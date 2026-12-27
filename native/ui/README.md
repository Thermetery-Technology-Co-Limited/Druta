# Druta user guide

Druta monitors and tunes NVIDIA cards from Kepler to Blackwell. It comes with **absolutely
no warranty**: wrong voltages, and above all wrong writes to a voltage controller over I2C,
can destroy a card. Read
[Safety First](https://github.com/Thermetery-Technology-Co-Limited/Druta#safety-first-what-can-go-wrong)
before you change anything.

## Start

Run `druta-ui.exe`; nothing is installed. Windows asks once for administrator approval, which
every write to the card needs. Without it Druta only monitors.

Pick the card at the top. Moving a slider or typing a value only stages it. The card changes
when you press **Apply** beside it. **Undo last write** puts back what the last write
changed, and **Reset controls** returns the ordinary controls to stock.

**Layout** switches between **Verbose (Classic)**, with everything on a few dense tabs, and
**Focused**, with one page per task. The list beside it selects the language. Files to start
from are beside the program:
[skins](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/main/native/ui/THEMES.md) and
[translations](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/main/native/ui/TRANSLATIONS.md).

## Guides

| Topic | |
| --- | --- |
| Window, undo, GPU restart, bug reports, command line | [Getting started](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/main/docs/guide/getting-started.md) |
| Readings, all clock domains, shunt mods | [Monitor](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/main/docs/guide/monitor.md) |
| Offsets, power, fan, voltage, **Max it**, clock locks | [Controls](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/main/docs/guide/controls.md) |
| XBAR, SYS, VIDEO and firmware clock tables | [Per-domain clocks](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/main/docs/guide/per-domain-clocks.md) |
| Voltage/frequency curve | [V/F curve editor](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/main/docs/guide/vf-curve.md) |
| nvtune and Pascal BIOS timings | [Memory timings](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/main/docs/guide/timings.md) |
| Voltage controllers over I2C | [I2C controllers](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/main/docs/guide/i2c.md) |
| Quick slots, start at sign-in, catalogue | [Profiles](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/main/docs/guide/profiles.md) |
| Persistent firmware and driver overrides | [Registry and BIOS overrides](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/main/docs/guide/registry-overrides.md) |
| Power feedback, power saving, diagnostics | [Advanced controls](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/main/docs/guide/advanced.md) |

## If the screen stays black or Windows does not start

These commands need no working NVIDIA display and also run in Windows Safe Mode. Open an
administrator command prompt in the Druta folder with the same Windows account.

| After | Command |
| --- | --- |
| A firmware clock change | `druta-ui.exe --recover-clock-overrides`, which lists the saved slots, then the same command followed by the slot |
| A registry or BIOS override | `druta-ui.exe --registry-recover 0000:01:00.0`, with your card's slot |

Ordinary tuning is gone after a restart. Settings written to a voltage controller over I2C
can stay until the card has no power at all.

## Expert profiles

The gold **Expert profiles** button in both layouts opens a catalogue of tunes shared by
other users. The first visit asks you to accept the risks; Druta remembers that in
`%LOCALAPPDATA%\Druta\expert-terms.json`.

Druta fetches
[the catalogue](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/main/expert-profiles/catalog.json)
from GitHub and sends nothing about your card. If that fails it uses the last copy or the one
in the program; **GitHub** and **Bundled** switch between them.

Profiles are grouped by PCI device ID, your card's group first. A matching ID does not mean
matching hardware, and no profile guarantees stability. Only `[DAILY]` marks a tune intended
for everyday use. A tune marked **Rails unchanged** keeps rail changes you made earlier.

1. Check the model, memory, cooling and requested settings.
2. Choose **Load for review**. Another device ID blocks this unless you choose **Override and
   stage once**. A missing or contradictory ID cannot be overridden.
3. For a stock profile, restore stock voltages first. If the profile changes voltage limits,
   check Vrel and Alt-rel and tick **Rail limits**. Set **XOC** as the profile says. Leave both
   as they are until after an undo; undo does not change them.
4. Run **Preflight**. Druta computes each voltage limit from your card's own reference. For a
   tune with clocks, start from a stock curve and check the estimated clock and the memory
   offset. The clock is fitted to your card's steps, and the exact voltage point must exist.
5. **Apply expert profile** checks again, writes, reads back and records one undo for
   everything. If a step fails, look in the operation log.

**Discard** ends the review without undoing earlier writes. Expert profiles cannot be put on a
quick slot or applied at sign-in directly. **Contribute** shows
[how to share a tune](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/main/expert-profiles/README.md).

## Licence

Druta is free software under the GNU General Public License, version 3 or later; see
`COPYING`. The licences of the libraries it contains are listed in
[THIRD-PARTY-NOTICES](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/main/THIRD-PARTY-NOTICES.md).
Portions of this software are copyright © 2026 The FreeType Project
(https://freetype.org). All rights reserved.
