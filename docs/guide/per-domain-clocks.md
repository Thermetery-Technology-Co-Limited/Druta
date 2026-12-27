# Per-domain clocks

## XBAR clock offset

`Control → Clock offsets → XBAR clock offset`. A third offset mechanism, and it
is not a variation on the other two.

**Entering The Experimental Territory**: 
`NV_GPU_PUBLIC_CLOCK_ID` has four
members — `GRAPHICS 0, MEMORY 4, PROCESSOR 7, VIDEO 8` — and no crossbar entry
at all. 

`NvAPI_GPU_GetAllClockFrequencies`
reports `bIsPresent` for slots 0 and 4 only, and
`NvAPI_GPU_GetPstates20` exposes writable GRAPHICS and MEMORY rows; version 3
also reports a read-only VIDEO row on the tested TITANs. The
private per-point delta table (`0x23F1B133`) is indexed by V/F point rather
than by domain and carries GPU points only. All three are dead ends by
construction, not by accident.

The path that works is a private per-domain control block, `0xF58938F5` to read
and `0xD14B69CF` to write, both at version `0x000261A4`. It wraps the RM
`CLK_DOMAINS` controls. The layout was measured by sweeping the domain mask one
bit at a time and watching where the populated dword moved:

```
header dword 2 = DOMAIN BITMASK (bit d selects domain d; any bit the card
                 rejects fails the WHOLE call with -1, so it is probed one
                 bit at a time rather than hardcoded)
entry(d)       = 0x124 + d * 0x304
    +0x000  mode/type      reads 8, 9 or 2 per domain
    +0x10C  frequency delta, signed kHz
    +0x110  NVVDD delta, signed microvolts   — the rail slider writes this
    +0x114  MSVDD delta, signed microvolts — experimental request when layout validates
```

This block does not naively use the clock getter's domain numbering, because that numbering was off and would throw silent errors if you just ship the rest of the code using that. The mapping below was established by writing `+45 MHz` with my Titan RTX to each control index. We did that while using the Ctrl+H "HOLD" function that pinned the clock, we then recorded WHICH CLOCK ACTUALLY MOVED. XBAR was also doubly corroborated against GPUZ's reading. 

| control | moves | notes |
|---|---|---|
| 0 | GPC **and every ratio dependent with it** | XBAR, SYS, LTC and VIDEO all shift |
| 1 | XBAR | |
| 2 | MEM | Additional Memory Clock Offset; separate from the ordinary memory offset |
| 3 | SYS | |
| 5 | VIDEO | |
| 9 | LTC | coarser step — `+45` requested moved it `+30` |
| 4, 6, 7, 8 | nothing | accept a write, store it, move no clock — left unnamed |

### Blackwell diagnostic path

