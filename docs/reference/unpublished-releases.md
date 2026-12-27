# Unpublished release notes

These versions have no GitHub release, so their notes are kept here with their
original scope and validation claims. Every other version's notes are on the
[releases page](https://github.com/Thermetery-Technology-Co-Limited/Druta/releases).

The notes for three published versions were longer in the repository than on the
releases page. The full text is kept at their tags:
[1.9.06](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/1.9.06/RELEASE-NOTES-1.9.06.md),
[1.9.07](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/1.9.07/RELEASE-NOTES-1.9.07.md) and
[1.10.0](https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/1.10.0/releases/RELEASE-NOTES-1.10.0.md).

## Druta 1.9.08

Prerelease. Merges the registry and live-tuning line (PR #39) with the
1.9.03–1.9.07 power work (PRs #40 and #42).

### New since 1.9.07

- Manual profiles and Undo for voltage requests and controls, NVVDD offsets,
  low-power requests, V/F policies and ordinary tuning controls, plus combined
  profiles.
- Power-policy feedback adjustment: lower and upper bounds for understood
  integral-control policies.
- Live voltage-rail requests with explicit replay, independent VFE offsets,
  PERF-limit voltage requests and fixed REL bounds.
- Individual engine power-gating inhibits, PCIe link speed and additional
  profiler controls.
- Board power requests save an Undo point before writing. Readback
  verification is unchanged; a request whose Undo point cannot be saved is
  not sent.

Each control's tested scope and limits are in the [manual](../guide/MANUAL.md) and
[technical documentation](TECHNICALDOCUMENTATION.md). Support depends on the
current adapter and driver; results from the tested boards are not universal.

### Validation

The hardware-free suite passes 8623 tests. This merge adds no new hardware
qualification; earlier results stand for the boards they were measured on.

`Druta-1.9.08-win64.zip` contains the application, adjacent I2C profiles,
licenses, release notes, tests and matching source. Extract the whole folder
and run `Druta.exe`.

## Druta 1.9.04

Supersedes [1.9.03](https://github.com/Thermetery-Technology-Co-Limited/Druta/releases/tag/1.9.03) with fixes found by installing
431.60 and 621.01 on the local Gigabyte RTX 2080 SUPER AORUS Xtreme / TU104.
The XOC Power limit slider now accepts and restores configured requests across
these interfaces as well as the previously tested 581.42 layout. On 431.60,
native effective status settles at the same 360.938 W for 351 W and 400 W
requests; downstream override remains unqualified. On 621.01, native status reports software headroom
above 350 W. Physical enforcement on these two drivers remains unmeasured.

- Adds the short RM `26xx` power interface: captured 2524/2456-byte transport,
  644-byte client INFO, 388-byte client CONTROL, 120-byte role INFO, and
  5008/2108/14148-byte native INFO/CONTROL/STATUS. The native CONTROL mask is
  its first word. The older 3548/3480-byte interface remains separate.
- Validates v30 firmware policy definitions carried inside modern RM packets.
  On 621.01, treating the larger packet capacity as a v40-only firmware format
  had incorrectly refused the Turing role binding.
- Handles coupled peer requests, exact recovery, session-pin replay and
  driver-derived current visibility using the selected native geometry and
  validated firmware definition. Independent current requests retain the
  current adapter's reported bounds.
- Preserves full PCI/handle pairing, stable role binding, units, unknown
  bytes, exact request readback and compensating restoration. Runtime
  capability and packet checks select support; no driver/device allowlist or
  persistent registry/VBIOS mapping was introduced. Modern PERF diagnostics
  retain independent capability checks.

Both newly installed drivers accepted idle **349, 351 and 400 W** configured
requests against the board's reported 350 W ordinary maximum. Paired native
STATUS captures on 431.60 first reported effective board limits of
**349/350/350 W**, then settled within about 0.3 seconds at
**359.906/360.938/360.938 W**, with four subsequent samples per request agreeing
and core current remaining at **324 A** throughout. The plateau is consistent
with a 350 W clamp plus a driver status uplift; it is not a strict 350 W
reported effective cap and does not resolve physical behavior. Its qualified
scope is configured-request acceptance/readback/restoration and native
current-policy controls; downstream power-limit override remains unqualified.
On 621.01, the same requests produced native effective limits of
**359.906/361.969/412.5 W** and core current of **359.640/360.360/378 A**.
All five samples per request agreed on 621.01. These are software status values.
The control view now independently shows the NVML enforced limit alongside the
configured request. The production setter on both drivers
also accepted 351 W, re-applied a separate 350 A current pin after a repeated
board request, and refused an independent 360.001 A request. Every trial restored
the complete captured **250 W** client/native baseline and retained the
1062.5 mV V/F hold with P0 verified. Driver replacement used no Windows reboot.
These results apply to this shunt-modified board with its imperfect 16 GB
VRAM modification. See the
[live driver comparison](../../experiments/turing-driver-live-comparison-20261028.md),
[431.60 report](../../experiments/turing-43160-live-power-20261028.json),
[621.01 report](../../experiments/turing-62101-live-power-20261028.json), and
[431.60 static evidence](../../experiments/turing-43160-static-layout-20261028.md).

The earlier [offline ABI review](../../experiments/turing-driver-abi-review-20261028.md)
and 1.9.03 notes describe the investigation before these installations. Their
then-pending live comparisons are completed by the evidence linked above.

The owner separately reported a [FurMark A/B response](../../experiments/turing-owner-furmark-ab-20261028.md)
during the preceding 581.42 session: approximately 140% TDP with frequent power
throttling before extension, then more than 150% TDP and a reported PSU OPP
trip. This supports an operative limit increase on that board. The estimated
900 W+ transient is not a calibrated measurement, and shunt-modified TDP
readings do not establish actual GPU watts. Our 431.60/621.01 qualification
used idle request/readback/recovery checks; physical enforcement under load
on those drivers remains unmeasured. Four-digit Turing requests and a
universal physical ceiling remain unqualified. The inherited 1999 W XOC
envelope is a software request range.

This remains a prerelease on the registry-controls development line. See the
[1.9.0b notes](https://github.com/Thermetery-Technology-Co-Limited/Druta/releases/tag/1.9.0b) for the broader feature set and pending
qualification of separate persistent controls.

`Druta-1.9.04-win64.zip` includes the application, adjacent I2C profiles,
licenses, matching source, tests and public validation material. The source
manifest and accompanying ZIP SHA-256 identify the distributed bytes. Extract
the complete folder and run `Druta.exe`. The build uses CPython 3.13.8 and the
unchanged pinned dependencies.

Validation: the complete hardware-free suite passed **6530 tests** in 142.99 seconds.

## Druta 1.9.0a prerelease

This work in progress prerelease adds registry-backed NVIDIA controls and live
driver controls to [1.8.1](https://github.com/Thermetery-Technology-Co-Limited/Druta/releases/tag/1.8.1). The corresponding pull request
remains a draft. The features below are available for review and testing; the
pending tasks are explicitly excluded from completed support.

### New controls

- **Registry overrides:** preview selected VBIOS-field and driver-policy changes,
  activate them by restarting the selected GPU, and restore captured settings
  using durable Undo receipts. These overrides change the driver's loaded
  configuration; they do not flash the physical VBIOS. Registry overrides persist
  across driver and Windows restarts until restored.
- **Power limits:** raise supported BIOS ceilings and inspect finer power/current
  policies, linked-current requests and arbitration votes. The existing Power
  slider keeps the original BIOS range in its normal color and marks the
  extended range amber. Its numeric text turns amber outside that original
  range. XOC exposes a qualified live client-power path without a driver restart.
- **Clock controls:** supported offset ranges, factory offsets, rated base/boost
  metadata, all-P-state editability, and live VF monotonicity/smoothing policies.
  Editing rated metadata does not force an operating frequency.
- **Voltage controls:** supported minimum/ceiling and REL-policy overrides,
  voltage-request admission/startup controls, and live PWM voltage-device delay
  requests. Delay values describe configuration in microseconds, not measured
  physical switching latency.
- **Fan and thermal controls:** supported duty/RPM bounds, PWM frequency, stop
  settings, curve coordinates and reported thermal thresholds.
- **Model and performance controls:** supported Speedo/IDDQ substitutions,
  performance cache and host-update policy overrides, plus read-only diagnostics.
- **DIFR configuration:** disable captured enabled entries in a separate registry
  transaction, verify loaded P-state-to-LPWR routing and configured DFPR/MS DIFR
  support/state masks, and restore the original entry through Undo. A supported
  zero state mask and an unavailable mask are shown distinctly.

Capabilities are checked on the current adapter. The tested board's device ID,
driver version, firmware, limits and defaults are not compatibility allowlists
or universal values. See [the manual](../guide/MANUAL.md) for individual operations and
[technical documentation](TECHNICALDOCUMENTATION.md) for their contracts.

### Validation and limits

The full regression suite passes **6,130 tests**. Production Apply/Undo and
independent driver readbacks were exercised on the current RTX 5080, including
selected registry controls, live client-power requests through 999 W, live VF
policies, voltage-device delay requests and DIFR disables. The final original
image, registry settings and captured configuration were restored. Activation
used GPU-only restarts where required; Windows was not rebooted.

The live client-power path now also accepts an understood smaller layout. On
one shunt-modified RTX 3070 Ti / 595.97, a 381 W request read back against a
380 W reported maximum; a pinned peer was re-applied, and the full original
control state was restored. This was an idle test, not a physical-power test.
Ada has an independent smaller-INFO observation; its complete live write path
has not been tested here. Original-range coloring and arbitration-vote details
can be unavailable for the smaller layout without disabling the live request.

A successful request or configuration readback is not a physical power,
voltage, timing or residency measurement. In particular, the tested 999 W live
request did not remove downstream firmware power votes; a 451 W request still
encountered a 450 W downstream vote with the original BIOS configuration.
There is no claim of a universal BIOS power-limit bypass.

The Windows bundle is built from matching source and checked through its frozen
driver getters. Production UI callbacks were exercised against real driver
GETs with text storage substituted for rendering. Desktop capture was
unavailable in the validation environment, so the new panels have not received
a visual walkthrough of the packaged application.

### Pending tasks excluded from completed support

- **Physical enforcement and behavior:** measure finer power/current enforcement,
  DIFR execution/residency/power savings, voltage settling/timing, and behavior
  under alternate fan initialization. Configuration verification alone does not
  complete these tasks.
- **Remaining semantics:** decode and validate the remaining PERF_CF/LPWR fields,
  voltage thresholds/timers, IDDQ physical units and firmware evaluators, and
  unresolved power-policy channel roles. The raw PERF v70 LPWR-selector producer
  remains untraced; DIFR contracts use actual loaded selectors instead.
- **Arbitrary voltage-offset replay and recovery:** some live setters on the
  tested adapter return success while leaving requests unchanged. Exact readback
  rejects those changes. Full replay/Undo of arbitrary custom offsets remains
  incomplete; recovery is reported when the captured state cannot be reproduced.
- **Older hardware and operating systems:** the new controls have not received
  fresh physical validation across older generations or the separate legacy
  Windows branches. Legacy coefficient/offset paths requiring an exposed VDT
  remain unvalidated on this adapter. Existing support is not evidence that every
  new override works on every generation.
- **Unqualified overrides:** unavailable getters, unrecognized table layouts and
  unsupported routing remain unavailable. Arbitrary enabling of originally
  disabled DIFR entries and a working `EnableCoreVoltage` override are not
  completed features.
- **Release readiness:** finish the packaged UI walkthrough and remaining
  hardware validation, review the draft PR, and resolve the outstanding work
  before declaring a stable 1.9.0 release.

### Package

`Druta-1.9.0a-win64.zip` includes the complete application folder, adjacent I2C
profiles, licenses, these notes, regression tests, and matching source under
`source/`. `source/SOURCE-MANIFEST.json` records executable and source SHA-256
hashes. A ZIP checksum sidecar accompanies the release.

Extract the complete directory and run `Druta.exe`; keep the adjacent files
together. Python and the NVIDIA App are not required. New raw driver/firmware
dumps, vendor installers, private kernel-driver material and unreviewed
machine-specific research journals are excluded. Previously published board
measurements remain in the source package.

## Druta 1.8.0c

**Not published. Superseded by [1.8.0](https://github.com/Thermetery-Technology-Co-Limited/Druta/releases/tag/1.8.0).** The text
below is the note prepared for 1.8.0c. 1.8.0b remains
the less brittle uP9512R Verify build. 1.8.0c adds the commits below. Ada
controls are unchanged.

### Graphics V/F shape

Writing a core or memory clock offset keeps the graphics V/F shape. This
driver flattens the shared delta table on both calls. Druta snapshots the
graphics deltas and restores them after the offset write. Sending an offset
that is already stored does not call the driver again, so it cannot flatten
the table. Reset still clears the offsets without that restore.

### Pascal frequency sliders

On Pascal, frequency sliders whose measured clocks do not follow are hidden.
That covers the XBAR, SYS, and VIDEO controls. Additional Memory Clock stays.
The hide does not apply to Maxwell, Kepler, or later generations.

### EVGA RTX 3090 Ti Kingpin iCX

User-mode NVVDD and FBVDD requests for the EVGA RTX 3090 Ti Kingpin
(device `0x2203`, subsystem `0x49983842`), through the GPU's own NVAPI I2C
master. There is no private driver.

The commands were captured from RTX Classified Controller 3.1.9.0. A Druta
process has not sent them, so this does not claim the control works on a
card. The NVIDIA driver does not read the setpoint back, and GPU-Z will not
show it. A write persists until a power cycle.

NVVDD is 750 to 1150 mV. FBVDD is 1250 to 1450 mV. Both step by 5 mV. The
sliders start at 950 and 1300 mV, which were the last labels from the capture
session, not a reading. Apply is refused until that slider is moved. Apply
also requires the I2C-rail checkbox, Unlock, and Check iCX identity. Identity
re-reads the iCX firmware and does not require Unlock.

NVVDD Stock sends the captured Auto packet `09 00 96` and then the separate
`0E 01` trailer, once each. A manual Apply does not send that trailer. There
is no FBVDD stock command. Frequency, OCP, loadline, the init write, and the
save write are not sent. The voltage is not stored in a profile and is not
replayed at startup.

### AORUS GTX 1060

The read-only I2C survey of the AORUS GTX 1060 is recorded. No new control
is added for that card.

### Validation and scope

The hardware-free regression suite passed **1,774 tests**. The new cases
cover the iCX payloads and gates, the V/F restore, and the Pascal reset path.
The two discovery progress totals now count the Kingpin probe.

Not run from Druta on hardware: an iCX NVVDD or FBVDD write, NVVDD Stock, and
profile startup with a Kingpin installed. Do not treat the captured framing
as a confirmed Druta write.

These notes do not establish a safe voltage for any board.

### Package

`Druta-1.8.0c-win64.zip` contains:

- the onedir `Druta` application
- its beside-EXE I2C profile folder
- a matching working-tree source snapshot under `source/`, including these
  notes

`source/SOURCE-MANIFEST.json` records SHA-256 hashes for that source snapshot
and the packaged executable. Keep the extracted directory together; Python is
not required to run Druta.
