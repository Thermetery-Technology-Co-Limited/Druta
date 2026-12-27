# Control

The ordinary core and memory offsets work on the tested TITAN RTX and TITAN Xp
with drivers **472.12 and 580.97**. Druta selects NVML or the validated NVAPI
Pstates20 fallback through current capabilities, including an NVML setter that
reports `NOT_SUPPORTED` despite being exported. The memory slider keeps the same true-MHz units: NVML's
memory offset numbers are twice the corresponding NVAPI MHz values. For
example, the TITAN RTX's NVAPI range of -1000..+3000 MHz corresponds to
NVML -2000..+6000, or -250..+750 true MHz on its GDDR6 memory.
See [driver compatibility and measurements](../reference/DRIVER-COMPATIBILITY.md).

## Shunt-mod corrected power

`Device → Shunt mod…`. Simply type in the new effective resistance value to correct the power reading. Planned in the next release is a better per rail calibration.

If you modify the rails with shunt resistors of different resistance, then the multipliers per
rail need per-rail power, and the driver does not report it. Per-rail telemetry does exist on boards that carry an INA3221-class shunt
monitor but is not yet implemented.

## Max it

Had enough with boring sliders to the maximum? Click "max it". It does the V/F deflatten, maxes out the voltage boost, power limit, fan, and holds at 1093mv all in one click. You click it once, and the rest is the actual part of overclocking: changing the frequency. To do it as safely as possible, it does the following in order:

100% fan > maximized power limit > maximized voltage boost > VF deflatten > hold the maximum voltage point. 
(See below for what they do)

If you undo here, it undoes the four changes but *not* the hold because the hold is a
driver state, not a profile value, so `Undo last write` still leaves the card pinned. 

While that hold lasts, Druta also raises the voltage limits to the held
point plus 25 mV, so the point does not sit on the voltage ceiling (see
"Voltage-limit headroom" below). The limits go back when the hold ends.

Core and memory clock offsets, power limit, voltage boost, fan duty (with an
Auto button that restores the curve), and the GPU clock lock. All writes sit
behind the **Unlock controls** checkbox — untick it to make the app read-only.

Core offsets snap **down** onto the card's own grid before being sent, because
they land in the same per-point V/F delta table the curve editor uses.

## Voltage-limit headroom for V/F holds

A V/F point held on the effective voltage ceiling runs below the clock it
shows, and GPU-Z and Druta's header both show the programmed clock, so nobody
sees it. One TITAN RTX lost 15-28 MHz depending on the held point, and one RTX
3070 Ti lost one 15 MHz step. 25 mV of headroom removed the loss on both.

**Clocks > Keep headroom above a held point (strongly recommended)** is on by
default. While a hold (Ctrl+H or Max it) is in force, Druta raises
reliability, alt-reliability and overvoltage to the held voltage + margin and
puts them back when the hold ends.

- 25 mV is a fixed safe margin for every card, not tuned per card or
  generation. You can change it (6.25-100 mV).
- This is the one rail-limit write that does not need the **Rail limits**
  box: it only ever raises those three terms, to exactly the held point +
  margin, for as long as the hold lasts. Untick Keep headroom to stop it.
- The 1200 mV normal limit (1500 mV with XOC) applies to the held voltage;
  temporary headroom can exceed it by the selected margin. With the default
  25 mV margin and XOC off, a 1187.5 mV hold gets a 1212.5 mV ceiling and a
  1200 mV hold gets a 1225 mV ceiling. Manual rail requests keep their existing
  bounds. A hold above the current rail ceiling must still be enabled by
  raising the limits yourself before automatic headroom can apply.
- The held point's voltage stays the same, but the rail may run up to the
  margin higher. The TITAN RTX ran up to 18.75 mV higher; the 3070 Ti ran the
  full 25 mV higher.
- If the live rail reads above the raised ceiling, the raise comes off. It
  also comes off if another tool replaces the V/F lock.
- If Druta dies during a raise, the next session says so and offers a GPU
  device restart (PnP).

## Power policies

The Control tab's **Power policies** section lists every policy in the
driver's power-policy table as a slider, bounded by the card's own range.

- On the two cards measured, every board-limit write made the driver recompute
  several of them from the board limit. A value you set here is applied
  again after every board-limit write Druta makes, and marked `*` while the
  card holds it.
- **Stock** hands a policy back to the driver; **Max all** raises the board
  limit and every writable policy to its maximum.
- You can note each channel with its connector. Current rows on a noted cable
  are coloured by the current per 12 V wire, and the PCIe slot as a whole.
- Beware of your PSU's rating as you change power limit.

## Voltage and why it won't fry your GPU

> The NVVDD voltage offsets are *requests* and never write directly into anything low level. 

| request | vcore @ boost 0% | moved | vcore @ boost 100% | moved | |
|--------:|-----------------:|------:|-------------------:|------:|---|
|    `+0` |           781.25 | +0.00 |             781.25 | +0.00 | |
|  `+275` |          1056.25 | +275.00 |           1056.25 | +275.00 | 1:1, exact |
|  `+300` |          1068.75 | +287.50 |           1081.25 | +300.00 | 0% clips here |
|  `+325` |          1068.75 | +287.50 |           1093.75 | +312.50 | 100% clips here |
|  `+400` |          1068.75 | +287.50 |           1093.75 | +312.50 | |

Yes, I applied +400mv, and as expected, absolutely nothing bad happened. All values in mV. Clock pinned at 1500 MHz; the driver returned `ok` for every request, including `+400` (which would have been 1181.25 mV).

This offset requests a change through the driver; it does not write I2C.
The table above describes the original voltage limits. Its 1093.75 mV cap
is a default, not an immutable ceiling: on 2026-09-06, the separate per-rail
limit interface allowed both the TITAN RTX and TITAN Xp to report 1112.5 mV
with a suitable V/F request. Restoring the original limits restored the lower
live voltage in two repeated cycles on each card. The former claim here that
this cap could not be raised was disproved by that measurement. See
[the per-rail findings](../reference/VOLTAGE-RAILS-TITAN.md) for exact conditions and scope.

The Controls page also provides **Live voltage rail requests** for REL, ALT/OP,
OV, VMIN, VCRIT low and VCRIT high. Read the current requests, choose the rail
and field, and enter its offset in mV. Apply changes only that request and checks
the stored result without restarting the GPU. VCRIT readback confirms the stored
request; its effective threshold remains unverified. A driver that returns
success without applying a changed request is reported as a readback failure.
Availability is checked on the selected adapter, without a driver-version list.
