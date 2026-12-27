/* Druta - Copyright (C) 2026 Thermetery Technology Co Limited
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "curve_planner.h"
#include "headroom_state.h"
#include <drutacore/drutacore.h>
#include <memory>
#include <string>
#include <vector>

namespace druta::ui {
struct LiveData;
// Only the V/F curve is required. Every other step stands alone: one that this
// card does not offer has no target here and is listed in `unavailable`.
struct MaxItPlan {
    struct Unavailable { std::string step, why; };
    uint32_t fan_percent = 0, board_mw = 0;
    bool curve = false, boost = false, hold = false;
    std::vector<Unavailable> unavailable;
    // board_note names where board_mw came from: the XOC limit, the normal
    // maximum, or a configured request kept because it is already higher.
    // reason refuses the whole action.
    std::string reason, fan_range_note, board_note;
    bool ready() const { return curve && reason.empty(); }
};
MaxItPlan discover_max_it(const LiveData& live, const dc_fan_state& fans, const dc_fan_capabilities& fan_caps,
                          const dc_capabilities* static_caps, uint32_t board_target_mw, bool curve_planner_available);
struct TuningApi {
    decltype(&dc_gpu_lock) lock = nullptr;
    decltype(&dc_gpu_unlock) unlock = nullptr;
    decltype(&dc_gpu_identity_get) identity = nullptr;
    decltype(&dc_gpu_vf_lock_status) vf_status = nullptr;
    decltype(&dc_gpu_clk_lock_status) clock_status = nullptr;
    decltype(&dc_gpu_vf_lock_set) vf_set = nullptr;
    decltype(&dc_gpu_vf_lock_clear) vf_clear = nullptr;
    decltype(&dc_gpu_vf_lock_recovery_pending) recovery_pending = nullptr;
    decltype(&dc_gpu_vf_lock_recover) recover = nullptr;
    decltype(&dc_rails_hold_record_get) headroom_record = nullptr;
    decltype(&dc_rails_hold_apply) headroom_apply = nullptr;
    decltype(&dc_rails_hold_restore) headroom_restore = nullptr;
    decltype(&dc_rails_hold_live_ok) headroom_live = nullptr;
    decltype(&dc_rails_hold_overwritten) headroom_overwritten = nullptr;
    decltype(&dc_rails_limits) limits = nullptr;
    decltype(&dc_rails_initial_get) initial_get = nullptr;
    decltype(&dc_rails_initial_set) initial_set = nullptr;
    // Unset: raises are not tracked across a crash (tests, tools and headless runs).
    std::shared_ptr<HeadroomMarkers> markers;
};
struct TuningResult { bool ok = false; bool may_have_changed = false; std::string message; };
enum class HeadroomApplyOutcome { unverified, skipped_before_writer, no_set_issued, already_sufficient, request_verified };
struct HeadroomApplyEvidence {
    HeadroomApplyOutcome outcome = HeadroomApplyOutcome::unverified;
    uint32_t target_uv = 0;
    double margin_mv = 0;
    std::string detail;
    std::vector<std::string> last_writer_observations;
};
struct TuningState {
    bool owned = false, confirmed = false, headroom = false, recovery = false, tripped = false;
    uint32_t domain = 0, voltage_uv = 0;
    // Last apply on this open handle. Release and Undo only change current ownership.
    std::shared_ptr<const HeadroomApplyEvidence> last_headroom_apply;
    HeadroomMarkerStatus marker;
    bool maintenance_needed() const { return owned || headroom || recovery; }
};
// Writes that can move a held V/F point or its voltage headroom (boost, core and
// clock-domain offsets, voltage offsets, rail limits, the V/F curve, voltage
// tables and limits) wait until the hold is released. Board power, power
// policies, fan and memory offset do not, and stay available during a hold.
inline const char* hold_write_blocker(const TuningState& tuning) {
    return tuning.maintenance_needed()
        ? "Release the V/F hold first. This write can move the held point or its voltage headroom."
        : nullptr;
}
// One instance per opened handle. The caller must serialize calls and keep this object
// alive while state().owned, state().headroom or state().recovery is true.
class TuningActions {
public:
    TuningActions(TuningApi api, dc_gpu* gpu, const dc_gpu_identity& identity);
    CurvePlan prepare_max(const PlannerApi& api, CurvePlanRequest request, bool step_measured) const;
    TuningResult hold(uint32_t domain, uint32_t voltage_uv, bool headroom, double margin_mv, bool xoc,
                      bool allow_skipped_headroom = false);
    TuningResult maintain(); // minimal read/restore work even when the UI is paused
    TuningResult release();
    // Python restore_raised_limits_now: takes this session's headroom raise off
    // on the user's request, with one bounded retry; a hold stays in force.
    TuningResult restore_raised();
    // After a rail read: what a marker left for this card means. True when it changed the captured
    // starting limits, which another running window's raise had been taken for.
    bool check_marker();
    // The user's answer to an earlier session's raise that is still on the card: leave it.
    TuningResult keep_raised();
    TuningState state() const { auto state = state_; state.marker = watch_.status; return state; }
private:
    bool identity_ok();
    bool record(dc_rails_hold_record& out);
    bool restore_headroom(std::string& why, std::string* restored = nullptr);
    bool adopt_foreign_priors();
    TuningApi api_; dc_gpu* gpu_; dc_gpu_identity identity_; TuningState state_{};
    HeadroomWatch watch_;
};
}
