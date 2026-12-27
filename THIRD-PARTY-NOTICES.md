# Third-party notices

Druta is licensed under the GNU General Public License, version 3 or later; see
[COPYING](COPYING). This file covers the software of others that the program contains.
All of it is compatible with that licence.

| Component | Version | Licence | Source |
| --- | --- | --- | --- |
| Dear ImGui, with its bundled stb headers | 1.93.0 | MIT | [native/ui/vendor/imgui](native/ui/vendor/imgui) |
| ImPlot | 1.1 | MIT | [native/ui/vendor/implot](native/ui/vendor/implot) |
| FreeType | 2.15.0 | FreeType License (FTL) | [native/ui/vendor/freetype](native/ui/vendor/freetype) |
| zlib, inside FreeType | 1.3.1 | zlib | [native/ui/vendor/freetype/src/gzip](native/ui/vendor/freetype/src/gzip) |
| JSON for Modern C++ | 3.12.0 | MIT | [native/ui/vendor/json](native/ui/vendor/json) |
| YY-Thunks, in the published build | 1.2.3 | MIT | [Chuyu-Team/YY-Thunks](https://github.com/Chuyu-Team/YY-Thunks) |
| Microsoft Visual C++ runtime, linked statically | | Microsoft's terms for redistributable code | |

The vendored files are unmodified; [native/ui/vendor/README.md](native/ui/vendor/README.md)
records their exact commits.

The BIOS table rules in `native/ui/overrides/bios_fields*.cpp`,
`native/ui/power_relationships.cpp`, `native/ui/vbios_override_inventory.cpp`,
`native/ui/vbios_rom_reader.h` and `native/ui/vbios_voltage_graph.cpp` are adapted from the
[NVIDIA VBIOS Vix Editor](https://github.com/Panchovix/nvidia-vbios-vix-editor/tree/b0921c9d83046ee140a082e692be5ba3cc9da465),
Copyright (C) 2026 panchovix, licensed GPL-3.0-or-later.

**Not included.** NVIDIA's NVAPI, NVML and CUDA libraries are loaded from the installed
driver. [nvtune](https://github.com/sebastianmarrufo/nvtune) by Sebastian Marrufo is a
separate program under GPL-3.0-or-later. Druta starts it as a process and does not ship it;
see [Memory timings](docs/guide/timings.md).

## Licence texts

### MIT

Dear ImGui: Copyright (c) 2014-2026 Omar Cornut<br>
ImPlot: Copyright (c) 2020 Evan Pezent<br>
JSON for Modern C++: Copyright (c) 2013-2025 Niels Lohmann<br>
YY-Thunks: Copyright (c) 2018 Chuyu-Team

```
Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

### FreeType

Portions of this software are copyright © 2026 The FreeType Project
(https://freetype.org). All rights reserved.

FreeType is used under the [FreeType License](native/ui/vendor/freetype/docs/FTL.TXT).

### zlib

```
Copyright (C) 1995-2024 Jean-loup Gailly and Mark Adler

This software is provided 'as-is', without any express or implied
warranty.  In no event will the authors be held liable for any damages
arising from the use of this software.

Permission is granted to anyone to use this software for any purpose,
including commercial applications, and to alter it and redistribute it
freely, subject to the following restrictions:

1. The origin of this software must not be misrepresented; you must not
   claim that you wrote the original software. If you use this software
   in a product, an acknowledgment in the product documentation would be
   appreciated but is not required.
2. Altered source versions must be plainly marked as such, and must not be
   misrepresented as being the original software.
3. This notice may not be removed or altered from any source distribution.

Jean-loup Gailly        Mark Adler
jloup@gzip.org          madler@alumni.caltech.edu
```

## Provenance

Druta contains no NVIDIA proprietary source code. Its authors do not possess and have never
consulted any, nor any commercially confidential material. Every fact below is published by
NVIDIA, published by a third party, or measured here on our own cards.

The private interface ids are facts about the shipping ABI. Every private NVAPI id Druta
calls is present in the `nvapi64.dll` that comes with the driver: in `.text`, and again in
the `nvapi_QueryInterface` dispatch table in `.data` at a regular 16-byte stride. Anyone
with the driver can enumerate that table.

| material | source | status |
|---|---|---|
| That this control interface exists at all; that XBAR is domain index **1**; that one entry carries both a signed-kHz frequency offset and a µV rail offset | Loong0x00, LACT issue [#1147](https://github.com/ilya-zlobintsev/LACT/issues/1147) and the gist linked from it — Linux, R610/Blackwell, probed through NVIDIA's **open-source** kernel module | third-party public research |
| The Windows private NVAPI ids | enumerable from the shipping `nvapi64.dll` (15 of 15 verified here); also published independently by `SHANAjam/rtx5090-xbar-control` (MIT), which derives them the same way | facts about the shipping ABI |
| **The Windows control-block geometry** — header `0x124`, entry stride `0x304`, freq delta `+0x10C`, rail array from `+0x110` | **derived here.** It does not match the published Linux R610 layout (header `0x3c`, stride `0x40`, freq `+0x88`, rail `+0x90`) and self-checks against the driver's own version word: `0x124 + 32 × 0x304 = 24996` | measured here |
| `CTRL_CLK_DOMAIN_XBARCLK = BIT(1)`; boardobj class layout; `CTRL_CLK_CLK_DOMAIN_TYPE_*`; the PMU clock RPC list; VBIOS clocks-table field order | NVIDIA's own published nvgpu source | published by NVIDIA |
| GP102 instantiates no `.clk` subdevice | nouveau (in-tree Linux, MIT) | published |
| Decode of this card's VBIOS clocks / clock-programming / NAFLL tables | this project, from our own cards' ROM images | measured here |
| Every domain↔control pairing, every ratio and unit convention, and all four "does this knob actually move the card" verdicts | this project, on TU102 and GP102 | measured here |

LACT issue #1147 was opened by Loong0x00 and links their gist.
`SHANAjam/rtx5090-xbar-control` was created six days later, cites the issue and describes one
of its checks as an implementation of Loong0x00's. Loong0x00 worked against NVIDIA's
open-source kernel module; SHANAjam's notes describe disassembling the `nvapi64.dll` of the
driver package. Druta took no code from either, only the knowledge that the interface
exists. The Windows layout was derived and measured here and differs from theirs.

A control on a private interface that could not be compared with something NVIDIA published
is read-only, or is written by changing the block that was just read, and only if no other
field differs.

## Source of a release

The source of each published program is the tag it was built from;
[Building](docs/building.md) describes the build. The Microsoft runtime is a System Library
in the sense of section 1 of the GPL.
