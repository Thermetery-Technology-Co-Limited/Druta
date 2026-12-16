# Druta 2.0.1a — SLI prerelease

On the reported dual TITAN RTX setup, enabling SLI left the second card's
XOC slider at 100–320 W and disabled **Max it**. This prerelease addresses
both symptoms when Windows exposes a shared adapter for the group.

Druta checks the selected GPU against every member reported by the driver.
It uses that card's own power requests and frequency-lock status for
**Max it** and its Undo checks. If Druta cannot verify the target, the
extended range stays unavailable.

## Check your setup without applying a tune

1. Extract **Druta-native-legacy-x64-2.0.1a.zip** and run `druta-ui.exe`.
   Keep the extracted files together. **SHA256SUMS.txt** contains the ZIP checksum.
2. With SLI enabled, select each card by PCI slot. In Verbose, open
   **Advanced → Registry / BIOS overrides → Tuning support** to inspect the
   XOC range. On a supported TITAN RTX, the expected range is 0.001–1,999 W.
   The upper value is a software request ceiling. Firmware limits still apply.
3. With XOC enabled, inspect **Max it** and its tooltip. Leave **Apply** and
   **Max it** untouched. An active clock lock can still prevent Max it.
4. If a card still shows the nominal range or an unexpected refusal, select
   that card and use **Device → Create GitHub bug report ZIP**. Include the
   PCI slot and SLI configuration when reporting the issue.

## Validation

The packaged DLL passed 1,061 targeted tests, including 71 simulated SLI
cases. These cover every non-primary GPU position in two-, three- and
four-way groups, request readback and restoration, and ambiguous or
changing adapter identities. The packaged app passed 24 rendering checks.
Physical SLI verification is still pending.

[Druta 2.0.0](https://github.com/Thermetery-Technology-Co-Limited/Druta/releases/tag/2.0.0)
remains the stable release.
