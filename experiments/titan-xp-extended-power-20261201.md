# TITAN Xp: extended board request and the collapsed power limit (issue #103)

Scope: one NVIDIA TITAN Xp (GP102, PCI 0000:02:00.0), driver 581.42, VBIOS
86.02.3d.00.01, no active display, under a CUDA memcpy load of about 160 to
178 W at P2. The values below describe that adapter at that operating point
only. Issue #102 reports the same reading of policy 0 on another configuration.

Data: [titan-xp-extended-power-20261201.json](titan-xp-extended-power-20261201.json)
(22 runs, 163 snapshots). Tool: [probe_extended_power_peers.py](probe_extended_power_peers.py),
which restores the starting board and policy requests after every run that writes.
The first three 2026-12-02 runs started and ended at 1,999 W with policies 7, 8
and 13 at their maxima; the two `package-1.10.2d` runs only observed.

## What happens

The board policy (index 2) reports 125/250/300 W. With XOC, a request above
300 W makes the driver extrapolate six coupled requests linearly, without
clamping them to their own ranges: power policies 3, 4 and 5 and current
policies 7, 8 and 13. Policy 13 is the generation's named core current; 7 and
8 are unnamed.

| Board request | Policy 7 (max 17.0 A) | Policy 8 (max 32.7 A) | Policy 13 (max 218 A) |
| --- | --- | --- | --- |
| 250 W | 14.000 A | 27.000 A | 204.700 A |
| 301 W | 17.060 A | 32.814 A | 218.266 A |
| 1,999 W | 118.940 A | 226.386 A | 669.934 A |

With the board request at 300 W, the driver refused a direct write of
maximum + 1 to each of the six (RM 0x1F).

Under load the reported limit of policy 0 fell to its 1 mW minimum and the core
clock fell from 1911 to 139 MHz. Policy 0 has type 0x0B (11), which is the
"policy 11" of the report; policy index 11 on this card reports a zero range,
request and limit. Under load the collapse was present exactly when policy 7 or
policy 8 held a value whose low 16 bits have bit 15 set:

| Collapsed | Did not collapse |
| --- | --- |
| 32,814; 38,400; 41,000; 118,940 mA | 17,060; 20,000; 73,473; 78,300; 139,999; 226,386 mA |

Three board requests chosen from that rule beforehand (350, 700 and
1,241.228 W) behaved as predicted, and 301 W cleared when policy 8 alone was
returned. This is a correlation on one card; the driver's arithmetic was not
inspected. A value without bit 15 is not thereby safe: if only the low 16 bits
count, 139,999 mA on policy 8 is a limit near 8.9 A, just above the 8.06 A that
policy carried in that run. Policy 13 (231,300 and 324,400 mA, both with bit 15
set) and the power policies did not cause a collapse.

A request written at idle by the released 1.10.1 core left policy 0's limit
unchanged until load started; it then collapsed (one run). Writing 300 W to
policy 0's own request left its limit at 1 mW (one run). The 1.10.1 core's
ordinary policy setter refused the six policies in that state.

Writing the offending policy back to its own maximum cleared the throttle by
the next snapshot (2 to 3 s) with the board request still extended, and it held
across idle and load. Every later board request derives the six values again.

## Named current left derived (2026-12-02)

Run `core-current-left-derived`, with a core that has no repair: after each
board request the probe wrote policies 7 and 8, then 13, back to their maxima.
The second column is policy 13's derived request; the others are policy 0's
reported limit under load.

| Board request | Policy 13 derived | 7, 8 and 13 derived | 7 and 8 returned | 13 also returned |
| --- | --- | --- | --- | --- |
| 1,999 W | 669.934 A | 0.001 W | 221.9 to 222.5 W | 221.5 W |
| 700 W | 324.4 A | 0.001 W | 221.2 W | 221.1 W |
| 350 W | 231.3 A | 0.001 W | 186.5 W | 189.5 W |

With all three derived the card ran at 139 MHz with event reason 4 and 75.5 to
78.5 W board power. Each load snapshot taken while 7 and 8 were at their maxima
read 1911 MHz and event reasons 0 at 163.8 to 175.6 W, with 13 derived or
returned. The idle snapshot at 1,999 W read 1430 MHz and event
reason 1.

Run `core-current-direct-write-at-1999W`: at 1,999 W with 7 and 8 returned and
13 derived, the probe wrote 13 directly. Each snapshot follows its step by 3 s;
policy 13 read 669.934 A in all of them.

| Step | Result | Core clock | Core voltage | Board power | Event reasons | Policy 0 limit |
| --- | --- | --- | --- | --- | --- | --- |
| Before | | 1911 MHz | 1062.5 mV | 176.0 W | 0 | 221.4 W |
| Write 400 A | Refused (RM 0x1F); replay of 669.934 A refused | 1404 MHz | 750 mV | 118.3 W | 0 | 223.5 W |
| Write 218.001 A | The same | 1404 MHz | 750 mV | 118.3 W | 0 | 223.4 W |
| Write 669.934 A | Reported as already held | 1404 MHz | 750 mV | 118.4 W | 0 | 223.4 W |

The run's restore sent the 1,999 W request again and returned 7, 8 and 13 to
their maxima; its last snapshot read 1911 MHz at 177.2 W. Seen once. On
2026-12-01 (`isolate-single`) the driver refused 218.001 A the same way at a
300 W board request; the in-range original was restored and verified, and the
clock stayed at 1898 MHz.

A separate core session at 1,999 W, not in the JSON record: the current-limit
getter returned the Core current row at 669.934 A. The core refused 218.001 A
against its own bounds, and accepted and verified 200 A. Repeating the 1,999 W
request with XOC on made the driver derive 669.934 A again; with XOC off the
core answered "already configured" and wrote nothing.

