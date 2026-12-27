# Building and testing

Druta is C++17 and builds with CMake. No Python and no package manager is needed; the
libraries it uses are under `native/ui/vendor`.

Druta was a Python program up to version 1.9.1. Comments that name a `.py` file refer to that
release; `git show fa6ee83:src/druta/<file>` prints it.

## Build the application

You need Visual Studio 2022 or its Build Tools with the C++ workload, CMake 3.20 or newer
and Ninja. Open an *x64 Native Tools* command prompt in the repository:

```
cmake -S native -B native/build/msvc -G Ninja -DCMAKE_BUILD_TYPE=Release -DDRUTA_BUILD_UI=ON
cmake --build native/build/msvc
ctest --test-dir native/build/msvc --output-on-failure
```

The result is `native/build/msvc/ui/Release/druta-ui.exe`. It contains the core and needs no
other file to run.

### The published build

The download is built for Windows XP x64 and newer. `-DDRUTA_LEGACY_X64=ON` links
[YY-Thunks](https://github.com/Chuyu-Team/YY-Thunks), which supplies newer Windows functions
where they are missing, and sets the subsystem version to 5.02:

```
cmake -S native -B native/build/legacy-x64 -G Ninja -DCMAKE_BUILD_TYPE=Release -DDRUTA_BUILD_UI=ON -DDRUTA_LEGACY_X64=ON
cmake --build native/build/legacy-x64 --target druta-legacy-x64-package
```

This writes `native/build/legacy-x64/Druta-native-legacy-x64-Release.zip` with the
application, `druta-probe.exe`, the user guide, the licences and the recovery script. The
configure step downloads the pinned YY-Thunks archive and checks its hash; pass
`-DDRUTA_YY_THUNKS_ARCHIVE=<file>` to build offline.

Every build of the package checks the import tables of its programs against the exports of
XP x64, Vista and Windows 7. That is a static check. Starting on those systems has to be
tried on them.

### Options

| Option | Default | Effect |
| --- | --- | --- |
| `DRUTA_BUILD_UI` | OFF | Build the application and its tests (Windows) |
| `DRUTA_LEGACY_X64` | OFF | Build the published package (x64 MSVC with the UI) |
| `DRUTA_WERROR` | ON | Treat warnings as errors |
| `DRUTA_IMPORT_AUDIT` | ON | MinGW: fail on imports outside `native/tools/xp-imports.txt` |
| `DRUTA_SANITIZE` | OFF | AddressSanitizer and UBSan |
| `DRUTA_FUZZ` | OFF | The fuzzers (Clang) |
| `DRUTA_HOST_CXX` | found | Compiler for the tools that run during the build |

## Build the core on Linux

The core builds without the application and its tests run on Linux:

```
native/build.sh                      # linux, linux-asan, mingw-x86_64, mingw-i686
native/build.sh linux                # one of them
native/fuzz/run.sh                   # fuzz the packet decoders for 60 s each, with Clang
```

You need cmake, ninja and g++ or clang++; for the Windows targets also mingw-w64 with the
**Win32 thread model** (`*-g++-win32` on Debian), because the POSIX one imports functions
that XP does not have. Wine is optional and only starts the Windows programs.

The MinGW builds import nothing outside KERNEL32 and the C runtime. The core looks up all
other Windows and driver functions at run time.

## Tests

`ctest` runs everything without a graphics card: `drutacore-*` test the core against a
fake driver, `druta-tools-*` the build tools, `druta-ui-*` the application's services and
views, and `druta-ui-overrides` the override editor.

```
ctest --test-dir <build directory> -R druta-ui-overrides --output-on-failure
```

`druta-ui.exe --smoke-test DIR` walks through all pages with sample data and saves an image
of each. `--live-smoke-test DIR` does the same on the real card, reading only.

Some tools built next to the application open the real card: the `*-check` and `*-read`
programs, `druta-ui-clock-effect-probe`, `druta-ui-full-profile-capture-probe` and
`druta-ui-board-ceiling-cycle`. Several of them write. They are not part of `ctest`; read the
source in `native/ui/tools` before you start one.

`druta-probe.exe` reports what an installation offers: Windows version, exports, driver
interfaces and cards. It changes nothing and writes `druta-probe-report.txt` beside itself. The
report includes complete curve packets, so read it before you share it.

## Where things are

| Path | Contents |
| --- | --- |
| `native/include/drutacore` | The core's C interface |
| `native/src/core` | Packet layouts, validation and the C interface, without Windows calls |
| `native/src/backend` | NVAPI, NVML and RM: one file per feature |
| `native/src/win` | Run-time binding of Windows and driver functions |
| `native/src/probe` | `druta-probe.exe` |
| `native/tests`, `native/fuzz` | Core tests with the fake driver, fuzzers |
| `native/tools` | Import check and translation packer used by the build |
| `native/ui` | The application: views (`*_view.cpp`), services (`*_service.cpp`), profiles, I2C controllers (`i2c_*.cpp`) |
| `native/ui/overrides` | Registry and BIOS overrides, with their own tests |
| `native/ui/translations` | [Translations](../native/ui/TRANSLATIONS.md) |
| `native/ui/tests`, `native/ui/tools` | Application tests, live checks |
| `native/ui/vendor` | [Third-party code](../THIRD-PARTY-NOTICES.md) |
| `expert-profiles` | [Shared profiles](../expert-profiles/README.md) |

One thread owns the driver session; the window only sends it commands and shows its last
state. Each open card has one lock, which every core call takes, and callers can hold it
over several calls with `dc_gpu_lock`. The capture of an RM packet patches one function of
the process for the length of one call and takes a second lock after the card's.

## Changing hardware code

- Decide support from the generation and from what the driver of the current card answers.
  Never use a driver version, a device ID or a VBIOS version for that.
- A write reads first, changes only the selected fields, reads back exactly and can restore
  what it found. Unknown bytes stay as they are.
- A failed read is not a missing feature. Retry it a bounded number of times and keep
  controls that were already known to work.
- Test with the fake driver: other identities, partial capabilities and failed reads, not
  just the values of one card.

[Technical reference](reference/technical.md) describes the interfaces.
