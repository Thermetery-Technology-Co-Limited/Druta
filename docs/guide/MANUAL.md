How to use Druta:

Druta is from Sanskrit *druta* meaning fast. In Hindu performing art, it can also denote a “rapid shift (of expressions)", which is perfect for what this project is. 

## Display refresh and pausing

**Always refresh** is off by default each time Druta starts. While visible,
the window renders normally during interaction, then drops to a target of
10 FPS after 0.75 seconds without activity. Telemetry keeps its usual cadence.
Routine panel updates follow visible pages, including detached pages; hidden
panels do not trigger their extra diagnostic reads. Clock evidence and an
explicitly armed timing capture still process incoming telemetry.

Turn **Always refresh** on to keep normal rendering and telemetry running
at all times, including while minimized. This is a per-window display option,
not a saved tuning setting. **Pause display + monitoring** overrides it.

Click **Pause display + monitoring**, or minimize with **Always refresh** off, to stop
rendering, panel/layout updates, routine GPU telemetry and capability retries.
Restore the existing window from the taskbar or press **Ctrl+Shift+F11** to
resume. The shortcut restores only; holding it does not toggle the pause.
If another application owns the shortcut, Druta reports that it is unavailable
and taskbar restoration remains available.

The last readings remain marked stale after restoration until a fresh read
arrives. An in-flight read may finish when pause begins, but its old result
cannot overwrite the resumed session's readings. Pause does not apply, undo,
save or replay tuning settings.

Work already in progress, including verification and its restoration, finishes
through its existing lifecycle. Required maintenance for an active hold also
continues: Hold Headroom reads only its live rail and checks its owned lock,
instead of running the full telemetry scan. The window still processes restore,
close and shutdown messages while paused. Without active maintenance or an
in-flight operation, it issues no recurring GPU telemetry reads.

## Verify a live clock offset

Druta discovers the live clock-offset fields the selected adapter can read.
When a field and its clock counters match a previously measured dictionary
entry, both skins show its slider immediately. **Known pattern** lists the
clocks that moved in the earlier measurement. Opening the panel or matching
a pattern issues no test offset. To measure that response on your own card,
choose **Clocks → Recheck a known offset at P0** and select the field.

A writable field with an unfamiliar pattern offers **Verify at P0**.
Unlock controls and select the action. The additional memory offset also
requires **XOC**. If the card is below P0, Druta tries a temporary hold using
the legacy P0 interface or an existing V/F point at or below 950 mV. A lower
reported rail ceiling reduces that cap. Druta checks that the GPU reaches
P0 before changing the offset. If the hold cannot establish P0, bring the
selected card to a steady P0 and retry.
Use **Clocks → Verify all clock offsets at P0** to check the remaining
candidates. Druta finishes and restores each offset before starting the next.
During the batch, **Clocks → Stop after current clock offset** lets the
current check finish and restore its request.

Verify tests one field at a time. It records the original offset, briefly
requests 45 MHz less, and restores the original value. It compares the clock
counters before, during and after the change and checks the other offset
requests throughout. When several clocks move together, Druta repeats the
restored trial and reports the group if the response repeats. A driver can
store the requested offset even when the clock stays put.

A successful check labels the slider **Observed** for this adapter session.
If a recheck runs and finds insufficient evidence, the field returns to
**Verify at P0** so you can check it again at a steadier operating point.
Druta releases a hold acquired for the test after restoring the offset.
If cleanup is pending, **Restore test** checks ownership, restores the offset
at P0, and releases the test's hold. Opening another adapter or explicitly refreshing
capabilities clears session measurements and matches the dictionary again.

Discovery uses clock-packet layouts Druta understands. The driver supplies
the fields present on this adapter. Each test establishes the response at the
operating point where it ran.

## Firmware clock controls in the native GUI

Druta opens in **Verbose**. Use **Skin** in the menu bar to switch layouts.
Open **Control → Clock offsets** in Verbose or **Daily tuning** in Focused.
Druta reads the selected card’s clock table and shows the sliders it supports.
Choose a **Performance state** to edit that state's entries. The same editor is
available in **Advanced**, under **Registry / BIOS overrides** in Classic.

On Pascal, the state sliders set independent **GPC**, **XBAR** and
**SYS / Video** ceilings in 0.5 MHz steps. For the shared XBAR and SYS ratios,
**Est. target** finds the highest GPC frequency on the P0 voltage/frequency
(V/F) curve whose voltage is at or below the reported effective NVVDD limit.
It multiplies that frequency by the selected ratio. Staged core offset and
V/F curve edits update the preview before they are applied. The estimate stays
tied to the P0 curve even while the GPU idles or you select another performance
state. It needs a current curve and voltage limit. GPU Boost and the state's
independent ceiling can affect the clock you actually measure.
On the tested GTX 1050 Ti, SYS also governs the reported Video clock and
affects H.264 decode speed.

On Kepler and Maxwell cards with a supported nine-clock performance table,
**GPC**, **XBAR** and **SYS** have independent MHz targets for each state.
Each slider spans the targets already programmed for that domain on the card.
Moving the GPC slider leaves the independent XBAR and SYS targets as set.

The Pascal XBAR and SYS ratio sliders each accept 1–200% of GPC in whole-percent steps.
They apply across performance states, including states other than the one selected.
In a measured GTX 1050 Ti trial at 105%, each clock ran about 4.4% faster
than GPC in P0. A later trial raised XBAR from 107% to 117% and SYS from 108%
to 115% together. The display failed to return during driver initialization.
The slider range does not establish a stable clock for a particular card.
You can stage ceilings in
several states and change a ratio in the same draft. To apply or restore, run
Druta as administrator and enable **Unlock controls**. Choose **Review clock
changes** to see the state and values for every edit. **Apply and refresh
selected GPU** closes Druta, restarts the selected GPU and clears its ordinary
tuning. Druta checks the running image before and after clearing its temporary
registry records, then reopens the editor with the applied values. XOC, Rail
limits and I2C rail are ticked again if they were ticked before. You can adjust
a slider again, enable **Unlock controls**, and review and apply the next change.
Each Apply carries forward the other values in the session. Once Druta has
removed the staged records, an ordinary GPU restart clears the running edit.

**Optional recovery boot for Pascal XBAR or SYS ratio changes.** On Windows
Vista and later, the review offers **Use recovery boot for this Apply**.
It starts unchecked. **View recovery script** opens the packaged
`Druta-Recovery-Boot.cmd` in Notepad. To opt in, leave the Apply warning
open, run that script as administrator from the extracted Druta folder,
and confirm the GPU and edit shown. Then return to the warning to continue.

