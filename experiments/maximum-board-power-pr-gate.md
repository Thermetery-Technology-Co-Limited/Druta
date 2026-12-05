# Maximum board-power override PR gate

**Maximum-override gate passed.** 16 of 16 applicable package/card pairs verified a distinct reported maximum and restoration in final-rc7-20261203. Other PR gates are assessed independently.

R records observations only. W requires matched board, driver, package and candidate binaries, a distinct maximum requested through the shipping C++ service, exact independent driver readback and verified restoration. An image-backed trial must also verify the changed and restored images and original override state.

The [per-control ledger](adapter-regression-1.10.2d.csv) contains receipt keys and build fingerprints. The [per-pair publication results](feedback-publication-gates.csv) identify the verified feedback route and PCIe disposition for each pair.

| Card | Driver | Package | Pair status | Ordinary | Above ceiling | Changed maximum | Maximum gate | Power-policy feedback |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| KP | 581.42 | oem2.inf | Measured | W | Blocked before write | R, W | Passed | Defaults: R, Active: Unverified, Active Apply/Undo: Unverified, Firmware Apply/Undo: W |
| TXp | 581.42 | oem2.inf | Measured | W | W | R, W | Passed | Defaults: R, Active: Unverified, Active Apply/Undo: Unverified, Firmware Apply/Undo: W |
| KP | 581.80 | package | Measured | W | Blocked before write | R, W | Passed | Defaults: R, Active: Unverified, Active Apply/Undo: Unverified, Firmware Apply/Undo: W |
| TXp | 581.80 | package | Measured | W | W | R, W | Passed | Defaults: R, Active: Unverified, Active Apply/Undo: Unverified, Firmware Apply/Undo: W |
| KP | 566.36 | package | Measured | W | Blocked before write | R, W | Passed | Defaults: R, Active: Unverified, Active Apply/Undo: Unverified, Firmware Apply/Undo: W |
| TXp | 566.36 | package | Measured | W | W | R, W | Passed | Defaults: R, Active: Unverified, Active Apply/Undo: Unverified, Firmware Apply/Undo: W |
| KP | 572.83 | oem36.inf | Measured | W | Blocked before write | R, W | Passed | Defaults: R, Active: Unverified, Active Apply/Undo: Unverified, Firmware Apply/Undo: W |
| TXp | 572.83 | oem36.inf | Measured | W | W | R, W | Passed | Defaults: R, Active: Unverified, Active Apply/Undo: Unverified, Firmware Apply/Undo: W |
| KP | 516.94 | oem38.inf | Measured | W | Blocked before write | R, W | Passed | Defaults: R, Active: Unverified, Active Apply/Undo: Unverified, Firmware Apply/Undo: W |
| TXp | 516.94 | oem38.inf | Measured | W | W | R, W | Passed | Defaults: R, Active: Unverified, Active Apply/Undo: Unverified, Firmware Apply/Undo: W |
| KP | 576.80 | package | Measured | W | Blocked before write | R, W | Passed | Defaults: R, Active: Unverified, Active Apply/Undo: Unverified, Firmware Apply/Undo: W |
| TXp | 576.80 | package | Measured | W | W | R, W | Passed | Defaults: R, Active: Unverified, Active Apply/Undo: Unverified, Firmware Apply/Undo: W |
| KP | 617.42 | oem27.inf | Measured | W | Blocked before write | R, W | Passed | Defaults: R, Active: R, Active Apply/Undo: W, Firmware Apply/Undo: Unverified |
| TXp | 617.42 | oem27.inf | No device match | Untested | Untested | Untested | Excluded: No matching INF model, INF SHA-256 88729FCAFD1314B41843CB8D58B099EB02EF20033CC72F6A12E9041018D89D4D | Defaults: Untested, Active: Untested, Active Apply/Undo: Untested, Firmware Apply/Undo: Untested |
| KP | 595.72 | oem30.inf | Measured | W | Blocked before write | R, W | Passed | Defaults: R, Active: Unverified, Active Apply/Undo: Unverified, Firmware Apply/Undo: W |
| TXp | 595.72 | oem30.inf | No device match | Untested | Untested | Untested | Excluded: No matching INF model, INF SHA-256 5547A9C2DF8D182E9E8CC31277830B4F4836E90300427DC9D3AAE93BC1442BB6 | Defaults: Untested, Active: Untested, Active Apply/Undo: Untested, Firmware Apply/Undo: Untested |
| KP | 472.12 | oem37.inf | No device match | Untested | Untested | Untested | Excluded: No matching INF model, INF SHA-256 02EA891370CEA4FE6F814CECB9EDDA4D00D19BE81409F77C1B2C16224D6F1CCD | Defaults: Untested, Active: Untested, Active Apply/Undo: Untested, Firmware Apply/Undo: Untested |
| TXp | 472.12 | oem37.inf | Measured | W | W | R, W | Passed | Defaults: R, Active: Unverified, Active Apply/Undo: Unverified, Firmware Apply/Undo: W |
| KP | 381.65 | package | No device match | Untested | Untested | Untested | Excluded: No matching INF model, INF SHA-256 F438E78732894D9055BEBAFD7340E3732CE9FE45224E07228D6B31526E408C56 | Defaults: Untested, Active: Untested, Active Apply/Undo: Untested, Firmware Apply/Undo: Untested |
| TXp | 381.65 | package | Measured | W | Blocked before write | R, W | Passed | Defaults: R, Active: Unverified, Active Apply/Undo: Unverified, Firmware Apply/Undo: W |


