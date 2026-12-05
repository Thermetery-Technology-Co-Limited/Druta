# Druta 1.10.4 — stable native release

Druta 1.10.4 supersedes 1.10.3. It contains the native administrator-approval
fix from PR #105. Tuning controls and the native core's GPU request formats are
unchanged from 1.10.3.

## Download and run

Extract **Druta-native-legacy-x64-1.10.4.zip** and run `druta-ui.exe`.
Keep the files together. `SHA256SUMS.txt` lists the ZIP checksum.

## Administrator approval

- An interactive launch requests Windows administrator approval before opening
  the GPU session. If approval is declined, Druta remains available for
  monitoring and offers **Restart as administrator** in the header and File menu.
- The elevated UI loads the native core and starts its native workers under its
  active administrator token. A selected GPU is carried across the relaunch by
  PCI slot and expected UUID.
- A sign-in profile task registered with this build uses the highest available
  run level. A task without an active administrator token exits before opening
  the GPU or applying a profile. Disable and re-enable an older sign-in task to
  register it with the new run level.
- Standalone Python experiment scripts are separate processes. Launch them
  elevated when their write path needs administrator rights.

## Validation and limits

On a standard-user launch, the Windows approval flow reached an elevated
native UI and watchdog, and the UI loaded `drutacore.dll`. On a TITAN RTX with
driver 621.24, small native power, fan, core and memory requests were applied,
read back and restored. The Python backend independently round-tripped a 1 W
power request. Native BIOS relationship inspection and read-only preview worked;
override activation was not tested on 621.24.

The legacy x64 package audits the four shipped binaries against XP x64, Vista
and Windows 7 import inventories. That audit checks loader compatibility; it is
not a live functional test of the administrator prompt on those systems.
