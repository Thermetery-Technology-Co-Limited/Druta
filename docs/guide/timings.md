# Timings

> **TIMING WRITING IS A PASCAL ONLY FEATURE.** Ceteris paribus, writings on GP102 applied, and can be verified by re-reading.
> On TU102, 25 of 25 non-structural fields
> were dropped, and a kernel ioctl doing `WRITE_REGISTER_ULONG` then
> `READ_REGISTER_ULONG` as adjacent instructions returned the old value 300/300. This means that Turing rejects writing to the memoery timing at a very low level (ring -1) with no a software revert.

Decodes and edits the framebuffer-partition memory timing registers through
`nvtune`.



## Locating nvtune

nvtune is a separate program by the wonderful Sebastian Marrufo — a C++17 CLI plus a
kernel-mode driver — and it is free software:

**<https://github.com/sebastianmarrufo/nvtune>** — GPL-3.0-or-later.

> `nvtune` is necessary for the timing tab to work. **Druta does not ship nvtune:** Druta is more beginner friendly and ships no ring-0 drivers, but nvtune ships one, and you must enable test signing for your system for `nvtune`'s driver to be supported. 

### Requirements for Pascal Timing Tuning:

`nvtunedrv.sys` is **signed with a self-signed test certificate**
(`CN=nvtune test signing`, issuer identical to subject) — not a WHQL or
attestation signature. It will not load on a stock Windows machine. Making it
load requires, per nvtune's own `install-on-target.ps1`:

1. **Secure Boot off** — in firmware; test signing cannot be enabled while it
   is on.
2. **Core Isolation → Memory Integrity (HVCI) off** — Windows Security.
3. **`bcdedit /set testsigning on`**, then reboot. You get a "Test Mode"
   desktop watermark and the machine stops enforcing normal driver signing.
4. **Its certificate imported into `LocalMachine\Root` *and*
   `LocalMachine\TrustedPublisher`.**

Putting a third-party self-signed certificate in your Trusted Root store means that certificate can sign anything
your machine will subsequently trust, and that is not just this driver.

This is your call to make. If you are chasing a world record, you should be on a burner SSD with no sensitive data, and that carries very different consequences than running this on your daily rig with personal data. The rest of Druta works without needing to lax these requirements. 

If nvtune is not found, the tab offers an **Enable test signing…** button
rather than a wall of text. Upon clicking into the button, it shows the exact commands for you to copy and paste into CMD and offers a red button that runs them automatically.
That button cannot be clicked unless you run Druta with admin and secure boot disabled (please note that this can be dangerous). BitLocker is reported if it is on, because a boot-config change can force a recovery-key prompt at next boot. The outcome will be echoced.  On failure it shows which command failed and the error message, and offers no reboot. On success it offers `Reboot now` (because nothing is affected until then), which schedules the restart ten seconds out.

Once nvtune loads, the button **is demoted to `Device → Enable test signing…`**.

nvtune is located, in this order:

1. **`DRUTA_NVTUNE`**, and it is **exclusive** — a bad override fails rather
   than quietly running some other copy. Every register offset this tab decodes
   comes out of the binary that actually runs, so "some other copy" is a wrong
   answer, not an inconvenience. The pre-rename `TITANTUNE_NVTUNE` is still
   honoured.
2. Whatever was registered through **Device → Locate nvtune…**, remembered in
   `%LOCALAPPDATA%\Thermetery\Druta\nvtune.json`. A registration made before the
   rename is carried across once from `%LOCALAPPDATA%\TitanTune\nvtune.json`
   (copied, not moved, so a downgrade still works). Registration verifies the
   file exists before recording it.
