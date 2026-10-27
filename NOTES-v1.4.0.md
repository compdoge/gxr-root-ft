# v1.4.0 - gaze conditioning and VD-freeze fix milestone

Release notes for v1.4.0. Verification below covers offline behavior only.

The owner reports that v1.3.14's Manager-cgroup escape resolved the VD freeze
in testing. v1.4.0 retains that behavior without changing its migration or
watchdog policy. This is a report of successful field use, not proof that all
tracking freezes share that mechanism.

## Wink/squint work

The v1.3.14 source combined gaze sample deltas in milliseconds with One Euro
cutoffs in Hz. At a 16 ms update, the 0.35 Hz narrowed-lid filter accepted about
97.2% of the newest noisy sample instead of 3.4%. The v1.4.0 correction makes
the existing settings meaningful rather than simply increasing smoothing.

- Filter each eye only on a new sample, with independent freshness and
  previous-raw-sample velocity.
- Do not seed from an untrusted first sample. Hold a previously good gaze when
  that eye is stale or distrusted; reset velocity and bound the first reacquire
  step rather than snapping to centre or to the raw direction.
- Reject malformed eye indices and non-finite direction components.
- Add wink entry/exit hysteresis and an early raw-wink distrust path within
  the existing lid/pitch guards. Reset the fold after missing face data and
  remove the old artificial 100 ms first-step shortcut.
- Correct the WebUI wink-threshold tuning hint (lower catches more winks;
  higher avoids partial closures being treated as winks).

Independent per-eye gaze, firmware probe offsets, the UDP packet format and the
PC-side module are preserved. No attempt is made to copy undocumented vendor
eyelid thresholds or to replace per-eye gaze with a single combined gaze.

## Offline verification

- Full module/relay suite under WSL Ubuntu GCC 15.2: 142 passed, 0 failed.
- The suite includes the portable gaze test with 58 deterministic checks:
  time units, 30/60/72 Hz steps, previous-raw derivative, noise suppression,
  duplicate samples, startup distrust, hold/release, dropout, per-eye freshness,
  wink hysteresis, look-down guard, finite inputs and the first-step ramp.
- Final host relay/test compiler logs are empty with `-O2 -Wall -Wextra`.
- Android AArch64/API 29 binary rebuilt with existing NDK r29 and copied into
  the module; native and module versions are both 1.4.0 (versionCode 36).
- Bundled binary SHA-256:
  `e12f7be3d74bddb435350372617beae31117ec23e028842f0319434e7be9b716`.
- VD startup scripts are unchanged from v1.3.14. No headset or PC-module
  installation or live tracking test was performed during this development.

## Important limitation

The corrected filter introduces its intended latency. In particular, the
existing 0.35 Hz narrowed-lid setting is deliberately slow. Keep mathematical
correctness separate from a claim that the defaults feel best on a headset.
Wink/squint behavior has not been live-tested as part of this task.

See `headset/GAZE-WINK-INVESTIGATION.md` for the source and exact-AZF3 binary
evidence behind the change. Headset deployment and live validation remain
separate from this release.
