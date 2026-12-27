# Druta

A monitor and tuner for NVIDIA cards from Kepler to Blackwell,
driven through NVAPI/NVML private interfaces. Available controls depend on the
generation and the current adapter's runtime capabilities. It edits supported V/F curves
with planners built around how the boost arbiter actually behaves, and reads and
writes the framebuffer-partition memory timing registers.

Druta is an independent, unofficial tool; see
[Trademarks and affiliation](#trademarks-and-affiliation).

> ### ⚠ Read before running
>
> Druta is meant to be maximally transparent and revelatory, giving you the owner as much control to your hardware as possible. We aren't here to adjudicate what you do to your GPU; that's your call as the owner, but part of being transparent is to clearly communicate to you the risks involved. Thermetery is not selling you anything here, and there is no in-house version of Druta that is more powerful or unlocked. 
>
> Druta writes GPU voltage, clock and memory-controller registers directly into the API.
> Read [Safety](#safety-first-what-can-go-wrong) before enabling any write path.
>
> Druta ships dangerous low-level I2C writing capabilities COMPLETELY IMPERVIOUS TO ANY DRIVER/BIOS SAFEGUARDS. This can be useful for overclocking, but that also means that there is ABSOLUTELY NOTHING BETWEEN YOU AND A PAPERWEIGHT GPU.
>
> Windows, NVIDIA Falcon, VBIOS, drivers, etc. cannot stop a I2C write. We tried to ship guardrails, but you need to understand the risk before enabling I2C voltage control, which is by default *disabled*. 
>
> This program comes with **ABSOLUTELY NO WARRANTY** — see sections 15 and 16
> of [COPYING](COPYING). You assume all risk of running it. We are not selling you anything. If you "purchased" a copy of Druta, please contact your local authorities and your bank for scams, because Druta is completely and forever free.  

**[Download the latest release](https://github.com/Thermetery-Technology-Co-Limited/Druta/releases/latest)** ·
[all versions and release notes](https://github.com/Thermetery-Technology-Co-Limited/Druta/releases)

Druta is one program file, `druta-ui.exe`. There is nothing to install: start it and pick
your card. Choose **Layout → Focused** for a responsive dashboard with live readings and a
voltage/frequency curve beside the tuning controls.

## System requirements

- An NVIDIA card from Kepler (GTX 600) to Blackwell (RTX 50), with NVIDIA's driver
  installed.
- 64-bit Windows. Druta is tested on Windows 10 and 11. The build also targets Windows 7
  SP1, Vista SP2 and XP Professional x64 SP2; for those only its imports are checked.
- Administrator rights to change anything. Monitoring works without them.
- For memory timings, except on Pascal, the separate program
  [nvtune](docs/guide/timings.md#nvtune).

## Documentation

| I want to… | Read |
|---|---|
| Start Druta, pick a card, undo, report a bug | [Getting started](docs/guide/getting-started.md) |
| Understand the readings | [Monitor](docs/guide/monitor.md) |
| Change offsets, power, voltage and fan, or use **Max it** | [Controls](docs/guide/controls.md) |
| Move XBAR, SYS or VIDEO clocks | [Per-domain clocks](docs/guide/per-domain-clocks.md) |
| Edit the voltage/frequency curve | [V/F curve editor](docs/guide/vf-curve.md) |
| Edit memory timings | [Memory timings](docs/guide/timings.md) |
| Control a voltage regulator over I2C | [I2C controllers](docs/guide/i2c.md) |
| Save a tune or load it at sign-in | [Profiles](docs/guide/profiles.md) |
| Use or share an expert tune | [Using a tune](native/ui/README.md#expert-profiles) · [Sharing yours](expert-profiles/README.md) |
| Override firmware and driver settings, or undo that when Windows does not start | [Registry and BIOS overrides](docs/guide/registry-overrides.md) |
| Use power feedback, power saving and diagnostics | [Advanced controls](docs/guide/advanced.md) |
| Make a skin or a translation | [Skins](native/ui/THEMES.md) · [Translations](native/ui/TRANSLATIONS.md) |
| See which cards and drivers were tested | [Tested hardware](docs/reference/tested-hardware.md) · [Drivers and adapters](docs/reference/driver-compatibility.md) |
| Know how it works | [Technical reference](docs/reference/technical.md) · [I2C controllers](docs/reference/i2c-controllers.md) |
| Build or change Druta | [Building and testing](docs/building.md) |

## Safety First: What can go wrong?

On increasing order of severity:

- **Benign, read-only:** all Monitor telemetry, and *reading* on the Timings
tab. To bring the card to its full memory clock, Druta may run an ordinary CUDA
bandwidth workload; it makes the card busy for a few seconds and writes no register.

- **Reversible, needs admin, cleared by a reboot:** clock offsets, power limit,
voltage boost, fan, both lock mechanisms, and every V/F curve edit. A V/F edit
can crash the display driver and hang the machine; a reboot clears the settings
either way. Firmware clock tables and Pascal BIOS timings also last one driver session.
Druta uses temporary registry records to load the edited image and then clears them.

- **Persistent registry overrides, needs admin:** selected VBIOS-field and driver-policy
changes activate after restarting the selected GPU and survive driver/Windows
restarts. Use **Restore previous registry settings** to undo them; restarting
Windows alone does not remove them. These overrides do not flash the physical VBIOS.
See [Registry and BIOS overrides](docs/guide/registry-overrides.md), also for the
recovery command.

- **Can hang the machine and corrupt data held in VRAM, also cleared by a reboot:** memory timing writes.
They are volatile — the driver reprograms these registers per clock band, so an
edit is not expected to survive a band transition, let alone a reboot. Use
**Restore captured initial** when you want a deterministic revert rather than relying on
that. Several checks sit in front of every write, and a backup of the card's first
registers is kept, keyed by its UUID.

- **Can hang the machine and CANNOT be cleared by a reboot**: I2C voltage misapplications. However, this can be cleared by a full and clean power cycle, as in completely discharging the GPU of power. We recommend unplugging the PSU and powering on the machine to bleed the capacitors. This clears all I2C writes. 

- **Can degrade your hardware and accelerate its aging**: excessive rail voltages, especially for later generations. Experience tells us that Ada GPUs are extremely susceptible to degradation, especially AD102 series. 

- **Can PERMANENTLY DAMAGE YOUR HARDWARE**: out of bound I2C writes, especially in the XOC mode. Druta rejects any voltage above 2V even in the XOC mode because any voltage above it is certainly a typo, but 1.8V is only conditionally workable under LN2 depending on the generations, never with a stock air cooler for your daily 3070. *You can break your GPU core/VRAM/VRM, or any combination of the above, permanently and irreversibly.*

## License

Druta is free software: you can redistribute it and/or modify it under the
terms of the **GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later
version**.

Druta is distributed in the hope that it will be useful, but **WITHOUT ANY
WARRANTY**; without even the implied warranty of MERCHANTABILITY or FITNESS FOR
A PARTICULAR PURPOSE. See the [GNU General Public License](COPYING) for more
details.

Copyright (C) 2026 Thermetery Technology Co Limited.

`SPDX-License-Identifier: GPL-3.0-or-later`

Third-party software with its licences, provenance and the source for binary releases are
covered in [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

## Trademarks and affiliation

"Druta" and "Thermetery" are trademarks of Thermetery Technology Co Limited.
The GPL grants no rights in them: you may redistribute and fork the code, but
not use these names to brand a derivative.

**DRUTA IS AN INDEPENDENT, UNOFFICIAL TOOL. IT IS *NOT* AFFILIATED WITH,
SPONSORED BY, OR ENDORSED BY NVIDIA CORPORATION, ASUSTEK COMPUTER INC., GIGA-BYTE TECHNOLOGY CO., LTD., 
MANLI TECHNOLOGY GROUP LTD. DELL TECHNOLOGIES INC., GALAXY MICROSYSTEMS, PNY TECHNOLOGIES INC., OR
MICRO-STAR INTERNATIONAL CO., LTD.**

**NVIDIA, GEFORCE, RTX, QUADRO AND TITAN ARE TRADEMARKS OF NVIDIA CORPORATION.
ASUS AND STRIX ARE TRADEMARKS OF ASUSTEK COMPUTER INC. AFTERBURNER IS A
TRADEMARK OF MICRO-STAR INTERNATIONAL CO., LTD. AORUS IS A TRADEMARK OF GIGA-BYTE TECHNOLOGY CO., LID. 
MANLI IS A TRADEMARK OF MANLI TECHNOLOGY GROUP Ltd. GALAX IS A TRADEMARK OF GALAXY MICROSYSTEMS, AND PNY IS A 
TRADEMARK OF PNY TECHNOLOGIES INC.
THESE NAMES APPEAR HERE SOLELY
TO IDENTIFY HARDWARE AND SOFTWARE THAT DRUTA WORKS WITH OR IS COMPARABLE TO.**
