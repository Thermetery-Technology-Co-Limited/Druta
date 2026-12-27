# Voltage controllers over I2C

On some boards the voltage controller is connected to the GPU's I2C bus. Druta
can then read it and, for known parts, change its output directly.

This bypasses the limits of the GPU and its driver. A wrong value can destroy the
card. Druta restores what it changed when you close it normally. After a crash, a
driver restart or a forced exit the settings stay in the controller, even across a
reboot, until you restore them or cut the power. Close other programs that use the
same controller first.

## Supported controllers

| Controller | Control | Range (with XOC) | Step |
| --- | --- | --- | --- |
| Nuvoton NCT3933U | Three current outputs that shift rails | Whole range of the part | 10 or 20 µA |
| onsemi NCP4206 | Absolute voltage target | 600 to 1281 mV (1600) | 6.25 mV |
| uPI uP9512R | One offset for five load states | 0 to +50 mV (+150) | 10 mV |
| MPS MP2888A | Offset, or manual voltage command | -200 to +100 mV offset (whole range of the part) | 6.25 mV |
| MPS MP29816 | Offset | -50 to +50 mV (-640 to +635) | 5 mV |
| EVGA iCX (Ampere) | Core and memory voltage, frequency, protection, loadline | see [below](#evga-icx) | |

Finding a controller does not prove which rail it feeds. That takes board
knowledge or a meter. Many boards do not connect the controller at all, so an
empty scan is a normal result.

## Connect

1. Tick **I2C rail**. This alone does not touch the bus.
2. Choose the controller under **IC to scan**, or leave **Unknown -- Full Scan**.
3. Press **Connect / Scan**. Druta first tries the route it remembers for this
   card. **Full scan** ignores it and searches everything. Scanning only reads;
   **Cancel discovery** stops it.
4. If several candidates answer, select one.

**Advanced routing** probes a port and address you type in.

## Verify, Apply, Restore

Most controllers must be verified once per session. **Verify response** makes
small real writes at a held operating point, checks that the controller's own
voltage reading follows, and restores the entry value. If the reading is too
noisy, does not follow, or cannot be restored, Apply stays locked. Changing the
GPU, the controller or the route, or scanning again, clears the result.

Then move the slider and press **Apply** on that row. The readback shows the
stored request. The voltage shown beside it comes from the controller and is not
a calibrated measurement.

**Release / restore captured state** puts back what Druta found when it
connected. Turning off **I2C rail** and closing Druta do the same. If the restore
fails, Druta stays open and offers it again. When it fails twice in a row, Druta
asks whether to close anyway.

A verified response at one operating point says nothing about stability.

## NCT3933U

This chip pushes or pulls a small current into a voltage divider, like a manual
feedback mod. ASUS uses it on several cards.

**Raw outputs (µA)** shows OUT1 to OUT3 as signed currents: positive is source,
negative is sink. What a current does depends on the board. On one ASUS Strix /
Poseidon board OUT3 fed the GPU, OUT1 the memory and OUT2 the PEX/PLL rail;
-10 µA raised them by 10, 10 and 66 mV.

**GPU / memory / PEX-PLL (mV)** shows the same outputs in millivolts for this
wiring. Choose it only after you confirmed your board with a meter.

The chip cannot measure voltage, so there is no Verify. Use **Read settings**, and
**Zero** or **Zero all outputs** to clear it.

## MP2888A

Two recipes control the same chip:

- **MP2888A (ASUS Turing)** adds an offset to the voltage the GPU asks for.
- **MP2888A (ASUS Ampere)** sets a manual voltage. Druta first clamps the graphics
  clock to its minimum and tests two commands. **Restore** gives control back to
  the GPU and then removes the clamp. Manual voltage is never stored in a
  profile.

The names say where a recipe was measured; they do not limit it to those boards.
Each needs its own Verify. On the RTX 2080 Ti reference board the bus links to
this chip are not fitted and had to be added by hand.

## NCP4206

**Voltage target** sets an absolute voltage. **Auto** returns control to the GPU.

## uP9512R

One value sets the offset of all five load states and enables them. **Reset**
clears all five and disables them; it can only lower the voltage and therefore
needs no Verify. If the controller's bus lock is closed, Druta can only read.

## MP29816

Found on the RTX 5080 ASUS Astral. Voltage readings work. The driver rejected
every offset write that was tried there, so Verify fails and Apply stays locked.

## EVGA iCX

**Check iCX identity** takes the place of Verify. Every control has its own
**Apply**:

| Control | Range |
| --- | --- |
| NVVDD voltage request | 750 to 1150 mV, 1600 mV with XOC, 5 mV steps, or Auto |
| FBVDD voltage request | 1250 to 1450 mV, 5 mV steps |
| NVVDD and FBVDD switching frequency | 300 to 1000 kHz, 100 kHz steps |
| NVVDD and FBVDD overcurrent protection | Enable or Disable |
| NVVDD loadline | Level0 to Level15 |

**Auto** releases only the NVVDD request; FBVDD has no Auto. Each write first
holds the graphics clock at its minimum. That hold ends when the captured state is
restored.

**Save current iCX preset** stores the controller's present state. **Load iCX
preset** and **Restore captured iCX settings** only stage values; **Apply iCX
preset** writes those that differ and stops at the first failure. Presets are
never applied automatically.

The ranges are input limits, not tested safe values. Close EVGA Precision or
Classified before you apply anything.

## Adding a controller

Register facts and the way to add a part are in
[I2C controllers](../reference/i2c-controllers.md).
