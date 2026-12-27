# Profiles and undo points

Named profiles snapshot both offsets, the power limit, the voltage boost, the
fan **policy** (not just its duty — auto-at-0% and manual-at-0% read identically,
and handing a captured duty back as a manual duty would be a thermal change) and
every V/F delta, as readable JSON in `profiles/`. New profiles also capture
the **NVVDD/MSVDD limit fields as exact signed microvolt deltas**, estimated
absolute values for display, the NVVDD voltage offset, experimental MSVDD
requests, per-domain clock requests (including **Additional Memory Clock
Offset**), the identified I2C regulator's controls and XOC mode. Since 1.7.0
they also save every writable power policy, the values you set by hand and
your channel notes; on load each saved policy is matched against the live
table by channel, record type and range, and a profile from before 1.7.0
leaves this session's values set by hand alone. The profile
list names these values, and loading reports each control's result. Each rail
requires its own understood runtime interface. MSVDD requests retain their
experimental XOC requirement; stored readback is not proof of physical VOUT.
**Initial** restores first-read rail controls, which may contain prior tuning,
rather than claiming another board's factory defaults.

I2C tuning profiles save the controller state (such as an MP2888A offset,
NCP4206 absolute target/Auto, or all five uP9512R offsets and their enable bit),
its port/address, and a fingerprint of the bound register
recipe, including its limits. They do not save or replay
arbitrary VRM registers or replace that recipe's whitelist/envelope. Loading
restores the saved XOC mode and enables the required rail controls. Values that
need XOC (including above-normal carryover left after unticking XOC and a nonzero
Additional Memory Clock Offset) mark the saved profile as XOC so it can restore
those requests after reboot. An I2C load
automatically runs the existing verification under load if this session has not
verified the regulator yet, then executes its dry run and checked write. A
saved uP9512R state that already matches the controller writes nothing and
needs no Verify. A uP9512R whose SMBus lock is closed is read-only to Druta,
so profiles and undo points do not capture it.

MP2888A offers **ASUS Turing** (the original VID offset recipe) and **ASUS
Ampere** (manual nominal PMBus voltage). These are selectable control methods,
not board-identity restrictions. Manual PMBus Verify and Apply use an owned,
observed minimum graphics-clock clamp. Manual requests are session-only and
are omitted from profiles; return to Auto before loading a profile. Existing
offset profiles retain their original recipe and verification path. See the
[manual](MANUAL.md#i2c-controller-selection) and [1.8.1 notes](https://github.com/Thermetery-Technology-Co-Limited/Druta/releases/tag/1.8.1).

Private-control profiles must match the GPU, VBIOS and driver. If these change,
save a fresh profile after validating the settings on that configuration.
Older JSON profiles still load their original fields; their menu rows explicitly
say that I2C/per-rail settings were not saved. Missing fields never reset a rail
to an invented zero. A failed voltage restore stops before applying clocks that
may depend on it; the log reports any partial application and the undo point
contains the preceding rail settings too.

The delta table is written **last** and wins, because the core offset and the
delta table are the same driver rows. A profile from a different card or VBIOS
asks for a second, deliberate confirmation.

## Load at Windows sign-in

In **Profiles > Load profile**, choose **Load at startup** beside a named
profile. Run Druta as administrator when configuring this option. It stores a
fixed copy of that tune for this Windows user and registers an interactive,
elevated Task Scheduler task with a 30-second sign-in delay. No password is
stored. Selecting the action again replaces the startup copy; overwriting the
ordinary named profile does not silently update it. Only one startup profile
is selected per user, bound to the saved card. **Disable startup loading**
removes the selection and task. Moving a portable installation requires selecting
the profile again from its new location so the task points to the new EXE.
Tasks registered by older builds used the least-privileged run level; disable
and re-enable startup loading with this build to register the highest available
run level. An administrator account can run that task elevated at sign-in. A
sign-in task without an active administrator token exits before opening the GPU
or applying the profile (Task Scheduler result `0x2E4`).
If a standard Windows account supplies another administrator account's UAC
credentials, the elevated Druta session and its sign-in task belong to that
administrator account, not the original standard account.

Automatic loading requires positive evidence of a clean previous Windows
shutdown/boot and a clean Druta session. A crash, forced termination, power loss,
missing/corrupt session record or unavailable Windows boot evidence causes the
profile to be **skipped for the entire boot**. Reopening Druta cannot retry it
automatically during that boot; manual loading remains available. A normal
Windows shutdown while Druta is open is recognized through `WM_ENDSESSION`.
Shutdown during I2C verification/profile application remains unclean. The next
clean boot can load again. Hibernate/Fast Startup variants without matching
boot evidence also skip loading rather than assuming success.

The attempt is recorded on disk **before any GPU is opened for startup loading**.
A second Druta window cannot own startup loading or clear the first window's
crash marker. GPU/driver identity and a complete undo capture are checked again
before applying. A startup application failure is logged and is not retried
automatically. Configuration/session files live in `%LOCALAPPDATA%\Druta\`;
they are separate from the portable source/binary distribution.

Windows references: [shutdown notifications](https://learn.microsoft.com/en-us/windows/win32/shutdown/wm-endsession),
[unexpected reboot events](https://learn.microsoft.com/en-us/troubleshoot/windows-client/performance/event-id-41-restart),
[Task Scheduler schema](https://learn.microsoft.com/en-us/windows/win32/taskschd/task-scheduler-schema).

An automatic undo point is taken before each of: the core-offset apply, `Reset
all to stock`, the V/F apply, `Reset curve to stock`, a profile load, and **a
memory timing write**. None of these is a stock baseline — `Reset curve to
stock` zeroes the table, which is not the same as putting a previous state back.
