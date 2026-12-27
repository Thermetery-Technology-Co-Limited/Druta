# Advanced controls

The **Advanced** page holds everything beyond daily tuning. Except for the
[registry and BIOS overrides](registry-overrides.md), all of it lasts until the
driver restarts and is never reapplied on its own.

Most panels are empty until you press **Read** or **Refresh**. **Apply** changes
one field and checks it; **Restore initial** returns to the first reading of this
session. A panel your card or driver does not support says so and does not affect
the others.

## Extended power requests

With **XOC**, the power slider accepts up to 1999 W where the driver has the live
client power interface. This does not change the BIOS limits.

- **Configured, enforced and effective differ.** A card can store 400 W and still
  report a lower effective limit. **Power/current arbitration** shows which
  policy holds it back.
- **Very high requests can backfire.** On one RTX 3070 Ti, 1024 W gave a native
  limit of 7.4 W, because a value in the driver wrapped around. More is not always
  more.
- **Current limits follow.** On Pascal and other cards with the same table, the
  driver derives current limits from the board request and can put them above
  their own maximum. Except on Turing and Ampere, Druta returns the unnamed ones
  to their maximum, because on a TITAN Xp two of them left above it throttled the
  card. **Core current** keeps the driver's value and says "Derived by the driver
  from the board request; above its reported maximum".
- **After XOC is cleared** an extended request stays active. **Stock** returns to
  the rated limit.
- An amber part of the slider lies beyond the original BIOS range.

## Power policy feedback

**Power-policy feedback adjustment** changes how far a policy's control loop may
move above or below its limit. 100 % means exactly the limit. Press **Read**,
choose a policy, enter **Lower adjustment (%)** or **Upper adjustment (%)** and
press **Apply now**; **Use reported default** goes back. The lower value cannot
exceed the upper one. The effect under load has not been measured.

## Live voltage controls

| Panel | What it does |
| --- | --- |
| **Runtime voltage-request control** | Allows or blocks voltage requests as a whole. Several other panels need it enabled |
| **Runtime VF policy control** | Turns the driver's monotonicity and smoothing checks of the V/F curve on or off. Some drivers refuse |
| **Live voltage rail requests** | The stored signed offsets per rail: REL, ALT/OP, OV, VMIN, VCRIT low, VCRIT high. The effect of the two VCRIT values is not verified |
| **Live REL equation bounds** | Upper bound, or both bounds, of the reliability equation. **Restore BIOS bounds** resets both |
| **Live voltage constants** | OV constant, ALT addend and VMIN constant of each rail, in mV |
| **Voltage policy offsets** | Independent offsets for REL, ALT, OV and VMIN. They need offset definitions: **Install offset definitions** adds them, with an offset of 0 mV, to the BIOS copy the driver loads and restarts the GPU. They stay until **Remove offset definitions**. Definitions installed by an earlier Druta version can be used but not removed, because that version saved no undo |
| **Voltage switch-delay requests** | Delay in microseconds before a voltage step |

If the card rounds a voltage to another step, Druta takes the change back.

## Power saving and PCIe

These panels turn off power-saving functions, for example to rule them out as a
source of stutter or instability. Readback shows the driver's setting, not
whether an engine is really gated.

| Panel | What it does |
| --- | --- |
| **Live engine-level power gating (ELPG)** | Disable for the group the driver chooses |
| **Individual engine power gating** | Disable for one engine: graphics, memory system, video decode and encode, optical flow, JPEG |
| **Live engine clock gating**, **Live block clock gating**, **Live second-level clock gating (SLCG)** | Hold disabled; ELCG and SLCG can also be held enabled |
| **Live DIFR disable request** | Ask the driver not to use the display's idle refresh feature |
| **Live idle thresholds** | Idle time in microseconds before an engine saves power |
| **Live adaptive power policy** | Allow or disable the driver's automatic adjustment; it can also move the idle thresholds |
| **Manual PCIe speed request** | Ask the link to retrain to another generation |

A hold is a counted request of this Druta window. **Release** removes only its own;
another program can still hold the same function. Leaving Druta releases them.

## Diagnostics

Read-only: **Power/current arbitration** lists for each policy the request, the
votes of the driver and firmware, and the resulting limit, and can show how
policies depend on each other. **Driver policy diagnostics** lists the
performance limits the driver has registered.