The script uses Windows Boot Configuration Data (BCD) to select a copy of
the current Windows entry for one Safe Mode boot. It keeps the usual boot
entry as the default and does not rewrite the boot sector or install a
BootExecute program. Have your account password and, if the system drive
uses BitLocker, its recovery key available. After a freeze, sign in to Safe
Mode with the same account and approve recovery. Stay in Safe Mode until
Druta confirms cleanup, then restart normally. Windows XP Professional x64
uses the manual procedure below.
[Windows one-time boot selection](https://learn.microsoft.com/en-us/windows-hardware/drivers/devtest/bcdedit--bootsequence)
and [Safe Mode RunOnce behavior](https://learn.microsoft.com/en-us/windows/win32/setupapi/run-and-runonce-registry-keys).

**If the display stays black after a clock edit**, a separate helper can remove
the staged records while Windows is responsive. If the machine freezes or
cannot start normally, sign in to Windows Safe Mode using the account that
applied the edit. Open an administrator command prompt in the Druta folder:

```bat
druta-ui.exe --recover-clock-overrides
```

Use the PCI slot listed for the affected card. For example, for a card at
`0000:01:00.0`, run:

```bat
druta-ui.exe --recover-clock-overrides 0000:01:00.0
```

After recovery confirms the staged records are clear, restart Windows normally.
The recovery command uses the saved record for that GPU and works without
loading the NVIDIA driver. It reports conflicts if registry values have changed.

Use **Restore original clocks and refresh GPU** to return to the clocks from
before the first Apply. Returning every field to its original value with the
sliders also closes the session.
If the GPU has already restarted, **Verify clock override** checks the original
image and closes the saved session. After an interrupted activation, use
**Inspect saved override** on the same adapter, then choose Verify or Restore
according to the reported state.

## Pascal BIOS memory timing

Choose **Timings → BIOS memory timing → Read P0 BIOS timings** in either native
skin. Keep the selected GPU at P0 with a steady memory clock. Druta shows
fields whose controller readback matches the selected firmware row. Each row
lists the current encoded value, its range and its register bits. tCL is
read-only. Edit one or more values, choose **Review BIOS timing changes**,
then **Apply timings and refresh selected GPU** to load the batch with one
driver restart. Druta uses temporary driver records for the override.

If the GPU idles during the restart, return it to the same P0 memory clock and
choose **Verify P0 timing override**. Druta checks the actual controller words
as well as the driver-visible image. **Restore original firmware settings and
refresh GPU** returns to the original firmware image.

On the MSI GTX 1050 Ti (GP107) at P0 and 3504 MHz, the controller confirmed
individual edits and restoration for tRC, tRFC, tRAS, tRP, tWL, tRCDRD,
tRCDWR, RPRE, WPRE, CDLR, tWR, W2R_BUS, R2W_BUS, PDEX, PDEN2PDEX, AOND,
tREFI, tRRD and WRCRC. tCL read 22 throughout. Druta withheld tCCDL and tCCDS
because their BIOS and controller values differed. These measurements cover
programming and restoration at that operating point.
[Measured values for each timing](../reference/TECHNICALDOCUMENTATION.md#hardware-verification-on-the-msi-gtx-1050-ti)

An earlier trial on the same 1050 Ti confirmed tFAW at 28 → 29 → 28 cycles,
bringing the verified total to 20. On the tested RTX 3070 Ti, tFAW stayed at
20 cycles after the edited image loaded. [tFAW trial records](../../experiments/firmware-tfaw-20261119.json)

## Native backend preview

The C++ core is opt-in while hardware validation continues. Start
`Druta.exe --backend native` to use it, or `Druta.exe --backend python` for
the Python backend, which remains the default. `--backend auto` tries the
native library and falls back to Python if it cannot load, has an incompatible
ABI, lacks the required interface, or cannot open the card. Explicit `native`
reports a failure and never silently falls back. The same choices can be set
in the `DRUTA_BACKEND` environment variable. A process keeps one backend for
all its cards; its helper processes inherit the choice.

Help > About and the application log show the selected backend.
`Druta.exe --version` shows the version and requested backend without opening
a card. `DRUTA_NATIVE_LIB` can select a particular native library for testing.
An unattended `--startup-profile` launch with no explicit backend still uses
Python. Selecting a backend does not save or reapply tuning after a driver
restart; session controls and manual profile application keep their existing
behavior.

To collect a read-only comparison on a specific card:

```powershell
Druta.exe --backend-compare 0000:01:00.0 C:\Druta-reports\comparison-1
```

The output directory must be new and its parent must exist. Two separate
processes capture Python and native results, with a two-minute limit each:
identity, static capabilities, one telemetry tick, V/F curve, rail limits and
diagnostics, current limits, power policies, clock-domain rows, P-state table
and the Windows target binding. This command never applies tuning or profiles.
It writes `python.json`, `native.json`, `comparison.json` and `diff.txt`.
Exit code 0 means complete equal captures; 1 means differences or an incomplete
capture; 2 means invalid arguments or an output error. Live readings occur at
different times, so a telemetry difference alone is not evidence of a backend
defect. Preserve the captures with the tested device and operating conditions.

Windows bundles built with `build.ps1` include a core matching the Python
process architecture. The script builds it with CMake and Visual C++ first;
`-NativeLibrary PATH` selects an existing architecture-matched CMake DLL,
including a MinGW cross-build. `-NativeToolset v141_xp` selects that installed
toolset for a native build targeting XP. The native core's legacy-OS target
does not extend the Python front end's OS support. The shipped source snapshot
includes the C++ source and build recipes, and its manifest records the
bundled DLL hash.

# I. Hotkeys built for gamers:

- V/F curve editing is controlled by WASD: AD changes the point, WS changes the frequency.
- Shift + one of WASD moves the points 3x faster in any given direction. 
- Ctrl+Z undoes any given changes on the curve for a generous 64 changes deep. Ctrl+Y redoes that change. 
- Ctrl+H *holds* a given point on the V/F curve.


# II. A couple useful functions:

## Manual profiles and Undo

### NVVDD offset profiles and Undo

On supported adapters, **Profiles > Save profile > NVVDD offset** saves the
current core rail offset request in exact microvolts. Apply saves the previous
request for **Undo last write**; unchanged requests create no Undo point.
A failed selected capture or Undo save prevents the write. Named and combined
profiles require explicit loading in the current session. Their bounds use the
current XOC mode, and request readback does not measure physical voltage.
The local [NVVDD profile trial](../../experiments/nvvdd-offset-profiles-20261105.md)
verified a +1.25 mV stored request, selected Undo, named and combined loading,
and exact restoration of the compared native requests.

### Manual voltage-request profiles and Undo

In **Live voltage rail requests**, **Save requests profile** saves the six stored
offsets for each available rail. Load it from **Profiles > Load profile**.
These are separate, manually loaded profiles; ordinary tune profiles do not yet
include this section. They never load automatically at startup or after a GPU
driver reset. The voltage-request gate must already be enabled.

Each field's **Apply** saves its previous value immediately before a real write.
**Profiles > Undo last write** restores only that field. Loading a requests profile
also saves an undo point covering just its fields. Saving an undo point must
succeed before these writes proceed, and an unchanged field creates no undo point.
Boost, clocks, gate state and unrelated requests are preserved. VCRIT values are
stored requests; their effective thresholds remain unverified.

### Manual voltage-control profiles

The voltage gate, live REL bounds, live constants and switch-delay sections each
have a **Save ... profile** button. It captures the available controls in that
section for manual loading from **Profiles**. These profiles do not enable other
sections or load at startup or after a GPU reset.

Applying or restoring one of these controls saves its previous selected values
for **Undo last write**. An upper-bound edit saves only the upper bound; a
both-bounds edit saves the pair. Constants and delays save only the selected
rail/role or device. A profile load saves the fields it will change first.
If a later write fails, the log identifies it and remaining writes stop; Undo
can restore the captured pre-load values. Driver-reported values still have to
pass each control's existing verification. Not every whole-microvolt value is
accepted, and these requests are not physical voltage or latency measurements.

### Manual low-power request profiles

DIFR, grouped ELPG, ELCG, BLCG, SLCG and each individual engine inhibit now have
**Save request profile**. The profile records only this Druta instance's request:
released, held disabled, or held enabled where the control supports it. Loading
uses this instance's live controller; it never takes ownership of another
client's requests. Profiles are applied manually, never at startup or after reset.

Changing a request saves its previous intent for **Undo last write**. Loading a
different enabled/disabled mode releases this instance's old request before
acquiring the new one. A failed acquisition is reported; Undo can attempt to
restore the saved intent. This does not promise restoration of global gating
state. Release remains available if an undo snapshot cannot be saved, with an
explicit log message. Normal exit and GPU-switch cleanup keep their existing
behavior; DIFR still requires explicit release.

Idle thresholds and shared adaptive policy are not included: changing either
can affect the other, and their current getters cannot establish a complete
restorable state. Saved request ownership is distinct from those shared values.
The examined threshold setter can set a separate shared reason bit that numeric
threshold restoration does not clear. The adaptive getter exposes only an
aggregate Boolean; its setter changes a different bit. Neither an old number
nor that Boolean is a complete Undo snapshot. See the
[readback boundary](../../experiments/shared-power-profile-boundary-20261102.json).

### Manual V/F policy profiles

**Save VF policies profile** captures the live monotonicity and smoothing flags.
Load it manually from **Profiles**. Applying either flag saves just the changed
fields for **Undo last write**; loading a profile saves its selected fields first.
The startup processing mode, curve and registry settings are not saved or changed
by these profiles. Automatic startup and post-reset loading are unavailable.

The existing driver restrictions still apply. In the current local startup mode,
disabling monotonicity and a separate smoothing attempt were refused; exact restoration was verified, but a changed
profile round trip was not qualified. Pre-write snapshots remain available after
a failed attempt, so Undo can be a no-op after verified automatic restoration.
Choose an earlier autosave explicitly to return to an earlier action.
The [separate smoothing trial](../../experiments/clock-vf-smoothing-profile-20261105.json)
returned RM 0x56 on the RTX 5080 / 617.42 and verified the exact original header.

### Undo for ordinary tuning actions

Memory and per-domain clock offsets, voltage boost and fan changes now save an
Undo point before writing. **Profiles > Undo last write** restores only the
selected request, or the complete prior fan policy. Unchanged clock/boost/fan
requests do not create a snapshot. A failed snapshot blocks Apply; Fan Auto
still returns control to the driver and reports that Undo was unavailable.

Board power, current limits, individual power-policy Apply/Stock and Max-all
save the coupled power requests and this instance's pin choices. Undo restores
the board request first, then supported changed policies, and verifies the full
result. If policy coupling prevents an exact return, the log reports partial
restoration rather than success. Undo does not write back a Core current that
the driver had derived above its maximum; see
[Power slider extensions](#power-slider-extensions). Explicit Stock remains
available when its snapshot cannot be saved, with a log message. Power actions
can change pin intent even when their displayed number is unchanged, so they
still save a snapshot. These Undo profiles are manually loaded and never replay
after reset.

On the GTX 1050 Ti with driver 375.63, Druta recognized the older power-policy
transport and read a 66–113 W board range through NVML. When NVML owns the
configured board request and there are no policy pins, the native GUI can use
NVML for ordinary board Apply and Undo. Both require exact configured-request
readback. Individual policy sliders and extended requests still require their
own supported interfaces.

Ordinary rail-limit **Apply** now saves only the selected fields; linked
reliability edits save both fields. Each field's **Stock** saves its preceding
value, and **Reset all** captures all affected rail fields. These resets restore
the session's first-read values, which may already include tuning. Undo returns
to the values immediately before the action. Temporary V/F hold headroom is
excluded from the saved user requests and replanned for a retained hold.
For a hold owned by this Druta window, explicitly applying or restoring a value
equal to its temporary raise makes that value your chosen request. Profile
capture retains the choice, and releasing the hold restores only the other
temporary values. Failed readback does not change the recorded user choice.
The native GUI does not yet write rail limits during its own hold; release the
hold first.

An unchanged Apply creates no Undo point. If saving fails, Apply stops; an
explicit Stock/reset remains available and logs that Undo could not be saved.
The [local rail trial](../../experiments/rail-limit-profiles-20261105.json) covered all
eight fields across NVVDD and MSVDD, linked edits, Stock, Reset all and manual
profile loading. Every original request and voltage boost matched afterward.

### Named profiles for individual ordinary controls

In **Profiles > Save profile**, choose **Contents** to save just the current
memory offset, voltage boost, rail limits, fan policy, coupled power/current requests,
power-policy feedback bounds, or an
available clock-domain offset. Saving reads the applied requests; staged edits
in the input boxes are not saved. **Full tune** retains the ordinary capture.

Load these scoped profiles manually from **Profiles** or include them in a
combined profile. Loading saves an Undo point for the selected controls first.
Fan-only loads preserve unrelated manual voltage control and P0 holds. Fan
profiles require the same adapter and a currently compatible fan layout;
driver and VBIOS version strings are informational for these manual profiles.
Scoped profiles never load at startup or after a GPU reset.
Rail-limit profiles use the existing **Rail limits** write gate and current
voltage bounds; loading does not enable that gate or XOC automatically.

Local qualification covers [named ordinary profiles](../../experiments/ordinary-named-profiles-20261102.json)
and [rail-limit profiles](../../experiments/rail-limit-profiles-20261105.json).

### Combined manual profiles

Open **Profiles > Load profile**, then **Combine profiles...**. Choose saved
sections or Undo snapshots, name the combination and save it. The file contains
copies of those snapshots; changing the original files does not change it.
Loading is always manual, including when an ordinary tune is one component.
Combined profiles cannot be selected for startup or automatically reapplied
after a GPU driver reset.

Each component is checked before loading, and the selected current values are
saved as one **Undo last write** snapshot. Existing I2C verification still
applies to ordinary tunes. Active manual PMBus voltage is handed back before
capturing the ordinary tune's Undo state, as with ordinary profile loading.
Low-power sections restore this app's owned requests. If a component fails,
later components stop; the log reports the result and the saved Undo remains
available for manual loading.

Overlapping targets are rejected, including a V/F curve with a separate core
offset and voltage controls sharing an equation. Native REL/constants edits
cannot be combined with voltage-policy offsets because they can invalidate
the offset definitions. Gates are enabled first only when explicitly included;
a saved gate-disable runs last. Loading does not add missing controls or change
their existing capability requirements. Shared idle thresholds and adaptive
policy are still excluded because a complete restorable state is unavailable.

Local trials cover [combined scoped profiles](../../experiments/combined-profiles-20261102.json)
and a [combined full tune](../../experiments/combined-full-profiles-20261102.json).
They do not establish arbitrary voltage replay; combined I2C sequencing has
offline coverage only.

### Ordinary tune profiles

**Profiles > Save profile > Contents: Full tune** captures the applied curve, clocks, power, fan policy,
confirmed per-rail limits and voltage offsets, the Additional Memory Clock
Offset, the identified I2C regulator's offset, and (since 1.7.0) every
writable power policy with the values set by hand and the channel notes. The
Load profile list shows
these settings. Loading also restores XOC mode and enables the rail controls
needed by the tune; I2C verification runs under load in each new session.

Saving a profile is unavailable until verification and profile application have finished,
so temporary verification voltages cannot become a saved tune. Loading checks
the complete saved payload before changing any control. Fractional memory
offsets are preserved in the driver's supported units, and replaying an
already-correct clock-domain offset is a successful no-op.

Voltage fields preserve fractional millivolts when read, edited and reapplied.
For example, 12.5 mV NVVDD offset and a 1068.75 mV reliability limit keep those
values in the input boxes. Driver voltage requests use integer microvolts;
I2C requests use the identified controller's step. Core offsets snap to the
card's physical frequency bin on Apply, and the displayed result can be
reapplied without moving to another bin.

In the native Classic UI, the five numbered **Profile** buttons apply your
assigned profiles. Open the selector to see their names or change a slot.
Choosing a profile assigned to another slot swaps those two buttons.
Click **Save...** on the bar to save the current GPU settings. Choose the
library or a numbered slot as the destination. Clicking an empty numbered
button opens the form for that slot. Right-click a filled button to update
its profile or enter a new name to replace the slot assignment. Choose
**Daily / Advanced** for everyday settings, **V/F curve** for the configured
curve, or **Full tune** for a broader capture. Druta remembers your **Capture**
and **Save to** choices as soon as you select them, including after a restart.
Select a profile and check **Apply on startup** to save a copy for that GPU
at Windows sign-in. Open Druta from the notification area to resume
monitoring after startup. **Profile actions** can disable startup even when
the original profile is unavailable.

In the Python frontend, only ordinary full-tune profiles support startup loading. For one of these,
choose **Load at startup** beside its named profile to apply a saved copy at
Windows sign-in. Configure this while running Druta as administrator. Selecting
it again updates that copy; **Disable startup loading** turns it off. The card,
VBIOS and driver must still match. After changing drivers, save a fresh profile.

If Windows or Druta did not shut down normally, or the shutdown record cannot
be verified, automatic loading is skipped for that boot. You can still load a
profile manually. Reopening Druta does not bypass the skipped boot. After a
clean shutdown and boot, automatic loading can resume.

## EVGA iCX voltage and controller settings

Select the EVGA iCX controller on the target Ampere adapter and check its
identity. The displayed controller requests are not physical voltage readings.
Close other tools that write to the same controller before applying changes.
Enable the I2C rail controls, Unlock, edit the desired request, then Apply.
Druta enables the controller's write gate if necessary and checks the returned
request before reporting success. A successful driver call alone is not enough.

NVVDD requests are 750-1150 mV, extended to 1600 mV with XOC; FBVDD requests
are 1250-1450 mV. Both use 5 mV steps. **NVVDD Auto affects only NVVDD.**
You can adjust FBVDD while NVVDD remains on Auto. The Auto action does not
change FBVDD, and its placeholder count is not a measured 750 mV rail.
FBVDD has no inferred Auto or factory-reset action. Use an external meter to
confirm physical voltage.

Five additional controls have their own staged choice and Apply button:

| Control | Choices |
| --- | --- |
| NVVDD switching frequency | 300-1000 kHz in 100 kHz steps |
| FBVDD switching frequency | 300-1000 kHz in 100 kHz steps |
| NVVDD overcurrent protection (OCP) | Enable or Disable |
| FBVDD overcurrent protection (OCP) | Enable or Disable |
| NVVDD loadline | Level0 through Level15 |

Selecting a choice does not write it. Each Apply verifies that setting and
preserves its sibling and other readable controller settings. Missing readback
in one group does not remove the others. A previously confirmed value marked
`*` is stale; check the readback status before applying. Unknown selected
encodings or malformed responses refuse the operation. Transient read failures
have bounded recovery; an uncertain write is never automatically resent.

Voltage Apply, NVVDD Auto, setting Apply, and preset Apply first hold the
graphics clock at the driver's minimum lockable frequency. Release or quitting
clears that clock lock. Closing Druta does not undo the controller requests;
use NVVDD Auto explicitly and confirm FBVDD and the other settings separately.

The preset controls use Druta's JSON format:

- **Save current iCX preset** saves complete current controller readback to a
  JSON file. It does not save unapplied row edits.
- **Load iCX preset** validates the file and displays all eight setting fields
  in a separate preview. Loading does not write the controller or replace row
  edits.
- **Apply iCX preset** deliberately applies the preview after fresh identity,
  write-gate, XOC-range, and clock-clamp checks. Only settings that differ from
  complete current readback are sent, and the final settings are verified.
- **Restore captured connection settings** stages the first complete read from
  this controller connection through the same preview and Apply path. These
  are captured settings, not factory defaults. A controller or GPU change
  clears the captured and pending presets.

A partially failed preset stops immediately. Earlier verified changes remain
applied, and the failed operation may also have applied. Druta reports the
partial result without automatically retrying or rolling back. Refresh the
readback before choosing the next action. These presets are never automatically
replayed at startup, and saving a preset does not write controller EEPROM.

The command formats and returned states were established with black-box
Classified captures on one EVGA RTX 3090 Ti Kingpin. This verifies controller
setting readback, not physical PWM frequency, OCP trip behavior, or the
loadline's electrical effect. The displayed ranges are input policy, not
measured safe operating ranges.

## 1. `De-flatten`:
When two or more points on the VF curve land on the same frequency, only the one with the lowest voltage will ever be used. For example, if 1081, 1087, and 1093mv all correspond to 2000mhz, the card will always run at 1081mv, 2000mhz. Deflatten makes sure that every point on the the V/F curve between 1000mv to 1091mv (adjustable) are *mathematically strictly increasing*. That way, you can run 1091mv immediately without a hard voltage mod. 

The TITAN RTX and TITAN Xp default cap is 1093.75 mV. On the confirmed
boards, **Rail limits** can raise the NVVDD ceiling; the V/F planning cap
follows it. Both cards were measured at 1112.5 mV with a 1125 mV ceiling and
a de-flattened curve requesting that point. Raising the ceiling alone may
leave the card at the beginning of its existing flat. MSVDD controls are not
available on these TITANs. See [the measured procedure](../reference/VOLTAGE-RAILS-TITAN.md).

(Joined overclocking during the time of 4000/5000 series? It might be helpful to know that for 1000-3000 series, almost desktop every GPU can be overvolted to 1091mv by manipulating of the voltage curve. You DO NOT need to bin for voltage.)

## 2. `Hard deflattern`
**Mandatory hard mod required**
This mode is actually the opposite of deflatten. It flattens everything after 800mv (adjustable), overclocks the 800mv point to the standard P0 frequency, and flattens every point above that. That way, the driver will lock 800mv. This looks counterintuitive because it works in conjunction with a hardware voltage mod and a completely inoperable `refin_adj` (or whatever that the BIOS uses to control the voltage internally) to neutralize *imperfect power limit bypasses*. 

*Imperfect power limit bypasses* are for GPUs with no XOC BIOS and don't completely work with shunt mods, such as Titan Xp, 2x8-pin 3080, 4080 Super, 3060, etc. These GPUs still power throttle after shunt mods, even at low percentage of TDP. The power estimation comes from the core and cannot be easily bypassed. By fooling the GPU core that it's at 800mv, you lower the internal power limit reading. However, because you took out `refin_adj` or similar, the core is actually at whatever higher voltage that you set it at with your external hard mod, which is why I made you check a box to make sure that you have both setup in place. 

## 3. (my favorite function) `Max it`: 

Hover over **Max it** to see the fan duty and board power it would request for the selected card. Druta chooses the highest common manual duty across its fans. The board power target is the top of the XOC range when XOC is on, and the maximum of the normal board-power range otherwise. Max it never lowers a configured board request that is already higher; it keeps that request and writes no board power. The tooltip names the board target's source and the source of the fan limits.

Click **Max it** to apply those targets, request 100% voltage boost, shape the V/F curve, and hold its cap point. Druta checks the target and the settings needed for Undo again at Apply. When hold headroom is enabled and the card reports a lower NVVDD ceiling after boost, Max it uses the highest curve point at or below that ceiling. The operation log shows the chosen point when it changes.

On cards with a qualified rail writer, Druta can also raise the voltage limits to the held point +
25 mV (Clocks > Keep headroom above a held point, on by default), because a
point held on the voltage ceiling runs below the clock it shows. 25 mV is a
default margin. The limits go back when the hold ends. If the rail writer
confirms that its single attempt issued no SET and the V/F hold still reads
back correctly, the native Max it log reports the skipped headroom separately.
The 1200 mV normal limit (1500 mV with XOC) applies before adding headroom,
so a 1200 mV hold can temporarily raise the rail ceiling to 1225 mV without
XOC. The held voltage must already be at or below the current rail ceiling.

While the native GUI owns a V/F hold, its headroom or a V/F recovery, board
power, power policies (including Core current), fan and the memory offset can
still be applied, stocked and undone. **Load profile...** and **Saved
requests** check only the controls they would change. The numbered **Profile**
buttons and the **Profile catalog** need a profile that contains nothing else,
apart from power labels. Voltage boost, core and clock-domain offsets, voltage
offsets, rail limits, V/F curve writes and voltage tables or limits wait until
the hold is released, because they can move the held point or its headroom;
their controls say so. Undo of such a write releases the hold first; the
voltage table and limit panels' own Undo and Recover wait for the release. A
hold taken with **Hold selected point** or Ctrl+H has its own Undo entry, which
releases only the hold; releasing the hold removes that entry.

Kepler and Maxwell cards with the legacy P0 API instead have a yellow
**Lock P0 and max fan** button here. Availability is based on generation and API support, without device, subsystem,
driver-version or VBIOS allowlists. The button confirms P0 and the top memory
band before setting manual fan duty to 100%. Loaded core clocks were about
540 MHz on GTX 745 and 705 MHz on GTX 690; this keeps memory in its top band
without maximizing core boost.
The GTX 690 shares one blower between its two GPU cores.
**Release P0** drops the hold; **Auto** restores automatic fan control.
**Undo last write** restores the saved fan policy while retaining the P0 hold.
**Reset all to stock** releases the hold and restores Auto; closing Druta
releases the hold but leaves fan duty as set. Clock, power and voltage settings
are not changed by this button.

## 4. What about XBAR?

Monitor shows the reported XBAR clock. The native GUI offers an XBAR firmware
ratio and per-state ceilings on supported Pascal cards. See
[Firmware clock controls in the native GUI](#firmware-clock-controls-in-the-native-gui).

## 5. Shunt mod corrected power

It currently lives under taskbar > Device > `Shunt mod corrected power`. Simply type in the new effective resistance value to correct the power reading. Planned in the next release is a better per rail calibration.

## Clock controls after startup

If the driver cannot answer a clock-control check at startup, Druta retries the
failed checks twice in the background. Controls that recover appear automatically
when you finish any active edit or operation. Existing controls and staged values
are retained, and discovery does not change GPU settings or scan I2C.

After those retries, use **Device > Refresh capabilities** to check again. A
control is shown only after the current adapter returns a supported, validated
response; retrying does not make an unsupported clock layout writable.

# III. How to load `nvtune`?

The power-limit knob and tune profiles preserve the configured request,
including fractional watts. Enforced power telemetry can lag behind that
request and remains a separate live reading.

On the measured RTX 5080 / VBIOS 98.03.3b.c0.6f / driver 580.97, memory-offset
Apply snaps half-MHz requests toward zero to the whole-MHz values the driver
can retain. Other cards keep their existing offset precision. This board's
memory command-clock divisor remains unknown; no timing-nanosecond conversion
is inferred from its reported memory clock.

`nvtune` is an external tool distributed by Seby; Druta does not bundle it. You
must enable test signing for it to work on your machine. Druta can locate an
existing copy, but does not download tools or install updates. Druta is an
offline tool. It does not download or upload anything.

You should almost always use `Read memory timings (will hold P0)` (blue) because changing P states can change timings, and reading/changing memory timing when the card is idling at P16 is useless for your endeavors. `read timing` is for sanity checks after you have applied your changes. 

`Load nvtune` and `Enable Test Signing` are conspicuously displayed when nvtune isn't loaded.

Timing Apply requires Unlock controls and a fresh confirmed performance band
immediately before writing. An old capture cannot authorize a write after the
card returns to idle. The GTX 745 must reach its 900 MHz memory band; 405 MHz
idle does not qualify. Negative memory offsets are accounted for when checking
the band. A failed helper or unreadable register is reported as a failure, not
as proof that the hardware rejected the value.

If the helper reports an unknown chip layout, Druta retains raw register
captures and disables decoded timing Apply and Restore. RTX 5080 reported
`UNKNOWN_1B3` with the helper tested here. Druta also checks the helper's help
text before previewing a change: newer helpers require explicit `--dry-run`,
while the recognized legacy convention requires `--commit` for writes.
Unrecognized command conventions refuse the preview.

### Upcoming GPU recovery

Use the red **Panic Button (PnP Reset, Deeper than Shift+Ctrl+B)** in the
upper-right shared header to attempt recovery from a driver or timing failure.
It remains visible while the tab page scrolls; **Device > Restart GPU device
(PnP)...** starts the same recovery immediately, without a confirmation. The
display may go blank and other GPU applications may lose their device. Close
other workloads and save staged edits first.

Druta closes, restarts that exact Windows device, and opens a fresh window. It
does not reapply a profile or reboot Windows. The result appears in the log and
is saved in `%LOCALAPPDATA%\Druta\device-recovery`. If Windows needs a reboot,
Druta reports that requirement. This is not a guarantee of recovery from a
hardware hang or of stock settings. Administrator rights are required. Windows
10 version 2004 and later use `pnputil /restart-device`; older Windows uses
SetupAPI's property-change restart of the same device, which Windows may defer
to a reboot. When neither is available Druta stays open and logs why.

From an elevated shell, after closing existing Druta windows, the same operation
is available as `Druta.exe --restart-gpu 0000:01:00.0`; replace the PCI slot with
the card shown by `Druta.exe --list-gpus`.

### Upcoming timing profiles

Druta 1.6.0 adds **Save timing profile...** and **Load timing profile...** to the
Timings tab. Save records the current decoded broadcast timing fields together
with any red, staged edits. It only exports a capture taken in the top memory
band whose active framebuffer partitions agree; raw registers, inferred fields,
and structural training fields are never profile values.

Load accepts Druta timing profiles and nvtune-compatible `fields` profiles. It
replaces the staged timing edits only: it never writes the GPU. Review the
normal preview and use **Apply to memory controller** to make a write; the
existing fresh-band and write checks still apply. A raw `nvtune save -o`
register backup is for nvtune restore, not a timing profile, and Druta refuses
to turn it into broadcast writes. Upstream nvtune `save --profile` is fixed in
[v1.0.2-alpha](https://github.com/sebastianmarrufo/nvtune/releases/tag/v1.0.2-alpha);
use its emitted profile with that version or newer installed.

Once `nvtune` EXE is loaded, these buttons move up to the `Device` menus on the taskbar. 

## I2C controller selection

Check **I2C rail** to reveal discovery controls; checking it does not scan.
The **IC to scan** dropdown defaults to **Unknown -- Full Scan**. Select a
known controller to limit discovery to that IC, then press **Connect / Scan**.
Druta first checks a compatible remembered route using fresh identity and
settings reads; if that fails, it scans the selected scope. **Full scan**
always searches all supported controllers, bypassing the remembered route.

Open I2C regulator to see each candidate's port, address and scan-time
telemetry. Choose a candidate when several respond. For voltage controllers
such as MP2888A, press Verify before Apply. Scanning clears verification but
preserves staged curve edits. Verification is repeated after changing GPUs or
controllers, and cannot pass if restoration fails. NCT3933U current-DAC controls
instead use **Read settings** and register readback; they cannot measure rail
voltage. See [NCT3933U.md](../../i2c/NCT3933U.md).

MP2888A has two selectable control recipes for the same physical controller:

- **MP2888A (ASUS Turing)** retains the original GPU VID offset method through
  register 23h, including Stock and existing saved offset profiles. It remains
  the default. This is the recorded working method on the TITAN RTX die fitted
  to an ASUS RTX 2080 Ti Strix PCB.
- **MP2888A (ASUS Ampere)** uses manual PMBus voltage through nominal command
  21h and the E1h mode bit. This method was measured on the ASUS Strix RTX 3070 Ti.
  Its value is a nominal command in 6.25 mV steps; existing coarse and fine
  trims are retained.

The names identify control recipes, without restricting discovery by GPU or
board identity. Selecting a recipe changes no controller register. Each needs
its own Verify. Controller-reported voltage is displayed separately; it is not
a calibrated physical reading. Use an independent meter to establish physical
core voltage.

Before manual PMBus Apply or Verify, Druta takes its own minimum graphics-clock
clamp and checks that the clock has settled. It refuses an unreadable lock state or a
lock held by another application. Verify checks two PMBus commands and their
reversal at that clock. It does not validate stability at an overclocked point.

**Auto** selects GPU PWMVID control. Release, exit and controller changes restore
the captured controller state before releasing Druta's clock clamp. A failed
restoration keeps the clamp and the recovery state. Other controller fields,
protection, calibration, EEPROM, phase count and switching frequency are retained.
Manual PMBus voltage is session-only: profiles omit an active manual request.
Return to Auto before loading a profile. Existing MP2888A offset profiles still
replay through the original offset recipe, with fresh verification as needed.

While Verify is running, the selected controller and risk modes stay fixed.
Closing Druta cancels verification and waits for the original control state's
restoration attempt to finish before the process exits. Cancellation cannot
authorize Apply, and a failed restoration leaves the session marked unclean for
automatic startup loading. A forced process termination or power loss cannot
run this cleanup. Ordinary reboot does not necessarily clear I2C settings;
use the controller's Stock/Auto action or a full power cycle as appropriate.

## Registry and BIOS overrides

In Verbose, **Retry** next to the Rail limits badge reads the selected GPU again. In Focused, use **Rails → Retry rail detection**. **Detected** means the driver returned fresh limit fields for at least one rail. Hover the badge or use **Copy info** to see which rail answered and whether Druta has observed a compatible write interface. Apply checks the requested value separately. A card can report NVVDD even when MSVDD is unavailable.

On Pascal, compare the reported effective ceiling with both reliability fields
and overvoltage. The lowest of reliability plus the active boost contribution,
alternate reliability, and overvoltage can cap the rail. **Vmin** requests a
floor. The available V/F points and the current operating mode determine the
live voltage. The Rails panel shows the driver's effective ceiling separately.

In the native GUI, open **Advanced → Registry / BIOS overrides → Tuning support** in Verbose, or **Advanced → Tuning support** in Focused. **Read tuning support** shows the Max it targets, the configured power range available under XOC, and fields recognized in the running firmware image. You can run it with XOC off. Reading the report leaves the settings as they are. Each firmware family has its own result, so an unfamiliar fan layout can appear alongside a recognized thermal or power-management table.

The same report reads the driver's Speedo and IDDQ model inputs. Each available input shows its active value, hardware value, default, range, and any override. IDDQ values use raw driver units. The memory timing editor needs a stable P0 controller reading, which you can obtain separately through **Timings → BIOS memory timing → Read P0 BIOS timings**.

Use **Power relationship weights → Read relationships** to compare firmware policy definitions with the driver's INFO records, including their units and bounds. The native clock, timing and relationship editors apply their own field, readback and recovery checks before an edit. When a native firmware override restarts the GPU and reopens Druta, XOC, Rail limits and I2C rail are ticked again if they were ticked before.

In the legacy Python frontend, open **Advanced > Registry / BIOS overrides**, then **Read current fields**.
The **Advanced** tab groups everything beyond daily tuning into **Power
policies**, **Registry / BIOS overrides** (the fields described in this
section persist across GPU restarts; native Pascal clock edits last for one
driver session), **Live voltage controls** and **Live power-saving & PCIe** (this driver
session only), and read-only **Diagnostics**. Its top line repeats the newest
log entry, so a refused write there is visible without switching tabs.
The panel shows understood BIOS fields and sensed silicon-model inputs for the
selected adapter. Direct Speedo and IDDQ substitutions are writable when their
live input identity, range and effective readback are available. IDDQ values
are raw model integers; their physical units remain unresolved. They are not
current-limit settings or measured current.

Edit values, choose **Preview changes**, and review the saved transaction before
**Apply and restart GPU**. Apply closes Druta, stages the selected adapter's
registry values, restarts that GPU through Windows PnP, and reopens Druta with
fresh driver handles. It never restarts Windows or reapplies a startup tuning
profile. Changes persist across application exits until restored.
New BIOS patch transactions preserve the existing GPU-firmware selector.

**Restore previous registry settings** undoes the latest transaction. Undo keeps
the original value types and absence of values, preserves unrelated external
changes, and reports conflicts instead of replacing externally changed values.
Receipts are stored under `%LOCALAPPDATA%\Druta\registry-overrides`. If the GPU
backend cannot start, run the independent recovery command as administrator:

```powershell
.\Druta.exe --registry-recover 0000:01:00.0
```

Use your adapter's PCI slot. The saved Windows device identity must still match.
The helper can restore registry values without a live NVAPI/NVML connection;
success also requires the GPU to restart and the selected readbacks to return.

BIOS activation is checked against the exact expected running image. Understood
power/current policy metadata, core/memory offset ranges, fan duty/RPM bounds, PWM frequency and
the operating temperature limit also require matching driver readback. Some
Blackwell power/current policies derive their active maximum from the default
limit; the preview explains this relationship and rejects ineffective maximum
edits. Fan bounds use the driver's underlying duty/RPM fields; its public
30-100 percent range can remain unchanged. PWM readback verifies the loaded Hz
setting; the hardware derives an integer period, so it is not an electrical
frequency measurement. The operating-temperature
control accepts whole Celsius values and currently supports lowering the limit;
supported slowdown and shutdown thresholds must remain unchanged. Other decoded
BIOS fields are experimental: loading their bytes does not establish a physical
effect. Increasing a board-power maximum does not automatically increase every
other power/current policy or prove that the board draws the requested wattage.
Speedo and IDDQ change software model inputs while the raw hardware fuses stay
intact. IDDQ transactions also verify the other model inputs and configuration;
an ignored, rounded or otherwise mismatched value triggers undo.

Minimum, rated and maximum edits are supported for full class 1 in the shorter
v30 power table when its native-policy binding is available. Other classes in
that table remain read-only; activation and recovery on the RTX 3070 Ti remain
unqualified.

Numeric power/current fields use the displayed W or A units in both the
input and Preview. Raising a policy maximum leaves the configured request
separate: on the tested RTX 5080, a 450 -> 455 W board maximum and its Undo
preserved the 360 W request and all other power control records. This verifies
the panel workflow and loaded definition, not physical enforcement under load.
[Numeric workflow evidence](../../experiments/ui-registry-power-qualified-20261029.json).

**Memory subsystem (MS), NVDEC, NVENC, OFA and NVJPG entry disables** use
**Idle power management** fields. Apply changes for one engine at a time.
Preview describes the configured P-state eligibility and support changes; Apply
and Undo verify the selected controller, related support and captured peers.
A supported controller may have an empty configured mask, whereas an
unsupported controller has an unavailable mask. Unavailable support queries do
not prove an empty group mask.

MS supports qualified partial disables, complete enabled-entry shutdown and
understood shared-feature or mapped-capability losses. Depending on the captured
profile, a shared MS support query can remain readable and true or false, or a
dependent auxiliary group's queries can become unavailable. NVDEC requires
controller 12 supported and controller 17 independently unsupported. Partial
NVDEC and media disables preserve aggregate flags. A full NVDEC, NVENC, OFA or
NVJPG shutdown may remove support; if it removes the last valid type-4 role,
all eleven support queries must become unavailable and the selected controller's
support, mask and features must match the preview. Other dependency profiles and
physical residency or power savings remain unverified.

Evidence: [MS configuration](../../experiments/ms-configured-qualified-20261029.json),
[MS mapped capability](../../experiments/ms-mapping-loss04-qualified-20261030.json),
[additional MS cases](../../experiments/ms-mapping-neighbors-qualified-20261030.json),
[NVDEC](../../experiments/nvdec-configured-qualified-20261029.json),
[media](../../experiments/media-lpwr-configured-qualified-20261029.json),
[last-role qualification](../../experiments/media-type4-last-role-qualified-20261029.json),
and [LPWR panel callbacks](../../experiments/ui-lpwr-configured-qualified-20261029.json).
These cover the stated configurations, not all dependency profiles or physical
input. A packaged schema3 callback remains unqualified. A later OFA trial's
final observations matched its expected state, but early request differences
leave immediate settling unestablished.

**Linked base current** configures a base current carried by another power
policy. Druta resolves the BIOS relationship to its target policy and verifies
the loaded cache and firmware-reported base value after a GPU restart. Other power
definitions and requests must remain exact. The base request, weighted contribution
and target's effective limit are separate values; a lower competing vote can keep
the effective limit unchanged when this base request changes. Apply these separately from other registry
controls. Undo checks the original cache, reported value and requests; an
unverified restoration stays marked **recovery required**. These checks do not
measure physical overcurrent protection or enforcement under load.
The [weight and base-current composition trial](../../experiments/linked-current-weight-composition-5080-61742-20261105.md)
documents a changed base request with a non-unity weight. Restoring the current
edit retained the weight override; restoring that override then recovered the
original configuration.

**Driver behavior > Cache limit-conversion results** controls reuse of cached limit
calculations. Disabling it requests recalculation; it does not disable power-limit
enforcement. Its selected value, peer flags and registered limit inventory must
agree with fresh driver readback after activation and undo.

**Skip driver performance-limit updates** suppresses host-initiated updates.
The active switch and exact undo have been verified; its effect on autonomous
firmware enforcement remains unverified. Both driver-behavior controls require
a GPU restart and can be changed independently or together.

**Expose all-P-state overclocking editability** enables the driver's override for
supported non-P0 clock domains. Clearing it removes the override and requires
fresh readback to show disabled editability; if the driver default remains
enabled, the transaction rolls back. The override itself changes no offset.
Reported editability does not establish that every state-specific setter works.
Apply this control separately from BIOS clock-range edits. Underlying offsets,
ranges, peer metadata and adapter identity are checked after activation and undo.

**Enforce VF curve monotonicity** and **Enforce VF curve smoothing** control two
driver policy flags through `RMClkVfOverride`. Apply restarts the selected GPU
and verifies both flags and the other returned configuration fields. Disabling
either also changes a derived VF processing mode. These controls do not write
a curve or request a voltage. Their effect on the firmware's curve-processing
algorithm remains uncharacterized. Apply them separately from BIOS clock-range
edits; **Restore previous registry settings** restores the captured flags.

**Constant VMIN** changes an understood, unshared BIOS minimum-voltage equation
for the selected rail. Preview requires agreement with its independently
reported effective VMIN and retains existing voltage offsets. The target must
fit the rail's current reported upper limits. After restart, the effective VMIN
must match exactly and the other captured rail policies must remain unchanged.
If the driver rounds to another voltage step, Druta restores the previous
settings. The supported step is device-specific; the current upper limits do
not establish behavior at every operating point or measure physical voltage.

**OV constants and ALT addends** change understood constant voltage equations.
OV is an absolute BIOS constant, with the current rail offset retained. ALT is
an addend to that rail's complete REL equation; its displayed value is not an
absolute ceiling. Druta edits all three constant words together and checks the
entire loaded equation configuration after a GPU restart. The selected reported
limit must match exactly; rounding or an unexpected change triggers undo.
Complete rail-control requests must read back unchanged. When complete request
replay is available, Druta restores the captured rail offsets and voltage-boost
percentage after each GPU restart, including Undo and rollback. Each replay is
verified independently. If complete replay is unavailable, set boost to 0% before
applying OV, ALT or REL BIOS changes. Arbitrary legacy rail-request replay is
not yet qualified: a driver can report SET success while leaving an offset unchanged.
Druta reports the rail, affected field, requested and observed values, and any
separate boost or metadata discrepancy. An ignored request fails verification;
if the captured requests cannot be restored, recovery remains required.

**Live voltage constants** changes loaded constants without restarting the
GPU. Read the available rails and select an **OV constant**, **ALT addend** or
**VMIN constant**. Enter a value in mV and choose **Apply now**. The panel shows
the current constant, stored value and independently reported limit separately.
For example, changing an ALT addend from 20 to 15 mV can change a reported ALT
limit from 1060 to 1055 mV. **Restore initial value** returns that rail and role
to the value first read for this adapter and image in the current Druta session.
Live values last for the driver session; use BIOS fields for persistent changes.
Voltage boost, rail offsets and readable clock requests are retained. A rounded
reported value or unexpected peer change fails verification and attempts one
restoration of the original constant, with the recovery result shown. The
supported voltage step is device-specific.

VMIN also shows the maximum input allowed by that rail's currently reported
upper limits and retained signed VMIN offset. Druta checks the loaded constant
against the reported minimum before changing it. The new reported VMIN must
match exactly, while other policy values and requests remain unchanged.

**Voltage policy offsets** adds a separate signed offset to each supported
rail's REL, ALT, OV and VMIN policy. **Enable offsets and restart GPU** installs
zero offsets and reopens Druta after restarting the selected GPU. Windows stays
running. Activation requires understood BIOS/equation layouts and available
unused equation slots; unsupported roles remain listed separately. An active
registry transaction must be completed before enabling offsets.

After activation, **Read offsets** shows live values and reported limits. Select
a rail and role, enter a signed mV offset, and choose **Apply now**. These changes
take effect without restarting the GPU. **Save offset profile** captures the current
offsets; **Load and apply offset profile** explicitly replays them for the selected
adapter. A GPU driver restart reloads zero offsets; saved values are not applied
automatically. These files are separate from ordinary clock/tuning profiles.

Before **Apply now** or **Load and apply offset profile** changes any offset,
Druta saves the selected prior values for **Profiles > Undo last write**. An
unchanged request adds no undo point. If saving fails, no offset is written.
Undo uses the existing live offset definitions; it does not enable offsets,
change registry settings, restart the GPU or apply anything automatically.
A partial failure leaves its pre-write snapshot available for manual Undo.

Command-line access uses an explicit PCI slot and signed microvolts:

```text
Druta.exe --voltage-offsets --gpu 0000:01:00.0 enable
Druta.exe --voltage-offsets --gpu 0000:01:00.0 set --offset 0:REL=-5000 --offset 1:ALT=5000
Druta.exe --voltage-offsets --gpu 0000:01:00.0 capture --out offsets.json
Druta.exe --voltage-offsets --gpu 0000:01:00.0 read
Druta.exe --voltage-offsets --gpu 0000:01:00.0 replay --profile offsets.json
```

Offsets must be signed 32-bit microvolt values exactly representable by the
driver's float32 constant format. That numerical range is not a measured
operating range. Each write checks the exact equation definition and reported
policy change while preserving other direct policies and rail requests. The
effective limit remains a separately reported firmware result. Tests on one
RTX 5080 verified +5 and -5 mV independently for all eight roles and a mixed
profile replay after a driver restart. These results establish reported policy
control at the captured operating point, not physical regulator voltage or
support on every GPU. The original six-word rail-request path remains separate
and unqualified for arbitrary replay.

**Live REL equation bounds** changes the loaded REL equation without restarting
the GPU. Read the supported rails and enter a value in mV. **Apply upper**
changes only its upper bound. **Fix both bounds** sets its lower and upper
bounds to the entered value, preserving the equation's terms and links.
The panel shows loaded and stored bounds separately from reported REL, ALT and
effective limits. A fixed equation head does not fix the entire chained policy
or measured rail voltage.
**Restore BIOS bounds** restores both bounds from the currently loaded BIOS.
**Restore initial upper** restores only the upper value first read for this
adapter and image in the current Druta session. Use **Restore BIOS bounds** to
remove a changed lower bound as well.
Live edits last for the driver session; use the BIOS fields for persistent edits.
The evaluated V/F curve can briefly refresh after a write. A timed research
trial returned to its original curve without a second SET. Retained voltage and
readable clock requests are verified independently; unavailable optional
readbacks are listed. Failed dispatched changes attempt one restoration of the equation bounds
captured before the write and report whether recovery was verified. Arbitrary legacy
rail-request replay remains unqualified; independent voltage offsets use the
separate controls above.

The opt-in developer command `--ui-capture-live-rel-bounds RAIL VALUE_UV DIRECTORY`
exercises the packaged panel's Fix both bounds and Restore BIOS bounds callbacks
and records four frames. RAIL is 0 or 1, VALUE_UV is a positive integer in
microvolts, and DIRECTORY must be new with an existing parent. It cannot be
combined with another capture, startup-profile mode or recovery relaunch. It
performs real live edits, attempts restoration before exiting and records any
restoration failure. Ordinary launch does not run this trial.
Two packaged trials on the captured RTX5080 configuration verified both rails
after an independently observed original baseline. This covers programmatic
callbacks; physical input and failure/recovery walkthroughs remain pending.

For a read-only capture of an existing recovery-result relaunch, run
`Druta --ui-capture-recovery NEW_DIRECTORY --recovery-result RECEIPT`.
The receipt must be accepted for the selected GPU. `NEW_DIRECTORY` must not
exist, and its parent directory must already exist. This mode cannot be combined
with another capture mode, a startup profile, or a registry trial. It captures
two frames—the saved Undo state in the Registry panel and the existing Control
log—then restores the display and exits. It does not apply or undo registry
settings, restart the GPU, or create or inject a failure. The displayed
`Last device recovery (historical)` result may remain visible after the registry
is restored; it does not mean recovery is still pending. Undo availability
comes from the current saved receipt.

To capture a missing or unreadable receipt error from the helper, use:
`Druta --registry-overrides MISSING_RECEIPT --parent-pid PID --expected-slot
SLOT --ui-capture-recovery NEW_DIRECTORY`.
`NEW_DIRECTORY` must be new, with an existing parent. The helper waits for
`PID` to exit before reading the receipt, checks its target against `SLOT` when
the receipt loads, and relaunches the GUI on that slot with the helper result.
A missing or unreadable receipt is reported as the actual helper error; the
helper returns 1 without executing a registry transaction. This does not inject
a native/device failure. The capture flag itself does not apply settings or
restart the GPU, but a valid receipt still runs through the ordinary helper
action (default `apply`; use `--action restore` for restore) and can change
registry state and restart the GPU.

To exercise the real Undo callback, run the separate opt-in trial:
`Druta --ui-capture-recovery-undo NEW_DIRECTORY --recovery-result RESULT`.
`NEW_DIRECTORY` must be new, with an existing parent. `RESULT` must be accepted
for the selected GPU, and its Details path must match the active same-adapter
recovery-required receipt with Undo available. The trial captures the pending
panel and log, calls the Registry panel's ordinary **Restore previous registry
settings** action, and follows the existing helper/relaunch path. After the
helper and readback verification succeed, it captures the restored panel and
log. This changes the registry and restarts the selected GPU; it does not
reboot Windows. It cannot be combined with a startup profile or another
capture/trial mode. This exercises the callback programmatically; it does not
qualify physical input or broader failure/recovery handling.

Changing ALT can change the shared boost contribution and the computed REL and
effective limits on both rails. OV can change the selected rail's effective
limit. These computed outputs are recorded without assuming a firmware formula.
This checks loaded settings and reported limits, not measured regulator voltage
or enforcement under load. Apply these separately from other registry controls.

**REL upper clamps** change the maximum of an understood multivariate voltage
equation. Druta checks the complete loaded definition and changes only its upper
clamp; the lower bound, coefficients and linked equations stay unchanged.
The reported REL can remain below the clamp or be rounded to a voltage step.
Linked ALT limits and effective limits can change. With 0% requested boost,
unrelated rail limits and the boost contribution must stay unchanged. A missing
readback for an affected rail prevents applying; an unrelated missing rail does
not. Apply REL separately from other BIOS or registry controls. Undo restores
the captured definition and reported state. These checks establish loaded
configuration, without measuring physical voltage or enforcement under load.

**Fixed REL equation bounds** set the selected equation's lower and upper bounds
to the same value. Check **Set** to include this control in the preview; editing
its number alone does not select it. The initial number is the stored upper
bound, and the preview shows both original bounds. Polynomial terms, linked
equations and rail offsets are retained, so the reported REL can differ from
this equation value. Druta verifies both loaded bounds exactly and records the
reported result separately. Apply and Undo use the same request preservation
and GPU restart checks as the REL upper clamp.

**Startup REL adjustment** selects an explicit driver startup setting for the
currently affected rails. **Force -50 mV startup adjustment** requests that REL
offset; **Suppress startup adjustment** requests zero. **Leave unchanged** keeps
the current registry selection. An inherited setting is not labeled enabled or
disabled from its current offset alone.

Apply this separately from other controls. After GPU restart, Druta checks the
startup effect before replaying captured rail requests and boost. Undo restores
the exact previous registry value or absence and verifies the original requests.
Current drivers can ignore runtime offset writes; if a captured custom offset
cannot be restored, the transaction stays marked **recovery required**. A saved
registry value alone is not reported as complete restoration.

**Fan curves and zero-RPM thresholds** use the driver's current per-policy
configuration for readback. Temperatures use steps of 1/32 C; duty coordinates
use whole percent and RPM coordinates use whole RPM. The preview identifies a
stored coordinate that is inactive in the current RPM or duty mode.
Druta binds each policy to its reported cooler routes and preserves other
curve points, stop flags, duty/RPM values, cooler bounds and PWM settings.
Zero-RPM thresholds require an already supported and enabled stop policy.
A final curve point derived from a thermal-table limit cannot be changed
through its unused stored temperature. Temperatures and curve coordinates can
be changed together; apply them separately from zero-RPM enablement and
cooler-setting changes. These checks
verify loaded configuration; they do not measure physical fan response or
identify which of several routed policies currently controls fan speed.

**Global zero-RPM enablement** changes the support and enable flags in every
affected fan policy. Preview requires an understood binding for every edited
policy. Apply verifies the full loaded policy, routing and cooler configuration;
unsupported activation or any unexpected change triggers undo. Apply this
separately from fan-curve, threshold and cooler edits. This verifies the loaded
configuration; physical fan-stop behavior remains dependent on the active policy.

**Clock offset ranges** on understood v50 BIOS tables also use the driver's
typed domain table. This covers auxiliary domains such as XBAR, SYS and video
when their current bindings are available. Apply preserves other domain metadata
and current user-clock requests, and requires exact bound readback after restart.
Changing a range does not itself request a new clock offset.

**Factory clock offsets** change the loaded core or memory factory delta on
understood v10 factory/v50 clock tables. Apply checks the exact factory delta
after the GPU restart, including the core offset copied to an eligible XBAR
domain. Existing per-domain offsets, VF tuning requests and other clock metadata
are preserved. Zero disables the selected factory record. Apply factory offsets
separately from other registry or BIOS controls. Evaluated VF and P-state
frequencies can change; readback verifies the loaded configuration, without
establishing clock behavior under load.

**Rated base/boost clocks** change the stored absolute core frequency on
understood v10 factory/v50 clock tables. Apply one rated clock per transaction,
in whole MHz. A stored value of zero means that record is inactive; enter a
positive value to enable it and use **Restore** to undo the saved change.
After the GPU restart, Druta checks the public rated-clock query and both loaded
copies of every affected record. It derives linked-record changes from the
original frequencies reported by the current adapter, while preserving existing
clock offsets and VF tuning requests. These values describe rated metadata;
they do not force an operating frequency or prove a performance increase.

**GR power-gating entry disables** use **Idle power management** fields in a
separate transaction. Preview shows configured P-state eligibility and the
predicted dependency changes. Apply checks the selected memberships, routing,
support, available controller masks and features, and captured peers; Restore
checks the original configuration. Ordinary disables require enabled entries
consumed by the loaded P-state map.

Supported contracts cover ordinary disables, loss of qualified shared auxiliary
capabilities, and disabling all enabled entries, including entries unused by the
loaded map. Depending on the captured configuration, shutdown can make main GR
controller 0, auxiliary support queries or a shared group unavailable; GRRG
controller 2 or MSCG controller 4 support can also be lost. Other peer changes
fail verification and trigger restoration. Preview distinguishes a valid empty
mask from an unavailable group. A surviving role can retain support with a
contracted mask. Some auxiliary roles have support, P-state mask and feature
readback; another has no established separate per-P-state mask and is checked
through support-query availability. The type-4 path checks unavailable replies
without claiming an independently read empty support mask. Conditional dependency losses and broader
hardware qualification remain open; configured eligibility does not measure
physical residency or power savings. See [no-peer configuration](../../experiments/grpg-bit4-no-peer-qualified-20261029.json)
and [type-4 availability](../../experiments/grpg-bit1-availability-qualified-20261029.json).

**DIFR entry disables** use the existing **Idle power management** registry
fields. Disable a currently enabled DIFR entry in its own transaction, preview,
then apply with a GPU restart. The supported path checks the loaded P-state to
LPWR routing and the resulting configured DFPR/MS DIFR support and state masks.
**Restore previous registry settings** restores the captured original entry and
verifies its original configuration. Enabling an originally disabled entry
remains unavailable because its captured bytes do not establish support.
For a captured enabled entry, DFPR, MS DIFR SW-ASR, and CG subfeatures can also
be disabled. Preview reports the expected support, routed-state, and feature
result for each controller. Child-flag changes use a separate transaction from
a whole-row disable. Originally disabled rows or subfeatures remain read-only
because their captured bytes do not establish support. These configured
readbacks do not measure physical residency. Disabling DFPR may also remove
supported SW-ASR and CG; disabling SW-ASR also removes CG. Preview lists the
complete outcomes it can validate, and Apply verifies one complete outcome
after the GPU restart.

**DIFR configured state > Read DIFR configuration** shows the loaded mapping
and controller support. A supported controller with a zero mask has no configured
P-states; an unsupported controller has an unavailable mask. These are distinct
results. The read does not measure the executing P-state, feature residency or
physical power savings. Table layouts and routing that cannot be qualified are
reported before a DIFR write; unrelated controls retain their own capabilities.

**Live DIFR disable request** holds one counted request for this Druta instance.
Use **Read** to see request support and the separate driver-enabled readback;
that readback does not report feature residency. **Hold disable request** adds
this instance's request, and **Release this request** removes a request held by
this instance. This control does not enable originally disabled entries and
does not require a GPU restart. Release the request before switching GPUs or
closing Druta; it is not released automatically.

**Live engine-level power gating (ELPG)**, **Live engine clock gating (ELCG)**, **Live block
clock gating (BLCG)** and **Live second-level clock gating (SLCG)** provide
separate **Refresh**, **Hold disabled** and
**Release** controls. Hold adds this application's request to disable the named
mechanism; Release drops that request. Each requires independent evidence
before reporting a verified hold. BLCG checks a supported register layout
through NVIDIA's read-only register operations; an inaccessible or unknown layout
does not enable Hold. The readbacks are partial configuration witnesses, not
measurements of physical gating, residency or power savings.
The ELPG request applies to a group chosen by the driver, which can include
graphics and media controllers. That panel does not select individual controllers. While
held, each supported controller reports whether a new request transition was
observed; an overall verified hold does not prove every controller changed.

Turing, Ampere and Ada BLCG use separate five-register layouts. Hold requires readable values
containing only understood bits and at least one nonzero value, then checks that
all five words become zero. Release checks their return to the captured starting
values. A native policy mismatch is reported as a verification failure. The
Turing, Ampere and Ada paths have offline coverage; hardware qualification remains pending.

SLCG shows unavailable registers separately. Ampere, Ada and Blackwell Hold
needs at least one readable register and a compatible zero baseline; it verifies
the expected disable values and their return to zero on Release. Turing uses a
single source-bound register with a required 1 -> 0 -> 1 transition. Its named
request also changes 15 other source-table registers whose prior values and
transitions remain unverified; the panel identifies this limitation. These are
partial witnesses, not checks of every GPU subunit. Turing, Ampere and Ada have
offline coverage; their hardware qualification remains pending.

SLCG also provides **Hold enabled**. It checks the source-defined enabled values
and verifies rejection of a conflicting request on a separate temporary profiler
object. Enabled values may already match before the request; the UI reports this
arbitration check separately from actual register changes. Release before
switching between enabled and disabled holds. Other driver mechanisms can still
interfere, and this does not prove physical gating or residency.

ELCG also provides **Hold enabled** when every supported engine reports no
active disable reason. It holds an ENABLE request against conflicting profiler
requests; it does not force an engine past other driver restrictions. The panel
reports the arbitration check separately from changes to engine eligibility.
If other disable reasons are active, Hold enabled remains unavailable. Release
before changing modes. BLCG and ELPG currently offer Hold disabled and Release;
their ENABLE callbacks are not qualified as independent controls.

These four requests last only for the current session. Druta releases its own
requests on normal exit or GPU switch and never reapplies them after a driver
restart. They can be held independently; releasing one does not release the
others. No registry change or GPU restart is needed to use them.

**Individual engine power gating** provides separate **Refresh**, **Hold disabled**
and **Release** controls for Graphics (GR), Memory subsystem (MS), MS DIFR
SW-ASR, MS DIFR CG, NVDEC, NVENC, OFA and NVJPG. Each checks its own
availability, so an unsupported engine does not disable the others. Hold
adds one counted inhibit for the selected controller and checks its reason bit;
Release removes this instance's one request. Another client's request can keep
the inhibit active after release. Release a grouped ELPG hold before acquiring
an individual hold if it already sets that controller's reason bit.

The Graphics control changes the graphics controller's individual request,
whereas grouped ELPG asks the driver to inhibit a group that can include media.
Driver callbacks can reevaluate dependencies; an individual request does not
guarantee effects are physically confined to that one engine.

MS is available on the source-qualified Ampere, Ada and Blackwell layouts.
Turing MS remains unavailable because it has an additional unqualified path;
this does not disable other supported controls. The SW-ASR and CG requests
target separate DIFR subcontrollers and can coexist with the existing live DIFR
switch. They report driver requests, not measured memory power or residency.

These controls do not need a registry change or GPU restart. Druta releases its
own requests on normal exit or GPU switch and does not save or reapply them
after a driver restart. Readback confirms the driver's request state, not
physical gating, residency or power savings.

To validate an individual control on another adapter from a source checkout,
use `experiments/individual_power_gating_validation.py`. Read-only inventory is
the default; substitute the intended adapter's PCI slot in these commands:

```powershell
python experiments/individual_power_gating_validation.py --gpu <PCI-slot> --out individual-read.json
python experiments/individual_power_gating_validation.py --gpu <PCI-slot> --controller 4 --trial --out ms-trial.json
```

The trial selects one controller: 0 Graphics, 4 MS, 10 SW-ASR, 11 DIFR CG,
12 NVDEC, 13 NVENC, 14 OFA or 15 NVJPG. Each output must be a new file. The
JSON separates the selected request result from peer coverage; unreadable peers
remain unverified. No workload, registry change or restart is performed.

**Idle threshold** provides **Refresh** and **Apply** for Graphics (GR),
Memory subsystem (MS), MS DIFR SW-ASR, MS DIFR CG, NVDEC, NVENC, OFA and
NVJPG. Choose a controller and refresh its current state before entering a
positive integer in microseconds.
Changing the selection clears the entered value and readback, so refresh the new
selection before applying. Druta displays the driver's applied value, which may
be quantized.

Each controller is checked independently. Apply requires a source-qualified
Blackwell layout, selected controller support, both raw threshold words and a
unique conversion scale. A failed or ambiguous read prevents Apply for that
selection without disabling other controllers.

The value is a driver request: actual gating latency, residency and power are
not measured. Druta checks the other threshold word after Apply and reports a
verification failure if it changed. The request is session-only and is not
saved or reapplied after a driver restart. The microsecond label follows the
driver's threshold names and source dataflow; it is not a physical timing
measurement.

For some GR, MS and media requests, the driver may also set a separate
reason bit associated with adaptive power and send a firmware request. Returning the
threshold number to its earlier value does not establish that the separate bit
was cleared. The source-defined construction for the two MS DIFR controllers
skips this auxiliary callback.

**Live adaptive power policy** provides **Refresh**, **Allow** and **Disable**
for Graphics (GR), Memory subsystem (MS), NVDEC, NVENC, NVJPG and OFA, where
the selected role reports support. Refresh each selection before requesting a
change. Unavailable roles do not disable the supported controls.

Disable requests a shared adaptive-policy disable bit; Allow clears that bit.
Other driver reasons can keep the aggregate policy disabled. Druta distinguishes
an observed aggregate transition from an accepted request whose effect cannot
be independently verified. This is shared driver policy, not an owned hold or
a measurement of physical gating, residency or power savings.

The driver may also change idle thresholds. In the local trial, Disable changed
the selected first threshold from 100 to 70,000 microseconds; Allow did not
immediately return every threshold to its previous number. Refresh **Idle
threshold** for current values. Allow does not clear the separate reason that
manual idle-threshold requests may set. These controls use no registry changes
and are not saved or reapplied after a driver restart.

When a change in either of these two panels can affect the other panel's
selected controller, Druta marks that readback stale and requires **Refresh**
before another change there. Any typed idle-threshold value is preserved.
This does not issue another tuning request or restore an earlier setting.

**Manual PCIe speed request** provides **Refresh**, **Request speed** and
**Request previous speed**. Refresh to read the programmed target, both endpoints'
negotiated generation and width, and their maximum generations. Available choices
come from the current adapter and link capabilities on the understood Blackwell
register layout.

A request asks the driver to retrain the link; it is not a permanent speed lock.
Druta reports a verified change only when the target and both endpoint speeds
match, width is preserved, and unrelated target-register bits remain unchanged.
An accepted command without that readback remains unverified. The driver may
later change speed through its own power management.

Request previous speed explicitly requests the target captured before the last
verified change in this panel. It does not restore every internal driver state.
Each changed panel request saves a PCIe-only Undo point first; a no-op saves
nothing. A failed Undo capture prevents the request.

Use **Save PCIe speed profile**, or **Profiles > Save profile > Contents: PCIe
speed**, to save the currently applied target. A staged selection is not saved.
The profile contains the target generation and adapter identity, without a raw
register image, link-width setting or captured negotiated speed. Manual loading
checks current capabilities and saves Undo before requesting the saved target.
Combined profiles may include one PCIe speed component alongside other controls.
An accepted request whose target/link readback does not match is reported as
unverified, not as a successfully loaded profile.

These requests use no registry entry and require no restart. Saved PCIe profiles
must be loaded manually and never replay at startup or after a driver restart.
The local [Gen 1 / Gen 2 trial](../../experiments/pcie-speed-5080-61742-20261105.md)
verified both the change and return to the original observed state. The
[profile callback trial](../../experiments/pcie-speed-profiles-20261105.json) verified
named save/load, selected Undo and a single-component combined profile with an
isolated profile directory. Neither trial measured power savings or throughput.
ASPM L1 and LTR are separate controls.

**Runtime VF policy control** reads the active monotonicity and smoothing checks.
After **Read VF policies**, use **Apply policies now** to change either check
without restarting the GPU. **Restore initial policies** restores the values
from the first successful read for this adapter in the current application
session. A failed change attempts to restore the immediately preceding values
and reports whether that restoration was verified.

Some startup modes reject disabling these checks. In that case, apply the
corresponding registry setting with a GPU restart first. A live change retains
the startup processing mode and leaves the stored registry settings unchanged;
restarting the driver reloads the registry policies. Restore the initial live
values before using registry Undo. The controls verify
the driver's active policy flags. They do not write a VF curve or request a
voltage, and physical firmware enforcement remains unmeasured.

**Runtime voltage-request control** reads the driver's current admission switch.
After reading it, **Apply gate now** allows or suppresses driver voltage requests
immediately. **Restore initial gate** returns to the state captured by the first
successful read for this adapter in the application session. Each change checks
fresh readback; a failed change attempts to restore the state immediately
preceding it. This switch does
not request a voltage or raise a voltage ceiling. It uses no registry entry and
does not restart the GPU. A failed read disables its Apply action until a fresh
read succeeds.

**Voltage switch-delay requests** reads the supported PWM devices and their
current delay requests in microseconds. Select the device by its displayed
domain and operation, enter a positive whole number, then use **Apply delay
now**. DEFAULT and IPC_VMIN are separate device roles. **Restore initial delay**
returns the selected device to the value from its first successful read in this
application session. Other devices' requests are preserved; a failed write
attempts an exact restoration and reports its verified result.

These live changes use no registry entry or GPU restart and are reloaded when
the driver restarts. The field is a positive 32-bit request; its representable
range is not a measured timing range. Readback verifies configuration, while
physical switching latency and firmware scheduling remain unmeasured. The
separate power-up/down delay words are not controlled here. A missing or
unrecognized peer device does not remove an independently supported control.

Intermediate voltage-policy delay is a separate interface. The tested RTX
5080 / 617.42 inventory contained only type 5, without the type 2/4 delay
handlers; no policy-delay control was added. See the scoped
[source and inventory result](../../experiments/policy-intermediate-delay-5080-61742-20261105.md).

**Power/current arbitration > Read arbitration** separates the requested limit,
host votes, firmware votes and effective limit for each understood policy. A
lower firmware vote can keep the effective limit below the host request. Client
numbers remain numeric until their roles are established. These reads do not
change settings; a failed refresh labels any retained result as historical.
The fields are read sequentially, and firmware votes can lag a recent change.
Refresh again before concluding that a request has propagated to dependent limits.
The [relationship arithmetic investigation](../../experiments/power-relationship-formula-5080-20261105.md)
explains the endpoint interpolation and rounding found in saved 5080 captures.
Its exact numerical fit does not establish the PMU producer or a live weight
setter; Druta continues to show returned limits rather than calculated substitutes.

**Read relationships** in the same panel shows configured relationship targets,
reported weights, and each understood target's minimum, nominal and maximum.
It also shows understood type-0 source ranges, type-32 linked references and
type-33 inclusive relationship ranges.
Type-32 fields select one relationship record; type-33 fields select a range.
Each relationship is joined to its target policy; relationship and policy
indices are not interchangeable. Other source-policy types
remain explicitly uninterpreted. These records explain configured dependencies,
not which firmware client produced a vote. This view does not predict or apply
limits. See the [INFO source and live-read evidence](../../experiments/power-relationship-info-20261105.md).
The [type-33 host traces](../../experiments/power-type33-relationship-ranges-20261105.md)
establish those range fields independently in the examined 617 and 621 host
drivers. Reversed ranges display as empty; missing relationships, unsupported
types and absent targets display as unavailable rather than inferred links.

**BIOS fields > Power / current > Relationship weight** edits qualified weights
through the existing registry override preview. Enter a multiplier, where 1 is
unity, in exact steps of 1/4096 (0.000244140625). Apply refreshes the GPU driver;
this BIOS-override exception persists until changed or restored. It does not
change ordinary tuning controls' session-only behavior. The selected weight,
target identity and all other INFO bytes must match after refresh. A shared
relationship can affect multiple contributions to a limit, so its weight is
not a direct multiplier of the final effective limit. See the
[changed-weight trial](../../experiments/power-weight-override-5080-61742-20261105.md)
for the tested request and its driver-reported effect; no physical enforcement
or universal accepted range is implied.

**Driver policy diagnostics > Read driver policies** shows registered performance
limit slots, feedback-controller flags and registry-selected feedback policies.
Registered slots are an inventory; their presence does not show that they are
currently limiting the GPU. Unknown flags stay labeled as raw values. Each group
is read independently, and retained values after a failed refresh are labeled
historical.

## Power slider extensions

After **Power limit** Apply, the slider and adjacent input show the configured
request read back from the card. If a 400 W request reads back as 350 W, both
return to 350 W and the result reports the mismatch. If readback is unavailable,
the current setting is explicitly unverified. Druta shows this adapter's last
verified value when available and labels it as last known; a later valid poll
updates the value and clears that unavailable-readback warning.

The control view separately shows the configured request, NVML-reported
enforced limit and native effective limit. For example, configured and NVML
enforced values can both show 400 W while native status reports a lower limit.
Druta reports that difference. An unavailable native read stays explicitly
unavailable and does not disable the ordinary slider. Agreement with NVML does
not verify native status or actual power draw.

On GPUs exposing the live client-power interface, **XOC** extends the same
slider to positive requests up to 1999 W (or the current BIOS maximum if
higher). This is a software request range. It does not change BIOS limits,
and firmware can still enforce a lower limit. Ordinary requests keep the
existing driver path. Extended requests take effect without restarting the
GPU or Windows. The configured request and measured draw remain separate;
**Advanced > Diagnostics > Power/current arbitration** shows host and
firmware votes and effective limits.

With XOC enabled, a slider that stays within the ordinary range shows the
available interval and the driver's diagnostic when one is available.
On driver 512.15, the RTX 3070 Ti and TITAN Xp each accepted a 1,999 W
configured request at idle. Undo restored their starting requests of 310 W
and 300 W respectively. [Hardware test results](../../experiments/titan-xp-max-it-51215.md#1999-w-xoc-slider-and-apply-on-driver-51215)

On adapters using v30 firmware power-policy definitions, changing the board
request can also recalculate other power and current requests, including when
the driver uses larger modern packets. Druta checks the resulting control
records and re-applies values pinned in this session. Arbitration-vote
details and original-BIOS-range coloring may be unavailable independently of
the live request control. The reported limit is not a measurement of actual
power draw.

A pinned policy value preserves its configured request, not a guaranteed
effective limit. In the local [source-pin crossover trial](../../experiments/power-explicit-source-20261105.md),
policy 2 stayed requested at 350 W while the board request moved from 365 W
to 345 W. Its firmware arbitration output nevertheless fell from 350 W to
345 W, and policy 9's derived vote fell with it. An explicit request therefore
did not detach that policy from the other limits in this tested configuration.

Pascal adapters can expose this interface too. A Gigabyte GTX 1060 6GB on
driver 576.80 reported a 90/180/200 W ordinary range and accepted idle 201 W
and 250 W configured requests above that maximum with XOC, each read back
exactly and restored to its captured 180 W setting. Its Core current slider
reads 1/86.8/95 A on the same driver, and its native effective power limit
reports 185.625 W against a configured 180 W. Nothing here measures actual
power draw, and a card can still enforce a lower limit.

An extended request can make the driver derive current requests above their
own reported maximum. After each board request on a v30 table, Druta writes
each unnamed current policy that is above its reported maximum back to that
maximum. The generation's named currents (**Core current**, and on Blackwell
also its other rail) keep the value the driver derives from the board request.
The hint of the **Core current limit** row on the Control tab, and the Advanced
page's policy table, then read "Derived by the driver from the board request;
above its reported maximum". A new request for a named current is still limited
to its reported maximum. Whether a card honours a derived limit under a load
that reaches it has not been measured. Turing and Ampere are excluded from
this repair as whole generations, so every current there keeps the driver's
value. Power policies stay as derived. On one TITAN Xp with driver 581.42,
under a compute load of about 160 to 178 W at P2, two unnamed current policies
left derived collapsed the reported power limit and throttled the card; Core
current left derived did not. Why only some values collapse is not known, and
other cards were not tested for it. See the
[measurements](../../experiments/titan-xp-extended-power-20261201.md).

Applying the extended request a card already holds still returns an unnamed
current above its maximum, with XOC on or off, without sending the board
request again; this repairs a card left in that state by an earlier build. When
Core current is the only current above its maximum, nothing is sent and the
result reports that the board request already matches. Core current Apply and
Stock accept values up to the maximum. Undo of that change leaves the current
as it is and reports that the earlier value was derived by the driver. To get
the driver's value back, remove the Core current pin with Undo or Stock, then
apply a board request other than the one the card holds, with XOC on for an
extended one.

When the driver refuses a current-policy write and no restoring write is
accepted after it, Druta re-sends one other in-range current policy unchanged
and verifies the table. It never sends back a value above that policy's
reported maximum. On one TITAN Xp, a refused write held the core at 1,404 MHz.
With driver 566.36 that lasted until the driver accepted a policy write or a
new board request; with 581.42 a new board request ended it, and nothing else
was tried. Other cards were not tested. See the
[measurements](../../experiments/titan-xp-refused-set-20261203/README.md).

**Full tune** does not save a derived Core current, and the save message says
so. Loading the profile sends its board request when that differs from the one
the card holds, and the driver derives the current from it. A saved Core
current at or below the maximum is applied as before, including a maximum saved
by 1.10.2c. When a profile pins Core current while it is derived, Undo removes
that pin; the value stays until a board request derives it again. Full tune, **Python coupled power action** profiles and saved Undo
snapshots load while Core current is above its maximum; on Turing and Ampere
earlier builds refused them. A coupled power/current requests profile that
includes Core current can be neither saved nor loaded in that state.

Turing adapters can expose several understood packet layouts. On one Gigabyte
RTX 2080 SUPER AORUS Xtreme, driver 581.42 used 124-byte native controls,
431.60 used the smaller `26xx` interface, and 621.01 used larger modern packets
carrying v30 firmware definitions. All three accepted idle 351 W and 400 W
configured requests above the reported 350 W ordinary maximum and restored
their captured client/native power controls. Configured requests and native
effective limits can differ: on 431.60, 349/351/400 W requests first reported native effective
limits of 349/350/350 W, then settled within about 0.3 seconds at
359.906/360.938/360.938 W, with core current remaining at 324 A. The plateau is
consistent with a 350 W clamp plus a driver status uplift; it does not resolve
physical enforcement. On 621.01, the same requests produced native effective
limits of 359.906/361.969/412.5 W and core current of
359.640/360.360/378 A. These are software status values, not physical watts.

The 431.60 and 621.01 production checks also verified repeated board requests
with a separate 350 A current pin. On 621.01, core current stayed readable after
driver-derived values exceeded its advertised maximum; new independent current
requests still use the adapter's own bounds. See the
[driver comparison](../../experiments/turing-driver-live-comparison-20261028.md) for
scope and measurements. The 431.60 qualification establishes configured-request
acceptance and recovery; its settled status plateau leaves downstream override
unqualified. The 621.01 status reports software headroom above the ordinary
maximum. The control view independently shows the NVML enforced limit alongside
the configured request; neither value measures actual power draw.
The separate [owner FurMark A/B report](../../experiments/turing-owner-furmark-ab-20261028.md)
supports operative limit changes on the shunt-modified board during the prior
581.42 session; physical enforcement on 431.60 and 621.01 remains unmeasured.

The 1.9.05 checks on the same modified board with 472.12 also accepted and
restored 349/351/400 W requests. NVML's enforced limit echoed those requests,
while native effective status first returned 349/350/350 W and settled at
359.906/360.938/360.938 W. Core-current requests were 359.640/360.360/378 A;
effective current was 359.640/360/360 A. Druta retains such driver-derived
current observations only with a matching extended v30 board request and full
native definitions/control snapshots. New independent current requests remain
bounded by the adapter's 360 A maximum. A separately pinned 350 A limit survived
a repeated 351 W board request, and the captured 250 W power baseline was
restored. These status values do not establish physical enforcement. See the
[472.12 comparison](../../experiments/turing-47212-compatibility-20261028.md).

Very high requests can produce a lower native effective limit. On one RTX
3070 Ti, a 1,024 W request reported a 7.424 W native board limit, while a
1,999 W request reported 1,012.893 W; NVML retained the complete requests and
the linked current limits kept increasing. These observations fit a wrap in
the native status path. Raising the request therefore does not guarantee a
higher effective limit. See the measured policy table in
`experiments/ampere-live-client-power-20261027.md` for scope and details.

Turning XOC off retains an already configured extended request and allows
movement back toward the normal range. Profiles that capture such a request
carry XOC for replay. Stock beside Power limit restores its rated request.
Stock beside another power policy restores that policy's default while
retaining an extended board request; its result states that host-derived
limits were not recomputed.

The existing **Power limit (W)** slider keeps the original BIOS range in its
usual color. When a BIOS override extends the range, the added portion is tinted
amber. The number in the adjacent input box also turns amber whenever it is
outside the original range; values exactly on the original endpoints keep the
normal color. Typing, dragging, profile updates and Stock use the same rule.

Druta reads the original limits from its saved original BIOS when an override is
active. If the original image cannot be established, the slider tooltip explains
that extension coloring is unavailable. A higher requested value can still be
limited by another power or current policy.

### Power-policy feedback adjustment

Under **Advanced > Power policies**, **Power-policy feedback adjustment** exposes the
active lower and upper adjustment bounds for understood integral-control
policies. Press **Read**, select a policy, enter **Lower adjustment (%)** or
**Upper adjustment (%)**, and press its **Apply now** button. Each **Use reported
default** button reapplies the corresponding reported default. Active values
and defaults are displayed separately; sample counts are read-only.

100% means a 1x bound relative to the policy's current limit. These are
feedback-controller bounds, not guaranteed constant multipliers or changes
to the main board power request. The lower bound cannot exceed the active
upper bound, and the upper must be positive. Percentages are rounded to the
nearest representable step of 100/4096 percentage points, and the exact active
value is shown after readback. A successful request does not prove physical
power consumption or remove other firmware limits.

The panel preserves the mode, sample counts, other limits and opaque fields.
Changes require explicit application in the current session. Each bound action
saves a selected-field Undo point before writing; a no-op saves nothing.
Choose **Profiles > Save profile > Contents: Power-policy feedback bounds**
to save the currently applied bounds of all available integral policies.
Staged input, sample counts, modes and ordinary board/policy requests are not
included. Loading is manual, saves Undo first, and checks the current adapter
and policy identities. These profiles never replay at startup or after a reset.
Combined profiles may include separate lower and upper snapshots; the loader
validates their final pair and orders writes without inverting the bounds.
If a later write fails, the results identify earlier verified changes. A failed read marks retained values stale and disables
Apply until another read succeeds. Other power controls remain available if
this additional interface is unavailable.

The local [upper-bound qualification](../../experiments/power-policy-integral-upper-5080-61742-20261105.md)
records a changed reported effective limit and exact restoration on one RTX
5080. The [lower-bound trial](../../experiments/power-integral-lower-5080-61742-20261105.md)
verified a retained configuration change and exact restoration, with no change
to the effective limit at idle; its effect under load remains unmeasured.
Sample-count and mode writes are not exposed. The
[past-count failure investigation](../../experiments/power-integral-count-failure-20261105.md)
records a timeout, invalid-client errors and a driver TDR recovery sequence.
Future-count writes were not attempted; accepted count ranges and the active
receiver's update requirements remain unproved.

The [manual profile qualification](../../experiments/power-integral-profiles-20261105.json)
records saved-pair loading, pair Undo and upper-only Undo preserving a changed
lower bound, with exact final request-state restoration.

## Clock-offset compatibility

Druta uses the available clock-offset interfaces, without selecting support by
driver version. Starting in 1.9.05, an NVML offset setter that returns Not
Supported (3) can fall back to NVAPI Pstates20, just as a missing NVML export
already does. The fallback checks the current P0 clock entry, editable range,
units and exact offset readback. Other NVML errors remain failures. Offset
writes preserve a readable graphics V/F shape through the existing restoration
path and report a failed curve restoration.

On the modified TU104 with 472.12, core -15 MHz, memory -1 true MHz and combined
offset checks restored the captured offsets, graphics curve, 1062.5 mV P0 hold
and observed 7750 MHz memory baseline. A core write also preserved an applied
nonzero memory offset. Earlier 431.60 checks restored the captured offsets,
graphics curve and hold, but memory changed from 8000 to 7750 MHz. That change
is unresolved; restoring those fields does not prove complete physical clock
state restoration. The
[472.12 comparison](../../experiments/turing-47212-compatibility-20261028.md) records
the tested scope and links both clock reports.

After a live display-driver replacement, a blank white application window can
need minimizing/restoring and resizing. This recovered the packaged UI in the
472.12 comparison despite an already complete rendered framebuffer; a PnP
restart alone did not clear it. The presentation cause remains unresolved.
