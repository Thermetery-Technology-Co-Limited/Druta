// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "app_actions.h"
#include <cstdint>
#include <string>
#include <vector>

namespace druta::ui {
struct SessionSnapshot;

// Capture only the selected, already cached session. No GPU calls, registry
// reads, ROM images, profiles, screenshots or arbitrary local files are copied.
BugReport capture_bug_report(const SessionSnapshot& snapshot, const std::string& windows_version);
// A small uncompressed ZIP so the report works on XP/Vista without a shell,
// external tool or compression DLL. Throws before creating a partial file.
std::vector<std::uint8_t> encode_bug_report_zip(const BugReport& report);
}
