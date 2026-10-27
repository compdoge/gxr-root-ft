# Wink/squint gaze instability investigation

Date: 2026-10-26. Offline only. No relay code or device state changed.
Source baseline: commit `1655258`, relay v1.3.14. The owner reports the separate
freeze mitigation works; this investigation does not revisit that issue.

This is the historical v1.3.14 investigation. Its proposed fixes were later
implemented in v1.4.0; see `../NOTES-v1.4.0.md` for the changes and verification.

## Primary finding: filter time units are wrong

`gxr_alvr.c:302` defines `now_ms()` as `now_us() / 1000`.
`compute_and_send()` obtains `now` from that clock. At lines 2015-2017, the gaze
filter uses `now - g_gazeMs` directly as `dt`, with a fallback from
`tx_period_ms()`. Both are milliseconds. Its derivative and alpha equations at
lines 2097-2101 then combine this value with cutoffs declared in Hz.

For `alpha = 1 / (1 + (1 / (2*pi*cutoff_hz)) / dt_seconds)`, the update interval
must be seconds. This is a direct dimensional error, not a fitted hypothesis.

Calculated at 16 ms, ignoring the small adaptive-cutoff contribution:

| Cutoff | Current new-sample weight | With seconds |
|---|---:|---:|
| 1.5 Hz, normal gaze | 0.993412 | 0.131037 |
| 0.35 Hz, narrowed-lid gaze | 0.972365 | 0.033990 |
| 1 Hz, derivative smoothing | 0.990151 | 0.091348 |

Thus the current narrowed-lid smoothing passes almost all the noisy input.
The derivative magnitude is also calculated per millisecond, rather than per
second, weakening the speed-dependent cutoff term. Any prior estimate of
hundreds of milliseconds of *current* squint-filter lag based only on the
configured Hz values is incorrect: the implementation does not realize those
cutoffs. Correcting units will introduce the intended smoothing and its real
latency, which must be tested rather than assumed desirable.

## Exact-build vendor check

Retained AZF3 eye host: `libperception_eye_tracking_host_plugin.so`, 20,796,824
bytes, SHA-256
`b621f85c50059fcd4b4f0cb3ba9aebbeb0cee6298d6572ab64fa5ad13afb6882`.
Read only from the artifact identified by the retained vergence-audit report.
Bounded disassembly used the existing Android NDK r29 `llvm-objdump`, not
execution of the target. REA has no configured native analysis provider on this
Windows host; no provider or dependency was installed and no target was opened.

Observed static facts:

- The vendor One Euro core at `0x4946fc` subtracts timestamps at `0x49472c`,
  converts the delta to floating point, multiplies by the double at `0xc7fb0`
  (`1e-9`, checked from original bytes), then takes its reciprocal at
  `0x494750`. The alpha calculation uses the reciprocal of that frequency.
  Unlike the relay, it explicitly accounts for time units.
- Config factory `0x49396c` passes default property value 0 at `0x4939a0`.
  Its byte jump table at `0xd44dd` resolves cases 0..3 to `0x493b14`,
  `0x4939d8`, `0x493a00`, `0x493a2c`. The default writes config words 0,1
  from `0xc8110`, and zero at config+0x14.
- Filter constructor `0x493c20` has jump table `0xd44e1`. Case 0 targets
  `0x493cf8`, which writes a null filter pointer. Thus default type 0 really
  selects no optional filter; this was only inferred in the older report.
- The per-frame manager at `0x487fe0` obtains eye-state output at `0x488048`.
  It loads its filter pointer at `0x48811c` and skips filtering when null.
  A non-null filter is applied through `0x48865c`, with output read back at
  `0x488674`. These facts do not establish the exact OpenXR consumer's active
  settings or prove its blink fallback semantics.

Do not attribute stable OpenXR behavior solely to optional vendor smoothing.
The retained audit establishes that the client gaze is derived from a combined
gaze point, whereas the relay hooks raw independent per-eye tensors. Validity,
binocular fallback and later processing can differ even with that filter off.

## Other source-level mechanisms

These are observed code paths; their contribution to a particular user's
visible shake remains inferred.

1. Wink fold uses a single raw closure-gap threshold of 0.35, without separate
   enter/exit thresholds (`1797-1802`). It ramps emitted lid closure over 200 ms.
   Gaze trust later consumes that *modified* openness (`2065,2077-2088`). A raw
   direction can already be corrupted before the emitted lid triggers hold;
   hold preserves the latest filtered output, not a separately recorded clean
   pre-wink sample. Gate chatter can also alternate hold and update.
2. Raw gaze pitch is itself used to decide whether a low lid means blink
   (`2071-2086`). A corrupted pitch below the -20 degree guard can evade the
   blink and soft-smoothing branches. Removing that guard blindly is not safe:
   retained captures show genuine downward gaze drives low face-model openness.
3. Both eyes share `g_eyedir_ms`; either eye refreshes it, and the mask is not
   expired per eye (`2005,2063,2168-2171`). One eye can therefore remain stale
   while the other keeps the pair apparently fresh. With no fresh pair, the
   zero-initialized gaze tail is emitted instead of the last good gaze.
4. The wink ramp advances on compute time while reusing a face sample for up to
   500 ms, and its boost is not reset in the no-face branch (`1788-1815`). A
   face-data interruption can change apparent closure and trust independently
   of actual eyelid movement.
5. There is no vendor eye-state input to the relay. Its pupil/lid/pitch trust
   rules are heuristics, not the OpenXR validity contract. Pupil candidate
   selection and an expired baseline also deserve separate review, but neither
   is necessary to demonstrate the filter defect.

## Correction to older eyelid RE conclusions

The retained `eye-postprocessing-re.md` (2026-10-13) recovered vendor eyelid
math but left its order relative to the relay hook unresolved (section 7.4).
Its earlier assertion that the relay necessarily double-counted an already
applied fold should not be repeated as established fact.

Commit `a24ed93` records the later 2026-10-17 wink capture: the raw wink closure
only reached 0.53-0.66, while a bilateral blink reached 1.00. That newer evidence
supports the current pre-remap interpretation. The vendor remap thresholds and
the complete blink-state behavior remain unresolved; do not invent replacements
and describe them as matching OpenXR.

## Recommended next implementation scope

1. Correct gaze-filter time units, isolate the math in a testable helper, and
   add deterministic step/noise tests at multiple input intervals. Verify the
   adaptive term and derivative history too, rather than merely changing a
   cutoff constant. Avoid mixing the fix with arbitrary beta retuning.
2. Test hold/reacquire transitions, per-eye freshness and wink threshold chatter
   offline. Fix demonstrated state bugs separately from perceptual tuning.
3. Preserve true independent per-eye gaze; replacing it with combined gaze may
   look stable by discarding the capability that the relay exists to expose.
4. Treat actual vendor-state or later-stage gaze probe adoption as a separate
   exact-build change. Static addresses alone do not establish a safe live hook.

No live capture, install, source-code fix, commit or release was performed by
this investigation. No scratch files or native provider sessions were created.
