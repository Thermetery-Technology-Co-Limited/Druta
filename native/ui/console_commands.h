// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <string>
#include <vector>
namespace druta::ui {
// The commands that work when the window cannot be used:
//   --help, --version, --list-gpus, --restart-gpu SLOT
// arguments[0] is the program. False when the command line names none of them.
bool dispatch_console_command(const std::vector<std::wstring>& arguments, bool administrator, int& exit_code);
std::string usage_text();
}
