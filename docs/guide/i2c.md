# I2C controllers

## NCT3933U current-DAC outputs

This is somewhat different than your typical I2C control. NCT3933U is used 
by many ASUS Strix GPUs to do what is effectively a feedback mod via automated
I2C controll. 

The current ASUS CG611P / Strix-Poseidon route
uses OUT3 GPU and OUT1 memory at 10 mV per normal negative 10 µA command, and
OUT2 PEX/PLL at 66 mV; doubled commands are 20/20/132 mV. Positive current
lowers these measured rails. Other boards remain raw until their owner verifies
and selects a route. See [NCT3933U controls and validation](../../i2c/NCT3933U.md).

## Contributing I2C controller support

Start with the [I2C contribution workflow](../../i2c/CONTRIBUTING.md),
[recipe and adapter reference](../../i2c/PROFILES.md), and
[I2C PR template](../../.github/PULL_REQUEST_TEMPLATE/i2c_profile.md).
NCP4206, MP2888A, MP29816 and uP9512R discovery scan actual buses without GPU
board-ID filters. Checking **I2C rail** reveals the controls; **Connect / Scan**
or **Full scan** starts discovery, with probe progress and cancellation.
Since 1.8.0a, Full scan on every generation also probes the uP9512R identity
on every address of ports 0-7: 896 more single-byte reads, about a third more
than before, and no writes. A board that answers as both a uP9512R and another
controller now lists both and needs an explicit selection.
Launch, checking the box and switching GPUs do not start a scan. I2C-bearing
profiles require that manual scan first.
Another board with one of these controllers usually needs discovery and
Verify/restore evidence, rather than a duplicate TOML profile. Druta lists
matching candidates by port/address; an ambiguous scan requires selection.
Verify performs bounded writes and must confirm restoration before Apply.
