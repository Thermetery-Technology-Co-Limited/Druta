# Druta 1.11.0 — Expert profile browser prerelease

Open **Expert profiles** with the gold trophy in Classic or Focused. Each
GPU now has a group of tunes with a count. Druta puts the selected GPU's
Device ID first when there is a match. Click a card to see its settings.
Browsing leaves the GPU alone.

![Two Titan Xp tunes in the bundled catalog](https://raw.githubusercontent.com/Thermetery-Technology-Co-Limited/Druta/1.11.0/releases/screenshots/1.11.0/titan-xp.jpg)

## Finding a tune

- Search for a GPU, author, cooling tag, title, VRAM, Device ID or clock
  speed. Try `2075` in **Bundled** to find the internal binning tune.
- **GitHub** and **Bundled** show separate catalogs. Their numbers count
  all profiles in each source. The count beside a GPU follows your search.
- Review one tune at a time. **Discard** lets you choose another before
  applying. **Preflight** and **Apply expert profile** remain separate.
  A different Device ID still blocks loading unless you override it once.

## Two Titan Xp examples

| Jiacheng's air-cooled tunes | Core | De-flatten | NVVDD limits |
| --- | ---: | ---: | --- |
| GitHub and bundled | 2062 MHz | 1100 mV | Vrel and Alt-rel at 1.100 V |
| Thermetery internal binning, bundled | 2075 MHz | 1093.75 mV | Unchanged |

**Both tunes are for benchmarking only.** These are requested settings.
Actual clocks and voltages depend on the card. If you applied the 1.100 V
tune, use Undo to restore the previous limits before returning to stock
rails. Choosing the binning tune leaves existing rail limits in place.

![GitHub profile with both requested limits](https://raw.githubusercontent.com/Thermetery-Technology-Co-Limited/Druta/1.11.0/releases/screenshots/1.11.0/github.jpg)

## Download and checks

Extract **Druta-native-legacy-x64-1.11.0.zip** and run `druta-ui.exe`.
Keep all files together. The checksum is in **SHA256SUMS.txt**.
[1.10.4](https://github.com/Thermetery-Technology-Co-Limited/Druta/releases/tag/1.10.4)
remains the stable release.

All 181 native tests and 24 packaged UI smoke-test phases passed. The
screenshots use preview mode. GPU write tests used simulated hardware.
These checks do not establish stability on a physical card.

[Using an expert profile](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/1.11.0/native/ui/README.md#expert-profiles)
· [Share a tune](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/1.11.0/expert-profiles/README.md)
