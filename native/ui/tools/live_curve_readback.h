/* Druta - Copyright (C) 2026 Thermetery Technology Co Limited
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "backend.h"
#include <cmath>
#include <map>
#include <optional>
#include <utility>

namespace druta::ui::live_check {

enum class CurveMatch { evaluated, requests };
struct CurveRow { double voltage; std::int64_t frequency_minus_delta_khz; std::int32_t delta; };

inline bool curve_signature(const LiveData& d, std::map<uint32_t, CurveRow>& out) {
    if (!d.curve_freq_div || !d.curve_error.empty() || d.curve.empty() || d.curve.size() > DC_VFP_POINTS) return false;
    for (const auto& p : d.curve) {
        const double khz = p.freq_mhz * 1000.0 * d.curve_freq_div;
        if (!std::isfinite(p.volt_mv) || !std::isfinite(khz) || khz < 0 || khz > UINT32_MAX ||
            std::abs(khz - std::round(khz)) > 0.000001) return false;
        const auto frequency_minus_delta = static_cast<std::int64_t>(std::llround(khz)) - p.delta_khz;
        if (!out.emplace(p.idx, CurveRow{p.volt_mv, frequency_minus_delta, p.delta_khz}).second) return false;
    }
    return true;
}

inline bool same_curve(const LiveData& before, const LiveData& after,
                       std::optional<std::pair<uint32_t, int32_t>> edit = {},
                       CurveMatch scope = CurveMatch::evaluated) {
    std::map<uint32_t, CurveRow> a, b;
    if (before.curve_freq_div != after.curve_freq_div || !curve_signature(before, a) ||
        !curve_signature(after, b) || a.size() != b.size()) return false;
    for (const auto& entry : a) {
        const auto it = b.find(entry.first);
        const auto expected = edit && edit->first == entry.first ? edit->second : entry.second.delta;
        if (it == b.end() || it->second.voltage != entry.second.voltage || it->second.delta != expected ||
            (scope == CurveMatch::evaluated && it->second.frequency_minus_delta_khz != entry.second.frequency_minus_delta_khz))
            return false;
    }
    return true;
}

inline bool idle_for_control_trial(const LiveData& d) {
    return !d.tuning.maintenance_needed() && !d.frequency.ownership.needs_cleanup() && !d.i2c.clock_owned &&
        (!(d.telemetry.present & DC_T_VF_LOCKED) || !d.telemetry.vf_locked_count) &&
        (!(d.telemetry.present & DC_T_CLK_LOCK) || (!d.telemetry.clk_lock_min_mhz && !d.telemetry.clk_lock_max_mhz));
}

inline bool control_trial_state(const LiveData& before, const LiveData& sample, bool expect_undo) {
    return sample.telemetry_valid && idle_for_control_trial(sample) && sample.undo_available == expect_undo &&
        !sample.undo_metadata_only && same_curve(before, sample, {}, CurveMatch::requests);
}

// Board power can change unpinned driver-derived requests. Compare row identities,
// explicit pins and each pinned request, excluding observed currents and wattages.
inline bool same_power_pins(const LiveData& before, const LiveData& sample) {
    using Pin = std::pair<std::string, std::optional<double>>;
    const auto collect = [](const LiveData& data, std::map<uint32_t, Pin>& pins) {
        for (const auto& row : data.power_policies) {
            if (row.state.availability != Availability::available || row.binding.empty() ||
                (row.pinned && (!std::isfinite(*row.pinned) || row.state.current != row.pinned)) ||
                !pins.emplace(row.id, Pin{row.binding, row.pinned}).second) return false;
        }
        return true;
    };
    std::map<uint32_t, Pin> original, current;
    return collect(before, original) && collect(sample, current) && original == current;
}

// A memory-only daily profile owns one session Undo entry while applied.
inline bool memory_profile_matches(const LiveData& before, const LiveData& sample,
                                   double expected_mhz, bool expect_undo) {
    const auto index = static_cast<size_t>(ControlId::memory);
    const auto& memory = sample.controls[index];
    return memory.availability == Availability::available && memory.unit == before.controls[index].unit &&
        memory.current && *memory.current == expected_mhz && sample.undo_available == expect_undo &&
        !sample.tuning.maintenance_needed() && !sample.frequency.ownership.needs_cleanup() &&
        !sample.i2c.clock_owned && same_curve(before, sample, {}, CurveMatch::requests);
}

} // namespace druta::ui::live_check
