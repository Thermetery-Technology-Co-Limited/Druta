# Druta 1.10.3 — stable native release

Druta 1.10.3 supersedes 1.10.1 as the latest stable release. It combines the
pre-Pascal changes of the 1.10.1β–δ prereleases, the extended board-power
fixes of 1.10.2c and 1.10.2d, the older-driver board-power and feedback
controls, and a wider Max it and V/F hold. 1.10.2a–d were prereleases; there is
no 1.10.2 stable release.

## Download and run

Extract **Druta-native-legacy-x64-1.10.3.zip** and run `druta-ui.exe`.
**SHA256SUMS.txt** lists its checksum. The bundled `druta-probe.exe` is
read-only; review its report before sharing it. Read the
[manual](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/1.10.3/MANUAL.md)
before applying hardware or firmware changes.

## Changes since 1.10.1

### Max it and the V/F hold

- With XOC on, Max it requests the top of the XOC board-power range instead of
  the normal maximum. It never lowers a configured board request that is
  already higher.
- While Druta holds a V/F point, board power, power policies (including Core
  current), fan and the memory offset can still be applied, stocked and undone,
  and the hold is kept. A board request made during the hold still lets the
  driver derive Core current from it. **Load profile...** and **Saved
  requests** check only the controls they change; the numbered **Profile**
  buttons and the **Profile catalog** need a profile with nothing else apart
  from power labels.
- Voltage boost, core, clock-domain and voltage offsets, rail limits, V/F curve
  writes and voltage tables or limits still wait for the release, because they
  can move the held point or its headroom. Their controls are greyed out with
  the reason, and Druta refuses them before any write. Their Undo releases the
  hold first.
- **Hold selected point** and Ctrl+H record their own Undo entry, which only
  releases the hold. Releasing the hold removes it.
- Max it releases this window's own frequency lock and hold only after the
  checks that write nothing, so a refused Max it keeps both.
- A timing helper or CUDA worker exit that is not yet confirmed no longer
  appears as an uncertain hold. Hold and scoped profile Apply wait for it and
  say so.

### Board power, policies and firmware overrides

- After a live board request on a coupled policy table, Druta returns the
  unnamed current policies above their reported maximum to it. Core current
  keeps the value the driver derives from the board request, and Undo and
  profiles do not write that value back. This runs on Pascal, Ada and
  Blackwell. See the 1.10.2c and 1.10.2d notes on GitHub for the details.
- When the driver refuses a current-policy write, Druta re-sends one other
  in-range current policy unchanged, from a fresh table read. On the measured
  TITAN Xp a refused write otherwise held the core at 1,404 MHz until the next
  accepted policy write.
- On older drivers the native GUI reads the board's original power range and
  occupied feedback policies, and can preview, apply and undo the maximum-power
  ceiling and supported firmware feedback defaults. Both overrides persist
  across driver refreshes. Druta journals the original state and keeps Undo
  until a fresh process verifies the loaded ROM, registry state and policy
  readback.
- After a native firmware override restarts the GPU and reopens Druta, XOC,
  Rail limits and I2C rail are ticked again if they were ticked before.
- Older-driver fan readback and restoration stay on the verified control
  source, and the returned singleton V1 rail layout is checked before the
  direct NVVDD setter is used.

### Pre-Pascal, window and reports

- On pre-Pascal GPUs the core offset no longer needs a V/F table, and the board
  power slider uses the adapter's NVML setter and reported bounds without a
  decoded policy table. Both still need range checks and exact readback.
- An unhandled crash or a UI that stops responding for about 30 seconds opens
  a report window with Close and Restart. The optional dump and summary stay
  local under `%LOCALAPPDATA%\Druta\CrashReports`.
- After 2 s without a presented frame, the window replaces its Direct3D 9
  device. On one two-GPU machine it stopped drawing when the monitor moved to
  the other GPU.
- The probe records the complete returned V/F curve and boost-table packets,
  and more clock and memory fields, for layouts the parser rejects.

## Validation and limits

All 177 native tests passed in the release configuration. The four packaged
binaries passed the XP x64, Vista x64 and Windows 7 x64 import audits.
A second clean build of the four binaries, from the same source and toolchain
on the same machine, differed only in link timestamps and the probe's build
date. The packaged `druta-ui.exe` passed its read-only live smoke test (24 of
24 phases), including the phase that replaces a working Direct3D device.

One TITAN Xp (driver 566.36, VBIOS 86.02.3d.00.01, Windows 11 build 22000,
with the monitor attached) ran the Max it and hold flows with the packaged
`drutacore.dll`. The requests were applied through the UI's client code by a
test harness, not by clicking in the window.

| Step, XOC on | Board request | Core current | Hold | Core clock | Board power |
| --- | ---: | ---: | --- | ---: | ---: |
| Max it at idle, from 300 W | 1,999 W | 669.934 A, derived | 1093.75 mV, confirmed | 1999 MHz | 89 W |
| Same, CUDA memory-copy load at P2 | 1,999 W | 669.934 A | kept | 1999 MHz | 179 to 180 W |
| 1,998 W during the hold | 1,998 W | 669.667 A | kept | 1999 MHz | 181 W |
| 1,999 W, then Hold selected point | 1,999 W | 669.934 A | 1081.25 mV, confirmed | 1974 MHz | 183 W |

Where nvidia-smi was read (every step except 1,998 W), it reported the
matching power limit. Also seen during the holds:

- Policy 10, fan duty and the memory offset were applied and undone, and the
  hold was kept. Voltage boost, a core offset and Stock boost were refused
  with nothing written.
- A 200 A Core current pin applied during the hold. Its Undo left 200 A, as
  documented in 1.10.2d, and the next board request derived 669.934 A again.
- One reading just after the policy 10, fan and memory-offset writes showed
  the software power cap and software thermal slowdown reasons. The next
  reading, with those writes still applied, was clear.
- A Max it with its cap below the ramp floor was refused before any write and
  kept the hold.
- Undo returned the card to 300 W, Core current 218 A and all 80 V/F deltas
  as found. With XOC off, the Max it target was the normal 300 W maximum.

Not established:

- Max it's release of its own frequency lock is covered by native tests only.
  NVML frequency locks need Volta or newer, and only the TITAN Xp was written
  for this build.
- Re-ticking the gates after a firmware-override restart is covered by native
  tests only; no override restart was run with this build. The real monitor
  move between GPUs was not retested either.
- The load stayed below 190 W, far under 300 W, so no gain from the extended
  request and no behavior at the derived Core current limit was measured.
  3D loads, other boards, drivers and generations, and legacy Windows runtime
  were not checked with this build.
- The older-driver ceiling and feedback controls were qualified on TITAN Xp
  and RTX 3090 Ti across 10 drivers before this build, as described in
  [the regression ledger](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/1.10.3/experiments/adapter-regression-1.10.2d.md).
  They were not rerun with it.

The 1,999 W setting is a software request ceiling; driver, firmware and board
limits still apply. Request readback does not prove a physical clock, power or
voltage effect.

This stable release is tagged from the combined release branch. That branch
has since been merged into `main` with its files unchanged.
