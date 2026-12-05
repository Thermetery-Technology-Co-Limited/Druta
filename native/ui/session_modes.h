// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cwchar>
#include <string>
namespace druta::ui {
// The gate checkboxes (XOC, Rail limits, I2C rail) that were ticked when a
// firmware override handed off to its helper. The helper's GPU restart and the
// fresh process would otherwise start with all of them off.
struct SessionModes {
    bool xoc = false, rail_limits = false, i2c_rail = false;
    bool any() const { return xoc || rail_limits || i2c_rail; }
    bool operator==(const SessionModes& o) const {
        return xoc == o.xoc && rail_limits == o.rail_limits && i2c_rail == o.i2c_rail;
    }
    SessionModes operator|(const SessionModes& o) const {
        return {xoc || o.xoc, rail_limits || o.rail_limits, i2c_rail || o.i2c_rail};
    }
};
inline std::wstring session_mode_arguments(const SessionModes& modes) {
    std::wstring out;
    if (modes.xoc) out += L" --restore-xoc";
    if (modes.rail_limits) out += L" --restore-rail-limits";
    if (modes.i2c_rail) out += L" --restore-i2c-rail";
    return out;
}
// True if the argument names a mode not already set; a repeat is not accepted.
inline bool parse_session_mode_argument(const wchar_t* argument, SessionModes& modes) {
    const auto take = [](bool& flag) { if (flag) return false; flag = true; return true; };
    if (!std::wcscmp(argument, L"--restore-xoc")) return take(modes.xoc);
    if (!std::wcscmp(argument, L"--restore-rail-limits")) return take(modes.rail_limits);
    if (!std::wcscmp(argument, L"--restore-i2c-rail")) return take(modes.i2c_rail);
    return false;
}
}