## Feedback and reader publication gates

**Combined qualification passed.** 16/16 applicable pairs met the feedback, reader and review gates. The reader column records any accepted unavailable PCIe target.

Each pair requires a same-build active CONTROL Apply/Undo or a firmware-default Apply/Undo with signed-kernel evidence for the observed integral classes. A firmware proof qualifies its own route. Independent active-ratio readback keeps its measured grade.

| Driver | Package | Card | Feedback route or blocker | PCIe / thermal recurrence | Other review items |
| --- | --- | --- | --- | --- | --- |
| 581.42 | oem2.inf | KP | Firmware default W (active CONTROL field absent in traced classes 0/3) | Passed | Passed |
| 581.42 | oem2.inf | TXp | Firmware default W (active CONTROL field absent in traced classes 0/3) | Passed | Passed |
| 581.80 | package | KP | Firmware default W (active CONTROL field absent in traced classes 0/3) | Passed | Passed |
| 581.80 | package | TXp | Firmware default W (active CONTROL field absent in traced classes 0/3) | Passed | Passed |
| 566.36 | package | KP | Firmware default W (active CONTROL field absent in traced classes 0/3) | Passed | Passed |
| 566.36 | package | TXp | Firmware default W (active CONTROL field absent in traced classes 0/3) | Passed | Passed |
| 572.83 | oem36.inf | KP | Firmware default W (active CONTROL field absent in traced classes 0/3) | Passed | Passed |
| 572.83 | oem36.inf | TXp | Firmware default W (active CONTROL field absent in traced classes 0/3) | Passed | Passed |
| 516.94 | oem38.inf | KP | Firmware default W (active CONTROL field absent in traced classes 0/3) | Passed | Passed |
| 516.94 | oem38.inf | TXp | Firmware default W (active CONTROL field absent in traced classes 0/3) | Passed | Passed |
| 576.80 | package | KP | Firmware default W (active CONTROL field absent in traced classes 0/3) | Passed | Passed |
| 576.80 | package | TXp | Firmware default W (active CONTROL field absent in traced classes 0/3) | Passed | Passed |
| 617.42 | oem27.inf | KP | Active CONTROL policy 2 upper Q12 4424 to 4423 to 4424. All 14 rows matched and the session closed cleanly. | Passed | Passed |
| 595.72 | oem30.inf | KP | Firmware default W (active CONTROL field absent in traced classes 0/3) | Passed | Passed |
| 472.12 | oem37.inf | TXp | Firmware default W (active CONTROL field absent in traced classes 0/3) | Passed | Passed |
| 381.65 | package | TXp | Firmware default W (active CONTROL field absent in traced board class 0) | Configured PCIe target N (accepted unavailable), thermal passed | Passed |
