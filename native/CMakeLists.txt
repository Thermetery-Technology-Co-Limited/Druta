cmake_minimum_required(VERSION 3.16)
cmake_policy(SET CMP0091 NEW)  # MSVC runtime library selection below
project(drutacore LANGUAGES C CXX)

# Druta native core: a static library with a C ABI, built for every Windows from
# XP up and for Linux (tests only). DRUTA_BUILD_UI adds the desktop application,
# one executable that contains the core.
#
#   Linux, sanitized, for the test suite:   cmake -S native -B native/build/linux-asan -DDRUTA_SANITIZE=ON
#   Windows x64 from Linux (MinGW-w64):      -DCMAKE_TOOLCHAIN_FILE=native/cmake/mingw-x86_64.cmake
#   Windows x86 from Linux (MinGW-w64):      -DCMAKE_TOOLCHAIN_FILE=native/cmake/mingw-i686.cmake
#   Windows with MSVC:                       cmake -S native -B native/build/msvc -T v141_xp (XP) or default
#
# Rules that keep one binary running on XP through 11:
#   * The C runtime is linked statically: no UCRT or VC redistributable.
#   * Only KERNEL32 and the system C runtime are imported. Every other Windows
#     DLL (gdi32 D3DKMT*, setupapi, shell32, nvapi64, nvml, ...) is loaded with
#     LoadLibrary/GetProcAddress at run time and each export is a capability.
#   * MinGW: after every link, tools/check_imports.cpp limits each Windows
#     binary's imports to the allowlist in tools/xp-imports.txt (kernel32
#     functions documented for XP by Microsoft and an export history, msvcrt
#     functions from two secondary sources) and its PE header versions to XP's.
#     That is a check of the import tables and headers, not a proof that the
#     binaries start on XP. GCC's runtime references five Vista functions;
#     src/win/runtime_imports.c binds those at run time instead.
#   * No exceptions cross the C ABI; no C++ types in it.

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()
if(MSVC)
  # Release is built for size, for the core and the application alike: /O1 takes
  # 18% off druta-ui.exe and adds about 0.01 ms to the CPU time of a frame.
  # Tried without a worthwhile gain: /Gw, /Zc:inline, /OPT:ICF=5 (0), /GL with
  # /LTCG (1%). RTTI stays on: clock_effect_verify.cpp uses dynamic_cast.
  foreach(language C CXX)
    string(REGEX REPLACE "/O2( /Ob2)?" "/O1" CMAKE_${language}_FLAGS_RELEASE "${CMAKE_${language}_FLAGS_RELEASE}")
  endforeach()
endif()

