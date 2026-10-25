#!/system/bin/sh
# Resolve the relay config, then run the relay under a respawn loop. Both
# service.sh (boot) and action.sh (Manager Action button) call this, so the
# config is read in exactly one place.
#
# The supervisor exists for two reasons:
#   - the sender has a watchdog that exits when its main loop really stalls (a
#     long unscheduled gap is logged and survived instead, see gxr_alvr.c), and
#   - nothing used to restart the relay after any exit, so one crash meant a
#     reboot or a manual Action tap.
# Because of it, a deliberate stop must kill the SUPERVISOR first: killing the
# relay alone would just make the supervisor start it again.
#
# Two exits are terminal and are NOT restarted: rc=137 (something outside this
# module killed the relay) and rc=5 once its bounded retries are used up (another
# relay holds the single-instance lock). See the respawn loop below for why.
MODDIR=${0%/*}
[ -f "$MODDIR/module.prop" ] || MODDIR=/data/adb/modules/gxr-alvr
LOG=/data/local/tmp/gxr_alvr.log
# rc=5 means another relay holds the flock. The holder may be the healthy relay
# that won a start race, an instance that has not finished its own SIGTERM exit
# (the relay disarms tracefs on the way out, which can take a moment), or one
# that is stopped/blocked and will never release the lock. A few fixed retries
# give only the "still exiting" case time to finish; they do NOT recover a stuck
# holder. Never keep spawning: the lock, not this loop, prevents two relays.
LOCK_RETRY_MAX=3
LOCK_RETRY_S=2

# pkill is not guaranteed to be on PATH in the minimal shell the Manager and the
# installer run with (customize.sh already carries the same fallback).
kill_matching() {
  /system/bin/pkill "$@" 2>/dev/null && return 0
  pkill "$@" 2>/dev/null && return 0
  return 1
}

# Sample from outside the relay: a process blocked in the kernel or frozen by a
# cgroup cannot write its own diagnostics until it resumes. Never print cmdline,
# environment, cgroup paths, or /proc/<pid>/stack (which can contain addresses).
relay_cpu_state() {
  [ -r "/proc/$1/stat" ] || return 1
  IFS= read -r statline < "/proc/$1/stat" || return 1
  # stat field 2 (comm) is parenthesised; fields after its final ") " start at
  # state (3), making utime/stime fields 12 and 13 of the remainder.
  case "$statline" in *') '*) ;; *) return 1 ;; esac
  set -- ${statline##*) }
  [ "$#" -ge 13 ] || return 1
  relay_state=$1
  shift 11
  case "$1:$2" in *[!0-9:]*|'') return 1 ;; esac
  relay_ticks=$(($1 + $2))
}

relay_freezer_state() {
  relay_freeze=unknown
  [ -r "/proc/$1/cgroup" ] || return
  while IFS=: read -r hierarchy controllers group; do
    # Kernel-supplied paths are only used for bounded reads; never log a path.
    case "$group" in /*) ;; *) continue ;; esac
    case "$group" in *'..'*) continue ;; esac
    case ",$controllers," in
      *,freezer,*)
        for base in /dev/freezer /sys/fs/cgroup/freezer; do
          if [ -r "$base$group/freezer.state" ]; then
            IFS= read -r relay_freeze < "$base$group/freezer.state" || relay_freeze=unknown
            return
          fi
        done
        ;;
      ',,')
        if [ -r "/sys/fs/cgroup$group/cgroup.events" ]; then
          while read -r key value; do
            if [ "$key" = frozen ]; then relay_freeze=$value; return; fi
          done < "/sys/fs/cgroup$group/cgroup.events"
        fi
        ;;
    esac
  done < "/proc/$1/cgroup"
}

monitor_relay() {
  relay_pid=$1
  if ! relay_cpu_state "$relay_pid"; then
    echo "gxr-alvr: sampler unavailable (initial process-state read failed)"
    return
  fi
  echo "gxr-alvr: sampler started"
  last_ticks=$relay_ticks
  still=0
  reported=0
  while sleep 2; do
    relay_cpu_state "$relay_pid" || return
    if [ "$relay_ticks" = "$last_ticks" ]; then
      still=$((still + 1))
      if [ "$still" -ge 2 ] && [ "$reported" -eq 0 ]; then
        relay_freezer_state "$relay_pid"
        case "$relay_freeze" in FROZEN|FREEZING|THAWED|0|1) ;; *) relay_freeze=unknown ;; esac
        relay_wchan=unknown
        if [ -r "/proc/$relay_pid/wchan" ]; then
          IFS= read -r relay_wchan < "/proc/$relay_pid/wchan" || relay_wchan=unknown
        fi
        # wchan should be a symbol, not a raw kernel address or arbitrary text.
        case "$relay_wchan" in ''|0x*|*[!a-zA-Z0-9_.-]*) relay_wchan=unknown ;; esac
        echo "gxr-alvr: sample: wall_s=$(date +%s) relay pid=$relay_pid cpu_ticks_unchanged=${still}x2s state=$relay_state wchan=$relay_wchan freezer=$relay_freeze (not proof of a stall)"
        reported=1
      fi
    else
      if [ "$reported" -eq 1 ]; then
        echo "gxr-alvr: sample: wall_s=$(date +%s) relay pid=$relay_pid cpu_ticks_resumed state=$relay_state"
      fi
      last_ticks=$relay_ticks
      still=0
      reported=0
    fi
  done
}

# An Action/WebUI start inherits the Manager's per-app cgroup. setsid does not
# detach from cgroups. Move only this --loop shell, before it forks the relay and
# sampler; never move the Manager, alter other controllers, or change the
# watchdog. The mount and exact app-leaf shape must match before any write.
unified_group() {
  [ -r /proc/self/cgroup ] || return 1
  while IFS=: read -r id controllers group; do
    if [ "$id" = 0 ] && [ -z "$controllers" ]; then
      case "$group" in /*) printf '%s\n' "$group"; return 0 ;; esac
      return 1
    fi
  done < /proc/self/cgroup
  return 1
}

escape_manager_cgroup() {
  original=$(unified_group) || {
    echo "gxr-alvr: cgroup: membership unreadable; using legacy start" >>"$LOG"
    return 0
  }
  case "$original" in
    /uid_*/pid_*)
      uid=${original#/uid_}; uid=${uid%%/*}
      app_pid=${original##*/pid_}
      case "$uid:$app_pid" in
        *[!0-9:]*|:*|*:) echo "gxr-alvr: cgroup: unexpected app leaf; using legacy start" >>"$LOG"; return 0 ;;
      esac
      ;;
    *) return 0 ;; # boot or already outside an app leaf
  esac

  root=/sys/fs/cgroup
  dest=$root/gxr-alvr
  # /proc/self/cgroup gives a hierarchy-relative path, not a mount point.
  # Do not write into an unverified bind mount or a guessed v1 hierarchy.
  if ! awk '$4=="/" && $5=="/sys/fs/cgroup" && / - cgroup2 / {found=1} END {exit !found}' /proc/self/mountinfo 2>/dev/null ||
     [ ! -r "$root/cgroup.controllers" ] || [ ! -e "$root/cgroup.procs" ] || [ -L "$dest" ]; then
    echo "gxr-alvr: cgroup: v2 root not verified; using legacy start" >>"$LOG"
    return 0
  fi
  created=0
  if [ ! -d "$dest" ]; then
    if ! mkdir -m 0755 "$dest" 2>/dev/null; then
      echo "gxr-alvr: cgroup: cannot create relay group; using legacy start" >>"$LOG"
      return 0
    fi
    created=1
  fi
  # A reused leaf could have been frozen by something else. Never enter it
  # unless its own freezer is readable and currently clear.
  if [ ! -r "$dest/cgroup.freeze" ] ||
     ! IFS= read -r frozen < "$dest/cgroup.freeze" || [ "$frozen" != 0 ]; then
    [ "$created" = 1 ] && rmdir "$dest" 2>/dev/null
    echo "gxr-alvr: cgroup: relay group not thawed; using legacy start" >>"$LOG"
    return 0
  fi
  if [ ! -e "$dest/cgroup.procs" ] ||
     ! { printf '%s\n' "$$" > "$dest/cgroup.procs"; } 2>/dev/null; then
    [ "$created" = 1 ] && rmdir "$dest" 2>/dev/null
    echo "gxr-alvr: cgroup: migration unavailable; using legacy start" >>"$LOG"
    return 0
  fi
  actual=$(unified_group) || actual=unknown
  if [ "$actual" = /gxr-alvr ]; then
    echo "gxr-alvr: cgroup: supervisor migrated out of app leaf (verified)" >>"$LOG"
    return 0
  fi
  # A write can succeed but membership verification can fail. Restore this
  # shell to its original leaf before allowing a legacy start in that case.
  if [ "$actual" != "$original" ]; then
    if ! { printf '%s\n' "$$" > "$root$original/cgroup.procs"; } 2>/dev/null ||
       [ "$(unified_group)" != "$original" ]; then
      echo "gxr-alvr: cgroup: migration state unknown; not launching relay" >>"$LOG"
      return 1
    fi
  fi
  [ "$created" = 1 ] && rmdir "$dest" 2>/dev/null
  echo "gxr-alvr: cgroup: migration not verified; using legacy start" >>"$LOG"
  return 0
}

