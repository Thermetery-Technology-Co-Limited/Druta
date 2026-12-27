# Druta 1.10.2d candidate regression on RTX 3090 Ti Kingpin and TITAN Xp

A locally patched Druta 1.10.2d candidate was tested on Windows 11 build 22000 with an EVGA RTX 3090 Ti Kingpin and a stock TITAN Xp. Live checks covered 16 of 20 package and GPU pairs across 10 driver versions. All 23 GUI smoke phases passed on 16 pairs.

The candidate was built from prerelease tag `1.10.2d` at commit [c15621eb5bd62678a554f727f8353a74a9b6969b](https://github.com/Thermetery-Technology-Co-Limited/Druta/commit/c15621eb5bd62678a554f727f8353a74a9b6969b).

| Test artifact | SHA-256 |
| --- | --- |
| druta-ui.exe | `3ecf4ba64ef26072cfb8f682fe1361cf816b1f6e6fdffc7e8b80d06f59bff1ee` |
| drutacore.dll | `43946c6e5dbc8c172b4ceb7b766211bd749fede0c3712e391fd5dc29580a70be` |

## TITAN Xp at 301 W

On 7 drivers (472.12, 516.94, 566.36, 572.83, 576.80, 581.42, 581.80), Druta read back the 301 W board request. The driver derived a 218.266 A Core current request for policy 13, above its 218 A maximum. The unnamed current policies stayed within their maxima. Reapplying the same board request preserved the configuration. Profile capture omitted the unpinned derived current, and the saved power profile passed preflight. Undo restored the 250 W board request and the complete 13-policy starting configuration. These values describe requested limits. Physical board draw was not measured.

## Driver 516.94 observations

- RTX 3090 Ti NVVDD rail-limit trials recorded field 0 W, field 1 W, field 2 W, field 3 W.
- RTX 3090 Ti ROM and driver policy definitions agreed on type, channel, unit, minimum, rated value and maximum for 14 of 14 policy indices.
- TITAN Xp NVVDD rail-limit trials recorded field 0 W, field 1 W, field 2 W, field 3 W.
- TITAN Xp ROM and driver policy definitions agreed on type, channel, unit, minimum, rated value and maximum for 13 of 13 policy indices.
- TITAN Xp manual fan trial (W). Initial fan reading 23%, manual target 24%, readback 24%, reading after Undo 24%. Undo verified the original fan policy and requests.

## TITAN Xp on driver 381.65

The selected pass bound the stock TITAN Xp. All seven ordinary round trips verified a changed request, readback and restoration. The passing trials covered core, memory, power, fan, boost, curve, profile.

NVML reported the ordinary board request at 250 W. The native ceiling cycle verified 300 W to 305 W and back to 300 W. The firmware-default cycle verified policy 2 upper Q12 from 4224 to 4223 and back to 4224. Full ROM, INFO, CONTROL and managed registry checks passed. Independent active CONTROL bounds remain unverified.

The firmware image contained 13 policy definitions. The configured relationship reader returned no qualified rows, annotations lacked a fresh row with a channel and type, and full-profile preflight reported missing power policies. The named-current and above-ceiling board-request trials stopped before writing. The configured PCIe target was recorded as N under the user-accepted 381.65 exception. Thermal readback passed. [Per-pair publication results](feedback-publication-gates.csv)

An earlier attempt, recorded separately, enumerated zero GPUs. NVAPI initialization returned −6 and NVML initialization returned 999. SHA-256 of the earlier binding receipt is `2623c66820b93f0b1d47fef7fc8eeec591e235abf0d2ecb3bc68ea72f0a71ed5`, and the earlier probe receipt is `c16ccd408b0e4317857a09eaed6240a9677dd7127e42dfe84b505920df52f1b7`.

The per-control CSV records outcomes, build fingerprints, receipt identifiers and hashes. [Scoped evidence table](adapter-regression-1.10.2d.csv).

## Adapters

| Key | Adapter | Drivers with measurements |
| --- | --- | --- |
| KP | EVGA RTX 3090 Ti Kingpin (GA102) | 581.42, 581.80, 566.36, 572.83, 516.94, 576.80, 617.42, 595.72 |
| TXp | Stock TITAN Xp (GP102) | 581.42, 581.80, 566.36, 572.83, 516.94, 576.80, 472.12, 381.65 |

## Driver packages

OEM INF names in the inventory column identify the original cache entries. Windows can assign a different published INF name on installation. The scoped CSV records the observed INF and the installed kernel hash. Matching INF and kernel hashes verify those two files.

| Driver | Package inventory | KP | TXp |
| --- | --- | --- | --- |
| 581.42 | oem2.inf | Measured, GUI 23/23, INF and kernel verified | Measured, GUI 23/23, INF and kernel verified |
| 581.80 | vendor package | Measured, GUI 23/23, INF and kernel verified | Measured, GUI 23/23, INF and kernel verified |
| 566.36 | vendor package | Measured, GUI 23/23, INF and kernel verified | Measured, GUI 23/23, INF and kernel verified |
| 572.83 | oem36.inf | Measured, GUI 23/23, INF and kernel verified | Measured, GUI 23/23, INF and kernel verified |
| 516.94 | oem38.inf | Measured, GUI 23/23, INF and kernel verified | Measured, GUI 23/23, INF and kernel verified |
| 576.80 | vendor package | Measured, GUI 23/23, INF and kernel verified | Measured, GUI 23/23, INF and kernel verified |
| 617.42 | oem27.inf | Measured, GUI 23/23, INF and kernel verified | No device match |
| 595.72 | oem30.inf | Measured, GUI 23/23, INF and kernel verified | No device match |
| 472.12 | oem37.inf | No device match | Measured, GUI 23/23, INF and kernel verified |
| 381.65 | vendor package | No device match | Measured, GUI 23/23, INF and kernel verified |

## Interface evidence

Each cell lists the grades recorded for at least one named subcontrol. W requires a changed request, exact readback and verified restoration. R records a live read. N records a tested refusal or unavailable control. Blank cells have no qualifying observation. Mixed grades apply to different subcontrols or trials described in the scoped evidence table.

### KP — EVGA RTX 3090 Ti Kingpin (GA102)

| Interface | 581.42 | 581.80 | 566.36 | 572.83 | 516.94 | 576.80 | 617.42 | 595.72 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Core and memory offsets | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| Per-domain clocks (XBAR, SYS, VIDEO, LTC, extra MEM) | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| V/F curve edit, point lock and hold | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| NVML frequency lock | R | R | R | R | R | R | R | R |
| Legacy P0 hold and max fan | N | N | N | N | N | N | N | N |
| V/F hold headroom | R | R | R | R | R | R | R | R |
| Clock V/F policy (monotonicity, smoothing) | N | N | N | N | N | N | R | R |
| Memory timings (nvtune) |  |  |  |  |  |  |  |  |
| Voltage boost | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| NVVDD offset | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| NVVDD rail limits (REL, ALT, OV, VMIN) | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| MSVDD rail | R | R | R | R | R | R | R | R |
| Six-word rail requests | N | N | N | N | N | N | R | R |
| Voltage-request gate | R | R | R | R | R | R | R | R |
| `EnableCoreVoltage` registry startup gate | R | R | R | R | R | R | R | R |
| VFE equations: constants, REL clamps and bounds, startup REL | N | N | N | N | N | N |  |  |
| Independent VFE policy offsets |  |  |  |  |  |  |  |  |
| IDDQ model inputs (registry) | N | N | N | N |  | N | N | N |
| PERF-limit voltage request, PWM switch delay | R | R | R | R |  | R | R | R |
| Board power limit | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| Live client power above reported max (XOC) | R | R | R | R | R | R | R | R |
| Maximum board-power override (change and restore the reported maximum) | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| Current limits and named power policies | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| Power-policy feedback bounds | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| Power relationships: weight, linked base current | R | R | R | R | R | R | R | R |
| GR power gating (GRPG) entry disables (registry) | R | R | R | R | R | R | R | R |
| MS, NVDEC, NVENC, OFA, NVJPG entry disables (registry) | R | R | R | R | R | R | R | R |
| DIFR (entry disable, live inhibit) | R/N | R/N | R/N | R/N | N | R/N | R/N | R/N |
| Grouped engine-level power gating (ELPG) hold | R | R | R | R | R | R | R | R |
| Engine clock gating (ELCG) hold | R | R | R | R | R | R | R | R |
| Block clock gating (BLCG) hold | R | R | R | R | R | R | R | R |
| Second-level clock gating (SLCG) hold | R | R | R | R | R | R | R | R |
| Individual power-gating inhibits | R | R | R | R | R | R | R | R |
| Idle thresholds |  |  |  |  |  |  |  |  |
| Adaptive power policy |  |  |  |  |  |  |  |  |
| PCIe link speed | R | R | R | R | R | R | R | R |
| Fan manual and Auto | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| `RmFan2XOverride` fan-init selector (registry) | R | R | R | R | R | R | R | R |
| Registry and BIOS overrides, Undo, recovery | R/N | R/N | R/N | R/N | R/N | R/N | R/N | R/N |
| Profiles and Undo | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| I2C regulators | R | R | R | R | R | R | R | R |

### TXp — Stock TITAN Xp (GP102)

| Interface | 581.42 | 581.80 | 566.36 | 572.83 | 516.94 | 576.80 | 472.12 | 381.65 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Core and memory offsets | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| Per-domain clocks (XBAR, SYS, VIDEO, LTC, extra MEM) | R | R | R | R | R | R | R | R |
| V/F curve edit, point lock and hold | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| NVML frequency lock | N | N | N | N | N | N | N | N |
| Legacy P0 hold and max fan | N | N | N | N | N | N | N | N |
| V/F hold headroom | R | R | R | R | R | R | R | R |
| Clock V/F policy (monotonicity, smoothing) | N | N | N | N | N | N |  | N |
| Memory timings (nvtune) |  |  |  |  |  |  |  |  |
| Voltage boost | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| NVVDD offset | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| NVVDD rail limits (REL, ALT, OV, VMIN) | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| MSVDD rail | R | R | R | R | R | R | R |  |
| Six-word rail requests | N | N | N | N | N | N |  | N |
| Voltage-request gate | R | R | R | R | R | R |  | N |
| `EnableCoreVoltage` registry startup gate | R | R | R | R | R | R | R | R |
| VFE equations: constants, REL clamps and bounds, startup REL | N | N | N | N | N | N |  |  |
| Independent VFE policy offsets |  |  |  |  |  |  |  |  |
| IDDQ model inputs (registry) | N | N | N | N |  | N |  |  |
| PERF-limit voltage request, PWM switch delay | R | R | R | R |  | R |  |  |
| Board power limit | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| Live client power above reported max (XOC) | W/R | W/R | W/R | W/R | W/R | W/R | W/R | R |
| Maximum board-power override (change and restore the reported maximum) | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| Current limits and named power policies | W/R | W/R | W/R | W/R | W/R | W/R | W/R | R/N |
| Power-policy feedback bounds | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| Power relationships: weight, linked base current | R | R | R | R | R | R | R | R/N |
| GR power gating (GRPG) entry disables (registry) | R | R | R | R | R | R | R | R |
| MS, NVDEC, NVENC, OFA, NVJPG entry disables (registry) | R | R | R | R | R | R | R | R |
| DIFR (entry disable, live inhibit) | R/N | R/N | R/N | R/N | N | R/N | N | N |
| Grouped engine-level power gating (ELPG) hold | R | R | R | R | R | R |  | N |
| Engine clock gating (ELCG) hold | R | R | R | R | R | R |  |  |
| Block clock gating (BLCG) hold | N | N | N | N | N | N |  |  |
| Second-level clock gating (SLCG) hold | N | N | N | N | N | N |  |  |
| Individual power-gating inhibits |  |  |  |  |  |  |  | N |
| Idle thresholds |  |  |  |  |  |  |  | N |
| Adaptive power policy |  |  |  |  |  |  |  | N |
| PCIe link speed | R | R | R | R | R | R | R | N |
| Fan manual and Auto | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/R |
| `RmFan2XOverride` fan-init selector (registry) | R | R | R | R | R | R | R | R |
| Registry and BIOS overrides, Undo, recovery | R/N | R/N | R/N | R/N | R/N | R/N | R/N | R/N |
| Profiles and Undo | W/R | W/R | W/R | W/R | W/R | W/R | W/R | W/N |
| I2C regulators |  |  |  |  |  |  |  |  |

## Documented 301 W comparison

| Driver | Adapter | Operation | Result | Observation |
| --- | --- | --- | --- | --- |
| 581.42 | KP | 301 W documented board request | Blocked before write | This board lacks the measured 250 W / 300 W restoration qualification, the Kingpin's 900 W maximum is outside this test |
| 581.42 | TXp | 301 W documented board request | W | 250000 -> 301000 mW. 3 idle samples, 3 passed, added stress load=False, direct peer writes=False.  |
| 581.42 | TXp | Derived Core current observed at 301 W | R | Policy 13 requested 218266 mA against 218000 mA maximum |
| 581.42 | TXp | Derived-current omission at 301 W | R | Policy 13 requested 218266 mA against 218000 mA maximum. Capture, omission from each stored policy field and preflight: derived_current_preserved_and_profile_omission_verified |
| 581.80 | KP | 301 W documented board request | Blocked before write | This board lacks the measured 250 W / 300 W restoration qualification, the Kingpin's 900 W maximum is outside this test |
| 581.80 | TXp | 301 W documented board request | W | 250000 -> 301000 mW. 3 idle samples, 3 passed, added stress load=False, direct peer writes=False.  |
| 581.80 | TXp | Derived Core current observed at 301 W | R | Policy 13 requested 218266 mA against 218000 mA maximum |
| 581.80 | TXp | Derived-current omission at 301 W | R | Policy 13 requested 218266 mA against 218000 mA maximum. Capture, omission from each stored policy field and preflight: derived_current_preserved_and_profile_omission_verified |
| 566.36 | KP | 301 W documented board request | Blocked before write | This board lacks the measured 250 W / 300 W restoration qualification, the Kingpin's 900 W maximum is outside this test |
| 566.36 | TXp | 301 W documented board request | W | 250000 -> 301000 mW. 3 idle samples, 3 passed, added stress load=False, direct peer writes=False.  |
| 566.36 | TXp | Derived Core current observed at 301 W | R | Policy 13 requested 218266 mA against 218000 mA maximum |
| 566.36 | TXp | Derived-current omission at 301 W | R | Policy 13 requested 218266 mA against 218000 mA maximum. Capture, omission from each stored policy field and preflight: derived_current_preserved_and_profile_omission_verified |
| 572.83 | KP | 301 W documented board request | Blocked before write | This board lacks the measured 250 W / 300 W restoration qualification, the Kingpin's 900 W maximum is outside this test |
| 572.83 | TXp | 301 W documented board request | W | 250000 -> 301000 mW. 3 idle samples, 3 passed, added stress load=False, direct peer writes=False.  |
| 572.83 | TXp | Derived Core current observed at 301 W | R | Policy 13 requested 218266 mA against 218000 mA maximum |
| 572.83 | TXp | Derived-current omission at 301 W | R | Policy 13 requested 218266 mA against 218000 mA maximum. Capture, omission from each stored policy field and preflight: derived_current_preserved_and_profile_omission_verified |
| 516.94 | KP | 301 W documented board request | Blocked before write | This board lacks the measured 250 W / 300 W restoration qualification, the Kingpin's 900 W maximum is outside this test |
| 516.94 | TXp | 301 W documented board request | W | 250000 -> 301000 mW. 3 idle samples, 3 passed, added stress load=False, direct peer writes=False.  |
| 516.94 | TXp | Derived Core current observed at 301 W | R | Policy 13 requested 218266 mA against 218000 mA maximum |
| 516.94 | TXp | Derived-current omission at 301 W | R | Policy 13 requested 218266 mA against 218000 mA maximum. Capture, omission from each stored policy field and preflight: derived_current_preserved_and_profile_omission_verified |
| 576.80 | KP | 301 W documented board request | Blocked before write | This board lacks the measured 250 W / 300 W restoration qualification, the Kingpin's 900 W maximum is outside this test |
| 576.80 | TXp | 301 W documented board request | W | 250000 -> 301000 mW. 3 idle samples, 3 passed, added stress load=False, direct peer writes=False.  |
| 576.80 | TXp | Derived Core current observed at 301 W | R | Policy 13 requested 218266 mA against 218000 mA maximum |
| 576.80 | TXp | Derived-current omission at 301 W | R | Policy 13 requested 218266 mA against 218000 mA maximum. Capture, omission from each stored policy field and preflight: derived_current_preserved_and_profile_omission_verified |
| 617.42 | KP | 301 W documented board request | Blocked before write | This board lacks the measured 250 W / 300 W restoration qualification, the Kingpin's 900 W maximum is outside this test |
| 595.72 | KP | 301 W documented board request | Blocked before write | This board lacks the measured 250 W / 300 W restoration qualification, the Kingpin's 900 W maximum is outside this test |
| 472.12 | TXp | 301 W documented board request | W | 250000 -> 301000 mW. 3 idle samples, 3 passed, added stress load=False, direct peer writes=False.  |
| 472.12 | TXp | Derived Core current observed at 301 W | R | Policy 13 requested 218266 mA against 218000 mA maximum |
| 472.12 | TXp | Derived-current omission at 301 W | R | Policy 13 requested 218266 mA against 218000 mA maximum. Capture, omission from each stored policy field and preflight: derived_current_preserved_and_profile_omission_verified |
| 381.65 | TXp | 301 W documented board request | Blocked before write | The complete qualified 13-row policy table is unavailable |

## Vendor diagnostics

| Driver | Adapter | Check | Result |
| --- | --- | --- | --- |
| 381.65 | TXp | Druta enumeration | Bound TITAN Xp with the expected PCI slot, UUID and 381.65 driver |

## Windows registry observations

A stored-value R records an exact device-software-key lookup, including confirmed absence. The startup-behavior row records whether the driver consumed the setting. Windows can expose the device key while vendor APIs cannot bind the GPU.

## Host timing-helper inventory

Windows service state and registered-executable discovery were read once per package. The inventory did not invoke the helper or read either adapter’s memory timing registers.

| Driver | Package | Service | State (query exit) | Configured helper present | Helper SHA-256 |
| --- | --- | --- | --- | --- | --- |
| 581.42 | oem2.inf | nvtunedrv | RUNNING (0) | True | af4e5fb9d975509f908046ac37f47d1cc752c397362a6ab6fb9ac232dcda4e21 |
| 581.80 | package | nvtunedrv | RUNNING (0) | True | af4e5fb9d975509f908046ac37f47d1cc752c397362a6ab6fb9ac232dcda4e21 |
| 566.36 | package | nvtunedrv | RUNNING (0) | True | af4e5fb9d975509f908046ac37f47d1cc752c397362a6ab6fb9ac232dcda4e21 |
| 572.83 | oem36.inf | nvtunedrv | RUNNING (0) | True | af4e5fb9d975509f908046ac37f47d1cc752c397362a6ab6fb9ac232dcda4e21 |
| 516.94 | oem38.inf | nvtunedrv | RUNNING (0) | True | af4e5fb9d975509f908046ac37f47d1cc752c397362a6ab6fb9ac232dcda4e21 |
| 576.80 | package | nvtunedrv | RUNNING (0) | True | af4e5fb9d975509f908046ac37f47d1cc752c397362a6ab6fb9ac232dcda4e21 |
| 617.42 | oem27.inf | nvtunedrv | RUNNING (0) | True | af4e5fb9d975509f908046ac37f47d1cc752c397362a6ab6fb9ac232dcda4e21 |
| 595.72 | oem30.inf | nvtunedrv | RUNNING (0) | True | af4e5fb9d975509f908046ac37f47d1cc752c397362a6ab6fb9ac232dcda4e21 |
| 472.12 | oem37.inf | nvtunedrv | RUNNING (0) | True | af4e5fb9d975509f908046ac37f47d1cc752c397362a6ab6fb9ac232dcda4e21 |
| 381.65 | package | nvtunedrv | RUNNING (0) | True | af4e5fb9d975509f908046ac37f47d1cc752c397362a6ab6fb9ac232dcda4e21 |

## Scope and open results

The scoped evidence table retains untested interfaces, unmet preconditions, unresolved layouts and incomplete readback or restoration. The package table identifies cards outside each INF’s device list and pairs without hardware measurements. Earlier release and driver observations remain in the [adapter matrix](../docs/reference/ADAPTER-MATRIX.md).