option(DRUTA_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer (Linux/clang/gcc)" OFF)
option(DRUTA_WERROR "Treat warnings as errors" ON)
option(DRUTA_FUZZ "Build the libFuzzer targets (clang only)" OFF)
option(DRUTA_IMPORT_AUDIT "MinGW: fail the build when a Windows binary imports a DLL or function outside tools/xp-imports.txt (documented for XP) or its PE header asks for a newer Windows" ON)
option(DRUTA_BUILD_UI "Build the Windows native UI preview (independent of the core XP target)" OFF)
option(DRUTA_LEGACY_X64 "Build the standalone MSVC desktop package for XP Professional x64, Vista and Windows 7" OFF)
if(DRUTA_LEGACY_X64)
  include(cmake/legacy-x64.cmake)
endif()

add_library(druta_options INTERFACE)
if(MSVC)
  target_compile_options(druta_options INTERFACE /W4 /permissive- /utf-8 /Zc:__cplusplus)
  if(DRUTA_WERROR)
    target_compile_options(druta_options INTERFACE /WX)
  endif()
  # Static CRT: no vcruntime/UCRT redistributable on the target machine.
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
else()
  target_compile_options(druta_options INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wconversion
                         -Wsign-conversion -Wcast-align -Wformat=2 -Wundef)
  if(DRUTA_WERROR)
    target_compile_options(druta_options INTERFACE -Werror)
  endif()
endif()

if(WIN32)
  # XP as the floor for the headers and the PE operating-system and subsystem
  # versions: 5.1 for 32-bit (XP), 5.2 for 64-bit (XP x64 is NT 5.2 and there is
  # no older 64-bit Windows for this machine, so nothing is lost; 5.2 is also
  # the GNU linker's own default for x86-64 images).
  target_compile_definitions(druta_options INTERFACE _WIN32_WINNT=0x0501 WINVER=0x0501
                             WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
  if(MINGW)
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
      set(DRUTA_PE_MINOR_VERSION 2)
    else()
      set(DRUTA_PE_MINOR_VERSION 1)
    endif()
    set(DRUTA_WIN_LINK_FLAGS -static -static-libgcc -static-libstdc++
        -Wl,--major-subsystem-version=5,--minor-subsystem-version=${DRUTA_PE_MINOR_VERSION}
        -Wl,--major-os-version=5,--minor-os-version=${DRUTA_PE_MINOR_VERSION})
    target_link_options(druta_options INTERFACE ${DRUTA_WIN_LINK_FLAGS})
  endif()
endif()

if(DRUTA_SANITIZE)
  if(MSVC)
    target_compile_options(druta_options INTERFACE /fsanitize=address)
  else()
    target_compile_options(druta_options INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
    target_link_options(druta_options INTERFACE -fsanitize=address,undefined)
  endif()
endif()
if(DRUTA_FUZZ)
  # Coverage and comparison tracing inside the core itself, not just the harness:
  # without this libFuzzer never learns the packet sizes and command words.
  target_compile_options(druta_options INTERFACE -fsanitize=fuzzer-no-link)
endif()

# ---- XP import shims for the MinGW GCC runtime (see src/win/runtime_imports.c) ---------------
# An OBJECT library linked straight into each Windows binary: its import-pointer
# definitions must be on the link line before libgcc.a and libkernel32.a are
# searched, which a member of the static drutacore_impl archive would not be.
if(MINGW)
  add_library(druta_runtime_imports OBJECT src/win/runtime_imports.c)
  target_link_libraries(druta_runtime_imports PRIVATE druta_options)
endif()

# Audit a Windows binary's imports and header versions after every link. The
# audit is a stamp-producing step of the default build, not a POST_BUILD
# command: a failed POST_BUILD would leave the binary looking up to date, while
# a missing stamp makes every later build run the audit again until it passes
# (and a changed allowlist or audit reruns it too).
function(druta_import_audit target)
  if(MINGW AND DRUTA_IMPORT_AUDIT)
    set(stamp ${CMAKE_CURRENT_BINARY_DIR}/${target}.imports-ok)
    add_custom_command(OUTPUT ${stamp}
      COMMAND ${CMAKE_COMMAND} -E remove -f ${stamp}
      COMMAND druta-check-imports --allowlist ${CMAKE_CURRENT_SOURCE_DIR}/tools/xp-imports.txt --quiet
              $<TARGET_FILE:${target}>
      COMMAND ${CMAKE_COMMAND} -E touch ${stamp}
      DEPENDS ${target} druta-check-imports ${CMAKE_CURRENT_SOURCE_DIR}/tools/xp-imports.txt
      COMMENT "Auditing the imports of ${target} against tools/xp-imports.txt"
      VERBATIM)
    add_custom_target(${target}-import-audit ALL DEPENDS ${stamp})
  endif()
endfunction()
# A shipped Windows binary: the shims (seam undefined) and the audit.
function(druta_windows_binary target)
  if(MINGW)
    target_link_libraries(${target} PRIVATE druta_runtime_imports)
    druta_import_audit(${target})
  endif()
endfunction()
include(cmake/host-tools.cmake)
if(MINGW AND DRUTA_IMPORT_AUDIT AND NOT TARGET druta-check-imports)
  message(FATAL_ERROR "The XP import audit needs a native C++17 compiler for its tool; install one, "
                      "set DRUTA_HOST_CXX, or configure with -DDRUTA_IMPORT_AUDIT=OFF")
endif()

# ---- core (implementation, static) -------------------------------------------------------------
add_library(drutacore_impl STATIC
  src/backend/i2c.cpp
  src/backend/clkdom.cpp
  src/backend/clkdom_names.cpp
  src/backend/clocks.cpp
  src/backend/current_limits.cpp
  src/backend/client_power.cpp
  src/backend/client_power_controller.cpp
  src/backend/perf_diagnostics.cpp
  src/backend/clock_bios.cpp
  src/backend/vbios_image.cpp
  src/backend/voltage_peers.cpp
  src/backend/power_arbitration.cpp
  src/backend/rail_limits.cpp
  src/backend/rails.cpp
  src/backend/legacy_p0.cpp
  src/backend/target.cpp
  src/backend/exports.cpp
  src/backend/fan.cpp
  src/backend/gdi.cpp
  src/backend/gpu.cpp
  src/backend/hook.cpp
  src/backend/nvapi.cpp
  src/backend/nvml.cpp
  src/backend/power_layouts.cpp
  src/backend/power_limit.cpp
  src/backend/reset_all.cpp
  src/backend/rm_transport.cpp
  src/backend/telemetry.cpp
  src/backend/vfcurve.cpp
  src/backend/vflock.cpp
  src/backend/voltage.cpp
  src/core/rail_transport.cpp
  src/core/sleep.cpp
  src/core/slot.cpp
  src/core/sha256.cpp
  src/core/vf_plan.cpp
)
if(NOT WIN32)
  find_package(Threads REQUIRED)
  target_link_libraries(drutacore_impl PUBLIC Threads::Threads)
endif()
target_include_directories(drutacore_impl PUBLIC include src)
target_link_libraries(drutacore_impl PUBLIC druta_options)

# ---- drutacore (the C ABI) ---------------------------------------------------------------------
add_library(drutacore STATIC
  src/core/abi.cpp
  src/core/abi_i2c.cpp
  src/core/abi_clkdom.cpp
  src/core/abi_current_limits.cpp
  src/core/abi_client_power.cpp
  src/core/abi_client_power_controller.cpp
  src/core/abi_perf_diagnostics.cpp
  src/core/abi_clock_bios.cpp
  src/core/abi_vbios_image.cpp
  src/core/abi_model_inputs.cpp
  src/core/abi_voltage_peers.cpp
  src/core/abi_power_arbitration.cpp
  src/core/abi_rail_limits.cpp
  src/core/abi_rails.cpp
  src/core/abi_legacy_p0.cpp
  src/core/abi_target.cpp
  src/core/abi_power_layouts.cpp
  src/core/abi_power_limit.cpp
  src/core/abi_reset.cpp
  src/core/abi_transport.cpp
  src/core/abi_vfplan.cpp
)
target_include_directories(drutacore PUBLIC include)
target_link_libraries(drutacore PRIVATE drutacore_impl)

# ---- druta-probe (Windows only: read-only capability report) -----------------------------------
if(WIN32)
  add_executable(druta-probe src/probe/druta_probe.cpp)
  target_link_libraries(druta-probe PRIVATE drutacore_impl)
  druta_windows_binary(druta-probe)
  if(DRUTA_LEGACY_X64)
    druta_legacy_x64_binary(druta-probe CONSOLE)
  endif()
endif()

# ---- tests (Linux and Windows hosts) -----------------------------------------------------------
enable_testing()
# Contains every object of the C ABI, so that its import audit covers the whole core.
add_executable(drutacore-selftest src/core/selftest.cpp $<TARGET_OBJECTS:drutacore>)
target_link_libraries(drutacore-selftest PRIVATE drutacore_impl)
druta_windows_binary(drutacore-selftest)
add_test(NAME drutacore-selftest COMMAND drutacore-selftest)

# ---- druta-runtime-imports-test (MinGW only: the shims' fallbacks, run under Wine by build.sh) ----
# runtime_imports.c compiled into this executable alone with its test seam; the
# shipped binaries above link druta_runtime_imports, where the seam is undefined.
if(MINGW)
  add_executable(druta-runtime-imports-test src/win/runtime_imports_test.cpp src/win/runtime_imports.c)
  target_compile_definitions(druta-runtime-imports-test PRIVATE DRUTA_RUNTIME_IMPORTS_TEST=1)
  target_link_libraries(druta-runtime-imports-test PRIVATE druta_options)
  druta_import_audit(druta-runtime-imports-test)
endif()

# ---- optional native desktop preview (separate Windows UI requirements) ---------------------
if(DRUTA_BUILD_UI)
  add_subdirectory(ui)
endif()

# ---- fuzzers (clang + libFuzzer; run native/fuzz/run.sh) --------------------------------------
if(DRUTA_FUZZ)
  add_executable(rail_transport_fuzz fuzz/rail_transport_fuzz.cpp)
  target_link_libraries(rail_transport_fuzz PRIVATE drutacore_impl)
  target_compile_options(rail_transport_fuzz PRIVATE -fsanitize=fuzzer,address,undefined)
  target_link_options(rail_transport_fuzz PRIVATE -fsanitize=fuzzer,address,undefined)
  add_executable(perf_decode_fuzz fuzz/perf_decode_fuzz.cpp)
  target_link_libraries(perf_decode_fuzz PRIVATE drutacore_impl)
  target_compile_options(perf_decode_fuzz PRIVATE -fsanitize=fuzzer,address,undefined)
  target_link_options(perf_decode_fuzz PRIVATE -fsanitize=fuzzer,address,undefined)
endif()
# The tests of the core over tests/fake_driver.cpp share one executable. The
# cases of <area>_test.cpp start with the area's first word, which selects them.
# A cross build cannot run them, and its audit covers every binary beside them.
if(NOT CMAKE_CROSSCOMPILING)
  set(core_test_areas
    client_power clkdom clocks current_limits fan hold_headroom identity power_limit rail_transport rails session transport vf)
  add_executable(drutacore-tests tests/main.cpp tests/fake_driver.cpp)
  target_include_directories(drutacore-tests PRIVATE tests)
  target_link_libraries(drutacore-tests PRIVATE drutacore drutacore_impl druta_options)
  foreach(area IN LISTS core_test_areas)
    target_sources(drutacore-tests PRIVATE tests/${area}_test.cpp)
    string(REPLACE "_" "-" test_name ${area})
    string(REGEX REPLACE "_.*" "" prefix ${area})
    add_test(NAME drutacore-${test_name} COMMAND drutacore-tests ${prefix}_)
  endforeach()

  add_executable(druta-tools-test tests/main.cpp tests/check_imports_test.cpp tests/pack_translations_test.cpp
                 src/core/sha256.cpp)
  target_include_directories(druta-tools-test PRIVATE tests src)
  target_include_directories(druta-tools-test SYSTEM PRIVATE ui/vendor/json)
  target_compile_definitions(druta-tools-test PRIVATE DRUTA_NATIVE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
  target_link_libraries(druta-tools-test PRIVATE druta_options)
  foreach(area imports translations)
    add_test(NAME druta-tools-${area} COMMAND druta-tools-test ${area}_)
  endforeach()
endif()

# Injected NVAPI packet and target checks; no driver or GPU access.
add_executable(drutacore-clock-discovery-test tests/clock_discovery_test.cpp)
target_include_directories(drutacore-clock-discovery-test PRIVATE include src)
target_link_libraries(drutacore-clock-discovery-test PRIVATE drutacore druta_options)
druta_windows_binary(drutacore-clock-discovery-test)
add_test(NAME drutacore-clock-discovery COMMAND drutacore-clock-discovery-test)
add_executable(drutacore-i2c-test tests/i2c_test.cpp)
target_include_directories(drutacore-i2c-test PRIVATE include src)
target_link_libraries(drutacore-i2c-test PRIVATE drutacore drutacore_impl druta_options)
druta_windows_binary(drutacore-i2c-test)
add_test(NAME drutacore-i2c COMMAND drutacore-i2c-test)
add_executable(drutacore-rails-request-packet-test tests/rails_request_packet_test.cpp)
target_include_directories(drutacore-rails-request-packet-test PRIVATE include src)
target_link_libraries(drutacore-rails-request-packet-test PRIVATE drutacore drutacore_impl druta_options)
druta_windows_binary(drutacore-rails-request-packet-test)
add_test(NAME drutacore-rails-request-packet COMMAND drutacore-rails-request-packet-test)
add_executable(drutacore-vbios-image-test tests/vbios_image_test.cpp)
target_include_directories(drutacore-vbios-image-test PRIVATE include src)
target_link_libraries(drutacore-vbios-image-test PRIVATE drutacore drutacore_impl druta_options)
druta_windows_binary(drutacore-vbios-image-test)
add_test(NAME drutacore-vbios-image COMMAND drutacore-vbios-image-test)

add_executable(drutacore-model-inputs-test tests/model_inputs_test.cpp)
target_include_directories(drutacore-model-inputs-test PRIVATE include)
target_link_libraries(drutacore-model-inputs-test PRIVATE drutacore druta_options)
druta_windows_binary(drutacore-model-inputs-test)
add_test(NAME drutacore-model-inputs COMMAND drutacore-model-inputs-test)
add_executable(drutacore-voltage-peers-test tests/voltage_peers_test.cpp)
target_include_directories(drutacore-voltage-peers-test PRIVATE include src)
target_link_libraries(drutacore-voltage-peers-test PRIVATE drutacore drutacore_impl druta_options)
druta_windows_binary(drutacore-voltage-peers-test)
add_test(NAME drutacore-voltage-peers COMMAND drutacore-voltage-peers-test)