# --loop <bin> <relay args...>: this is the supervisor itself.
if [ "$1" = "--loop" ]; then
  shift
  escape_manager_cgroup || exit 1
  delay=2
  lock_fail=0
  while :; do
    started=$(date +%s)
    "$@" </dev/null >>"$LOG" 2>&1 &
    relay_pid=$!
    monitor_relay "$relay_pid" >>"$LOG" 2>&1 &
    monitor_pid=$!
    # wait preserves the relay's exit code; the sampler never restarts or
    # signals the relay and is stopped before any supervisor retry.
    wait "$relay_pid"
    rc=$?
    kill "$monitor_pid" 2>/dev/null
    wait "$monitor_pid" 2>/dev/null
    ran=$(( $(date +%s) - started ))
    echo "gxr-alvr: relay exit timestamp wall_s=$(date +%s) pid=$relay_pid rc=$rc" >>"$LOG"
    if [ "$rc" = "5" ]; then
      holder=$(pidof gxr_alvr 2>/dev/null)
      if [ "$lock_fail" -lt "$LOCK_RETRY_MAX" ]; then
        # Retrying is safe: a losing start exits before it touches tracefs, so
        # it cannot disturb the relay that holds the lock.
        lock_fail=$((lock_fail + 1))
        echo "gxr-alvr: relay exited rc=5 (another relay holds the lock; holder pid=${holder:-unknown}); retry ${lock_fail}/${LOCK_RETRY_MAX} in ${LOCK_RETRY_S}s" >>"$LOG"
        sleep "$LOCK_RETRY_S"
        continue
      fi
      # Out of retries. Do not start a second relay and do not kill the holder:
      # it may be the healthy one. Say so instead of stopping silently.
      echo "gxr-alvr: relay exited rc=5; lock still held by pid=${holder:-unknown} after ${LOCK_RETRY_MAX} retries. Not starting a second relay and not killing the holder from here: it is either the relay that won the start or one that is stopped/blocked and cannot release the lock, and retries cannot free a stopped holder. Supervisor stopping; tap Action or WebUI Resume to try again" >>"$LOG"
      exit 0
    fi
    lock_fail=0
    if [ "$rc" = "137" ]; then
      # 128+9: something OUTSIDE this module sent SIGKILL (on Android that is
      # usually lmkd under memory pressure, or a vendor/thermal policy killing
      # background work). That is a decision about this process, not a crash, so
      # do not overrule it: restarting means rebuilding every uprobe and asking
      # the kernel for the whole ring buffer again, which is exactly the load the
      # killer was trying to shed, and if it keeps happening the two of us fight.
      # The relay is not running now; start it again from the Manager (Action
      # button) or the WebUI when it suits you.
      echo "gxr-alvr: relay was killed from outside (rc=137 SIGKILL); not restarting. Tap Action or use the WebUI Pause/Resume to start it again" >>"$LOG"
      exit 0
    fi
    # Back off on repeated failure: without this, a relay that can never start
    # (e.g. a firmware update moved the probed symbols, so arming fails with
    # rc=3) is retried every 2 s forever and logs a line every 2 s. A run that
    # lasted long enough to be healthy resets it.
    [ "$ran" -ge 60 ] && delay=2
    echo "gxr-alvr: relay exited rc=$rc after ${ran}s; restarting in ${delay}s" >>"$LOG"
    sleep "$delay"
    delay=$((delay * 2))
    [ "$delay" -gt 60 ] && delay=60
  done
