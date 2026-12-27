# Building and developing

## Build
DEPRECATED AND WILL BE REWRITTEN SOON
```powershell
python -m pip install -r requirements.txt
.\build.ps1
```

The local build produces `dist\Druta\Druta.exe` and
`dist\Druta-1.9.08-win64.zip`. Distribute the
whole `Druta` folder or ZIP: the EXE needs its adjacent `_internal` folder.

`dist\Druta\source\` contains the matching working-tree source, including
uncommitted fixes, build scripts, requirements, documentation, regulator
profiles, and regression tests. `source\SOURCE-MANIFEST.json` records SHA-256
hashes of the EXE and source files, plus the Git revision and whether the
working tree had changes. The build refuses to package if source files change
during compilation. Private research, GPU session profiles, and generated
build files are excluded. To rebuild from the included source, run the same
commands inside `source`.

## Development

Use Python 3.11 or newer. Release builds use the interpreter and dependency
versions recorded in `requirements.txt`.

```powershell
python -m venv .venv
.\.venv\Scripts\Activate.ps1
python -m pip install -e ".[dev]"
python -m druta
```

Run the hardware-free regression suite:

```powershell
python -m pytest
```

Lint and type-check:

```powershell
ruff check src/ tests/
pyright
```

Application modules live in `src/druta/`; regression tests live in `tests/`.
The root `druta.py` remains a small compatibility launcher so existing source
commands and registered sign-in tasks keep working after the move.
The [diagnostic commands](../guide/per-domain-clocks.md#blackwell-diagnostic-path) use package modules and require the editable
installation above. For example, `python -m druta.tools.i2c_discover --help`
shows the survey options without accessing a GPU.

Existing source profiles and undo snapshots remain in the checkout's
`profiles/` directory, and editable regulator recipes remain in `i2c/`.
Bundled applications retain their existing `_internal/profiles/` storage and
beside-executable `i2c/` overrides. A regular wheel installation stores tuning
profiles under `%LOCALAPPDATA%\Thermetery\Druta\profiles` and includes its
regulator recipes and license documents as package data.
