# Druta 1.10.1b

This native x64 prerelease combines the Pascal/Ampere work in PR #99, the
TITAN RTX/Turing validation in PR #100, the Blackwell changes in PR #101, and
an experimental GM204 power-table control. It is built from the combined
experiment branch; these pull requests have not been merged into `main`.

## Changes since 1.10.1a

- Turing clock, power, current, rail, V/F, and BIOS relationship operations now
  use the captured layout and exact request or image readback. The 417.35
  firmware descriptor relocation is qualified without relaxing complete-image
  restoration.
- Blackwell accepts the observed legacy32/V40 client-power and BIOS
  relationship layouts when their packet geometry and selected metadata match.
  The VRAM timing page clearly marks Turing and newer as unsupported.
- The Classic profile bar can capture and save directly to a selected slot.
- Maxwell cards with the understood V30 power table expose an **experimental**
  board-power maximum editor. It previews one selected row, requires an
  explicit activation and GPU refresh, and retains a receipt for exact-image
  restoration. A request is bounded to 10% above that ROM's original maximum.
  It does not flash the ROM.

## Verification and limits

The TITAN RTX matrix in PR #100 covers ten NVIDIA driver versions from 417.35
through 621.24 on one Windows 10 adapter. PR #101 records five RTX 5080
driver versions from 595.97 through 621.40. The 1999 W tests were idle
software-request checks; they do not establish physical enforcement at that
power. The earlier GTX 1050 Ti and RTX 3070 Ti matrix is in PR #99.

The attached GTX 980 ROM passed 27 bounded planner checks. The GM204 editor's
driver acceptance and physical effect have **not** been tested on a GTX 980.
The Pascal/Ampere host still needs the affected-control rerun against this
combined tree. Older Windows startup and render behavior also require guest
testing; import checks alone do not establish it.

The combined build passed all 173 native regression tests and the XP x64,
Vista x64, and Windows 7 x64 import audits for its packaged binaries. The
separate guest-check kit passed its host control run, including binary hashes,
ABI, probe, worker loader, and 23 fixture GUI phases on Windows 10. This host
run does not replace testing in the older Windows guests.

## Downloads

Extract **Druta-native-legacy-x64-1.10.1b.zip** and run `druta-ui.exe`.
**Druta-legacy-x64-1.10.1b-guest-check.zip** contains the separate legacy
Windows validation utility. **SHA256SUMS.txt** lists both ZIP checksums.
