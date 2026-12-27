# Per-domain clocks

Besides core and memory, a GPU has clocks for the crossbar (XBAR), system (SYS),
video and the host interface (HOST), which takes in the work the CPU sends. Druta offers
two ways to change them. Which one you see depends on the card.

| Method | Cards | Restart | Lasts |
| --- | --- | --- | --- |
| [Live offsets](#live-offsets) | Where the driver has a per-domain control table | No | Until the driver restarts |
| [Firmware clock controls](#firmware-clock-controls) | Pascal; Kepler and Maxwell with a supported performance table | GPU only | Until the driver restarts |

## Live offsets

Each row adds an offset in MHz to one clock. The driver does not say which clock
a row moves, and drivers and generations differ, so Druta checks:

- **Known pattern**: the row and the card's counters match a behaviour that was
  measured before. The slider is ready to use.
- **Verify at P0**: the row is unknown. The check lowers it by 45 MHz for a
  moment, watches every clock and restores it. If a clock follows, the slider
  appears and is marked **Observed**. **Opposite direction** means the clocks named there
  rose while the request was lowered.

A check needs **Unlock controls** and a steady P0. If the card is not in P0,
Druta takes a temporary hold at 950 mV or less. The extra memory offset also
needs **XOC**. In the **Clocks** menu:

- **Verify all clock offsets at P0** checks one row after another,
- **Stop after current clock offset** ends that run cleanly,
- **Recheck a known offset at P0** tests a row Druta already knows.

If a check could not clean up after itself, **Restore test** does it. Results are
kept until you change the GPU or refresh capabilities. A driver can also store an
offset without moving any clock; such a row stays unverified.

On Turing, offset row 0 moves the core and everything that follows it, so an
XBAR offset is a shift against the core clock. Pascal has no live XBAR or SYS
offset.

## Firmware clock controls

These change the clock tables of the running firmware image through a driver
option. The BIOS chip on the card is not written.

Open them under **Control > Clock offsets** (Classic), **Daily tuning** (Focused)
or **Advanced**.

**Pascal** has, for each performance state, ceilings for GPC, XBAR and SYS /
Video, up to 200 % of the original. Two further sliders set XBAR and SYS as 1 to
200 % of the core clock in all states. **Est. target** shows what a ratio gives at
the highest curve point under the present voltage limit.

**Kepler and Maxwell** have one MHz target per performance state for GPC, XBAR
and SYS, within the range already programmed for that clock.

To change them:

1. Move the sliders. Several states and ratios can be changed together.
2. Press **Review clock changes** and read the list.
3. Press **Apply and refresh selected GPU**. Druta closes, restarts the GPU,
   checks the loaded image, removes its temporary registry records and reopens.
   Other tuning is cleared. XOC, Rail limits and I2C rail are ticked again if
   they were ticked before.

**Restore original clocks and refresh GPU** returns to the state before the first
Apply. Any other restart of the driver does the same.

The slider range says nothing about stability. On a GTX 1050 Ti a ratio of 105 %
ran, and 117 % XBAR with 115 % SYS left the screen black.

### If the screen stays black

Wait: while Windows still runs, a helper removes the staged records. If the
computer freezes or does not start normally:

1. Start Windows in Safe Mode and sign in with the account that applied the edit.
2. Open an administrator command prompt in the Druta folder.
3. Run `druta-ui.exe --recover-clock-overrides` to list the saved slots, then
   repeat it with the slot, for example
   `druta-ui.exe --recover-clock-overrides 0000:01:00.0`.
4. When it confirms the cleanup, restart Windows normally.

This works without the NVIDIA driver and only touches values Druta wrote.

For Pascal ratio changes you can prepare this in advance on Windows Vista and
later: tick **Use recovery boot for this Apply**, then run
`Druta-Recovery-Boot.cmd` as administrator while the warning is open. **View
recovery script** shows it first. It selects Safe Mode for the next start only
and leaves the default boot entry alone. Keep your password and, with BitLocker,
your recovery key at hand.

If the GPU restarted by itself, **Verify clock override** closes the saved
session. After an interrupted Apply use **Inspect saved override** and then
Verify or Restore.
