# Monitor

Should be self-explainatory. 

I included seven tiles: 
- core clock, 
- XBAR clock, 
- memory clock (converted to true MHz when
the memory type is known), 
- GPU temp, 
- hotspot, 
- power, 
- vcore. 

The clock tiles show the **programmed** clock (on my TITAN RTX that is what
GPU-Z and NVML show) with the **measured** one right under it and the gap
between them, e.g. `measured 2087  Δ -27.9`. The core line turns amber at one
clock bin and red at three, either way (running above counts too), only under
load and once the reading has settled; hover it for the raw numbers. XBAR and
memory are shown but not coloured. On a card whose second clock array just
copies the first, it says so instead of showing a number.

Within the subtitle there are:
- the p-state, 
- XBAR's delta against core, (will be deprecated) 
- the memory type and Gbps, 
- the hotspot delta, and 
- the power limit.

Below them: **ALL CLOCK DOMAINS**, then the clocks-event and perf-decrease masks
(including the insufficient-aux-power bit, a canary for a transplant's power
wiring), 
- a GPU/board power split with per-domain utilisation, 
- PCIe link generation and width with AER error counters, and a 
- a state line carrying the energy counter for your curiosity, 
- fan duty/RPM, 
- applied offsets, 
- voltage boost, and **both** clock mechanisms read straight from the driver.

## All clock domains

`NvAPI_GPU_GetAllClocks` (`0x1BD69F49`) is documented by the community as
"probably deprecated". It is nevertheless very useful.

Here's how the format works: there are 288 dwords that are **two arrays over the same 32 domains, an exact partition**
— verified over a 192-sample sweep, and enforced by asserts:

| array | dwords | per domain | at | contents |
|---|---|---|---|---|
| A | 0–63 | 2 | `2*d` | `{freq_kHz, capability flags}` |
| B | 64–287 | 7 | `64 + 7*d` | `{freq_kHz, srcid, 0, 0, 0, 0, 0}` |

And the A/B is very important and useful data. 

### On column A and B:

Having this is what disabused me from believing that XBAR writing worked 
for Pascal, and I am glad that this feature exists. It also reflects thermal 
throttling or similar. 

** A is the clock target the driver programmed, and B is what's actually measured. **

Measured on TU102, GPC, under ~99% load, sampled ≥8 s after the last clock
change (40 samples per locked case, 20 free-boosting):

| state | A | B | Δ |
|---|---|---|---|
| free-boosting at 1950 | 1950.0 | 1949.90 | −0.10 MHz |
| locked at 1920 | 1920.0 | 1917.03–1921.37 | within 3 MHz |
| locked at 1350 | 1350.0 | 1364.91–1364.94 | **+14.9, dead steady** |

If values in B are substantially and consistently lower than those in A, especially at P0, then barring a thermal throttling, some of the settings probably aren't properly registered. 

### Deducement of domains:

`0x1BD69F49` reports no names to the clocks that it reports, and the formats are drastically different between Turing and Pascal. 

Each name is now correlated against figures the driver reports independently:

- A domain matching the core clock at 1× is **GPC**; at 2× it is **`GPC2CLK`**,
  named for what it actually holds rather than silently halved.
- A domain matching the memory clock is **MEM** (in Pascal, it reads as 4x the actual value under tools like GPUZ).
- A domain reading **zero on a card that is demonstrably running** is marked
  `unpopulated` and loses its name. An empty slot is not a slow clock.
- The TU102 name table is applied **only** when the card presents the TU102
  signature (GPC correlating to domain 0). GP102 gets its own, gated the same
  way.

Four grades: **CONFIRMED** (correlated against ground truth), **ALMOST CERTAIN** (amber,
with a `?` — behaviour established, the *word* is an analogy), **unnamed**
(index only), **unpopulated**.

For example: 

| domain | TU102 | GP102 |
|---|---|---|
| 0 | GPC — confirmed | reads zero |
| 1 | XBAR — confirmed | reads zero |
| 4 | MEM — confirmed | MEM — confirmed |
| 15 | — | **GPC2CLK** —  (2× the core freq) |
| 16 | — | **XBAR2CLK?** — ALMOST CERTAIN (see below) |
| 21 | VIDEO — confirmed | reads zero |
| 31 | PCIe link generation, not a frequency — rendered `gen N` | same |

**GP102 domain 16** first surfaces when it consistently help 0.962–0.970 of `GPC2CLK` across the whole top half of the curve, and a +60 MHz
core offset moved it by twice the core's move while changing that ratio by
0.0006. So it is a 2× domain dependent on the core freq. Additionally, the XBar offset mentioned later would attempt to change this value (to no avail, irrelevant here). See [Pascal clock controls](per-domain-clocks.md#pascal-clock-controls).

**TU102's XBAR law**, deduced and corroboated by the later BIOS analysis:

```
XBAR = max(540, snap15(0.95 * GPC + 15))
```