The Turing mapping above is not reused for Blackwell. Blackwell-generation GPUs
use the same `0xF58938F5` / `0xD14B69CF` interface, but the Windows control
block's frequency and MSVDD fields are at different offsets in the public
Blackwell [implementation notes](https://github.com/SHANAjam/rtx5090-xbar-control/blob/main/docs/TECHNICAL_NOTES.md).  Druta therefore selects a separate candidate
layout and only exposes the XBAR, SYSCLK and VIDEO controls when the card's
one-hot domain probe and version echo succeed.  On the validated RTX 5080 /
610.88 path these controls are indices 1, 3 and 4 respectively. The UI writes
the XBAR request with the same sign selected by the user; this was confirmed
by an end-to-end test after the first build exposed a reversed XBAR slider.

Before testing a new Blackwell card or driver, collect a read-only report:

```powershell
python -m druta.nvbackend --clkdom-debug --json > clkdom-debug.json
```

For an administrator-only, temporary mapping check, use the explicit probe:

```powershell
python -m druta.nvbackend --clkdom-map-probe --confirm > clkdom-map.json
```

If the mapping probe reports accepted writes but no settled clock movement,
compare the two frequency-field candidates with the field-only probe:

```powershell
python -m druta.nvbackend --clkdom-field-probe --confirm > clkdom-fields.json
```

This tests only `+0x10C` and `+0x114`; it never writes the neighbouring NVVDD
or MSVDD fields.

Repeat with `--delta -5` and compare the signs of the same observations. A
real mapping should reverse direction; a P-state transition or idle-clock
change is not evidence.

If the field probe accepts the writes but controls 1/3/4 all remain inert,
scan the other non-core/non-memory control indices:

```powershell
python -m druta.nvbackend --clkdom-control-probe --delta 25 --confirm > clkdom-controls.json
```

The scan deliberately excludes controls 0 and 2 because another driver branch
may use them for GPC and memory.  Only if that is acceptable for the test card,
repeat with `--include-core-memory`; the probe still restores the complete GET
buffer after every individual write:

```powershell
python -m druta.nvbackend --clkdom-control-probe --include-core-memory --delta 25 --confirm > clkdom-controls-all.json
```

For a driver that stores a small request but shows no physical response, the
explicit diagnostic also accepts a larger temporary delta up to `±200 MHz`:

```powershell
python -m druta.nvbackend --clkdom-field-probe --delta 200 --confirm > clkdom-fields-plus200.json
python -m druta.nvbackend --clkdom-field-probe --delta -200 --confirm > clkdom-fields-minus200.json
```

Use this only with a stable test point and workload. The larger limit applies
to the temporary probe, not to the normal UI slider.

The mapping probe changes one small frequency request at a time, records a
short median/range window of the physical clock observations, and restores the
complete buffer in a `finally` block.  For a conclusive result, first use a
fixed GPU-clock/V/F hold or a steady workload; otherwise a P-state transition
is reported as unstable rather than as a mapping.  It is not run automatically
by the UI.  Include the GPU model, driver, VBIOS and both JSON reports when
reporting a driver-specific failure. Do not use the probe on a non-Blackwell GPU
or with an untrusted driver build.  GPC is retained as an operating-point
diagnostic, but only the direct XBAR/SYS/memory/VIDEO observations can make the
mapping verdict.  Large requests scale the minimum effect threshold (up to
25 MHz) so ordinary core/counter jitter is not mistaken for a mapping; the JSON
retains `median_shift_candidates` and reverse-direction observations for review.

### Pascal clock controls

The native GUI offers GPC, XBAR and SYS ceilings for each supported Pascal
performance-state entry, plus XBAR and SYS ratios to GPC across all states.
On the GTX 1050 Ti, changing the SYS ceiling also changed H.264 decode
throughput. Apply reloads the selected GPU for one driver session. See the
[manual](MANUAL.md#firmware-clock-controls-in-the-native-gui) and
[GP107 measurements](../reference/TECHNICALDOCUMENTATION.md#pascal-clock-controls-in-the-native-gui).

#### Earlier GP102 live-offset tests

There are docuementations floating around the internet saying that values
of XBAR/SYSCLK/etc. are "NAFLL (noise-aware frequency locked loops)"s for Pascal. 
The name tempted me to say that the "locked loops" are why I couldn't manupulate 
the clocks, because a natural read was that it would be hard coded.

I was inveigled by that thought and was going to write it off, but then I 
dug into the BIOS and found that Turing BIOSes also classified XBAR/SYS/etc. 
as NAFLLs in the BIOS. 

TU102's NAFLL device table has ten entries — GPC0-5 plus XBAR (id 2), SYS (id 0), VIDEO
(id 10) and LTC (id 11), at clocks indices 0/1/3/5/9, exactly the domains Druta
drives. GP102 has eight: GPC0-5, SYS, XBAR. **No VIDEO NAFLL and no LTC NAFLL
exist on the part**, which is why controls 5 and 9 are refused there and why
domains 5/6 are `FIXED 600`/`FIXED 540` instead.

GP102's clock programming table
reserves four dependent slots per program and populates two of them inside GPC's
program — `dom 1 (XBAR) = 97%`, `dom 3 (SYS) = 90%`. There are no such slots for Turing.
The same search over GP102 finds all three as a positive control. 

On the stock GP102 image, XBAR's target follows GPC.

#### The definitive mechanism for Pascal/Turing XBAR frequencies: 

We did a swept test for Pascal, querying 16 V/F across the V/F curve. 

```
private domain 15 = GPC    value/core = 2.0000, spread 0.0007
                           (the 2x unit convention mentioned earlier)
private domain 16 = XBAR   k = 0.966808 through the origin
                           affine k = 0.966370, c = +1.51, R2 = 0.99993
```

As a reminder, for TU102:

```
TU102   XBAR = max(540, snap15(0.95 x GPC + 15))
        at GPC 1800 -> 1725; a pure ratio gives 1710, which is already on the
        15 MHz grid, so the +15 is a real term and not rounding
```

The sweep also inspired the a further BIOS investigation, because the data above calls for two competing hypotheses:

| hypothesis | predicts | vs measured 0.966808 |
|---|---|---|
| dependent ratio byte `0x61` = 97% | 0.970000 | off by 0.003192 |
| `freq_max` pair 3695/3822 | 0.966771 | **off by 0.000037** |

The `freq_max` pair fits the stock GP102 measurements 86 times more closely. The corresponding fields were

```
0x08449   XBAR program 25 freq_max = 0x0E6F = 3695
0x082F7   XBAR dependent ratio byte    = 0x61   = 97
```

The stock sweep establishes the clock relationship. The GP107 tests changed the
firmware fields independently through the driver's image override and measured
the resulting clocks. The physical BIOS stayed intact.

A very deep swipe in the BAR0 also resulted in no relevant result. Furthermore, according to NVIDIA's published RM-to-PMU interface, every per-domain frequency operation exists **only** as a clk-3.5 entry point:

```
NV_PMU_RPC_ID_CLK_CLK_DOMAIN_35_PROG_VOLT_TO_FREQ            0x02
NV_PMU_RPC_ID_CLK_CLK_DOMAIN_35_PROG_FREQ_TO_VOLT            0x03
NV_PMU_RPC_ID_CLK_CLK_DOMAIN_35_PROG_FREQ_QUANTIZE           0x04
NV_PMU_RPC_ID_CLK_CLK_DOMAIN_35_PROG_CLIENT_FREQ_DELTA_ADJ   0x05
```

There is no 3X or 3.0 equivalent of any of them: 
"Apply the client's frequency delta to this domain" is an operation completely absent in pre-3.5
domain.


The live offset panel therefore keeps Pascal XBAR and SYS read-only. The
native firmware clock editor is available under **Advanced**.
