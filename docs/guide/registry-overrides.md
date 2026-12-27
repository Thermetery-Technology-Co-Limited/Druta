# Registry and BIOS overrides

Some limits are fixed when the GPU starts: the values in its BIOS image and the
inputs of the driver's voltage model. NVIDIA's driver can take replacements for
them from the Windows registry. This editor writes those replacements. The BIOS
chip on the card is never changed.

These are the only settings in Druta that stay after a restart. They stay until
you restore them.

Find it under **Advanced > Registry / BIOS overrides**.

## Change something

1. **Read current fields** lists what Druta understands in this card's BIOS, with
   the stored value of each field. Use the filter to find one by name.
2. Enter the new value. A field that cannot be edited says why.
3. **Preview changes** shows exactly what will be written and what is expected
   afterwards. Some changes cannot share one Apply; the message says so. Do them
   one after another.
4. **Apply and restart GPU** closes Druta, writes the values, restarts the GPU
   (not Windows) and reopens Druta. The screen can go black for some seconds.

After the restart Druta compares the loaded image and the driver's own readings
with the preview. If they do not match, it undoes the change by itself.

Applying needs administrator rights and **Unlock controls**. Your ordinary tuning
is cleared by the GPU restart and not reapplied.

## Undo

**Restore previous registry settings** reverts the last change and restarts the
GPU. It returns every value to exactly what it was, including values that did not
exist. If another program changed one of them since, Druta reports the conflict
and leaves it alone.

Saved states are kept under `%LOCALAPPDATA%\Druta\registry-overrides`.

## Recovery

If Druta or the GPU does not start after a change, open an administrator command
prompt in the Druta folder and run the command with your card's PCI slot:

```bat
druta-ui.exe --registry-recover 0000:01:00.0
```

It needs no working NVIDIA driver, so it also works from Windows Safe Mode. Use
the same Windows account. The preview dialog shows the slot; note it before you
apply. "Recovery required" in a message means that an undo could not be
confirmed; restore again before changing anything else.

## What can be changed

Which groups appear depends on the BIOS of your card. A group Druta does not
understand is missing or read-only.

| Group | What it is |
| --- | --- |
| Power / current | Minimum, rated and maximum value of each power or current limit |
| Relationship weights | How strongly one limit counts in another; 1 is neutral |
| Linked base current | The base value one policy passes to another |
| Clock offsets | Range of the offset sliders |
| Factory clocks | The factory core and memory offset, base and boost clock |
| Base / Boost clock override | A separate stored replacement of the rated clocks |
| Clock controllers | Parameters of the clock controllers |
| Thermal | Maximum operating temperature; can be lowered |
| Fans, fan curves | Duty and RPM limits, PWM frequency, curve points, zero-RPM thresholds |
| Voltage | VMIN and OV constants, ALT addend, REL upper clamp and fixed bounds |
| Startup REL adjustment | Whether the driver lowers the reliability limit by 50 mV at start |
| Idle power management | Turn off power-saving entries per engine and state |
| Silicon model inputs | Speedo and IDDQ, the leakage and speed values behind the voltage model |
| Driver behavior | Cached limit calculations, performance-limit updates, editable offsets in all P-states, V/F curve checks |

Beside the editor are the older panels **Power relationship weights** and
**Board maximum**; Maxwell cards have **Experimental Maxwell power table**
instead of both. **Tuning support** is a
read-only report of what the running image contains.

## Limits of this method

- **Loaded is not the same as effective.** The driver confirms that it uses a
  value. Whether the hardware behaves differently was measured for few fields. A
  higher power maximum does not make the card draw more, and another limit can
  still be lower.
- A new maximum does not change your present request. Set the slider afterwards.
- Voltages are rounded to the card's step. A value the card rounds differently is
  undone.
- Speedo and IDDQ replace the numbers in the driver's calculation, not the fuses.
  IDDQ is a raw number without a known unit.
- Factory and rated clocks are stored data. A higher boost clock there does not
  promise that the card reaches it.
- Entries for power saving can only be turned off. Druta cannot turn on what the
  BIOS leaves off.
- A new NVIDIA driver can ignore a replacement. Read the fields again after an
  update.
