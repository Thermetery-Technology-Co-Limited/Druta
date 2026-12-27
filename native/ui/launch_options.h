// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "session_modes.h"
#include "ui_view.h"
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
namespace druta::ui {
struct LaunchOptions {
    int width = 0, height = 0;
    float scale = 0;
    std::wstring smoke_dir, capture, recovery_receipt, restart_instance;
    bool recovery_helper = false, restart_child = false;
    uint32_t parent_pid = 0;
    std::string slot, expected_uuid, weight_result;
    Page page = Page::daily;
    std::optional<Presentation> presentation;
    bool preview = false, startup_profile = false, elevation_attempted = false;
    SessionModes restore_modes; // gates to turn back on after a firmware override
};
// Splits a command line, the program first. "--core VALUE" is dropped: sign-in
// tasks and shortcuts made by versions with a separate core DLL carry it.
std::vector<std::wstring> launch_arguments(const wchar_t* command_line);
// arguments[0] is the program. False for anything unknown, malformed or incompatible.
bool parse_launch_options(const std::vector<std::wstring>& arguments, LaunchOptions& options);
}
