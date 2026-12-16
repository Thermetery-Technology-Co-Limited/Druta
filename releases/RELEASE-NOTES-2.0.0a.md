# Druta 2.0.0a — Focused dashboard prerelease

Choose **Skin → Focused** to try the new dashboard. Druta still opens in
**Verbose (Classic)**. If the window is narrow, look under **View** for the
skin and language menus.

## Tuning and live readings side by side

On a wide screen, **Daily tuning** keeps the controls and Apply buttons on
the left. On the right you can watch clocks, temperature, power, utilization
and voltage while you edit. The V/F preview shows the current curve in teal
and a matching draft in amber. Select **Open V/F curve** to edit it.

![Focused on a Titan Xp with tuning controls, live readings and the V/F curve](https://raw.githubusercontent.com/Thermetery-Technology-Co-Limited/Druta/2.0.0a/releases/screenshots/2.0.0a/daily.png)

## Smaller windows

Narrow the window and the panels stack. Your draft stays intact. Collapse
**Operation log** to free up space and keep the latest message visible.

![The compact Focused dashboard in Simplified Chinese](https://raw.githubusercontent.com/Thermetery-Technology-Co-Limited/Druta/2.0.0a/releases/screenshots/2.0.0a/compact.png)

## Languages, colors and monitoring

- Switch between English, Brazilian Portuguese, Simplified Chinese and
  Traditional Chinese. The Chinese options require a supported Windows font.
  Some technical labels and diagnostic messages remain in English.
- Choose **Skin → Load custom skin...** and open the included
  `example.druta-theme` to try Forest. Choose **Default colors** to switch back.
- In **Monitor**, use **Shunt mod** under board power to switch between raw
  and corrected watts for this session. The switch leaves saved resistances
  and GPU power settings alone.

![Focused Monitor in Brazilian Portuguese with the bundled Forest theme](https://raw.githubusercontent.com/Thermetery-Technology-Co-Limited/Druta/2.0.0a/releases/screenshots/2.0.0a/monitor.png)

**Expert profiles → Contribute** now shows how to share a tune. Verbose
keeps the rail voltage controls in view when resizing, and Monitor tooltips
no longer wrap their labels one character at a time.

## Windows x64 download

Extract **Druta-native-legacy-x64-2.0.0a.zip** and run `druta-ui.exe`.
Keep the files together. Use **SHA256SUMS.txt** to verify the download.
This is a prerelease. [1.10.4](https://github.com/Thermetery-Technology-Co-Limited/Druta/releases/tag/1.10.4)
remains the stable release.

All 184 native tests and 24 rendering checks on the packaged app passed.
The screenshots show live readings from a Titan Xp and an RTX 3090 Ti.
No tuning changes were applied to capture these screens. The settings shown
are specific to those cards.

[Make a skin](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/2.0.0a/native/ui/THEMES.md)
· [Translate Druta](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/2.0.0a/native/ui/TRANSLATIONS.md)
· [Share a tune](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/2.0.0a/expert-profiles/README.md)
