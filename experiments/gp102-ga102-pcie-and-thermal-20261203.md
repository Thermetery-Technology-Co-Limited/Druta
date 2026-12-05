# GA102 and GP102 PCIe targets and GP102 thermal selectors

## Configured PCIe speed

On Windows drivers 516.94 and 581.80, each adapter returned the same word in both consecutive idle reads of register `0x8c040`. The results below apply to both drivers. Bits 19:18 encode the configured speed in reverse generation order. On GP102, codes 0, 1 and 2 select Gen 3, 2 and 1. Code 3 has no defined mapping in that path. On GA102, codes 0 through 3 select Gen 4 through Gen 1.

| Adapter | VBIOS | Raw word | Bits 19:18 | Configured target | Negotiated GPU and root |
| --- | --- | --- | ---: | --- | --- |
| RTX 3090 Ti (GA102) | 94.02.a0.00.a7 | `0x80405800` | 0 | Gen 4 | Both Gen 4 x8 |
| TITAN Xp (GP102) | 86.02.3d.00.01 | `0x80485800` | 2 | Gen 1 | Both Gen 1 x8 |

The helper ran the candidate clock-gating service against the frozen RC4 core. Each sample read the architecture (`0x20801701`), both endpoint capabilities and negotiated link status (`0x20801823`), and the local target register (GLOBAL READ32 through `0x20800122`). Each command completed with zero core, NT and RM status, each register operation succeeded, and the five low register bits were clear. Both rows had an empty set of writable generations, no initial restore target and no ownership or Undo state. Manual speed transitions on these chips remain unqualified.

The 516.94 Windows `nvlddmkm.sys` reference has SHA-256 `c3e1d9b94d4313d5384b2d6b8855924f92eeeddd34d34e076144cbfdc4fc5add`. In that image the speed command `0x20801805` reaches RVA `0x31c500`. The chip lookup at `0x1a840c` identifies GP102 at index 30 and GA102 at index 43. The constructor at `0xd1e1b8` selects the GP102 handler chain `0x2458b0 → 0x243340` or the GA102 chain `0x4950a0 → 0x492c40` with physical fallback `0x4927a0`. The physical paths encode the requested rate at `0x24345f` and `0x4928bd`, respectively. GA102 also has a management-message branch. [NVIDIA chip table](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/515.43.04/src/nvidia/generated/g_hal_archimpl.h#L21-L75) · [NVIDIA GA102 HAL index](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/515.43.04/src/nvidia/generated/g_chips2halspec_nvoc.c#L35-L44)

The companion record preserves each driver, VBIOS, raw word, decoded generation, endpoint capability and full receipt SHA-256. [Compact evidence for both drivers](gp102-ga102-pcie-and-thermal-20261203.json)

## TITAN Xp maximum operating temperature

The sampled TITAN Xp ROM (SHA-256 `af652e70c0f2919f7cad9870bf984cbdb68aec8f2c01673f809002a0ed38b861`) has a six-byte thermal policy header at file offset `0x30aa3`: `10 06 1c 04 02 ff`. It selects policy 2 for the acoustic temperature controls and supplies no firmware selector for the maximum operating temperature. On 516.94 the named NVML GPU_MAX query returned `NVML_ERROR_NOT_SUPPORTED`. Acoustic current, minimum and maximum returned 84, 65 and 93 °C, matching policy 2. Shutdown and hardware slowdown returned 99 and 96 °C. Policy 0 contains three 94 °C values. The decoder preserves them as raw thresholds. [NVIDIA BIT specification](https://download.nvidia.com/open-gpu-doc/BIOS-Information-Table/1/BIOS-Information-Table.html) · [NVML threshold definitions](https://docs.nvidia.com/deploy/nvml-api/latest/api/group__nvmlDeviceEnums.html)

In the same 516.94 driver image, RVAs `0x7030ed–0x70312d` map the header selectors and fill the missing long-header selector with `0xff`. The serializer at `0x328560` exposes the resulting indices in thermal info command `0x2080852a`. The 516.94 NVML implementation (SHA-256 `e45872e6621c0f4751ee49aa4e23e5ab554bed900f9636016f147a94c56708c9`) uses info bytes +4 and +7 for GPU_MAX and byte +5 for acoustics. Its absent-selector check is at `0xa6d46–0xa6dad`. The driver can apply an additional runtime selector on some boards. The reported ROM absence describes the firmware, while the named NVML query records runtime availability on the tested setup. The SHA-256 of the 516.94 NVML capture is `348316a7c4cd14e12865534d578c870327494a8f4e7831311a04ecd7cd964573`.

On 516.94 the live INFO response (0x5d0 bytes) and STATUS response (0x544 bytes) both contained active mask `0x05`. INFO bytes +4 through +7 were `ff 02 ff ff`, confirming both GPU_MAX selectors were absent and acoustic index 2 was active. For that index, INFO contained signed Q8 minimum 16,640 and maximum 23,808, and STATUS contained current 21,504. These decode to 65, 93 and 84 ?C, respectively. The adapter identity stayed constant and both commands completed with zero core, NT and RM status. The full live receipt has SHA-256 `43b8b7f72557fe5c154126f1c860b6eff142a8cc2661990b5d1c2a416515fccc`.
