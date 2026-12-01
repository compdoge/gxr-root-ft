Galaxy XR face tracking relay v1.4.2 - clear saved status in the WebUI

A small WebUI fix on top of v1.4.1. Tracking behaviour is unchanged.

## What changed

- **"Saved" now means saved.** Changing any connection, developer or dilation
  field, or pressing **Reset to defaults**, removes the green "Saved" message.
- **Unsaved changes are no longer overwritten.** The page's 10 second refresh,
  Pause/Resume and saving another card could put the old value back over a change
  you had not saved yet. Edited fields are now left alone until you save them or
  press **Refresh**.
- **The developer options "Saved" message stays visible.** It was cleared almost
  immediately after saving.

## Coming from v1.4.0

v1.4.2 includes the v1.4.1 gaze retune and blink cross-eye fix. Gaze settings you
saved in the WebUI before still override the newer defaults. To use the new
defaults, open **Developer options**, press **Reset to defaults**, then
**Save & restart relay**.

## Validation and limitations

- Offline module/relay suite: 142 passed, 0 failed.
- The WebUI changes passed 25 checks against a simulated page and root bridge.
  They have not been tried in the KernelSU WebUI on a headset.
- The AArch64/API 29 binary was rebuilt with Android NDK r29 and reports v1.4.2.
- The v1.4.1 gaze changes still have not been validated on a headset.

For Galaxy XR SM-I610 firmware I610UEU2AZF3 and its exact-build probes. After
installing, check the current log for `v1.4.2 armed` to confirm the updated
relay is running.

Logs are not anonymized: they can include LAN IPs, process/app identities and,
with verbose mode enabled, eye measurements. Review or redact exports before
sharing them publicly.
