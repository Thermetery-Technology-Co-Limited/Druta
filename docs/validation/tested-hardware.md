# Tested hardware

Development boards (measurements describe these configurations, not universal defaults):

| | die | arch | memory | board |
|---|---|---|---|---|
| **RTX 5080** | GB203 | Blackwell | GDDR7 | ASUS Strix, shunt modded |
| **RTX 4080 Super** | AD103 | Ada | GDDR6X | Manli Polar White |
| **RTX 3090Ti** | GA102 | Ampere | GDDR6X | EVGA Kingpin |
| **RTX 3070Ti** | GA104 | Ampere | GDDR6X | ASUS Strix OC |
| **Titan RTX** | TU102 | Turing | GDDR6 | die transplanted onto an ASUS RTX 2080 Ti Strix PCB |
| **RTX 2080 Super** | TU104 | Turing | GDDR6 | Gigabyte AORUS Xtreme |
| **RTX 2070 (400 non-A)** | TU106 | Turing | GDDR6 | die transplanted onto an ASUS 2080 Super Strix PCB |
| **Titan Xp** | GP102 | Pascal | GDDR5X | stock, unmodified |
| **Titan Xp** | GP102 | Pascal | GDDR5X | die transplanted onto an ASUS 1080Ti Poseidon |
| **GTX 1060 9Gbps** | GP106 | Pascal | GDDR5 | Gigabyte AORUS Xtreme|
| **Titan X** | GM200 | Maxwell | GDDR5 | die transplanted onto a GALAX GOC LN2 |
| **GTX 745** | GM107 | Maxwell | GDDR5 | Dell OEM (no 8-pin) |
| **GTX 770** | GK104 (A2) | Kepler | GDDR5 | PNY Reference |
| **GTX 690** | GK104 (A1) | Kepler | GDDR5 | EVGA Reference |

## Scope

Research software, developed against the cards named at the top. Struct
layouts, NVAPI ids and the empirical laws in this documentation were verified against those;
nothing here should be assumed to generalise to a third card without
re-verifying. 

## Validation reports

Controlled-write reports: [Maxwell/Pascal](MAXWELL-PASCAL-VALIDATION.md),
[RTX 5080 / Blackwell](BLACKWELL-VALIDATION.md) and
[RTX 4080 SUPER / Ada](ADA-VALIDATION.md), including controlled
writes, readbacks, restoration and the limits of the tested coverage.
