# Licensing and provenance

Druta is GPL-3.0-or-later; see the [license summary](../../README.md#license) and [COPYING](../../COPYING).

## Third-party software

The prebuilt `Druta.exe` bundles Dear PyGui (MIT), CPython (PSF), OpenSSL
(Apache-2.0), libffi (MIT-style), the PyInstaller bootloader (GPL-2.0-or-later
with the Bootloader Exception) and the Microsoft C runtime. All are compatible
with GPL-3.0-or-later, and their licenses are reproduced verbatim in
[THIRD-PARTY-NOTICES.md](../../THIRD-PARTY-NOTICES.md).

Running from source redistributes none of them.

NVIDIA's NVAPI and NVML are **not** redistributed — `nvapi64.dll` and
`nvml.dll` are loaded from the installed driver at runtime.

NVML discovery supports both DCH drivers (the Windows system directory)
and older Standard drivers (the native Program Files directory under
`NVIDIA Corporation/NVSMI`). Missing or unloadable libraries report each
attempted path and the underlying Windows error.

[`nvtune`](https://github.com/sebastianmarrufo/nvtune) is a **separate
program** by Sebastian Marrufo, invoked as a subprocess. It is also
GPL-3.0-or-later, so the two licences match exactly — but it is a separate
work, not a component of Druta, and it is not bundled. See
[Locating nvtune](../guide/timings.md#locating-nvtune).

## Provenance

Every feature of Druta can be reconstructed from public knowledge. 

**Druta contains no NVIDIA proprietary source code.** 
We do not possess or have ever consulted any NVIDIA proprietary source code, or any commerically confidential material. Every fact below is either published by NVIDIA,
published by a third party, or measured here on our own cards.

**The private interface ids are facts about the shipping ABI, not inherited
knowledge.** Every private NVAPI id Druta calls is present in the `nvapi64.dll`
that comes with the driver — in `.text`, and again in the `nvapi_QueryInterface`
dispatch table in `.data` at a regular 16-byte stride.
Anyone holding the driver they are licensed to run can
enumerate that table for themselves, so these ids are independently derivable
and are treated as such here.


| material | source | status |
|---|---|---|
| That this control interface exists at all; that XBAR is domain index **1**; that one entry carries both a signed-kHz frequency offset and a µV rail offset | Loong0x00, LACT issue [#1147](https://github.com/ilya-zlobintsev/LACT/issues/1147) and the gist linked from it — Linux, R610/Blackwell, probed through NVIDIA's **open-source** kernel module | third-party public research |
| The Windows private NVAPI ids | enumerable from the shipping `nvapi64.dll` (15 of 15 verified here); also published independently by `SHANAjam/rtx5090-xbar-control` (MIT), which derives them the same way | facts about the shipping ABI |
| **The Windows control-block geometry** — header `0x124`, entry stride `0x304`, freq delta `+0x10C`, rail array from `+0x110` | **derived here.** It does not match the published Linux R610 layout (header `0x3c`, stride `0x40`, freq `+0x88`, rail `+0x90`) and self-checks against the driver's own version word: `0x124 + 32 × 0x304 = 24996` | measured here |
| `CTRL_CLK_DOMAIN_XBARCLK = BIT(1)`; boardobj class layout; `CTRL_CLK_CLK_DOMAIN_TYPE_*`; the PMU clock RPC list; VBIOS clocks-table field order | NVIDIA's own published nvgpu source | published by NVIDIA |
| GP102 instantiates no `.clk` subdevice | nouveau (in-tree Linux, MIT) | published |
| Decode of this card's VBIOS clocks / clock-programming / NAFLL tables | this project, from our own cards' ROM images | measured here |
| Every domain↔control pairing, every ratio and unit convention, and all four "does this knob actually move the card" verdicts | this project, on TU102 and GP102 | measured here |

**Tracing the experimental feature.** 

LACT #1147 was first opened by Loong0x00 and links their
own gist from its body. `SHANAjam/rtx5090-xbar-control` was created six days after that issue,
cites it in its references, and describes one of its own checks as a direct
implementation of Loong0x00's. That seems to me to be the chain of provenance.

We compared this heavily against NVIDIA's published
nvgpu for the table, which is why it is leaned on so heavily throughout this document.

Both upstream rows rest on material anyone can obtain: Loong0x00 worked against
NVIDIA's open-source kernel module, and SHANAjam's own notes describe
disassembling the `nvapi64.dll` shipped in the driver package. Druta took neither
one's code — only the knowledge that the interface exists, after which the
Windows layout was derived and measured here, and it does not match theirs.

Druta does not ship anything writable that uses a private interface could not be corroborated against something NVIDIA
published. It is either read-only here (the per-domain hard VF lock) or written
only through read-modify-write with a diff guard that refuses if any dword other
than the intended one changed.

## Source for a binary release

Local EXE bundles include their exact working-tree source in the adjacent
`source/` directory, with `SOURCE-MANIFEST.json` linking its hashes to the
executable. This includes uncommitted edits, so the Git revision alone need
not describe the build. See [Build](../development/building.md#build) for the recipe and package layout.

Every tagged release on GitHub carries the Corresponding Source for the
executable published with it — that is the tag itself, since Python source *is*
the preferred form for making modifications. `Druta.spec` and
`requirements.txt` are the scripts controlling the build. CPython and the
Microsoft C runtime are excluded as System Libraries under GPL-3.0 section 1;
Dear PyGui is not, so its pinned version in `requirements.txt` identifies the
source that goes with a given build.
