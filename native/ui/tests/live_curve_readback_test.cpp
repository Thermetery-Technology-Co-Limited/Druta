/* Druta - Copyright (C) 2026 Thermetery Technology Co Limited
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "tools/live_curve_readback.h"
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace {
using namespace druta::ui;
using namespace druta::ui::live_check;

void check(bool result, const char* message) {
    if (!result) {
        std::fprintf(stderr, "live curve readback: %s\n", message);
        std::exit(1);
    }
}
}

int main() {
    LiveData baseline{};
    baseline.curve_freq_div = 1;
    baseline.curve = {{4, 900.0, 1605.0, 15000}, {5, 906.25, 1605.0, 0}};

    auto restored = baseline;
    restored.curve[1].freq_mhz = 1590.0;
    std::swap(restored.curve[0], restored.curve[1]);
    check(same_curve(baseline, restored, {}, CurveMatch::requests),
          "Core Undo restored the configured rows despite a later evaluated clock change");
    check(!same_curve(baseline, restored), "Evaluated curve drift is still reported");

    restored.curve[0].delta_khz = 15000;
    check(!same_curve(baseline, restored, {}, CurveMatch::requests), "A changed raw delta must fail");
    restored = baseline;
    restored.curve[0].volt_mv += 6.25;
    check(!same_curve(baseline, restored, {}, CurveMatch::requests), "A changed voltage mapping must fail");
    restored = baseline;
    restored.curve[0].idx = 6;
    check(!same_curve(baseline, restored, {}, CurveMatch::requests), "A changed row index must fail");
    restored.curve[0].idx = restored.curve[1].idx;
    check(!same_curve(baseline, restored, {}, CurveMatch::requests), "A duplicate row must fail");
    restored = baseline;
    restored.curve.pop_back();
    check(!same_curve(baseline, restored, {}, CurveMatch::requests), "An incomplete curve must fail");
    restored = baseline;
    restored.curve_freq_div = 2;
    check(!same_curve(baseline, restored, {}, CurveMatch::requests), "A changed frequency divisor must fail");
    restored = baseline;
    restored.curve[0].freq_mhz = std::numeric_limits<double>::infinity();
    check(!same_curve(baseline, restored, {}, CurveMatch::requests), "An invalid frequency sample must fail");
    auto& memory = baseline.controls[static_cast<size_t>(ControlId::memory)];
    memory.availability = Availability::available;
    memory.unit = "MHz true";
    memory.current = 0;
    baseline.curve[0].delta_khz = -15000;
    auto applied = baseline;
    applied.curve[0].freq_mhz += 12.5;
    applied.controls[static_cast<size_t>(ControlId::memory)].current = 1;
    applied.undo_available = true;
    check(memory_profile_matches(baseline, applied, 1, true), "Target memory and signed requests survive drift");
    check(!same_curve(baseline, applied), "Evaluated clock drift remains visible");
    check(!memory_profile_matches(baseline, applied, 2, true), "Incorrect memory target fails");
    check(!memory_profile_matches(baseline, applied, 1, false), "Unexpected Undo owner fails");
    applied.curve[0].delta_khz = 15000;
    check(!memory_profile_matches(baseline, applied, 1, true), "Unexpected signed curve edit fails");
    restored = baseline;
    restored.curve[1].freq_mhz -= 12.5;
    check(memory_profile_matches(baseline, restored, 0, false), "Undo restores requests despite clock drift");
    restored.tuning.owned = true;
    check(!memory_profile_matches(baseline, restored, 0, false), "Residual tuning ownership fails");
    baseline.telemetry_valid = true;
    restored = baseline;
    restored.curve[1].freq_mhz -= 12.5;
    check(control_trial_state(baseline, restored, false), "Operating clock drift allows exact restoration");
    restored.undo_available = true;
    check(!control_trial_state(baseline, restored, false), "Undo left on the stack fails restoration");
    check(control_trial_state(baseline, restored, true), "Applied request owns an Undo entry");
    restored.curve[0].delta_khz += 1;
    check(!control_trial_state(baseline, restored, true), "Unexpected signed request still fails");
    restored = baseline;
    restored.frequency.ownership.recovery = true;
    check(!idle_for_control_trial(restored), "Pending clock recovery blocks a trial");
    restored = baseline;
    restored.telemetry.present |= DC_T_VF_LOCKED;
    restored.telemetry.vf_locked_count = 1;
    check(!idle_for_control_trial(restored), "An external V/F lock blocks a trial");

    PowerPolicy pin{};
    pin.id = 7; pin.binding = "explicit"; pin.state.availability = Availability::available;
    pin.state.current = pin.pinned = 80;
    PowerPolicy derived = pin;
    derived.id = 9; derived.binding = "derived"; derived.pinned.reset();
    baseline.power_policies = {pin, derived};
    restored = baseline;
    restored.power_policies[1].state.current = 90;
    check(same_power_pins(baseline, restored), "Unpinned derived current can follow the board request");
    restored.power_policies[0].state.current = 79;
    check(!same_power_pins(baseline, restored), "Pinned peer readback mismatch fails");
    restored = baseline;
    restored.power_policies[0].pinned.reset();
    check(!same_power_pins(baseline, restored), "Lost pin fails");
    return 0;
}
