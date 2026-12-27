// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "headroom_state.h"
#include <cstdint>

namespace druta::ui {
struct SessionSnapshot;
struct ClockReading;

// One warning when the core has run below the clock it shows for several judged readings in a
// row, one line when it runs the shown clock again.
class ClockGapWatch {
public:
    HeadroomNotes feed(const ClockReading& core, const std::string& hint);
private:
    unsigned samples_ = 0;  // of the reading last seen: each counts once however often the UI redraws it
    int below_ = 0, plain_ = 0;
    bool warned_ = false;
};
// architecture: whether this generation's limits can be raised; unset when it could not be read.
std::string clock_gap_hint(std::optional<bool> architecture, bool held);

// The log lines that follow from the session data rather than from a command.
class SafetyLog {
public:
    // architecture_read: this presentation asks for the generation at all.
    HeadroomNotes update(const SessionSnapshot&, bool architecture_read);
private:
    std::uint64_t generation_ = 0;
    HeadroomMarkerStatus marker_;
    ClockGapWatch gap_;
};
}
