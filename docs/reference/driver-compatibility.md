# Drivers and adapters

What each tested card has shown for each interface, and what differs between
drivers. This is evidence, not a list of supported cards: Druta decides at run time
from the architecture and from what the driver answers, never from a driver version,
a device ID or a VBIOS version.

The records behind the marks are kept in the
[old tree](https://github.com/Thermetery-Technology-Co-Limited/Druta/tree/e0531d7/experiments).

## Legend

| Mark | Meaning |
| --- | --- |
| W | A changed request was written, read back exactly and restored on this card |
| R | Read on this card; nothing was changed |
| S | Known only from driver code or packet layout; nothing ran on this card |
| N | Tried and unavailable or refused on this card |
| blank | No evidence |

A W does not mean that the hardware responded physically. Each cell covers one board
with the drivers below, not a generation. An S appears under every board of the
generation whose layout it describes. An N caused by a size refusal means that Druta
knows no layout that driver accepts; the interface may still exist.

## Adapters

| Key | Adapter | Drivers with evidence |
| --- | --- | --- |
| 770 | GTX 770 (GK104) | 472.12 |
| 690 | GTX 690, both cores (GK104) | 472.12 |
| 745 | GTX 745 OEM, DDR3 (GM107) | 472.12 |
| TXp | TITAN Xp, stock board (GP102) | 381.65, 472.12, 516.94, 566.36, 572.83, 576.80, 580.97, 581.42, 581.80, 582.66 |
| 1060 | Gigabyte AORUS GTX 1060 Xtreme 6G 9Gbps (GP106) | 472.12, 516.94, 572.83, 576.80, 581.42 |
| TRTX | TITAN RTX on an ASUS RTX 2080 Ti Strix PCB (TU102) | 472.12, 566.36, 580.97, 610.88 |
| 2080S | Gigabyte RTX 2080 SUPER AORUS Xtreme, shunt and 16 GB mods (TU104) | 431.60, 472.12, 581.42, 621.01 |
| 3070Ti | ASUS Strix RTX 3070 Ti, shunt mod (GA104) | 472.12, 512.15, 560.94, 581.80, 595.71, 595.97 |
| KP | EVGA RTX 3090 Ti Kingpin, water-cooled (GA102) | 516.94, 566.36, 572.83, 576.80, 581.42, 581.80, 595.72, 617.42 |
| 4080S | Manli RTX 4080 SUPER (AD103) | 581.42, 617.42 |
| 5080 | ASUS RTX 5080 Astral (GB203) | 580.97, 595.97, 610.88, 617.14, 617.42, 621.01, 621.40 |

## Matrix

| Interface | 770 | 690 | 745 | TXp | 1060 | TRTX | 2080S | 3070Ti | KP | 4080S | 5080 |
| --- | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: | :-: |
| **Clocks and V/F** | | | | | | | | | | | |
| Core and memory offsets | W | W | W | W | R | W | W | W¹⁸ | W¹⁷ | W | W |
| Per-domain clocks (XBAR, SYS, VIDEO, HOST, extra MEM) | R | N | R | W¹ | | W | | W | W¹⁷ | W | W |
| V/F curve edit, point lock and hold | N | N | N | W | R | W | R | W¹⁸ | W¹⁷ | W | W |
| NVML frequency lock | N | N | N | N | | W | | W¹⁸ | R¹⁷ | W | W |
| Legacy P0 hold and max fan | W | W | W | | | | | | | | |
| V/F hold headroom | | | | R¹⁷ | | W | | W | R¹⁷ | W | |
| Clock V/F policy (monotonicity, smoothing) | | | | | N | | | W¹⁸ | W | | W² |
| Memory timings (nvtune) | W | W | W | W | | N | | | | N | R |
| **Voltage** | | | | | | | | | | | |
| Voltage boost | N | N | N | W | R | W | W | W¹⁸ | W¹⁷ | W | W |
| NVVDD offset | | N | | W | R | W | | W | W¹⁷ | W | W |
| NVVDD rail limits (REL, ALT, OV, VMIN) | | N | | W | R | W | R | W | W¹⁷ | W | W |
| MSVDD rail | | N | | N | N | N | | N | N | N | W³ |
| Six-word rail requests | | | | | N | | | W | R | | W⁴ |
| Voltage-request gate | | | | R¹⁷ | R | | | W¹⁸ | R | | W |
| `EnableCoreVoltage` registry startup gate | | | | R¹⁷ | N | | | | N | | N |
| VFE equations: constants, REL clamps and bounds, startup REL | | | | | N | | | | N | | W |
| Independent VFE policy offsets | | | | | N | | | | N | | W |
| IDDQ model inputs (registry) | | | | | | | | | W¹⁴ | | W |
| PERF-limit voltage request, PWM switch delay | | | | R¹⁷ | | | | | R¹⁷ | | W⁵ |
| **Power and current** | | | | | | | | | | | |
| Board power limit | N | N | N | W | W⁸ | W | W | W¹⁸ | W | W | W |
| Live client power above reported max (XOC) | | | | W¹⁷ | W⁸ | | W | W¹⁰ | W¹⁰ | S | W |
| Maximum board-power override (change and restore the reported maximum) | | | | W¹⁷ | | | | | W¹⁷ | | |
| Current limits and named power policies | N | | N | W | W⁸ | W | W | W | W | W | W |
| Power-policy feedback bounds | | | | W¹⁷ | N | | | | W¹¹ | | W⁶ |
| Power relationships: weight, linked base current | | | | R¹⁷ | N | W¹⁹ | | | R¹⁵ | | W |
| **Low power** | | | | | | | | | | | |
| GR power gating (GRPG) entry disables (registry) | | | | R¹⁷ | N | | | | W | | W |
| MS, NVDEC, NVENC, OFA, NVJPG entry disables (registry) | | | | R¹⁷ | N | | | | W¹⁶ | | W |
| DIFR (entry disable, live inhibit) | | | | R¹⁷ | N | | | | N | | W |
| Grouped engine-level power gating (ELPG) hold | | | | R¹⁷ | R | | | W¹⁸ | R | | W |
| Engine clock gating (ELCG) hold | | | | R¹⁷ | R | | | W¹⁸ | R | | W |
| Block clock gating (BLCG) hold | | | | | N | S | S | W¹⁸ | R | S | W |
| Second-level clock gating (SLCG) hold | | | | | N | S | S | W¹⁸ | R | S | W |
| Individual power-gating inhibits | | | | | N | | | W¹⁸ | R¹² | S | W |
| Idle thresholds | | | | | N | | | | N | | W |
| Adaptive power policy | | | | | N | | | | N | | W |
| **Other** | | | | | | | | | | | |
| PCIe link speed | | | | R¹⁷ | N | | | | N | | W⁷ |
| Fan manual and Auto | W | W | W | W | R | W | W | W¹⁸ | W¹⁷ | W | W |
| `RmFan2XOverride` fan-init selector (registry) | | | | R¹⁷ | W⁹ | | | | W⁹ | | W⁹ |
| Registry and BIOS overrides, Undo, recovery | | | | R¹⁷ | | W¹⁹ | | W¹⁸ | R¹⁷ | | W |
| Profiles and Undo | W | W | W | W | | W | | W¹⁸ | W¹³ | W | W |

1. Additional memory clock only. XBAR, SYS and VIDEO are hidden on Pascal because the
   measured clocks did not follow.
2. The registry flags are W. A live disable was refused (RM `0x56`) in the default
   startup mode and accepted after the registry change.
3. Rail limits are W on both rails. The MSVDD offset is stored, but no voltage
   response has been shown.
4. W on 595.97, 617.14 and 617.42. On 621.01 and 621.40 the driver reports success
   and the request does not change.
5. The PERF-limit VMIN request is stored in CONTROL and STATUS. The reported voltage
   policy did not change.
6. Upper and lower bounds. A sample-count write returned RM `0x65` during a TDR, so
   counts stay read-only.
7. A link-width request was refused (RM `0x56`). An LTR request returned success and
   the register did not change.
8. W on 472.12, 516.94, 572.83 and 576.80; R on 581.42.
9. DWORD 1 was consumed: after a GPU restart the public fan readbacks and controls
   were unavailable. Restoring the absent value brought them back. Physical fan
   behaviour is unmeasured.
10. Native board status equals floor((request × upper word of policy 2 + 2048) / 4096)
    mod 2^20 at every request from 850 to 1,999 W on the Kingpin, whose word is 4424.
    The 3070 Ti fits a word of 4224.
11. Upper and lower bounds on policy 5 (v30 rows). Effective status followed the upper
    word; sample counts stay read-only.
12. GR and MS only; the media inhibits are unavailable.
13. Also profile restoration of the clock V/F policy.
14. Written with a trial script; Druta's reader decodes only the Blackwell row type, so
    it lists no IDDQ input here. NVVDD IDDQ followed every request; the voltage policy
    did not move, because no loaded VFE equation reads IDDQ.
15. Targets and weights are decoded on v30 rows.
16. MS only: both enabled rows were disabled and restored. Media and NVDEC rows were not
    tried.
17. From the [package runs of 2026-12-03](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/e0531d7/experiments/adapter-regression-1.10.2d.md) on
    the TITAN Xp and the Kingpin. The maximum board power was changed with the BIOS
    override, and feedback bounds were written as firmware defaults, or as an active
    request on the Kingpin with 617.42.
18. From the [RTX 3070 Ti run of 2026-11-11](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/e0531d7/experiments/native-3070ti-live-validation-20261111.md)
    and the [driver runs of 2026-11-26](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/e0531d7/experiments/native-driver-gpu-issues-20261126.md).
    Individual inhibits: GR and MS only.
19. One BIOS relationship weight on 472.12, changed from 4096 to 4097 and restored.

The GTX 1050 Ti (GP107) has no column. On 375.63, 431.36, 472.12, 512.15, 560.94, 581.80,
582.28 and 582.78 **Max it**, V/F edits, board power, NVVDD REL and a BIOS override were
applied and restored ([record](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/e0531d7/experiments/native-driver-gpu-issues-20261126.md)).

### I2C regulators

| Board, driver | Controller | Result | External meter |
| --- | --- | :-: | --- |
| GTX 770, 472.12 | NCP4206 | W | |
| GTX 690, both cores, 472.12 | NCP4206 | W | |
| GTX 745, 472.12 | None found | N | |
| TITAN Xp, stock board | None found | N | |
| TITAN Xp on a GTX 1080 Ti Poseidon PCB, 582.66 | NCT3933U | W | 1.128 → 1.119 V |
| AORUS GTX 1060 Xtreme, 581.42 | None; the uP9511P core rail is PWM-VID | N | |
| TITAN RTX, 472.12 | MP2888A, VID offset | W | |
| RTX 3070 Ti, 595.97 | MP2888A, PMBus command | W | 1.049 → 1.074 → 1.049 V |
| EVGA RTX 3090 Ti Kingpin | iCX | W | A 1295 mV request read 1.285 V (owner) |
| RTX 4080 SUPER, 581.42 and 617.42 | uP9512R | W (Verify only) | |
| RTX 5080, 580.97 | MP29816 | R reads, N writes | |

A controller's own ADC or VMON reading is not an external measurement.

### Not covered

- Other boards, and Windows 7 and Vista with the current application.
- Physical enforcement of power or current requests, gating residency or savings, and
  regulator output for the driver-side voltage controls. The only physical evidence is
  the meter readings above and an uncalibrated FurMark comparison of the 2080 SUPER's
  extended power limit by its owner.
- RTX 4080 SUPER: uP9512R Apply, Reset and profiles; client power writes.
- RTX 2080 SUPER: four-digit power requests.
- Paths without a working test on any card: ELPG and BLCG enable, the second idle
  threshold, ASPM, `EnableCoreVoltage`, VCRIT effective thresholds, live
  relationship-weight writes, enabling DIFR where the factory disabled it.

## What differs between drivers

### NVML and identity

Druta uses `nvmlInit_v2` or `nvmlInit`, a matching pair of count and index functions, and
the v3 or v2 PCI getter, by export. An error is not retried through an older function.
Optional metadata getters are independent of each other.

### Core and memory offsets

472.12 has neither of NVML's clock offset APIs. Other drivers have the export and answer
Not Supported (3). In both cases Druta uses the public NVAPI Pstates20 table and sends a
request with one clock delta for P0. No other NVML error switches the path.

NVAPI counts memory offsets in the reported memory clock's MHz; NVML's numbers are twice
as large. Ranges read on 472.12:

| Card | Core | Memory, NVAPI MHz | Memory slider, true MHz |
| --- | --- | --- | --- |
| TITAN RTX | -1000 to +1000 | -1000 to +3000 | -250 to +750 |
| TITAN Xp | -200 to +1200 | -1000 to +1000 | -250 to +250 |
| GTX 770 | -105 to +1001 | -2695 to +3505 | -1347.5 to +1752.5 |

The memory divisor is 1 on the DDR3 of the GTX 745 and 2 on the GDDR5 of the GTX 690.

On the RTX 2080 SUPER with 431.60, the reported memory clock stayed at 7750 MHz instead of
8000 after offsets, curve and hold were restored. The cause is unknown.

### Frequency lock

On 472.12 the NVML setter works on Turing but does not fill the NVAPI lock table. Druta
reads the lock with RM `0x20802077`, which returns two 328-byte records with minimum
(`0x4C`) and maximum (`0x4B`) in kHz. This also shows a lock set by another process.

NVML refuses frequency locks on Pascal, Maxwell and Kepler. `nvidia-smi -lgc` then prints
a warning but still exits with code 0.

### P0 hold on Kepler and Maxwell

`NvAPI_GPU_SetForcePstate` (`0x025BFB10`) with `(0, 2)` holds P0 and `(16, 2)` releases it.
The hold lowers the core clock under load: 540 instead of 1072 MHz on the GTX 745, 705
instead of 1201 MHz on the GTX 690. Application clocks are accepted but do not hold P0.

### Private controls on Kepler and Maxwell

On the GTX 690 with 472.12 the clock domain and rail getters return success with no
records, and the live rail getter returns Not Supported (-104). The same driver fills them
on Turing. Druta offers no per-domain, rail or power limit control on these cards.

Both GTX 690 cores share one blower. A fan request takes 0.7 to 1.0 s to read back.

### Clock domain control block

Most drivers use version `0x000261A4`. Older ones refuse it (-9) and use the compact
version `0x00010964`; see [the layouts](technical.md#per-domain-control-block).

### Voltage rails

The rail control getter answers to version 2 (`0x20AC8`), or only to version 1 (`0x10AC8`)
on 472.12. Live rail voltage is decoded only from its version 1 answer; version 2 has a
different record discriminator. A write needs a packet whose captured shape is known.

On 472.12, a changed minimum voltage takes effect on Pascal only after the same request is
sent again.

621.01 and 621.40 accept the six-field rail requests of the RTX 5080 and ignore them.
Druta reports the failure. 595.97, 617.14 and 617.42 store them.

### Power and current

The packet sizes differ by driver and even by card on one driver. Druta asks with each
known size until one is accepted; see
[Power and current limits](technical.md#power-and-current-limits). RM reports a wrong size
as `0x1F` or `0x3A`, depending on the driver.

A configured board request, NVML's enforced limit and the native effective limit are
three different readings. RTX 2080 SUPER with a reported maximum of 350 W:

| Driver | Configured | Native effective limit |
| --- | --- | --- |
| 431.60 | 349 / 351 / 400 W | 359.906 / 360.938 / 360.938 W |
| 472.12 | 349 / 351 / 400 W | 359.906 / 360.938 / 360.938 W |
| 621.01 | 349 / 351 / 400 W | 359.906 / 361.969 / 412.5 W |

On 431.60 and 472.12 an extended request is stored, but the effective limit stays near the
reported maximum.

On the TITAN Xp a request above 300 W makes the driver raise six coupled requests, some
beyond their own maximum. Under load, power policy 0 then collapsed to 1 mW and the core
clock to 139 MHz whenever current policy 7 or 8 held a value whose low 16 bits have bit 15
set, for example at 301 W ([record](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/e0531d7/experiments/titan-xp-extended-power-20261201.md)).
Setting the affected policy back to its own maximum clears it.

Six integral-feedback defaults exist in the policy INFO of 472.12 and 516.94, but their
CONTROL calls have no field for them, so feedback can only be changed there as a firmware
default ([record](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/e0531d7/experiments/windows-feedback-control-47212-51694.md)).

### Memory timings

- GTX 770: raising tCL from 18 to 19 caused a CUDA failure and a driver recovery
  (Windows event 4101).
- GTX 745: tCCDL and tCCDS start at zero, and `nvtune` warns when zero is restored.
- TITAN RTX: writes are dropped by the hardware and reported as dropped.

### Voltage controllers

- MP2888A on the TITAN RTX: a +75 mV request raised rail minus VID by 44 to 45 mV.
- NCP4206 on the GTX 770: requests of 1250 and 1262.5 mV read 1248.05 and 1263.67 mV. It is
  at port 2, address `0x20`, with identity `0x41` / `0x3298` / `0x01`.
