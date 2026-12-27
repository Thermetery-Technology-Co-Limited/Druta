# Controls

Classic shows these on the **Control** tab, Focused on **Daily tuning** and
**Rails**. Each row shows the configured request, your staged value and the live
reading. **Apply** writes one row; **Stock** or **Auto** gives it back to the
driver.

## Clock offsets

Core and memory offsets work on every supported generation. A core offset snaps
down to the card's own clock step. Core offset and V/F curve share the same
table in the driver, so applying one also changes the other; undo restores both.

Memory offsets are in true MHz. Tools that use NVML's numbers show twice the
value.

Further rows (XBAR, SYS, video, HOST, HUB, extra memory offset) are described in
[Per-domain clocks](per-domain-clocks.md).

## Power limit

The slider covers the range the card reports. After Apply it shows the request
the card returned, which can differ from what you asked for. The enforced limit
reported by NVML, the native effective limit and the measured draw are separate
readings.

With **XOC** the slider goes up to 1999 W where the driver offers the live power
interface. That is the range of the request. Firmware can still enforce less.
See [Extended power requests](advanced.md#extended-power-requests).

Know what your power supply, cables and connectors can carry before you raise
power.

### Power policies

**Advanced > Power policies** lists the other limits in the driver's power table,
each within its own range.

- When you raise the board limit, the driver recalculates several of the others.
  A policy you set by hand is pinned: Druta applies it again after its own
  board-limit writes and marks it with `*`.
- **Stock** hands a policy back to the driver. **Max all** opens the policy
  workspace with the board limit and every writable policy set to its maximum,
  for you to review and apply.
- **Policy workspace...** lets you name each channel after its connector.
  Currents are then coloured by the average per 12 V wire. That is a division,
  not a measurement of each wire.

## Fan

Set a duty, or press **Auto** to give the fan back to the driver. Undo restores
the previous mode of each fan, not just its speed.

## Voltage

**Voltage boost** (0 to 100 %) unlocks the top of the normal voltage range.

**NVVDD offset (mV)** is a request to the driver. The driver clips it at
the active voltage limit. On a TITAN RTX at 1500 MHz with its original limits,
requests up to +275 mV moved the core voltage one to one; +400 mV gave the same
1093.75 mV as +325 mV.

### Rail limits

Tick **Rail limits** to change the limits themselves. For each rail Druta shows
the fields the card reports:

| Field | Meaning |
| --- | --- |
| Reliability (REL) | Upper limit; voltage boost adds to it |
| Alternate reliability (ALT) | Second upper limit |
| Overvoltage (OV) | Absolute upper limit |
| VMIN | Floor |

The lowest of the three upper limits applies. **Link reliability +
alt-reliability** moves both together. Raising the limits alone may change nothing: the V/F curve must
also ask for a point in the new range. With both, a TITAN RTX and a TITAN Xp went
from 1093.75 to 1112.5 mV.

Absolute values are estimates: the driver stores a signed difference, and Druta
adds the value it read first. **Initial** returns to that first reading, which
can already contain earlier tuning.

If no rail is detected, press **Retry** beside the badge. **Copy info** collects
the details for a bug report. Some cards report only NVVDD.

MSVDD requests need **XOC**.

## Voltage-limit headroom

A V/F point held right at the voltage limit runs slower than the clock it shows.
A TITAN RTX lost 15 to 28 MHz, an RTX 3070 Ti one 15 MHz step. A margin of 25 mV
removed the loss on both.

While Druta holds a point, it therefore raises the upper limits to the held
voltage plus 25 mV and puts them back when the hold ends. **Clocks > Keep
headroom above a held point (strongly recommended)** switches this off; the
margin can be 6.25 to 100 mV.

- The held point stays the same, but the rail can run up to the margin higher.
- Without XOC a point up to 1200 mV can be held, with XOC up to 1500 mV. The
  margin comes on top of that.
- If the measured rail is above the raised limit, or another program replaces the
  lock, the raise is removed.
- If Druta ends while a raise is active, the next start tells you and offers to
  restart the GPU. **Clocks > Restore raised limits now** puts them back by hand.
- Headroom does not need the **Rail limits** box. A held point must already be
  within the present limit.

## Max it

One button for the usual overclocking preparation. It sets, in this order:

1. fan to maximum,
2. power limit to the top of the normal range, or of the XOC range with XOC on
   (never lower than what is configured),
3. voltage boost to 100 %,
4. a [de-flattened curve](vf-curve.md#de-flatten),
5. a hold on the highest usable voltage point, with headroom.

Hover over the button to see the targets for your card. If the voltage limit is
below the chosen point, Druta uses the highest point under the limit and says so
in the log. What remains is finding a stable clock offset.

Only the curve is required. A step that your card does not offer or refuses is
skipped and named in the log; the hold needs a completed curve step.

Undo releases the hold and puts back the settings.

On Kepler and Maxwell the button is **Lock P0 and max fan**. It holds the top
memory state, not the highest core clock. **Release P0** ends it; the fan stays
as set until you press **Auto** or undo.

## Clock locks

**Hold selected point** (Ctrl+H) pins the card to one point of the V/F curve.
**Clocks > Frequency locks / legacy P0...** pins a clock range instead, on cards
whose driver offers it. The offered steps come from the card's clock table; its
top entry is not the boost ceiling. **Release** ends the range lock, also one that a
crash or another program left behind. A V/F hold of another program stays.

While Druta holds a point you can still change board power, power policies, fan
and memory offset. Voltage boost, core and domain offsets, voltage offsets, rail
limits and the curve could move the held point, so they wait until you release
it. Closing Druta releases its holds.
