# The V/F curve editor

This was the original reason why Druta was built: to automate a lot of tedious dot moving on the V/F curve that I have to do every time I approach a new GPU. Below I am recycling substantial amount of material from the [manual](MANUAL.md).

## The controls

Everythings are staged first. Nothing reaches the GPU until you click the green apply button, and
the plan banner above it proactively tells you exactly what that click will write.

V/F curve editing is controlled by WASD: AD changes the point, WS changes the frequency.
Shift + one of WASD moves the points 3x faster in any given direction.
Ctrl+Z undoes any given changes on the curve for a generous 64 changes deep. Ctrl+Y redoes that change.
Ctrl+H holds a given point on the V/F curve.

## De-flatten

When two or more points on the VF curve land on the same frequency, only the one with the lowest voltage will ever be used. For example, if 1081, 1087, and 1093mv all correspond to 2000mhz, the card will always run at 1081mv, 2000mhz. Deflatten makes sure that every point on the the V/F curve between 1000mv to 1091mv (adjustable) are mathematically strictly increasing. That way, you can run 1091mv immediately without a hard voltage mod.

(Joined overclocking during the time of 4000/5000 series? It might be helpful to know that for 1000-3000 series, almost desktop every GPU can be overvolted to 1091mv by manipulating of the voltage curve. You DO NOT need to bin for voltage.)

## Limited de-flatten

The narrow transform, demoted to the **Clocks** menu: it makes only the cap
point the unique top (i.e. it makes sure that the point of maximum voltage is not on the right side of a flat line), ignore flat portions below it. Useful for severe
thermal throttling with aggressive undervolting; the full reflatten should be used for the rest of the time.

It has two mechanisms, and which one fires depends on the card:

- **Raise** the boundary above whatever shadows it — the original behaviour.
- **Lower** the shadowing points instead, when the boundary is *already at the
  hardware maximum* and there is nothing to raise into. 

It stops as soon as a point sits below the one above it. 

## Hard de-flatten 

**Mandatory hard mod required**

This mode is actually the opposite of deflatten. It flattens everything after 800mv (adjustable), overclocks the 800mv point to the standard P0 frequency, and flattens every point above that. That way, the driver will lock 800mv. This looks counterintuitive, but it works in conjunction with a hardware voltage mod and a completely inoperable refin_adj (or whatever that the BIOS uses to control the voltage internally) to mitigate imperfect power limit bypasses.

Imperfect power limit bypasses are for GPUs with no XOC BIOS and don't completely work with shunt mods, such as Titan Xp, 2x8-pin 3080, 4080 Super, 3060, etc. These GPUs still power throttle after shunt mods, even at low percentage of TDP. The power estimation comes from the core and cannot be easily bypassed. By fooling the GPU core that it's at 800mv, you lower the internal power limit reading. However, because you took out refin_adj or similar, the core is actually at whatever higher voltage that you set it at with your external hard mod, which is why I made you check a box to make sure that you have both setup in place.

## The shape law: the delta table is not the curve

On Titan RTX, we discovered that two neighboring VF points cannot have a frequency delta more than 45mhz,

and the driver repairs a violation by **raising the lower** of the pair. This is now taken into account especially for the limited deflatten, because the frequency raises very quickly from the lower points. 

`evaluate_curve_law()` applies the rule in one forward and one backward pass and
reproduces every point of both experiments, so the planner predicts the reshape
instead of discovering it after the write. 

## Re-phase, and why apply does it for you

Re-phase turns a VF curve that you dragged with your mouse into the shape that will eventually be accepted by the driver WITHOUT APPLYING IT. It is a **lossy** step because it quantizes the curve into 15mhz increment of the base frequency.

If you hit apply, re-phase happens automatically by the driver anyway. 


## Undo and redo

`Ctrl+Z` / `Ctrl+Y` (and `Ctrl+Shift+Z`), 64 deep, over the **staged** working
copy. A snapshot is taken per *user action*, including:
- drag, keyboard nudge, Set MHz, planner, and per `Revert edits`, which is itself undoable because it sits
one button from apply.

**This is undo for the editor, not for the card.** It never touches hardware.
Undoing a *write* is the separate autosave mechanism behind `Profiles > Undo
last write`. 

The history is **cleared on every rebase** (`Read curve`, or the re-read after a
write). A snapshot is a set of deltas that only means anything against the
baseline it was taken under.

## The plan banner, and one-click apply

The banner directly above the apply button is recomputed on every edit and
states what the click will write: edited-point count, top ≤cap, peak, and park
point. It **reddens and takes the headline** for a plan that lowers the peak or
for a staged hard de-flatten, and the hard-de-flatten note is sticky underneath
a later ramp.