## Fix

After a live board request on a v30 table, and when asked for an extended
request the card already holds, the core writes every unnamed current policy
whose request is above its own reported maximum back to that maximum. It reads
the table again before each later write. The generation's named currents,
identified from the generation descriptor by index, type and mA unit, keep the
driver's value: on this card 7 and 8 are returned and 13 is left. The core
accepts a named current above its maximum as an observation only when a fresh
paired read of the live board request confirms it; a new request stays bounded
by the reported maximum. This runs on generations with a current-policy
profile. Turing and Ampere are excluded as whole generations; nothing was
measured on them here. Power policies stay as derived.

In the UI, applying the extended request a card already holds asks the core for
that repair without sending the board request again, with XOC on or off, when
an unnamed current is above its maximum. No Undo entry is recorded for it. This
repairs a card left in the collapsed state by an earlier build. MANUAL.md
(Power slider extensions) describes the UI for a derived named current.

## Acceptance

### 1.10.2d core (2026-12-02)

Run `named-current-left-derived-by-the-core`: the working-tree core driven by
the probe. Each board request reported
returning policy 7 to 17 A and policy 8 to 32.7 A, and left 13 as derived.
Policies 7 and 8 read 17 A and 32.7 A in every snapshot.

| Board request | Policy 13 | Core clock | Board power | Event reasons | Policy 0 limit |
| --- | --- | --- | --- | --- | --- |
| 1,999 W | 669.934 A | 1911 MHz | 163.6 to 169.4 W | 0 | 221.8 to 222.4 W |
| 700 W | 324.4 A | 1911 MHz | 170.2 W | 0 | 221.4 W |
| 350 W | 231.3 A | 1911 MHz | 170.7 W | 0 | 183.2 W |
| 301 W | 218.266 A | 1911 MHz | 172.0 W | 0 | 171.3 W |

The idle snapshot at 1,999 W read 1455 MHz and event reason 1.

### 1.10.2d package (2026-12-02)

The 1.10.2d UI client code with the packaged core, driven by a test harness,
not by clicking in the window. Runs `package-1.10.2d-board-apply-observed` and
`package-1.10.2d-profile-apply-observed` are the probe observing under load
from a second process; both read 1911 MHz, event reasons 0, policy 13 at
669.934 A and a policy 0 limit of 221.5 to 222.5 W at 166.2 to 170.5 W.

- From 250 W with XOC on, a 1,999 W Apply reported policies 7 and 8 returned
  and left 13 at 669.934 A.
- A Full tune saved in that state has no core-current entry, and its message
  says so.
- A Core current request of 218.001 A was refused; 200 A was applied and
  pinned. Undo removed the pin, left 200 A and said the earlier value was
  derived.
- Applying 1,999 W again sent nothing. Applying 1,998 W derived 669.667 A.
- Applying the Full tune's power part from 250 W derived 669.934 A again, also
  when a 669.934 A core-current entry was added by hand, as an earlier build
  stored it. With XOC off the profile was refused before any write.
- A Full tune saved at 1,999 W with Core current pinned at 200 A, applied
  while Core current was derived: 200 A was written and pinned. Undo removed
  the pin, left 200 A and said so. Before a fix made during this check, that
  Undo was refused every time.
- Undo returned the card to 250 W, with 7, 8 and 13 at 14 A, 27 A and 204.7 A.

### 1.10.2b (2026-12-01)

Each request was applied through the UI client and observed under load by the
probe from a second process. 1.10.2b and 1.10.2c returned policy 13 to 218 A
as well; 1.10.2d leaves it derived.

| Flow | Core clock | Board power | Event reasons | Policy 0 limit |
| --- | --- | --- | --- | --- |
| From 250 W: XOC on, 1,999 W applied at idle | 1911 MHz | 167 to 168 W | 0 | 221.8 to 222.4 W |
| Left at 1,999 W by the 1.10.1 core; XOC off, 1,999 W applied again | 1911 MHz | 171 to 175 W | 0 | 221.2 to 221.8 W |
| From 250 W: XOC on, 301 W applied | 1911 MHz | 178 W | 0 | 177.7 to 179.1 W |

In each flow the card stayed at P2 and policies 7, 8 and 13 read 17 A, 32.7 A
and 218 A. Undo returned the card to its previous request (250 W in the first
flow; 1,999 W with the currents at their maximum in the second, after a
1,500 W request). The stock request returned it to 250 W with 14 A, 27 A and
204.7 A. In the second flow one idle snapshot taken just after the
repair still read event reason 4 at 569 MHz; both load snapshots read 0.

## Not established

- Behaviour above about 178 W or at P0 under a 3D load. Policy 13's measured
  current never exceeded 79.2 A in this record (76.8 A on 2026-12-02), so
  neither 218 A nor a derived value was the binding limit. Whether the driver
  honours a core current limit above 218 A under a load that reaches it is not
  measured.
- Whether other boards, drivers or generations behave the same way, including
  whether a named current left derived is harmless there. A recorded
  RTX 3070 Ti table at 1,999 W also holds current requests above their maximum
  (72.696 A against 24.82 A); nothing was written to an Ampere card here.
- Whether bit 15 is causal, and why only some derived values collapse the
  limit.
- The cause of the 1404 MHz, 750 mV reading after the refused direct writes
  (event reasons 0; seen once). Restore snapshots of three runs also read 1430
  to 1455 MHz at 114 to 120 W, with event reason 1.
- What happens when a failure replay writes a derived above-maximum original
  back. The replays that restore an original request after a refused policy
  write, and the rollback after a failed board request, can attempt it;
  1.10.2d does not change them. Both such replays of 669.934 A recorded here
  were refused by the driver.
- Any gain from an extended request: under load the native effective board
  limit read 300 W or less for every extended request on this card.
