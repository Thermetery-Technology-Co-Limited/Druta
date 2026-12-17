# Druta 2.0.1 — SLI support for XOC and Max it

With SLI enabled, supported secondary GPUs can again use the **1,999 W XOC
request range** and **Max it**. The fix was verified on **two NVIDIA TITAN Xp
cards in SLI**.

When Windows presents multiple GPUs as one adapter, Druta checks the selected
card against every member of the group. Before applying **Max it**, Druta reads
that card's power request, checks for active clock locks and verifies that it
can restore the original request. If Druta cannot identify the target, it
leaves the extended range unavailable.

Select a card by PCI slot. In Verbose, open **Advanced → Registry / BIOS
overrides → Tuning support** to inspect its range. The 1,999 W value is a
software request ceiling. Firmware limits still apply.

## Verification

The GPU control code is unchanged from 2.0.1a. In addition to the dual TITAN Xp
hardware check, automated tests simulate every secondary position in two-,
three- and four-way SLI groups. They cover request readback, restoration and
changes to the adapter group.

## Windows x64 download

Extract **Druta-native-legacy-x64-2.0.1.zip** and run `druta-ui.exe`.
Keep the extracted files together. Use **SHA256SUMS.txt** to verify the ZIP.
