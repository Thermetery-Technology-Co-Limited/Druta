<!-- For I2C controllers: evidence from a board, or code for a new part.
Read docs/reference/i2c-controllers.md first. A board with a controller that is
already supported normally needs only the evidence sections. -->

## Contribution

- [ ] Evidence for a supported controller on another board
- [ ] New controller, telemetry only
- [ ] New or changed controller writes

## Hardware

- Card, PCI device and subsystem IDs:
- Driver, VBIOS:
- Controller marking, and how the rail was established:
- Stock or modified; bus links fitted by hand:

## Discovery

- Port and address; other candidates and the selection made:
- Identity registers with raw bytes:
- Source for each register: document, revision, page:

## Readings

| Operating point | Raw bytes | Decoded voltage | GPU reading or meter |
| --- | --- | --- | --- |
| | | | |

## Writes (leave out for telemetry only)

- Registers and bits written, supported range:
- Entry bytes, complete Verify log, bytes after restoration:
- Apply and Restore after Verify:

<!-- Verify writes to the controller. Report a failed or inconclusive result as it
is; do not enlarge the steps to get a pass. -->

## Checks

- [ ] `ctest` passes; new code has a simulated-bus test
- [ ] Discovery only reads; no test opens a real GPU
- [ ] Wrong identity, failed read, wrong readback and failed restoration are tested
- [ ] No allowlist of boards, drivers or VBIOS versions
- [ ] Measured and simulated results are told apart
