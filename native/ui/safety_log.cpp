// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "safety_log.h"
#include "clock_monitor_model.h"
#include "session.h"
#include <algorithm>
#include <cstdio>

namespace druta::ui {
namespace {
// About a second each: short enough for a benchmark run, and long enough that a clock
// transition, where the counter lags the target, does not count.
constexpr int gap_reads = 5;
double median(std::vector<double> values) {
    std::sort(values.begin(), values.end());
    const auto middle = values.size() / 2;
    return values.size() % 2 ? values[middle] : (values[middle - 1] + values[middle]) / 2;
}
}
HeadroomNotes ClockGapWatch::feed(const ClockReading& core, const std::string& hint) {
    if (core.stale || (core.available && core.samples == samples_)) return {};
    samples_ = core.available ? core.samples : 0;
    const bool plain = core.verdict == "ok", off = core.verdict == "warn" || core.verdict == "bad";
    // Rows of the older doubled clock have not been shown to differ from it.
    if (!core.available || core.name != "GPC" || core.state != "judged" || core.window.empty() || (!plain && !off)) {
        below_ = plain_ = 0;
        return {};
    }
    const double gap = -median(core.window);
    below_ = off && gap > 0 ? below_ + 1 : 0;
    plain_ = plain ? plain_ + 1 : 0;
    if (below_ >= gap_reads && !warned_) {
        warned_ = true;
        char text[200];
        std::snprintf(text, sizeof(text), "clock check: the GPU runs about %.0f MHz below the %.0f MHz it shows (measured counter, "
                      "%d readings at load). ", gap, core.a_mhz, gap_reads);
        return {{false, text + hint}};
    }
    if (plain_ >= gap_reads && warned_) {
        warned_ = false;
        return {{true, "clock check: the GPU runs the clock it shows again"}};
    }
    return {};
}
std::string clock_gap_hint(std::optional<bool> architecture, bool held) {
    if (!architecture)
        return "The GPU architecture could not be read this time, so headroom may not be applied; it is tried again at the next hold.";
    if (!*architecture)
        return "Druta cannot change this GPU generation's voltage limits, so voltage-limit headroom is not available here.";
    if (held)
        return "Check that the held point is at or below the voltage ceiling and that headroom is on (Clocks menu).";
    return "If the card is at its voltage limit, holding a point with headroom (Clocks menu) usually removes this.";
}
HeadroomNotes SafetyLog::update(const SessionSnapshot& session, bool architecture_read) {
    if (session.generation != generation_) {
        *this = {};
        generation_ = session.generation;
    }
    if (session.opening) return {};
    const auto& data = session.data;
    const auto architecture = architecture_read ? data.hold_headroom_architecture : std::optional<bool>(true);
    auto notes = headroom_marker_notes(marker_, data.tuning.marker, data.hold_headroom_architecture.value_or(true));
    marker_ = data.tuning.marker;
    if (data.clock_monitor)
        for (auto& note : gap_.feed(data.clock_monitor->readings[0], clock_gap_hint(architecture, data.tuning.owned)))
            notes.push_back(std::move(note));
    return notes;
}
}
