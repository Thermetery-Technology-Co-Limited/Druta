# Druta: Claude Code instructions

@AGENTS.md

`AGENTS.md`, imported above, is the instruction file shared with Codex and Grok.
Work on this repo alternates between those agents, so when either file gains a
newer standing instruction, bring the other one up to date.

## Release version names

Follow the shared `x.y.z` convention: `x` changes only for a major release,
`y` for added features, and `z` for fixes to the preceding release. Suffix a
diagnostic prerelease with a Latin letter (`a`–`z`) when its cause or solution
is established, or a Greek letter (`α`–`ω`) when the cause is uncertain and
the build is gathering evidence. Greek diagnostics may not resolve the issue.
Stable releases have no diagnostic suffix.

## Session-only tuning

The C++ frontend is the release target. Python 1.9.1 provides a behavioral
reference for ports. The Python frontend is deprecated, and Python remains
supported for plug-in experiment scripts. Follow AGENTS.md: no purely theoretical
issues, improvements beyond that scope, or closed GitHub issues. Check issue
state before issue-linked work; keep broader research/qualification deferred.

Undo and manual saved-profile integration for qualified controls are now in
scope, as recorded in AGENTS.md. Unresolved control research remains separate.

Follow AGENTS.md's session-only requirement: GPU driver restart is the user's
panic/reset action. Do not persist or automatically reapply new tuning requests
across it, or add restart-persistence validation to the functional backlog.
The user may opt one named profile into a single application at Windows
sign-in on its bound adapter, as described in AGENTS.md.

The user authorizes narrow exceptions for power relationship-weight overrides,
maximum board-power ceilings and firmware-backed power-feedback defaults through
registry/VBIOS configuration. These require a selected GPU driver refresh and
persist until removed or changed. Follow AGENTS.md's explicit behavior, durable
Undo and driver-loaded-value verification requirements. Ordinary tuning controls
remain session-only; firmware-default verification is not independent active
feedback readback.

## Hardware memory-timing tests

Run hardware memory-timing tests only at verified P0. Check the selected card's
P-state and memory clock immediately before and after each timing sample.

## Driver versions

- Never add a driver whitelist, allowlist or denylist, and never make a
  decision using only the NVIDIA driver version (version strings, R-branch
  numbers, version comparisons). Use the lower-level checks main already has:
  capability probes, export presence, transport and packet-geometry
  validation, and exact request readback. An export-presence fallback (for
  example NVML v1 versus v2 entry points) is fine, because it tests a
  capability, not a version.
- On the legacy-OS branches (`codex/windows-7-support`,
  `codex/windows-vista-support`), main's refusal and validation logic takes
  precedence over the branches' older refusals, which rejected things at the
  wrong time. Report any remaining difference to the user instead of carrying
  an old refusal forward as a legacy necessity.
