# Druta 1.10.1c diagnostic prerelease

This build adds a local bug-report export to the combined Pascal/Ampere,
Turing, Blackwell, and experimental GM204 tree released as 1.10.1b. Those
changes are still on a feature branch and have not been merged into `main`.

## Bug-report ZIP

In either native layout, choose **Device → Create GitHub bug report ZIP...**.
The archive contains a readable device report, structured session and
capability fields, up to 100 recent operation entries, and a short issue
template. It captures the current selected-device snapshot without changing
GPU settings or making another hardware request. It is saved locally for
review; Druta does not submit it to GitHub.

The export omits GPU UUIDs and lines containing local paths. Review its
free-form driver messages before posting. Missing or stale readings remain
marked, and reported requests do not establish physical effect.

## Validation and limits

All 174 native tests passed. They cover the ZIP writer, redaction, structured
power-policy fields, and the menu action. A generated fixture archive also
opened with Windows' standard ZIP reader. The packaged build passed its host
control run: four binary hashes, ABI, probe and worker checks, and 23 fixture
GUI phases. On a TITAN RTX with driver 621.24, the running app saved a real
read-only report ZIP with the expected four files, and its readable report
contained no literal GPU UUID or Windows path. The earlier GTX 980 power-table
experiment still lacks a live card test. Legacy Windows guest behavior and the
combined Pascal/Ampere rerun remain unverified for this exact build.

## Downloads

Extract **Druta-native-legacy-x64-1.10.1c.zip** and run `druta-ui.exe`.
**Druta-legacy-x64-1.10.1c-guest-check.zip** contains the separate legacy
Windows validation utility. **SHA256SUMS.txt** lists both ZIP checksums.
