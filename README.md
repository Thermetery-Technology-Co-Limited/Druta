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

Choose **Skin → Focused** for a responsive dashboard with live readings
and a voltage/frequency curve beside the tuning controls. The panels stack
in smaller windows.

Future releases use the C++ frontend. The Python frontend is deprecated.
Python remains supported for plug-in experiment scripts.

## Documentation

| I want to… | Read |
|---|---|
| Install, launch and pick a card | [Running Druta](docs/guide/getting-started.md) |
| Understand the readings | [Monitor](docs/guide/monitor.md) |
| Change offsets, power, voltage and fan, or use **Max it** | [Control](docs/guide/controls.md) |
| Move XBAR, SYS or VIDEO clocks | [Per-domain clocks](docs/guide/per-domain-clocks.md) |
| Edit the voltage/frequency curve | [V/F curve editor](docs/guide/vf-curve.md) |
| Edit memory timings with nvtune | [Timings](docs/guide/timings.md) |
| Control a voltage regulator over I2C | [I2C controllers](docs/guide/i2c.md) |
| Save, undo or load a tune at sign-in | [Profiles and undo points](docs/guide/profiles.md) |
| Use or share an expert tune | [Using a tune](native/ui/README.md#expert-profiles) · [Sharing yours](expert-profiles/README.md) |
| See every feature in detail | [Manual](docs/guide/MANUAL.md) |
| See which cards were tested | [Tested hardware](docs/validation/tested-hardware.md) |
| Build or develop Druta | [Building and developing](docs/development/building.md) · [Windows build and validation](docs/development/HANDOFF.md) |

The [documentation index](docs/README.md) also lists the technical reference,
driver compatibility and validation reports.

## Safety First: What can go wrong?

On increasing order of severity:

- **Benign, read-only:** all Monitor telemetry, and *reading* on the Timings
tab. Its driver needs admin to *start*, not to read through once running. The
induce load is an ordinary CUDA bandwidth workload — it makes the card busy for
a few seconds and writes no register.

- **Reversible, needs admin, cleared by a reboot:** clock offsets, power limit,
voltage boost, fan, both lock mechanisms, and every V/F curve edit. A V/F edit
can crash the display driver and hang the machine; a reboot clears the settings
either way. The native Pascal clock editor also lasts one driver session.
Druta uses temporary registry records to load the edited clock table and then
clears them.

- **Persistent registry overrides, needs admin:** selected VBIOS-field and driver-policy
changes activate after restarting the selected GPU and survive driver/Windows
restarts. Use **Restore previous registry settings** to undo them; restarting
Windows alone does not remove them. These overrides do not flash the physical VBIOS.
The development branch supports qualified GR power-gating entry disables,
including removal of all enabled entries, with exact configuration readback and
Restore. Additional dependency transitions and broader hardware qualification retain
their documented limits; configuration readback does not measure physical residency. See the [manual](docs/guide/MANUAL.md).

- **Can hang the machine and corrupt data held in VRAM, also cleared by a reboot:** memory timing writes.
They are volatile — the driver reprograms these registers per clock band, so an
edit is not expected to survive a band transition, let alone a reboot. Use
`Restore stock` when you want a deterministic revert rather than relying on
that. Four guards sit in front of every write; the fourth is a per-card stock
backup keyed by the card's UUID.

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

Third-party software, provenance and the source for binary releases are covered in
[Licensing and provenance](docs/reference/licensing-and-provenance.md).
Bundled licenses are in [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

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
