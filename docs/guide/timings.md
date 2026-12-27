# Memory timings

Druta has two independent ways to change memory timings:

| | nvtune | Pascal BIOS memory timing |
| --- | --- | --- |
| Reads | Every chip nvtune knows | Pascal |
| Writes | Live, Pascal | Pascal, through a GPU restart |
| Needs | nvtune, its kernel driver and Windows test signing | Administrator rights only |

Turing hardware rejects timing writes. On a TITAN RTX none of 25 tested fields
changed, even with adjacent register writes and reads from a kernel driver.

## nvtune

[nvtune](https://github.com/sebastianmarrufo/nvtune) is a separate free program
by Sebastian Marrufo. Druta neither contains nor downloads it. Without it the
rest of Druta works normally.

Its kernel driver is signed with a test certificate, so Windows loads it only if

1. Secure Boot is off,
2. Core Isolation > Memory Integrity (HVCI) is off,
3. test signing is on and Windows was restarted,
4. nvtune's certificate is in the machine's *Trusted Root* and *Trusted
   Publishers* stores.

From then on the computer accepts everything signed with that certificate. Think
twice before you do this on a computer with personal data.

**Device > Enable test signing...** (Focused: **Test-signing setup...**) shows the
state of each requirement and the exact commands, and can run them as
administrator. It warns when BitLocker is on, because changing the boot
configuration can make Windows ask for the recovery key.

### Finding nvtune

Druta looks for `nvtune.exe` in this order:

1. the environment variable `DRUTA_NVTUNE` (or `TITANTUNE_NVTUNE`); if it is set,
   nothing else is tried,
2. the file chosen with **Device > Locate nvtune...**,
3. the folder of `druta-ui.exe`,
4. a folder `nvtune` under `%LOCALAPPDATA%`, both Program Files folders, Desktop,
   Downloads and your home folder,
5. `PATH`.

**Forget nvtune location** clears the second entry. The service `nvtunedrv` must
be running: `sc start nvtunedrv` as administrator. The Timings page says which
part is missing.

### Reading

Timings belong to a memory clock. At idle they are much smaller and useless for
tuning, so read them at P0:

- **Read memory timings (will hold P0)** takes a V/F hold, waits for the full
  memory clock, reads and then releases that hold. If no hold is possible it runs
  a small CUDA copy load and reads while it runs. To write afterwards, keep the
  card at P0 yourself, for example with Ctrl+H.
- **Re-read timings** reads again at the present state, for a check after a write.
- **Auto-capture at P0** reads once whenever the card reaches a stable P0 by
  itself, at most every 30 seconds. It never starts a load or a hold.

Nanoseconds are shown only when the memory type and its clock divisor are known.

### Writing

1. Tick **Unlock controls** and read the timings at P0.
2. Type new values. A changed value is red. Structural fields and fields whose
   register is only guessed by nvtune cannot be edited.
3. Preview. Druta shows what would change without writing.
4. Press **Apply to memory controller**. Druta checks the memory clock again
   first; a reading taken earlier does not permit a write at idle.

Fields are written one by one. If one is **dropped** (the hardware ignored it),
**refused** by nvtune or cannot be confirmed, Druta stops there, shows its asked
and read values and lists the fields that **landed** and those **not sent**.

If nvtune warns that a value is outside its usual range or less than half of the
present one, nothing is written. **Write despite range warnings** allows exactly
the previewed values; any other warning still stops the write.

**Undo timing write** puts back the values from before all timing writes since
the last undo. **Restore captured initial** returns to the first reading of this
session. A copy of each
card's first registers is kept under `timing-backups` in the profile library.
A lower memory state or a driver restart also drops written timings.

If nvtune does not know the chip, Druta shows raw registers only.

### Timing profiles

**Save timing profile...** stores the decoded fields together with your staged
edits. **Load timing profile...** accepts Druta profiles and nvtune's `fields`
files. It only stages values; preview and apply them as usual. A raw `nvtune save
-o` backup is for nvtune's own restore and is refused. A profile loads only at the
memory clock and offset it was saved at.

## Pascal BIOS memory timing

This editor changes the timing row in the running firmware image through
temporary driver records. It needs neither nvtune nor test signing, and it does
not write the BIOS chip.

1. Bring the card to P0 with a steady memory clock, for example with Ctrl+H.
2. **Timings > BIOS memory timing > Read P0 BIOS timings**. Druta lists 22 fields
   and offers those whose value in the memory controller agrees with the
   firmware. tCL is read-only.
3. Enter values and press **Review BIOS timing changes**.
4. **Apply timings and refresh selected GPU** restarts the GPU once and checks
   the controller.

If the card idles afterwards, bring it back to P0 and press **Verify P0 timing
override**. **Restore original firmware settings and refresh GPU** undoes it.

On a GTX 1050 Ti, 20 fields were changed and restored one by one this way; tCCDL
and tCCDS were not offered because controller and firmware disagreed.
