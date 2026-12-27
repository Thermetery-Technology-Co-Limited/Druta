// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "profile_io.h"
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>

namespace druta::ui {
// Files that outlive a crash name the Druta process that wrote them: its PID and
// creation time (Windows FILETIME ticks), so a reused PID is not taken for it.
struct ProcessStart {
    enum class State { gone, unknown, known } state = State::gone;  // unknown: it runs, but cannot be queried
    std::int64_t ticks = 0;
};
struct ProcessQueries {
    std::uint32_t self = 0;
    std::function<ProcessStart(std::uint32_t pid)> start;
    std::function<std::int64_t()> boot_ticks;  // when this boot began
};
ProcessQueries windows_processes();

enum class OwnerState { self, alive, dead };
ProfileJson current_owner(const ProcessQueries&);
// A missing or malformed owner cannot be tied to a running window: dead. A process whose
// creation time can be read is decisive, whatever the clock says. Only one that cannot be
// queried is judged by its stored creation time: before this boot it is dead, else alive.
OwnerState owner_state(const ProfileJson& owner, const ProcessQueries&);

inline constexpr wchar_t druta_window_class[] = L"DrutaNativePreview";
// Other processes with a window of this program, and processes of the Python app, on any card.
// Not this program's helpers without a window. nullopt when unknown.
std::optional<unsigned> other_druta_windows();

// %LOCALAPPDATA%\Druta. Empty when Windows does not give the folder.
std::filesystem::path local_state_directory();

struct FileOutcome { bool ok = false; std::string message; };
// Flushed, then moved into place in one step. `exclusive` never replaces an existing file:
// Windows refuses the move and `exists` is set. Creates the folder. Throws std::runtime_error.
void write_state_file(const std::filesystem::path&, const std::string& text, bool exclusive = false,
                      bool* exists = nullptr);
// Python's reader keeps the last of duplicate keys and refuses a byte order mark.
// nullopt when there is no such file. Throws InvalidStateFile for other content than a JSON
// object, any other std::runtime_error when the file could not be read this time.
struct InvalidStateFile : std::runtime_error { using std::runtime_error::runtime_error; };
std::optional<ProfileJson> read_state_file(const std::filesystem::path&);
}
