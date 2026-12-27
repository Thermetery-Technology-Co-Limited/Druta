# Running Druta

## Run

- `dist\Druta\Druta.exe` — bundled application, no Python needed.
- `python druta.py` — launch a source checkout after installing
  `requirements.txt`; no editable installation is required.
- `python -m druta` — launch an editable or regular installed package.
- **Run as administrator** for every write path: clock lock, fan, power limit,
  V/F curve, memory timings.

The native UI requests Windows administrator approval once on an interactive
launch. If approval is declined, it stays open for monitoring and offers
**Restart as administrator** in the header and File menu. The elevated UI loads
`drutacore.dll` and launches its native workers under that process token.
Python-format profiles are parsed by the native process; they do not launch a
Python interpreter. Standalone Python experiment scripts are separate processes;
start them from an elevated terminal if their write path needs administrator rights.

## Picking a card

```
Druta.exe --list-gpus          # slots and names
Druta.exe --gpu 0000:02:00.0   # open on that card
```

`Device → Open a second window on…` will start a separate process, for
watching both cards at once. That is currently the only way to hold a lock on one card
while tuning the other.

Staged-but-unwritten V/F or timing edits will ask for a
confirming second click of the same button.

Stock backups are keyed by the card's **UUID** instead of its slot/model
name. Backups written under the older name/VBIOS scheme are still found and
reused, because the alternative is taking a fresh "stock" snapshot of a card
that is currently tuned.

## Restarting the GPU device

The red **Panic Button (PnP Reset, Deeper than Shift+Ctrl+B)** stays in the
upper-right shared header, including while the tab page scrolls. It and
**Device > Restart GPU device (PnP)...** immediately start a restart of the
selected NVIDIA display device through Windows PnP; there is no confirmation.
Druta identifies its exact PCI location and device instance, closes its window,
waits for the process to exit, restarts that device (Windows
`pnputil /restart-device`, or SetupAPI before Windows 10 version 2004), and
reopens with fresh driver handles. It does not
automatically apply any tuning profile or reboot the computer. A failed restart
or a Windows requirement to reboot is reported and saved under
`%LOCALAPPDATA%\Druta\device-recovery`.

Use this as a recovery attempt after a driver/timing failure. The display can go
blank and other GPU applications can lose their device; close other workloads
first. Unsaved edits in Druta are discarded. This does not guarantee recovery
from a hardware hang or restoration of every setting to stock. It requires
administrator rights. Windows 10 version 2004 and later restart the device with
`pnputil /restart-device`; older Windows uses
SetupAPI's property-change restart of the same device, which Windows may defer
to a reboot (Druta then reports it and does not reboot). A 32-bit Druta on
64-bit Windows cannot use SetupAPI's restart, so Druta stays open and logs that
requirement. Ambiguous device
locations and nonzero PCI segments are refused.

If the GUI is unusable, the same recovery path can be launched from an elevated
shell: `Druta.exe --restart-gpu 0000:01:00.0`, substituting the selected card's
slot from `Druta.exe --list-gpus`. Close existing Druta windows first.
