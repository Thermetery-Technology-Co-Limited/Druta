// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <windows.h>
#include <string>

namespace druta::ui {

// This path deliberately uses only Win32 controls. It must work when the
// renderer, GPU backend, or the C++ session has failed.
void install_crash_reporter() noexcept;
bool dispatch_crash_reporter(int argc, wchar_t** argv, int& exit_code) noexcept;
void start_crash_watchdog(HWND window) noexcept;
void crash_reporter_adapter(const std::string& slot, const std::string& name,
                            const std::string& driver) noexcept;
void crash_reporter_selection(const std::string& slot) noexcept;

}
