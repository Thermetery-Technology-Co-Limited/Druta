# Druta 1.10.5 — Expert profiles prerelease

The gold **Expert profiles** button in Classic and Focused opens a catalog
of GPU tunes shared by overclockers. [1.10.4](https://github.com/Thermetery-Technology-Co-Limited/Druta/releases/tag/1.10.4)
remains the latest stable release.

Download **Druta-native-legacy-x64-1.10.5.zip**, extract it and run
`druta-ui.exe`. Keep the files together. The ZIP checksum is in
`SHA256SUMS.txt`.

## Two Titan Xp profiles from Jiacheng

| Air-cooled benchmark profile | Core target | De-flatten point | NVVDD limits |
| --- | ---: | ---: | --- |
| GitHub and bundled | 2062 MHz | 1100 mV | Vrel and Alt-rel at 1.100 V |
| Thermetery internal binning, bundled | 2075 MHz | 1093.75 mV | Start at stock. Leaves limits unchanged. |

Both profiles request XOC, 1600 MHz true memory, maximum fan and a 1999 W
power limit. These are requests. The card determines actual clocks, voltage
and power. **Neither profile is intended for daily use.**

## Before applying

1. Review the first-use warning. Opening the catalog checks GitHub without
   sending GPU details. Choose **Show bundled profiles** to see the offline copy.
2. Compare the card, memory and cooling. **Load for review** stages the
   settings. A Device ID mismatch blocks loading unless you explicitly
   override it for this load. A matching ID cannot guarantee stability.
3. Set **XOC session mode** to match the tune. Enable **Rail limits** for the
   1.100 V profile. Run **Preflight** and check the card-specific requests.
   Only **Apply expert profile** writes the tune.
4. Keep the required modes enabled through **Undo**. Undo the 1.100 V
   changes before switching to the binning profile. Loading the stock-rail
   profile will not reset previously changed ceilings.

[How to contribute a profile](https://github.com/Thermetery-Technology-Co-Limited/Druta/tree/main/expert-profiles)

## Screenshots

The screenshots use preview mode. Druta fetched the 2062 MHz profile from GitHub.

![Jiacheng's Titan Xp profile with both NVVDD limits](https://raw.githubusercontent.com/Thermetery-Technology-Co-Limited/Druta/1.10.5/releases/screenshots/1.10.5/03-github-profile.jpg)

| Classic interface | First-use warning | Bundled profiles |
| --- | --- | --- |
| ![Classic profile bar](https://raw.githubusercontent.com/Thermetery-Technology-Co-Limited/Druta/1.10.5/releases/screenshots/1.10.5/01-classic.jpg) | ![Risk acknowledgment](https://raw.githubusercontent.com/Thermetery-Technology-Co-Limited/Druta/1.10.5/releases/screenshots/1.10.5/02-first-use.jpg) | ![Both air-cooled tunes](https://raw.githubusercontent.com/Thermetery-Technology-Co-Limited/Druta/1.10.5/releases/screenshots/1.10.5/04-bundled-profiles.jpg) |

## Validation

All 181 native tests and all 24 phases of the packaged UI smoke test passed.
The four packaged binaries passed the XP x64, Vista and Windows 7 import
audits. The Apply, readback and Undo tests used
simulated hardware. This release check did not establish stability on a
physical GPU or test those operating systems.
