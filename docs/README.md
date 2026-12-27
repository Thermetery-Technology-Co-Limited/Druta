# Druta documentation

New here? Read [Safety](../README.md#safety-first-what-can-go-wrong), then
[Running Druta](guide/getting-started.md).

## Guide

- [Running Druta](guide/getting-started.md) — launching, picking a card, restarting the GPU device
- [Monitor](guide/monitor.md) — tiles, programmed and measured clocks, clock domains
- [Control](guide/controls.md) — offsets, **Max it**, V/F-hold headroom, power policies, voltage requests
- [Per-domain clocks](guide/per-domain-clocks.md) — XBAR, SYS and VIDEO, with Blackwell and Pascal specifics
- [V/F curve editor](guide/vf-curve.md) — de-flatten modes, the shape law, undo, apply
- [Timings](guide/timings.md) — nvtune setup, reading at P0, timing profiles, write guards
- [I2C controllers](guide/i2c.md) — current DACs, regulator discovery, contributing support
- [Profiles and undo points](guide/profiles.md) — what a profile saves, loading at sign-in
- [Manual](guide/MANUAL.md) — the full feature manual, including registry and BIOS overrides

## Reference

- [Technical documentation](reference/TECHNICALDOCUMENTATION.md) — mechanisms, layouts and measurements
- [Driver compatibility](reference/DRIVER-COMPATIBILITY.md)
- [Adapter and interface matrix](reference/ADAPTER-MATRIX.md)
- [Compatibility gating audit](reference/COMPATIBILITY-GATING-AUDIT.md)
- Current limits: [generation-gated controls](reference/CURRENT-LIMITS-RTX5080.md),
  [Kepler and Maxwell](reference/CURRENT-LIMITS-KEPLER-MAXWELL.md)
- Voltage rails: [TITAN RTX and TITAN Xp](reference/VOLTAGE-RAILS-TITAN.md),
  [driver 472.12](reference/VOLTAGE-RAILS-47212.md)
- [Licensing and provenance](reference/licensing-and-provenance.md)
- [Release notes](https://github.com/Thermetery-Technology-Co-Limited/Druta/releases) on GitHub, and
  [notes for unpublished versions](reference/unpublished-releases.md)

## Validation

- [Tested hardware](validation/tested-hardware.md)
- [Maxwell and Pascal](validation/MAXWELL-PASCAL-VALIDATION.md)
- [Ada / RTX 4080 SUPER](validation/ADA-VALIDATION.md)
- [Blackwell / RTX 5080](validation/BLACKWELL-VALIDATION.md)
- [RTX 5080 clock-domain debugging](validation/DEBUG-SUMMARY-RTX5080.md) (Chinese)

## Development

- [Building and developing](development/building.md)
- [C++ rewrite handoff](development/HANDOFF.md) — Windows builds and real-machine validation
- [Native frontend parity backlog](development/backlog.md)

## Kept beside what they describe

- [Native core](../native/README.md) and [native UI](../native/ui/README.md)
- [Expert profiles](../expert-profiles/README.md)
- I2C [recipes](../i2c/PROFILES.md) and [contribution workflow](../i2c/CONTRIBUTING.md)
- Measurement write-ups in [`experiments/`](../experiments), next to their data
