/* Druta - Copyright (C) 2026 Thermetery Technology Co Limited
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <drutacore/drutacore.h>
#include "curve_planner.h"
#include "i2c_controls.h"
#include "i2c_driver.h"
#include "i2c_route_cache.h"
#include "tuning_actions.h"
#include "frequency_lock.h"
#include "rail_controls.h"
#include "vbios_rail_clamps.h"
#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace druta::ui {
struct TimingViewData;
struct ExpertRequest;
struct ClockMonitorData;
struct ScopedSnapshot;
struct ScopedProfileRequest;
class PolicyAnnotations;
struct PolicyAnnotationEffect;
struct PerfViewModel;
struct PowerArbitrationModel;
struct PowerWeightsData;struct PowerWeightRequest;
struct MaxwellPowerEdit;
struct FirmwareFeedbackEdit;
struct PascalClockTable;
struct VbiosOverrideInventory;
struct PascalClockEdit;
struct PowerIntegralData;
struct PowerIntegralRequest;
struct PowerIntegralKey;
struct VoltagePolicyData;
struct VoltagePolicyRequest;
struct VoltageTablesData;
struct VoltageTableRequest;
struct VoltageTableKey;
struct VoltageLimitsData;
struct VoltageLimitRequest;
struct VoltageLimitKey;
struct TimingEditorRequest;
struct PowerSavingData;struct PowerSavingRequest;struct PowerSavingKey;
struct ClockGatingData;struct ClockGatingRequest;enum class ClockGatingFamily;
enum class ControlId { core, memory, power, fan, boost, count };
enum class Availability { unknown, available, unsupported, transient };
struct ControlState {
    Availability availability = Availability::unknown;
    bool writable = false;
    bool stock_writable = false;
    std::optional<double> current, low, high, stock, step;
    std::string unit, detail;
};
enum class AdvancedKind { clock_domain, nvvdd, msvdd };
struct AdvancedId { AdvancedKind kind = AdvancedKind::clock_domain; uint32_t domain = 0; };
enum class ClockCheck { unavailable, candidate, known_pattern, verified, recovery };
struct AdvancedControl {
    AdvancedId id;
    std::string label;
    ControlState state;
    std::string binding;
    std::optional<ClockCheck> clock_check;
    bool can_verify = false;
    std::string observed_clocks;
    std::optional<uint32_t> observed_private_domain;
    std::string known_clocks;
    bool tested_pattern = false; // usable without a test in this session
};
struct RailId { uint32_t rail = 0; uint32_t field = 0; };
struct RailControl {
    RailId id;
    ControlState state;
    std::optional<double> estimated_base_mv;
    std::string binding;
    bool request_available = false; // Fresh field and unowned rail, independent of the session write gate.
};
// Python apply_vlim with Link ticked: the other field of the same rail, written
// in the same setter call as Command::rail. Value is the request delta in mV.
struct RailPartnerRequest {
    RailId id;
    double value = 0;
    std::string expected_binding;
    std::optional<int64_t> expected_request_raw;
};
// The estimated NVVDD ceiling the user's own requests allow (Python rail_ceiling_mv of
// user_rail_limits): a limit raised for a hold, here or in another window, is taken out.
struct VoltageCeiling {
    double mv = 0;
    std::array<std::int64_t, 3> requested_uv{}; // reliability, alt reliability, overvoltage
};
struct PowerPolicy { uint32_t id = 0; std::string label; bool named_current = false; bool core_current = false; ControlState state; std::string binding; std::optional<uint32_t> channel,policy_type; std::optional<double> observed_amps; std::optional<double> limit_amps; /* effective policy limit (Python limit_ma) */
    std::optional<double> observed_watts, limit_watts; /* the same reading and effective limit of a milliwatt row */
    std::optional<double> pinned; /* this session's pin of the request (Python row["pinned"]), in the row's unit */ };
