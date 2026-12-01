# TITAN Xp: extended board request and the collapsed power limit (issue #103)

Scope: one NVIDIA TITAN Xp (GP102, PCI 0000:02:00.0), driver 581.42, VBIOS
86.02.3d.00.01, no active display, under a CUDA memcpy load of about 160 to
178 W at P2. The values below describe that adapter at that operating point
only. Issue #102 reports the same reading of policy 0 on another configuration.

Data: [titan-xp-extended-power-20261201.json](titan-xp-extended-power-20261201.json)
(17 runs, 122 snapshots). Tool: [probe_extended_power_peers.py](probe_extended_power_peers.py),
which restores the starting board and policy requests after every run that writes.

## What happens

The board policy (index 2) reports 125/250/300 W. With XOC, a request above
300 W makes the driver extrapolate six coupled requests linearly, without
clamping them to their own ranges: power policies 3, 4 and 5 and current
policies 7, 8 and 13.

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
policy 0's own request left its limit at 1 mW (one run). The core's ordinary
policy setter refuses the six policies in that state.

Writing the offending policy back to its own maximum cleared the throttle by
the next snapshot (2 to 3 s) with the board request still extended, and it held
across idle and load. Every later board request derives the six values again.

## Fix

After a live board request on a v30 table, and when asked for an extended
request the card already holds, the core writes every current policy whose
request is above its own reported maximum back to that maximum. It reads the
table again before each later write. This runs on generations with a
current-policy profile. Turing and Ampere are excluded as whole generations,
because the core already accepts a derived above-maximum value of their named
current policy as an observation, and nothing was measured on them here. Power
policies stay as derived.

In the UI, applying the extended request a card already holds asks the core for
that repair without sending the board request again, with XOC on or off. No
Undo entry is recorded for it. This repairs a card left in the collapsed state
by an earlier build.

## Acceptance

Final build (label 1.10.2b). Each request was applied through the UI client and
observed under load by the probe from a second process.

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

- Behaviour above about 178 W or at P0 under a 3D load.
- Whether other boards, drivers or generations behave the same way. A recorded
  RTX 3070 Ti table at 1,999 W also holds current requests above their maximum
  (72.696 A against 24.82 A); nothing was written to an Ampere card here.
- Whether bit 15 is causal.
- Any gain from an extended request: under load the native effective board
  limit read 300 W or less for every extended request on this card.
