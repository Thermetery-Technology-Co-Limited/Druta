# Tested hardware

Druta is developed against these boards. Measurements in the documentation describe them
in this state; another board of the same model can differ.

| Card | Chip | Generation | Memory | Board |
| --- | --- | --- | --- | --- |
| RTX 5080 | GB203 | Blackwell | GDDR7 | ASUS, shunt modded |
| RTX 4080 SUPER | AD103 | Ada | GDDR6X | Manli Polar White |
| RTX 3090 Ti | GA102 | Ampere | GDDR6X | EVGA Kingpin |
| RTX 3070 Ti | GA104 | Ampere | GDDR6X | ASUS Strix OC |
| TITAN RTX | TU102 | Turing | GDDR6 | Chip moved to an ASUS RTX 2080 Ti Strix board |
| RTX 2080 SUPER | TU104 | Turing | GDDR6 | Gigabyte AORUS Xtreme |
| RTX 2070 (400 non-A) | TU106 | Turing | GDDR6 | Chip moved to an ASUS 2080 SUPER Strix board |
| TITAN Xp | GP102 | Pascal | GDDR5X | Stock |
| TITAN Xp | GP102 | Pascal | GDDR5X | Chip moved to an ASUS GTX 1080 Ti Poseidon board |
| GTX 1060 9Gbps | GP106 | Pascal | GDDR5 | Gigabyte AORUS Xtreme |
| GTX 1050 Ti | GP107 | Pascal | GDDR5 | |
| TITAN X | GM200 | Maxwell | GDDR5 | Chip moved to a GALAX GOC LN2 board |
| GTX 745 | GM107 | Maxwell | DDR3 | Dell OEM |
| GTX 770 | GK104 | Kepler | GDDR5 | PNY reference |
| GTX 690 | GK104 | Kepler | GDDR5 | EVGA reference |

[Drivers and adapters](driver-compatibility.md) shows what was tried on each of them.

## Test reports

The reports are kept in the old tree at commit `e0531d7`. All of them are short functional
checks: a request is written, read back and restored. None proves stability, and none
measures physical power or voltage unless it says so.

**[Maxwell and Pascal](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/e0531d7/MAXWELL-PASCAL-VALIDATION.md)**,
2026-09-07, driver 472.12, TITAN Xp and GTX 745. Core and memory offsets, fans, profiles and
a tFAW write worked on both, the P0 hold on the GTX 745, and on the TITAN Xp the power
limit, voltage boost, the rail limits, a V/F point and a point hold. 1,067 data comparisons under load found no
error, and the starting state was restored.

**[Blackwell](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/e0531d7/BLACKWELL-VALIDATION.md)**,
2026-09-07, driver 580.97, RTX 5080. Core, memory, power and fans, offsets of 20 MHz on
XBAR, SYS, VIDEO and MEM, the NVVDD offset, four limits on both rails, a 900 mV hold and a
1500 MHz lock. 1,169 data comparisons found no error. The driver truncates half units of
the memory offset toward zero. Memory timings were only read. Rail results are stored
requests, not measured voltages.

**[Ada](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/e0531d7/ADA-VALIDATION.md)**,
2026-10-07 to 2026-10-10, drivers 581.42 and 617.42, RTX 4080 SUPER. Ordinary controls,
profiles, hold headroom, per-domain offsets, the NVVDD offset and core current policy 13
worked. Memory timings can be read; a write was reverted at once. **Verify response** on
the uP9512R passed on both drivers: at +40 mV the controller's own reading went from 1130
to 1150 mV and back on 617.42, and from 1120 to 1150 to 1110 mV on 581.42. Apply, Reset and
profiles of that controller were not run on hardware.

**[Blackwell field layout](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/e0531d7/DEBUG-SUMMARY-RTX5080.md)**
(in Chinese), drivers 595.79 and 610.88, RTX 5080. Found where Blackwell keeps the clock and
rail fields, and that controls 1, 3 and 4 are XBAR, SYS and VIDEO.

**[RTX 3070 Ti](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/e0531d7/experiments/native-3070ti-live-validation-20261111.md)**,
2026-11-11, driver 595.97. First run of the C++ core on hardware: clocks, curve, locks,
power, 15 power policies, rail limits, the NVVDD offset, 13 power-saving and voltage
settings, profiles, and three minutes of polling with profile loads. The driver refused
the MSVDD offset. During hold headroom the reported voltage of the memory row of the V/F
table changed by 6.25 mV; whether the physical voltage did is not known.

**[GTX 1050 Ti and RTX 3070 Ti over ten drivers](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/e0531d7/experiments/native-driver-gpu-issues-20261126.md)**,
2026-11-26, 375.63 to 595.97. **Max it**, a V/F edit, board power, an NVVDD limit and a BIOS
override were applied and restored in all 14 combinations. On 431.36 the first BIOS
override needed a Windows restart before the driver answered again.

**[RTX 5080 over five drivers](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/e0531d7/experiments/blackwell-driver-regression-20261128.md)**,
2026-11-28, 595.97 to 621.40. Ordinary controls, curve, board requests of 451 and 1999 W at
idle and a BIOS power weight passed on all. The NVVDD limit is ignored by 621.01 and 621.40.

**[RTX 3090 Ti Kingpin and TITAN Xp over ten drivers](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/e0531d7/experiments/adapter-regression-1.10.2d.md)**,
2026-12-03, 381.65 to 617.42. 16 combinations, including a changed maximum board power with
an independent readback.

Smaller records on single interfaces, among them the GTX 1060, Turing and Kingpin runs, are
in the [experiments](https://github.com/Thermetery-Technology-Co-Limited/Druta/tree/e0531d7/experiments)
directory. The results of the first C++ application builds are in
[native/ui/validation](https://github.com/Thermetery-Technology-Co-Limited/Druta/tree/e0531d7/native/ui/validation).
Release notes, also of versions that were never published on GitHub, are in
[releases](https://github.com/Thermetery-Technology-Co-Limited/Druta/tree/e0531d7/releases).
