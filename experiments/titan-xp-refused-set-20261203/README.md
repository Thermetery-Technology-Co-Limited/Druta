# A refused policy write holds the core clock down (TITAN Xp)

One TITAN Xp (GP102, VBIOS 86.02.3d.00.01, driver 566.36), no display, under a
CUDA memory-copy load at P2 (memory 5,508 MHz throughout). Each case starts
from a fresh board request (stock, then the case's request) and a steady clock,
sends its writes, and samples telemetry every 0.5 s. `probe_refused_set.py`
is the script; `result-*.json` hold every sample and `run-*.log` the console.
The board request, every policy request and the XOC flag were restored after
each run. The findings apply to this card, driver and operating point only.

## Runs 1 and 2: 1.10.2d core

| Writes | Board | Result |
|---|---|---|
| none (twice) | 1,999 W | 1,885–1,911 MHz throughout |
| one SET of policy 7 at 17.001 A or policy 13 at 218.001 / 669.934 A, refused (RM 0x1F) | 1,999 W | 1,404 MHz within 0.02 s, for all 60 s (6 cases) |
| Druta's raw write of policy 13 at 218.001 A: refused, and its replay of the derived 669.934 A refused | 1,999 W | same (2 cases) |
| one refused SET of policy 7 or 13 | 250 W | same; policy 0's effective limit fell from about 165 W to 87 W (2 cases) |
| policy 7 re-sent at its unchanged 17 A, accepted | 1,999 W | no drop |
| a refused SET, then 6 s later an accepted SET (policy 7 or 13 unchanged, or 13 at 200 A) | 1,999 W and 250 W | 1,404 MHz until the accepted SET, back by the second sample after it (≤ 0.52 s; 4 cases) |
| Druta's raw write of policy 13: refused, replay of 204.7 A accepted | 250 W | no drop |

The requests read back unchanged after every refused SET. The original event
(1,404 MHz until the next board request) is run 18 of
`../titan-xp-extended-power-20261201.json`, with driver 581.42.
