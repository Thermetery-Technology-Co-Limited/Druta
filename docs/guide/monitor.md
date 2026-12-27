# Monitor

Seven tiles show core clock, XBAR clock, memory clock, GPU temperature, hotspot,
power and core voltage. Below them are all clock domains, the reasons the driver
gives for limiting clocks, the power split, the PCIe link with its error
counters, fans, applied offsets and the active clock lock.

## Programmed and measured clocks

The clock tiles show the **programmed** clock, which is also what GPU-Z and NVML
report, and under it the **measured** clock with the difference, for example
`measured 2087  Δ -27.9`. The core line turns amber at a difference of one clock
bin and red at three, in either direction, once the reading has settled under
load. Hover over it for the raw values. If a card's second clock array only
repeats the first, Druta says so.

A measured clock that stays clearly below the programmed one under load usually
means that a voltage limit or a temperature holds the card back. See
[voltage-limit headroom](controls.md#voltage-limit-headroom).

Memory is converted to its true clock when the memory type is known.

## All clock domains

The list comes from the driver's private clock counters. The driver reports
numbers, not names, so Druta names a domain by comparing it with clocks it knows
from other sources:

| Mark | Meaning |
| --- | --- |
| Confirmed | Matches an independent reading |
| Amber with `?` | Behaviour is established, the name is an analogy |
| Index only | Unknown |
| Unpopulated | Reads zero on a running card |

Pascal reports some domains at twice their real clock; they are labelled
`GPC2CLK` and `XBAR2CLK?`. Domain 31 is the PCIe link generation.
Details are in the
[technical reference](../reference/technical.md#clock-counters).

## Power and shunt mods

**Device > Shunt mod (corrected power)...** corrects the displayed power of a
card whose current shunts were changed. Enter the original and the new effective
resistance; the calculator also combines parallel resistors. **Use for all
rails** copies one value to every rail. Nothing is saved until you press Save;
the file is `%LOCALAPPDATA%\Thermetery\Druta\shuntmod.json`.

If the rails were changed by different ratios, the corrected total is an
estimate, because the driver reports no power per rail.

The **Shunt mod** checkbox beside power on the Monitor page switches between
corrected and reported watts for this session. Power requests always use the
driver's own watts.
