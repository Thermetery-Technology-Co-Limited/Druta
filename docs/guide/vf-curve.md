# The V/F curve editor

The curve tells the card which clock to run at which voltage. Classic shows the
editor below the controls and can open it in its own window; Focused has a **V/F
curve** page.

Edits are staged. Nothing reaches the card until you press **Apply V/F curve to
GPU** (Focused: **Apply curve**). The line above the button says what will be
written and turns red if the plan lowers the top of the curve.

## Editing

| Input | Action |
| --- | --- |
| Drag a point | Change its clock |
| **A** / **D** | Select the previous / next point |
| **W** / **S** | Raise / lower the selected point |
| **Shift** with these | Move in steps of three |
| **Set MHz** | Type an exact clock |
| **Ctrl+Z**, **Ctrl+Y** or **Ctrl+Shift+Z** | Undo, redo (64 steps) |
| **Ctrl+H** | Hold or release the selected point on the card |
| Drag empty space, wheel | Pan, zoom; **Fit view** resets |

These undo steps belong to the editor. To undo a curve that was written, use
**Undo last write**. **Revert edits** drops all staged edits. **Read curve** loads
the card's curve again and clears the edit history. **Reset curve to stock**
removes every offset from the card.

## De-flatten

If several points have the same clock, the card uses only the one with the lowest
voltage. When 1081, 1087 and 1093 mV all give 2000 MHz, it runs at 1081 mV.

**De-flatten** gives every point from the ramp floor to the voltage cap its own,
rising clock, so the card can really use the cap. Both limits can be changed; the
cap follows the card's voltage limit. On most desktop cards from GTX 10 to RTX 30
this reaches the stock limit of about 1.09 V without a hardware change. It
usually lowers the nominal top of the curve a little.

**Limited de-flatten** makes only the cap point the highest and leaves the rest
alone. It is in the **Clocks** menu (Focused: **Stage de-flatten**; the full
version is **Stage ramp**). It suits strong undervolts.

## Hard de-flatten

**Only for cards with an external voltage modification.** This does the opposite:
it raises the point at the chosen voltage (800 mV by default) to the full clock
and flattens everything above, so the driver believes the core runs at that low
voltage while your hardware modification sets the real one. That lowers the power
the card calculates for itself on cards that still throttle after a shunt mod.

Without the modification the core is asked for full clock at far too little
voltage. The checkbox for it is never remembered.

## What the driver does to a curve

- **Clock step.** Offsets are kept in the card's own step, 15 MHz on many cards.
  **Re-phase** rounds every point of your curve to it. Nothing is written until
  you press Apply.
- **Slope.** On a TITAN RTX two neighbouring offsets could not differ by more
  than 45 MHz; the driver raised the lower one. Druta applies this rule in its
  preview.

The preview is a calculation. After Apply, Druta reads the curve back and shows
what the card holds.
