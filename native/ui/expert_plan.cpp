// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "expert_plan.h"
#include "curve_profile.h"
#include "profile_catalog.h"
#include <cmath>
#include <iomanip>
#include <optional>
#include <sstream>
#include <stdexcept>

namespace druta::ui {
namespace {
ProfileJson expert_curve(const ExpertProfile& profile, const LiveData& live, const PlannerApi& api,
                         std::ostringstream& summary) {
    auto document = capture_curve_profile(live); // Validates layout, divisor, identity and raw deltas.
    CurvePlanRequest request;
    request.kind = CurvePlanKind::ramp;
    request.freq_div = live.curve_freq_div;
    request.step_khz = live.curve_step_khz;
    request.max_abs_delta_khz = live.curve_max_abs_delta_khz;
    request.max_rise_khz = live.curve_model_max_rise_khz;
    request.points = live.curve;
    const double cap = profile.deflatten_uv / 1000.0;
    request.cap_mv = cap;
    // For a low-voltage tune the ordinary editor floor can exceed the cap.
    // Move the default band down with the cap in that case.
    const double floor_mv = cap > curve_ramp_floor_default_mv ? curve_ramp_floor_default_mv :
        cap - (curve_cap_default_mv - curve_ramp_floor_default_mv);

    // Back out the original requests before adding the ramp. This is a
    // zero-delta estimate because the driver may propagate adjacent changes.
    std::optional<size_t> anchor;
    for (size_t i = 0; i < request.points.size(); ++i) {
        auto& p = request.points[i];
        p.freq_mhz -= p.delta_khz / (1000.0 * request.freq_div);
        p.delta_khz = 0;
        if (p.volt_mv == cap) {
            if (anchor) throw std::runtime_error("Multiple V/F points have the requested voltage");
            anchor = i;
        } else if (p.volt_mv >= floor_mv && p.volt_mv < cap &&
                   (!request.floor_mv || p.volt_mv < *request.floor_mv)) {
            request.floor_mv = p.volt_mv;
        }
    }
    if (!anchor) throw std::runtime_error("This adapter has no V/F point at the requested de-flatten voltage");
    if (!request.floor_mv) throw std::runtime_error("The requested de-flatten band has no lower V/F point");
    const auto plan = plan_curve(api, request);
    if (!plan.ok) throw std::runtime_error("De-flatten failed. " + plan.message);

    CurveDraft ramp;
    ramp.observe(0, request.points, true, request.freq_div);
    ramp.begin_gesture();
    for (const auto& change : plan.changes) {
        if (!ramp.stage_khz(static_cast<uint32_t>(change.idx), static_cast<double>(change.delta_khz)))
            throw std::runtime_error(ramp.status());
    }
    ramp.end_gesture();

    // Anchor the ramp to the same whole bins as a curve editor adjustment.
    // The editor clamps to its envelope. A portable tune must reject clipping.
    const auto& point = ramp.draft()[*anchor];
    CurveDraft target;
    target.observe(0, ramp.draft(), true, request.freq_div);
    if (!target.stage_frequency_mhz(point.idx, profile.core_mhz, request.step_khz, request.max_abs_delta_khz))
        throw std::runtime_error(target.status());
    const auto& rounded = target.draft()[*anchor];
    if (std::abs(rounded.freq_mhz - profile.core_mhz) > request.step_khz / 2000.0 + 1e-9)
        throw std::runtime_error("Core target is outside this adapter's V/F range");
    const int64_t shift = int64_t(rounded.delta_khz) - point.delta_khz;
    for (size_t i = 0; i < request.points.size(); ++i) {
        const int64_t raw = shift + ramp.draft()[i].delta_khz;
        if (std::abs(raw) > request.max_abs_delta_khz ||
            request.points[i].freq_mhz + static_cast<double>(raw) / (1000.0 * request.freq_div) <= 0)
            throw std::runtime_error("Shifted curve is outside this adapter's V/F range");
        document["points"][i]["delta_khz"] = raw;
    }
    summary << std::setprecision(9) << "Core " << rounded.freq_mhz << " MHz at " << cap
            << " mV (curve estimate, ramp from " << *request.floor_mv << " mV)";
    return document;
}
}

ProfileJson plan_expert_tuning(const ExpertProfile& profile, const LiveData& live, const PlannerApi& api,
                                std::string& summary) {
    summary.clear();
    if (profile.memory_mhz <= 0 || profile.core_mhz <= 0 || profile.power_w <= 0 || profile.deflatten_uv <= 0)
        throw std::runtime_error("Expert profile targets must be positive");
    if (!live.memory_divisor || !*live.memory_divisor || *live.memory_divisor > INT32_MAX / 2u ||
        !live.timing_top_memory_mhz || !*live.timing_top_memory_mhz)
        throw std::runtime_error("True memory clock divisor or highest supported memory clock unavailable");

    // Clock telemetry is in reported MHz. NVML offset units are twice that
    // rate, as in Clocks::mem_offset_scale and the performance-band check.
    const int64_t scale = 2LL * *live.memory_divisor;
    const int64_t offset = profile.memory_mhz * scale - 2LL * *live.timing_top_memory_mhz;
    if (offset < INT32_MIN || offset > INT32_MAX)
        throw std::runtime_error("Memory target cannot be represented in driver units");
    std::ostringstream details;
    auto curve = expert_curve(profile, live, api, details);
    ProfileJson controls = {
        {"power", {{"value", 1000LL * profile.power_w}, {"unit", "mW"}}},
        {"memory", {{"value", offset}, {"unit", "MHz true"}, {"scale", scale}}}
    };
    using Fan = ExpertProfile::Fan;
    auto fan_text = profile.fan_text();
    if (profile.fan != Fan::unchanged) {
        int percent = profile.fan_percent;
        if (profile.fan == Fan::maximum) {
            const auto high = live.controls[static_cast<size_t>(ControlId::fan)].high;
            if (!high || !std::isfinite(*high) || *high <= 0 || *high > 100 || std::trunc(*high) != *high)
                throw std::runtime_error("Maximum manual fan duty unavailable");
            percent = static_cast<int>(*high);
            fan_text += " (" + std::to_string(percent) + "%)";
        }
        controls["fan"] = {{"mode", profile.fan == Fan::automatic ? "auto" : "manual"},
                           {"value", percent}, {"unit", "%"}};
    }
    ProfileJson daily = {{"format", "druta-native-daily"}, {"version", 1},
                         {"target", curve.at("target")}, {"controls", std::move(controls)}};
    auto result = compose_profiles({{"Daily controls", std::move(daily)}, {"Core V/F curve", std::move(curve)}});
    details << ", memory " << profile.memory_mhz << " MHz true (" << std::showpos
            << static_cast<double>(offset) / static_cast<double>(scale) << std::noshowpos
            << " MHz), power limit " << profile.power_w << " W. " << fan_text << ".";
    summary = details.str();
    return result;
}
}