struct Device { std::string slot, name, uuid; };
struct I2cControlProfile {
    std::string id, label, description;
    bool available = false;
    double step_mv = 0;
    std::vector<double> presets_mv;
};
struct I2cViewData {
    I2cDiscoveryProgress discovery;
    bool available = false, gate = false, verified = false, clock_owned = false;
    uint32_t clock_mhz = 0;
    std::vector<I2cCandidate> candidates;
    std::optional<I2cRoute> selected;
    I2cStatus status;
    std::string message;
    std::vector<I2cControlProfile> control_profiles;
    std::string control_profile;
    I2cFamily family = I2cFamily::mp2888;
    ControllerView controller;
    uint64_t selection_revision = 0;
    bool needs_clock_clamp = true;
    bool captured_preset = false, pending_preset = false;
    std::string preset_preview;
    uint64_t prepared_preset_revision = 0;
};
struct ModelInputInventory;
struct OriginalBoardPowerRange {
    int64_t minimum_mw, maximum_mw;
};
struct LiveData {
    std::optional<OriginalBoardPowerRange> original_board_power_range;
    std::optional<dc_fan_state> fan_requests;
    FrequencyLockData frequency;
    std::shared_ptr<const PowerSavingData> power_saving;
    std::shared_ptr<const ClockGatingData> clock_gating;
    std::shared_ptr<const PerfViewModel> perf_diagnostics;
    std::shared_ptr<const PowerArbitrationModel> power_arbitration;
    std::shared_ptr<const PowerWeightsData> power_weights;
    std::optional<uint32_t> clock_architecture;
    std::shared_ptr<const PascalClockTable> pascal_clocks;
    std::vector<VbiosRailClamps> firmware_rail_clamps;
    std::shared_ptr<const VbiosOverrideInventory> firmware_inventory;
    std::shared_ptr<const ModelInputInventory> model_inputs;
    std::optional<double> inspected_xoc_max_w;
    std::string inspected_xoc_note;
    std::string pascal_clock_status;
    bool pascal_clock_fresh = false;
    Availability pascal_clock_availability = Availability::unknown;
    std::string pascal_clock_original_receipt;
    std::string pascal_clock_active_receipt;
    // Effective NVVDD ceiling reported during the same details refresh as the V/F curve.
    std::optional<double> pascal_p0_nvvdd_effective_mv;
    std::shared_ptr<const PowerIntegralData> power_integral;
    std::shared_ptr<const VoltagePolicyData> voltage_policies;
    std::shared_ptr<const VoltageTablesData> voltage_tables;
    std::shared_ptr<const VoltageLimitsData> voltage_limits;
    // Explicitly captured profile catalog; ordinary polling does not recapture it.
    std::shared_ptr<const ScopedSnapshot> scoped_profiles;
    std::shared_ptr<const ClockMonitorData> clock_monitor;
    // GPU.static mem_div / mem_type from dc_capabilities. Unset divisor means
    // the memory technology is unknown and memory clocks stay in driver units.
    std::optional<uint32_t> memory_divisor;
    std::string memory_type = "unknown";
    // clkdom_is_blackwell and clkdom_pairing (control index -> private domain),
    // paired against the same classified rows the Monitor domain table shows.
    bool clock_domain_requests_only = false;
    std::vector<dc_clkdom_pair> clock_domain_pairs;
    // tuning.headroom: this session's hold raised the voltage limits and the raise is in force.
    TuningState tuning;
    MaxItPlan max_it;
    bool max_it_available = false, reset_controls_available = false, hold_available = false;
    // dc_rails_hold_architecture (Python hold_headroom_architecture): whether this
    // GPU generation has the rail-limit control a hold raises. Unset: not read
    // yet or the architecture could not be read (try again); false also without
    // the export. A later unread answer keeps the last definite one. Read on
    // Classic polls only (set_live_readouts).
    std::optional<bool> hold_headroom_architecture;
    std::shared_ptr<const TimingViewData> timings;
    std::optional<uint32_t> timing_top_memory_mhz;
    I2cViewData i2c;
    dc_gpu_identity identity{};
    dc_telemetry telemetry{};
    bool telemetry_valid = false;
    std::string telemetry_error;
    std::array<ControlState, static_cast<size_t>(ControlId::count)> controls{};
    std::optional<double> nvml_power_min_w, nvml_power_max_w;
    std::optional<double> enforced_power_w;
    std::string xoc_power_range_note;
    // Python native_power_limit_for_ui (W): read on Classic polls only; unset
    // while hidden or after a failed read, which Python shows as unavailable.
    std::optional<double> native_power_limit_w;
    std::vector<AdvancedControl> advanced_controls;
    std::vector<PowerPolicy> power_policies;
    std::vector<RailControl> rail_controls;
    std::optional<VoltageCeiling> nvvdd_ceiling;
    std::optional<dc_rails_caches> rail_getter_cache;
    std::array<uint32_t, DC_RAILS_COUNT> rail_writer_evidence{};
    bool rail_mode_known = false, rail_mode_enabled = false;
    bool rail_writable_known = false, rail_writable = false;
    // Python build_volt_limits_rows / refresh_rail_live display readout: the
    // full read with the detail poll, the state alone on every other poll.
    // Unset without a rail service; a failed read keeps the last one, stale.
    std::optional<std::array<RailReadout, DC_RAILS_COUNT>> rail_readouts;
    std::vector<dc_vf_point> curve;
    dc_vf_layout curve_layout{};
    bool curve_writable = false;
    bool curve_reset_writable = false;
    uint32_t curve_step_khz = 0;
    uint32_t curve_freq_div = 0;
    int64_t curve_max_abs_delta_khz = 0;
    uint32_t curve_model_max_rise_khz = 0; // core software grid-derived bound, 0 when unavailable
    std::string curve_error;
    bool xoc_known = false;
    bool xoc_enabled = false;
    bool connected = false;
    std::string status;
    bool undo_available = false;
    bool undo_metadata_only = false;
    std::string undo_label;
};
// Work the host supplies for the backend thread and the open GPU, for services that
// keep their own state. Returns the result's message, or throws std::exception.
using GpuTask = std::function<std::string(dc_gpu*)>;
struct Command {
    enum class Operation { apply, stock, undo, save_profile, load_profile, apply_curve, reset_curve, set_xoc, set_rail_mode,
        i2c_scan, i2c_select, i2c_gate, i2c_read, i2c_verify, i2c_apply,
        i2c_recipe, i2c_reset, i2c_prepare_profile, i2c_save_profile, i2c_load_profile, i2c_stage_captured, i2c_apply_profile, i2c_release,
        timings_select_helper, timings_read, timings_preview, timings_apply, timings_undo,
        max_it, reset_controls, hold_curve_point, release_hold, save_curve_profile, i2c_zero_nct_outputs,
        prepare_scoped_profile, save_scoped_profile, apply_scoped_profile, refresh_perf_diagnostics,
        frequency_lock_apply, frequency_lock_max, frequency_legacy_p0_max_fan, frequency_lock_release, frequency_lock_refresh,
        timings_preview_batch, timings_apply_batch, timings_restore_initial, timings_save_profile,
        refresh_power_arbitration, power_integral_read, power_integral_apply, power_integral_undo, power_integral_restore, power_integral_save, power_integral_preview_profile, power_integral_apply_profile, power_integral_undo_profile, power_integral_recover_profile,
        voltage_policy_read, voltage_policy_apply, voltage_policy_restore, voltage_policy_undo, voltage_policy_recover, voltage_policy_save,
        preflight_catalog_profile, apply_catalog_profile,
        voltage_tables_read, voltage_tables_apply, voltage_tables_restore, voltage_tables_undo, voltage_tables_recover, voltage_tables_save,
        voltage_limits_read, voltage_limits_apply, voltage_limits_restore, voltage_limits_rom, voltage_limits_undo, voltage_limits_recover, voltage_limits_save,
        timings_capture_p0, timings_release_capture_hold,
        power_saving_read,power_saving_apply,power_saving_undo,power_saving_restore,power_saving_recover,power_saving_release,power_saving_save,
        clock_gating_read,clock_gating_apply,clock_gating_undo,clock_gating_restore,clock_gating_recover,clock_gating_release,clock_gating_save, save_fan_profile,
        power_weights_read,power_weights_preview,power_weights_prepare,power_weights_inspect,
        maxwell_power_read,maxwell_power_preview,
        save_full_profile,timings_forget_helper,
        // Python restore_raised_limits_now and the headroom setting turned off:
        // take this session's hold raise off; the hold stays.
        restore_raised_limits, pascal_clock_read, pascal_clock_prepare, pascal_timing_read,
        verify_clock_offset, restore_clock_test, verify_all_clock_offsets, read_tuning_support, firmware_feedback_preview, gpu_task,
        keep_raised_limits };
    Operation operation = Operation::apply;
    ControlId control = ControlId::memory;
    double value = 0;
    bool enabled = false;
    std::optional<I2cRoute> i2c_route;
    I2cFamily i2c_family = I2cFamily::unknown;
    std::string i2c_recipe, i2c_field;
    bool i2c_full_scan = false;
    uint64_t i2c_selection_revision = 0;
    uint64_t i2c_preset_revision = 0;
    std::wstring profile_path;
    std::shared_ptr<const ScopedProfileRequest> scoped_profile;
    std::shared_ptr<const ProfileJson> catalog_profile;
    bool unattended = false;  // the sign-in profile: nothing is written without a complete Undo point on disk
    std::shared_ptr<const ExpertRequest> expert;
    // Immutable UI-owned display metadata snapshot; never a tuning request.
    std::shared_ptr<const PolicyAnnotations> annotation_snapshot;
    std::shared_ptr<const GpuTask> task;
    std::wstring timing_helper_path;
    std::shared_ptr<const TimingEditorRequest> timing_editor;
    std::string timing_field;
    uint32_t timing_value = 0;
    uint64_t timing_generation = 0;
    bool timing_allow_hold = true;
    int64_t frequency_min_mhz = 0, frequency_max_mhz = 0;
    uint32_t integral_policy = 0, integral_raw = 0;
    bool integral_upper = false;
    std::shared_ptr<const std::vector<PowerIntegralRequest>> integral_requests;
    std::shared_ptr<const std::vector<PowerIntegralKey>> integral_selection;
    std::shared_ptr<const VoltagePolicyRequest> voltage_policy;
    uint32_t saving_families=31,clock_families=15;
    bool saving_lifecycle_release=false;
    std::shared_ptr<const std::vector<PowerSavingRequest>> power_saving_requests;
    std::shared_ptr<const std::vector<PowerSavingKey>> power_saving_selection;
    std::shared_ptr<const std::vector<ClockGatingRequest>> clock_gating_requests;
    std::shared_ptr<const std::vector<ClockGatingFamily>> clock_gating_selection;
    uint32_t voltage_families = 3;
    std::shared_ptr<const std::vector<PowerWeightRequest>> power_weight_requests;
    std::shared_ptr<const MaxwellPowerEdit> maxwell_power_edit;
    std::shared_ptr<const FirmwareFeedbackEdit> firmware_feedback_edit;
    std::string feedback_preview_sha256;
    std::string power_weight_receipt_id;
    std::shared_ptr<const std::vector<PascalClockEdit>> pascal_clock_edits;
    std::shared_ptr<const std::vector<VoltageTableRequest>> voltage_table_requests;
    std::shared_ptr<const std::vector<VoltageTableKey>> voltage_table_selection;
    std::shared_ptr<const std::vector<VoltageLimitRequest>> voltage_limit_requests;
    std::shared_ptr<const std::vector<VoltageLimitKey>> voltage_limit_selection;
    double curve_cap_mv = 1100, curve_floor_mv = 1000;
    uint32_t hold_point_index = 0;
    bool hold_headroom = true;
    double headroom_margin_mv = 25;
    std::optional<AdvancedId> advanced;
    std::optional<uint32_t> power_policy;
    std::optional<RailId> rail;
    // Linked apply only (Operation::apply with rail set): one setter call names both fields.
    std::optional<RailPartnerRequest> rail_partner;
    std::optional<std::string> expected_binding;
    // Comparison-only preconditions for a multi-control transaction, never
    // state to replay. Existing individual commands leave them unset.
    std::optional<int64_t> expected_request_raw;
    std::optional<std::string> expected_power_state;
    std::vector<dc_vf_point> expected_curve;
    std::optional<MaxItPlan> expected_max_it;
    uint32_t expected_curve_freq_div = 0;
    std::vector<dc_vf_delta> curve_deltas;
    std::shared_ptr<const dc_vf_layout> expected_curve_layout;
    bool return_captured_profile = false;
};
// One step of a multi-step action (Reset controls, Max it) as the step itself
// reported it; message already holds the same text.
struct ActionStep { std::string name; bool ok = false; std::string message; };
struct ActionResult {
    bool ok = false;
    bool may_have_changed = false;
    std::string message;
    std::optional<double> requested, readback;
    // Qualified UI effect, not proof of a UI/file commit or GPU mutation.
    std::shared_ptr<const PolicyAnnotationEffect> annotation_effect;
    // Reset controls and Max it: each step in the order it ran.
    std::vector<ActionStep> steps;
    std::shared_ptr<const ProfileJson> captured_profile;
    // Full capture: named currents left out because the driver derived them from the board request.
    std::vector<std::pair<uint32_t, std::string>> omitted_derived_currents;
};
inline bool is_i2c_operation(Command::Operation operation) {
    return (operation >= Command::Operation::i2c_scan && operation <= Command::Operation::i2c_release)
        || operation == Command::Operation::i2c_zero_nct_outputs;
}
inline bool is_auxiliary_operation(Command::Operation op){return op>=Command::Operation::power_saving_read&&op<=Command::Operation::clock_gating_save;}
// Only typed, explicit restoration/recovery may run when telemetry is disconnected.
inline bool is_integral_policy_recovery(Command::Operation op){
 return op==Command::Operation::power_integral_undo || op==Command::Operation::power_integral_restore ||
        op==Command::Operation::power_integral_undo_profile || op==Command::Operation::power_integral_recover_profile ||
        op==Command::Operation::voltage_policy_undo || op==Command::Operation::voltage_policy_recover ||
        op==Command::Operation::voltage_policy_restore;
}
inline bool is_auxiliary_recovery(Command::Operation op){return op==Command::Operation::power_saving_release||op==Command::Operation::power_saving_recover||op==Command::Operation::clock_gating_release||op==Command::Operation::clock_gating_recover;}
inline bool is_frequency_operation(Command::Operation operation) {
    return operation >= Command::Operation::frequency_lock_apply && operation <= Command::Operation::frequency_lock_refresh;
}
inline bool is_timing_operation(Command::Operation operation) {
    return (operation >= Command::Operation::timings_select_helper && operation <= Command::Operation::timings_undo) ||
        (operation >= Command::Operation::timings_preview_batch && operation <= Command::Operation::timings_save_profile) ||
        operation==Command::Operation::timings_capture_p0 || operation==Command::Operation::timings_release_capture_hold ||
        operation==Command::Operation::timings_forget_helper;
}
class IBackend {
public:
    virtual ~IBackend() = default;
    virtual PlannerApi planner_api() const { return {}; }
    // Installed before the worker starts. Only read-only discovery observes
    // cancellation; restoration and hardware writes always finish normally.
    virtual void configure_i2c_discovery(std::function<bool()>, std::function<void(const I2cDiscoveryProgress&)>, const std::wstring&) {}
    virtual void configure_timing_capture_cancellation(std::function<bool()>) {}
    virtual void configure_clock_check_cancellation(std::function<bool()>) {}
    virtual std::vector<Device> enumerate() = 0;
    virtual bool open(const std::string& slot, std::string& error) = 0;
    virtual void close() = 0;
    virtual bool auxiliary_cleanup_needed() const { return false; }
    virtual ActionResult prepare_close() { ActionResult r; r.ok = true; return r; }
    virtual std::optional<I2cViewData> i2c_state() const { return {}; } // worker state only, no hardware reads
    virtual bool maintenance_needed() const { return false; }
    // A timing helper or CUDA worker exit is still unconfirmed. maintenance_needed()
    // includes it, but it is not V/F hold ownership.
    virtual bool timing_exit_pending() const { return false; }
    virtual std::optional<TuningState> tuning_state() const { return {}; }
    virtual std::optional<FrequencyLockData> frequency_state() const { return {}; }
    virtual ActionResult maintain() { ActionResult r; r.ok = true; return r; }
    // Set on the worker before each read: whether the host shows the display-only
    // readouts (Classic). A backend skips their per-poll reads when they are hidden.
    virtual void set_live_readouts(bool) {}
    // Set on the worker before each read: Classic's Power policies section is open.
    // With live readouts shown, a read then re-reads the policy table at most once a
    // second (Python refresh_power_policies, POLICY_REFRESH_S). Read-only.
    virtual void set_policy_readouts(bool) {}
    virtual LiveData read(bool details) = 0;
    virtual LiveData rediscover_capabilities() { return read(true); }
    virtual ActionResult execute(const Command& command) = 0;
};
// markers: tracks voltage limits raised for a hold across a crash. Unset for tools and headless runs.
std::unique_ptr<IBackend> create_core_backend(std::shared_ptr<HeadroomMarkers> markers = {});
}