3. Derived locations — beside Druta first, then `nvtune\` under `%LOCALAPPDATA%`,
   both Program Files roots, and the current user's Desktop, Downloads and home.
4. `PATH`, last, being the least predictable.

Its driver service must be running: `sc start nvtunedrv`, elevated. With either
half missing the tab says **which**, lists every path tried, and stays read-only.

## Lock P0

Timings change with VRAM clocks. On Titan RTX for example:

```
NVML  405 (true  101 MHz)   RC=6   RFC=13   RAS=4   RP=2   CL=9   RD_RCD=2
NVML  810 (true  203 MHz)   RC=11  RFC=25   RAS=7   RP=4   CL=9   RD_RCD=4
NVML 7428 (true 1857 MHz)   RC=78  RFC=210  RAS=52  RP=26  CL=24  RD_RCD=26
```

At P0 those convert to RC 42.0 ns, RAS 28.0, RP 14.0, CL 12.9 — real GDDR6
numbers. The rest, at lower frequencies, is useless for our endeavor. 

Since reading timings at P16 is not useful, and since dropping back to the lower P states resets the timings, reading the timings locks P0 with Druta, which ships two buttons:

**`Read memory timings (will hold P0)`** — blue. It's the button you should use most of the times. It takes
the **V/F point lock, which is the same function as Ctrl+H,** on the highest point at or below the cap, waits for the
memory clock to arrive in the top band, captures, and **leaves the hold on**. No read happens until the memory clock is up.

The CUDA memcpy load is the fallback when the hold cannot be taken, such as in case there is no readable V/F curve. It captures *while the load runs* at P2. If the card is *already* at P0 the load is skipped entirely: opening a CUDA context on a P0 card pulls it
**down** to P2. This works because timings are selected per clock band, not per p-state. On Titan Xp, P2 (mem 5508) and P0 (mem 5702) are bit-identical across all 49 registers.

**`Re-read timings`** — a sanity check after you applied the settings, not a way to get a reading. Might be deprecated soon. 

If a timing write leaves the driver misbehaving, see
[restarting the GPU device](getting-started.md#restarting-the-gpu-device).

## Timing profiles

Druta 1.6.0 adds **Save timing profile...** and **Load timing profile...** on the
Timings tab. Save combines the decoded broadcast capture with red, staged
edits. It requires a top-band capture and matching active framebuffer
partitions, and stores timing fields only: it excludes raw registers, inferred
fields, and structural training fields.

Load accepts Druta timing profiles and nvtune-compatible `fields` files. It
only replaces the editor's staged edits, so it sends no GPU write. Review the
usual preview and choose **Apply to memory controller** to commit; all existing
fresh-band and write checks remain in force. A raw `nvtune save -o` backup is a
nvtune restore file, not an apply profile, and Druta will not broadcast it.
Upstream nvtune `save --profile` is fixed in
[v1.0.2-alpha](https://github.com/sebastianmarrufo/nvtune/releases/tag/v1.0.2-alpha).
Druta does not bundle, download, or automatically update nvtune.

## Writing


- **`timings.py` — read-only by construction.** Whitelists the read-only
  subcommands and rejects the rest.
- **`timingwrite.py` — the only module that can.** Driven from the **Edit
  timings** panel: an editable `new value` column. Timing values are green while it matches the
  register, and red once it does not. Only red rows are written. a `force`
  checkbox, `Revert edits`, and `Restore stock`.

Timing writings are quaduply guarded:

1. **Controls must be unlocked and the current card must be in its top memory
   band.** Apply checks a fresh P0/P2 memory-clock reading both before preparing
   the write and immediately before commit. The applied memory offset is removed
   before comparing against the nominal band. Unknown readings refuse the write;
   an earlier performance capture cannot authorize a later idle-state write.
   The nearby GP102/TU102 P2/P0 clock pairs are supported from measured register
   equivalence. Other chips use their highest enumerated clock; the GTX 745's
   idle 405 MHz state does not qualify against its 900 MHz top band.
2. **Range and structural refusals before nvtune.**
   Druta does not allow you to write into structural fields (training and phase fragments that have no "looser" or "tigher" direction)
   and fields in a register whose offset is only *inferred* by nvtune. The `new value` column is completely empty for these fields. 
   The `force` checkbox defeats nvtune's *warning* refusal but does not add the buttons for these values.
3. **A read-only preview always runs first.** Druta checks the helper's advertised
   command convention. Builds with a native preview receive `--dry-run`, or no
   flag when they explicitly advertise dry runs by default. Sebastian's released
   `v1.0.0-alpha` and `v1.0.1-alpha` instead write on bare `set` and reject
   `--commit`. For these builds Druta calculates the preview from read-only
   `fields` and the selected card's `dump --raw`, using the reported bit ranges,
   register addresses and complete words. No `set` command runs during preview.
   Additional internal helper checks, including older builds' typical-range
   warnings, may still refuse Apply. The preview identifies that limitation.
   Apply and Restore use the detected write convention; `--force` is passed only
   when supported. Druta still requires its force checkbox for preview warnings.
   Unknown command conventions refuse writes, and replacing the helper during
   preparation prevents commit. Process errors remain errors even when readback
   matches; a partly refused batch retains actual readbacks for every field.
4. **A per-card stock backup**, keyed by the card's **UUID**, NOT by PCI
   slot or by model name. nvtune's own default is `<slot>.stock.json` with
   an existence-only check, so swapping cards in one slot silently skipped the
   backup. 

Outcomes are reported as four distinct states — **landed**, **dropped** (reached
the hardware and was rejected), **refused** (nvtune declined; BAR0 never
touched), **failed** (including partial batches with actual readback retained).

**Compatibility regression in 1.4:** its native-preview requirement excluded
both public nvtune releases. Druta 1.2 could appear to work because its supposed
dry run sent bare `set` (which already wrote), then ignored the failed
`set --commit`. The compatibility fix keeps previews read-only and sends the
actual write only from Apply.