fi

# ---- config (see README.md, "Option files") ----
PC=$(cat "$MODDIR/pc" 2>/dev/null)
PORT=$(cat "$MODDIR/port" 2>/dev/null)
[ -z "$PORT" ] && PORT=41463
MIRROR=$(cat "$MODDIR/mirror" 2>/dev/null)
TONGUE=$(cat "$MODDIR/tongue" 2>/dev/null)
EXTRA=""
[ -n "$MIRROR" ] && EXTRA="$EXTRA --mirror-port $MIRROR"
[ "$TONGUE" = "0" ] && EXTRA="$EXTRA --tongue-extras 0"
[ -f "$MODDIR/verbose" ] && EXTRA="$EXTRA --verbose"
if [ -f "$MODDIR/devopts" ]; then
  if grep -qvE '^(--[a-z0-9-]+( [A-Za-z0-9._,:/+-]+)?)?$' "$MODDIR/devopts"; then
    echo "gxr-alvr: ignoring devopts (unexpected content)" >>"$LOG"
  else
    EXTRA="$EXTRA $(tr '\n' ' ' < "$MODDIR/devopts")"
  fi
fi

# Shipped binary. Dev opt-in only: create "$MODDIR/dev" to prefer a binary
# pushed to /data/local/tmp/gxr_alvr (see README.md, "Dev mode").
BIN="$MODDIR/gxr_alvr"
if [ -f "$MODDIR/dev" ] && [ -x /data/local/tmp/gxr_alvr ]; then
  BIN=/data/local/tmp/gxr_alvr
