# Getting started

## Start Druta

Extract the ZIP and run `druta-ui.exe`. There is nothing to install.

Windows asks once for administrator approval. Every write to the GPU needs it:
clocks, voltage, power, fan, curve and timings. If you decline, Druta stays open
for monitoring and offers **Restart as administrator** in the header and in the
**File** menu.

As administrator the controls start unlocked. Clear **Unlock controls** to make
the session read-only. Moving a slider or typing a value only stages it; the
card changes when you press that control's **Apply**.

## Choose a card

Pick the GPU in the selector at the top, or start on a slot:

```bat
druta-ui.exe --gpu 0000:02:00.0
```

**Device > Open a second window on...** (Focused: **Open selected GPU in a
second window**) starts a separate process, so two cards can be watched or held
at the same time. Choosing another GPU while this window holds a V/F point also
opens a second window and leaves the hold alone.

## Layouts, skins and languages

The **Layout** dropdown switches between **Verbose (Classic)**, the default with
everything on a few dense tabs, and **Focused**, with one page per task. Both
show the same session, drafts and undo history. **Load custom skin...** loads a
colour file ([how to write one](../../native/ui/THEMES.md)); **Default colors**
removes it.

The dropdown beside it selects English, Brazilian Portuguese, Simplified Chinese
or Traditional Chinese ([translations](../../native/ui/TRANSLATIONS.md)). In a
narrow window both are under **View**. Choices are kept in
`%LOCALAPPDATA%\Druta\appearance.json`.

In Classic, drag a tab off the bar or right-click it and choose **Float page**
to give it its own window; **Dock back** returns it.

## Refresh and pause

The window draws at up to 60 FPS while you use it and drops to about 10 FPS
after 0.75 seconds without input. Minimizing stops drawing and telemetry.
**File > Always refresh** keeps both running while minimized. **Pause** stops
them in any case.

Restore the window from the taskbar or with **Ctrl+Shift+F11**. Old readings
stay marked as stale until fresh ones arrive. A held V/F point is still
maintained while Druta is paused or minimized.

## Session gates and the risk colour

Three checkboxes enable riskier groups of controls for the current session only:

| Checkbox | What it enables | Risk score |
| --- | --- | --- |
| **XOC** | Wider power, voltage and controller ranges | 1 |
| **Rail limits** | Writes to the per-rail voltage limits | 2 |
| **I2C rail** | Voltage controller access over I2C | 3 |

The scores add up and tint the window: 0 green, 1 yellow, 2 amber, 3 red, 4 and
more crimson. Ticking a box writes nothing. Clearing it does not undo what
is already applied.

## Undo and reset

**Undo last write** (Classic: **Profile actions**; Focused: **File**) puts back
what the last write changed. Druta saves that state before it writes; if it
cannot save it, it does not write, except for an explicit **Stock** or **Auto**. The newest 20 automatic undo files are kept
in the profile library. **Undo from history...** picks an older one.

**Reset controls** takes the ordinary controls back to stock and asks for a
second press.

A setting that the driver confirms is a request. It is not a measurement: the
clock, power or voltage the card really reaches is shown separately, and
physical voltage needs a meter.

## Restarting the GPU device

The red button in the header (**Panic Button (PnP Reset, Deeper than
Shift+Ctrl+B)** in Classic, **Panic / restart GPU** in Focused) and the entry in
the **Device** menu restart the selected display device through Windows. There is
no confirmation.

Druta closes, a helper restarts exactly that device and Druta reopens. The
screen can go black for some seconds, other programs using the GPU can fail and
staged edits are lost. No profile is reapplied. The result is stored under
`%LOCALAPPDATA%\Druta\device-recovery`.

It needs administrator rights. Windows 10 version 2004 and later use
`pnputil /restart-device`; older versions use SetupAPI, which can ask for a
reboot. Druta reports that and never reboots by itself. The restart clears
ordinary tuning of that driver session, but not controller settings written over
I2C, and it cannot recover a hardware hang.

## When something goes wrong

- **Controls are missing.** The driver may not have answered yet. Druta retries
  twice; after that use **Device > Refresh capabilities**. A control appears
  only when the selected card returns a layout Druta understands.
- **The window stays white after a driver installation.** Minimize, restore and
  resize it, or restart Druta.
- **Druta does not start after a registry override.** See
  [Recovery](registry-overrides.md#recovery).
- **Druta crashes.** A separate window offers to close or restart it and, if you
  tick the box, saves a dump under `%LOCALAPPDATA%\Druta\CrashReports`. The same
  window offers **Keep waiting** when Druta has not responded for about 30
  seconds. Nothing is uploaded. A dump can contain private data.

### Reporting a bug

**Device > Create GitHub bug report ZIP...** writes four text files: cached
readings, available controls and their ranges, driver and VBIOS versions, and up
to 100 log entries. It makes no new request to the card and uploads nothing.
UUIDs and local paths are left out; still look through it before you post it.

If the V/F curve is missing or wrong, also run `druta-probe.exe` and attach
`druta-probe-report.txt`. The probe only reads.

## Command line

| Option | Effect |
| --- | --- |
| `--gpu SLOT` | Open this PCI slot |
| `--expect-uuid UUID` | With `--gpu`: refuse another card in that slot |
| `--verbose`, `--classic`, `--focused` | Choose the layout |
| `--page NAME` | `daily`, `curve`, `advanced`, `monitor`, `timings`, `rails` or `i2c` |
| `--width N`, `--height N` | Window size in pixels, 640 to 7680 |
| `--scale N` | Interface scale, 1 to 3 |
| `--preview` | Show the interface with sample data; no GPU is opened |
| `--capture FILE.bmp` | Save a picture of the window and exit |
| `--list-gpus` | Print the PCI slot and name of every NVIDIA card |
| `--restart-gpu SLOT` | Restart that GPU through Windows, then open Druta. Needs an elevated prompt |
| `--registry-recover SLOT` | Put back registry settings saved by the override editor |
| `--recover-clock-overrides [SLOT]` | Remove staged firmware clock overrides; without a slot it lists them |
| `--help`, `--version` | Print the options or the version |

## Older Windows

The package is built for Windows 7 SP1 x64, Vista SP2 x64 and XP Professional
x64 SP2 as well as current Windows, but it has only been run on Windows 10 and
later. On an older system start with `druta-probe.exe`. Windows XP lacks the interface
used for fine current policies and the extended XOC power range; each other
control appears if the installed driver offers it. There is no 32-bit
application.
