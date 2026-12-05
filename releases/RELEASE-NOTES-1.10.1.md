# Druta 1.10.1 — stable native release

Druta 1.10.1 supersedes 1.10.0 as the latest stable release. It combines the
Pascal/Ampere, Turing, and Blackwell updates from the 1.10.1a–c prereleases,
the experimental GM204 power-table editor, and the local diagnostic ZIP export.

## Download and run

Extract **Druta-native-legacy-x64-1.10.1.zip** and run `druta-ui.exe`.
**Druta-legacy-x64-1.10.1-guest-check.zip** is a separate legacy Windows
validation utility, not the app. **SHA256SUMS.txt** lists both ZIP checksums.
Read the [manual](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/1.10.1/MANUAL.md)
before applying hardware or firmware changes.

## Changes since 1.10.0

- Classic adds five quick profile slots, direct Apply and Save, and an explicit
  option to apply one supported profile at Windows sign-in. The V/F editor
  shows staged edits and preserves a hold when a second GPU window opens.
- Pascal and Ampere clock, voltage, ClientPower, and BIOS relationship paths
  handle additional observed packet layouts with exact request or image
  readback. Turing clock, power, current, rail, V/F, and BIOS relationship
  operations use qualified layouts and explicit verification.
- Blackwell accepts the observed legacy32/V40 client-power and BIOS
  relationship layouts when packet geometry and metadata match. The VRAM
  timing page marks Turing and newer as unsupported.
- GM204 cards with a qualified V30 power table expose an **experimental**
  board-power maximum editor. It previews one selected row, requires an
  explicit activation and GPU refresh, and keeps a receipt for exact-image
  restoration. It does not flash the ROM. Its GTX 980 driver acceptance and
  physical effect have not been tested on a live GTX 980.
- **Device → Create GitHub bug report ZIP...** saves a local selected-device
  snapshot, structured capability and power-policy fields, and up to 100
  recent operations. It makes no new GPU request and does not upload. Review
  the ZIP before attaching it to a public issue.

## Validation and limits

The combined source passed 174 native tests and the packaged XP x64, Vista
x64, and Windows 7 x64 import audits. The package passed its Windows 10 host
control run, including four binary hashes, ABI, probe, worker, and fixture GUI
checks. A TITAN RTX on driver 621.24 saved a live, read-only diagnostic ZIP
with the expected four files. The earlier TITAN RTX, RTX 5080, GTX 1050 Ti,
and RTX 3070 Ti matrices are described in the 1.10.1a–b notes and linked PRs.

Legacy Windows guest behavior and the combined Pascal/Ampere affected-control
rerun have not been verified for this exact build. The 1,999 W setting is a
software request ceiling; driver, firmware, and board limits still apply.
Request readback does not prove a physical clock, power, or voltage effect.

This stable release is tagged from the combined release branch. The combined
changes have not yet been merged into `main`.