fi

# ---- stop the previous pair: supervisor first, or it resurrects the relay ----
kill_matching -f "$MODDIR/supervise.sh --loop"
sleep 1
kill_matching -x gxr_alvr
sleep 1
pidof gxr_alvr >/dev/null 2>&1 && { kill_matching -9 -x gxr_alvr; sleep 1; }

# ---- fresh log per start; the previous run is kept as .1 for diagnosis ----
[ -f "$LOG" ] && mv -f "$LOG" "$LOG.1"
[ -f "$LOG.1" ] && chmod 644 "$LOG.1" 2>/dev/null
# Keep the log readable by a non-root adb shell. The Manager's WebUI runs
# service.sh/action.sh as root with a restrictive umask, so the file the shell
# redirect below creates would otherwise come out root-only (0600) and could not
# be pulled for diagnosis. Allow read access, but only root should write the
# diagnostics. Create it here before the redirect appends.
: >> "$LOG" 2>/dev/null
chmod 644 "$LOG" 2>/dev/null

# ---- start (EXTRA is a validated flag list, so word-splitting it is intended) ----
set -- "$BIN" --port "$PORT" --state-dir "$MODDIR"
[ -n "$PC" ] && set -- "$@" --pc "$PC"
for a in $EXTRA; do set -- "$@" "$a"; done
setsid sh "$MODDIR/supervise.sh" --loop "$@" &
sleep 1
echo "gxr-alvr: supervised relay=$BIN pid=$(pidof gxr_alvr) -> ${PC:-auto(broadcast)}:$PORT mirror=${MIRROR:-none}"
