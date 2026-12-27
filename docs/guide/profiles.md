# Profiles

Profiles are readable JSON files in `%LOCALAPPDATA%\Druta\profiles`. Druta also
lists profiles in a `profiles` folder beside the program and those of older
versions in `%LOCALAPPDATA%\Thermetery\Druta\profiles`.

Saving reads what is applied to the card, not your staged edits. Loading checks
every item against the card before the first write, keeps one common undo for the
whole profile and reports each result. A profile never ticks XOC, Rail limits or
I2C rail for you.

## Quick slots

The Classic layout has a profile bar with five numbered buttons; each applies its
profile. The selector shows and changes the assignments.

**Save...** stores the present settings in the library or a slot:

| Capture | Contents |
| --- | --- |
| **Daily / Advanced** | Offsets, power, fan, boost and other everyday settings |
| **V/F curve** | The complete curve |
| **Full tune** | Everything Druta can capture together |

Click an empty slot to save into it, or right-click a used one to replace it.
Focused has **Save profile...** and **Load profile...** in the **File** menu.

## Apply on startup

Select a profile and tick **Apply on startup** while Druta runs as administrator.
Druta stores a copy of the profile in a Windows scheduled task that runs 30
seconds after you sign in, applies it once and stays in the notification area.
Click its icon to open the window.

- The copy does not follow later changes. Clear and tick the box again to update
  it, and also after you move the Druta folder.
- After a crash, a power loss or an unclean shutdown the profile is skipped for
  that start of Windows, so a bad overclock cannot lock you out. You can still
  load it by hand.
- It is applied only to the card it was saved for, also after that card moved to
  another slot. There is one startup profile per Windows user.
- XOC and rail limits are turned on first when the profile needs them. Settings of a
  separate voltage controller, and combined, fan and rail profiles, are only applied
  by hand. A clock offset that this card
  accepts only after a test in the same session cannot be loaded at startup.
- It is skipped when Druta cannot save a complete Undo point first, for example on
  a full disk.
- If the driver does not answer yet, Druta tries again for a minute.
- **Profile actions > Disable startup profile** removes the task even if the file
  or the card is gone.

## Profile catalog

**Profile catalog...** combines several files. Add profiles, tick the controls you
want from each, press **Preflight staged profile** and then **Apply staged
profile**. Two profiles that change the same thing are refused.

It accepts everything Druta saves, including fans, rail limits, power policies,
voltage tables, power-saving requests, timings and controller settings, and also
the JSON profiles of the older Python version of Druta. Items it does not
understand are named and refused, never dropped silently. Profiles from Python
Druta 1.0 to 1.2 do not say which card they belong to and are not accepted.

A saved controller setting needs that controller connected and usually verified
in the current session. iCX, timings and a second controller cannot all be combined.

**Rail / power profiles...** saves a selection of power policies and rail limits.
Many Advanced panels have their own **Save** and **Load** buttons for just that
panel.

## Expert profiles

The gold **Expert profiles** button opens a catalogue of overclocks shared by
other users. Druta downloads it from this repository and sends nothing about your
card.

Compare model, memory, cooling and requested settings, choose **Load for review**,
**Preflight**, then **Apply expert profile**. A profile for another PCI device ID
is blocked unless you override it. Two cards of the same model are not equally
good: start lower than the profile and test.

[How to share a tune](../../expert-profiles/README.md)
