# Share an expert GPU profile

Share a tune you tested on your own card. Give each GPU model its own entry.
Two cards with the same Device ID can still have different memory, cooling
and power limits. Settings that worked for you can crash or damage another
system.

## Send a profile on GitHub

1. Open [catalog.json](catalog.json) on GitHub and click the pencil to edit.
   If GitHub asks you to make a copy of the project, choose **Fork**.
2. Copy one profile from `{` to `}`. Paste it just before the final `]`.
   Put a comma between the two profiles.
3. Replace the example values with yours. Use the tables below. Keep the
   double quotes around text. Remove optional lines you do not need.
4. Choose **Commit changes** and make a pull request to Druta's `main`
   branch. Tell us what you tested, which cooler you used, how long you ran
   the test and what happened. Mention any changes to the card.

Use a public name or handle. Leave out serial numbers, GPU UUIDs, local file
paths and private information. Please send only the settings in this file.
You do not need to upload a full Druta backup.

Once the maintainers accept a profile, Druta can get it from GitHub. New
builds also include a copy of the catalog for offline use.

## Name and details

Druta builds the name for you, as in **[AIR] Jiacheng's Titan Xp Thermetery
internal binning**. Pick a short title that makes your profile name unique.

You can share more than one tune for the same GPU. Add one entry for each
tune. Keep your card's `device_id` and give each tune a different title.
For example, Jiacheng has two Titan Xp tunes called
**Thermetery internal binning** and **2062 MHz at 1.100 V**. Druta lists
them together when both are in the same catalog.

| Field | What to enter |
| --- | --- |
| `author` | Your name or handle, such as `Jiacheng`. |
| `written_for` | The GPU model, such as `Titan Xp`. |
| `device_id` | The four characters after `DEV_` in the GPU's Windows hardware ID. For `PCI\VEN_10DE&DEV_1B02`, enter `"1B02"`. |
| `title` | A few words about the tune, such as `Thermetery internal binning`. |
| `cooling` | One tag from the table below, in capitals without brackets. |
| `about` | Optional. A sentence about you. |
| `description` | Optional. What you tested, why you used these settings and any warnings. |
| `vram` | Optional. Memory type and chip code, such as `GDDR5X D9VRN`. |

To find your hardware ID, open **Device Manager**, expand **Display adapters**,
then open your card's **Properties**. Under **Details**, choose **Hardware Ids**.

| Tag | Use it for |
| --- | --- |
| `DAILY` | A tune you tested for everyday use |
| `AIR` | Air cooling |
| `WATER` | Water cooling |
| `CHILLER` | A liquid chiller |
| `DICE` | Dry ice |
| `LN2` | Liquid nitrogen |

Druta treats every tag except **DAILY** as unsuitable for daily use. Even
**DAILY** cannot guarantee stability on another card.

## Settings

Keep `"format": "druta-expert-v1"`. Enter whole numbers without units or
quotes for clocks, power and voltage. Use the actual clock you aimed
for. For example, if you added 100 MHz to 1500 MHz, enter `1600`.

| Field | What to enter |
| --- | --- |
| `power_w` | The power limit in watts. This is a request. Actual power use may differ. |
| `xoc` | `true` if you checked XOC, otherwise `false`. |
| `core_mhz` | The target GPU clock in MHz. |
| `memory_mhz` | The true memory clock in MHz. Use the clock before any data rate multiplier. |
| `fan` | Use `"maximum"`, `"auto"` or a percentage like `80`. Use `"unchanged"` to leave fan control alone, for example with an external cooler. |
| `deflatten_uv` | The top voltage point for De-flatten in microvolts. Multiply mV by 1000. Druta's 1093.75 mV point is `1093750`. |

## Voltage limits

If you used stock voltages, keep `"rails": "stock"`. Leave out `vrel_uv` and
`alt_rel_uv`. Start with stock voltages on your own card. Druta leaves the
rail settings as they are.

If you changed the NVVDD limits, use `"rails": "nvvdd"`. Include only the
limits you changed. Use the full voltage you want, in microvolts. For
example, 1.100 V is 1100000 microvolts.

| Field | What it sets |
| --- | --- |
| `vrel_uv` | Reliability limit (Vrel) |
| `alt_rel_uv` | Alternate reliability limit (Alt-rel) |

Druta calculates each request from the card's own estimated reference.
The actual voltage can be different. These limits do not set voltage boost,
voltage offsets or a fixed voltage. The de-flatten point is a separate setting.

To share only voltage limits, keep `xoc` and the profile details. Leave out
all five tuning fields together — `power_w`, `core_mhz`, `memory_mhz`, `fan`
and `deflatten_uv`. Druta will leave those controls alone.
