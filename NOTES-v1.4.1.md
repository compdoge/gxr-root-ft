# v1.4.1 - gaze responsiveness and blink cross-eye fix

Release notes for v1.4.1. Verification below is offline only.

## Why

v1.4.0 fixed a unit bug: the One Euro gaze filter was given milliseconds where it
expects seconds, so before v1.4.0 it barely smoothed at all. The cutoffs were
not retuned for the corrected units. With the fix in place:

- Normal gaze (1.5 Hz, beta 0.01) became a plain 1.5 Hz low-pass, taking about
  250 ms to reach 90% of a 15 deg saccade.
- In the narrowed-lid band (below openness 0.75, which also covers smiles and
  squints), 0.35 Hz took about 1 s.

Users reported eye tracking as "super smoothed", "slow motion", and "not as
responsive as default".

Eyes also went cross-eyed on blinks and squints. Verbose relay logs from the
owner's headset (I610UEU2AZF3, about 40k gaze rows, 930 blinks) show why:

- The raw per-eye direction goes bad about one frame before openness reports
  the lid shut. The last logged frame before a detected blink has a p90
  left/right vergence error of 10 deg, against a 2.9 deg open-eye baseline.
- The trust gate then held that corrupted onset sample for the whole blink.

## Changes

- Retuned gaze defaults for the real units. The raw direction vector is not unit
  length (z is about 2), so a fast saccade moves a component at about 7 units/s.
  - Normal: `--gaze-smooth-fmin 4.0`, `--gaze-smooth-beta 2.0`,
    `--gaze-smooth-dcut 4.0` (were 1.5 / 0.01 / 1.0).
  - Narrowed lid: `--gaze-soft-fmin 1.0` (was 0.35) plus the new
    `--gaze-soft-beta 0.5`.
  - Offline step and noise simulation at 30 and 60 Hz:
    - A 15 deg saccade reaches 90% in about 33 ms (was about 250 ms).
    - 1 deg rms still-eye noise comes out at about 0.5 to 0.6 deg rms.
    - In the narrowed-lid band, a saccade takes about 200 ms (was about 1 s), and
      6 deg rms squint jitter comes out at about 3 deg rms.
- Blink-onset rollback, `--gaze-blink-rollback-ms 100`. On the first untrusted
  sample, the eye holds the output from at least 100 ms earlier, not the
  corrupted onset frame. The history is consumed so back-to-back blinks cannot
  jump further back.
- Blink/squint vergence limit, `--gaze-max-converge 20` and
  `--gaze-max-diverge 6` (deg, 0 = off).
  - Applied only while an eye is untrusted, in the narrowed-lid band, or held,
    and for `--gaze-verg-window-ms 250` afterwards.
  - With open eyes it never applies, so a deliberate cross-eye passes through
    untouched. Crossing on purpose while squinting is still limited.
  - Applied to the true yaw before the swap/invert mapping.
  - Both eyes move by half the excess, so the shared gaze direction is kept.
- Reopen settle, `--gaze-reopen-ms`, is available but defaults to 0 (off). In a
  replay of the field logs, 80 ms made post-blink vergence error slightly worse.
- WebUI developer options expose all of the above. Fields equal to their default
  are not written, so a user who never changed a gaze option gets the new
  defaults. A value saved explicitly in `devopts` still overrides them.
- Native and module version 1.4.1, versionCode 37.

## Offline verification

- Full module/relay suite under WSL Ubuntu: 142 passed, 0 failed.
- The gaze selftest adds checks for:
  - rollback and hold
  - reopen settle
  - rollback/settle off matching the v1.4.0 path bit for bit
  - saccade speed and jitter damping of the new defaults
  - the vergence clamp
- Field-log replay through `gaze_state.h`, blink windows, emitted vergence
  excursion from the pre-blink baseline:
  - Rollback lowers the median during a blink from 2.5 to 1.8 deg.
  - Over the whole blink window, the gated limit brings the p99 vergence
    excursion from 20.1 to 16.6 deg. An always-on limit gave 16.5 deg, so gating
    it to blinks and squints loses essentially nothing.
  - The logs are a 50 ms verbose subsample, not every probe sample, so treat
    these as indicative.
- Android AArch64/API 29 binary rebuilt with NDK r29 and copied into the module.
  - Bundled binary SHA-256:
    `a03defa7e83ff312417597045cc23d0a27e4c8e18c062166c5c784c4e14f4e4e`

## Not verified

- No headset install or live wear test was done for this release.
- Whether the new defaults feel right on other users' faces and fits still needs
  live feedback.
- The crossing reports were about blinks and squints. A separate report of
  crossing with the headset closed or off was not found in the logs or chats
  reviewed.
