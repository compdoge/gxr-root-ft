#!/system/bin/sh
# KernelSU module service script: start the supervised relay as root at boot
# (and in late-load mode). MODDIR = the module dir.
#
# All config reading lives in supervise.sh, which also supervises the relay
# afterwards (see that file and README.md).
MODDIR=${0%/*}

# A reboot ends a WebUI pause; without this the page would still say "paused".
rm -f "$MODDIR/paused" 2>/dev/null

# late_start can be very early; give the system/network a moment.
sleep 8

sh "$MODDIR/supervise.sh"
