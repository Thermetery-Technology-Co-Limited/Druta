/* Druta - Copyright (C) 2026 Thermetery Technology Co Limited
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "backend.h"
#include <drutacore/model_inputs.h>
#include <drutacore/client_power_controller.h>
#include "profile_history.h"
#include "rail_controls.h"
#include "i2c_session.h"
#include "perf_view_model.h"
#include "power_arbitration_service.h"
#include "power_weights_service.h"
#include "power_integral_service.h"
#include "voltage_policy_service.h"
#include "voltage_tables_service.h"
#include "voltage_limits_service.h"
#include "voltage_evidence_provider.h"
#include "power_saving_service.h"
#include "clock_gating_service.h"
namespace druta::ui {
// The core functions the interface calls. Tests inject their own table.
struct CoreApi {
    std::shared_ptr<ProfileHistorySink> history;
    FrequencyLockApi frequency{};
    PerfViewApi perf{};
    PowerArbitrationApi arbitration{};
    PowerWeightsApi power_weights{};
    decltype(&dc_cpc_read_metadata) board_metadata = nullptr;
    decltype(&dc_gpu_vbios_target_bind) clock_bind = nullptr;
    std::function<PowerWeightCapture(dc_gpu*, bool)> pascal_clock_capture;
    std::function<void(const PowerWeightReceipt&, const PowerWeightReceipt&)> replace_pascal_clock_receipt;
    PowerIntegralApi power_integral{};
    VoltagePolicyApi voltage_policy{};
    VoltageTablesApi voltage_tables{};
    VoltageLimitsApi voltage_limits{};
    VoltageEvidenceApi voltage_evidence{};
    decltype(&dc_gpu_model_inputs_get) model_inputs = nullptr;
    PowerSavingApi power_saving{};
    ClockGatingApi clock_gating{};
    TuningApi tuning{};
    // Optional: Python hold_headroom_architecture, read for the Clocks menu only.
    decltype(&dc_rails_hold_architecture) hold_architecture = nullptr;
    decltype(&dc_rl_hold_headroom_ceiling_mv) hold_ceiling = nullptr;
    decltype(&dc_gpu_reset_all) reset_all = nullptr;
    I2cApi i2c{};
    PlannerApi planner{};
    RailApi rails{};
    decltype(&dc_abi_version) abi_version = nullptr;
    decltype(&dc_enumerate_gpus) enumerate = nullptr;
    decltype(&dc_gpu_open) open = nullptr;
    decltype(&dc_gpu_close) close = nullptr;
    decltype(&dc_gpu_identity_get) identity = nullptr;
    decltype(&dc_gpu_read_telemetry) telemetry = nullptr;
    decltype(&dc_clock_domains_classify) clock_classify = nullptr;
    decltype(&dc_gpu_public_clock_readings) public_clocks = nullptr;
    decltype(&dc_gpu_clkdom_measurements) clock_measurements = nullptr;
    std::function<void(unsigned)> clock_test_wait;
    decltype(&dc_gpu_retry_clock_capabilities) clock_retry = nullptr;
    decltype(&dc_gpu_refresh_capabilities) refresh_capabilities = nullptr;
    decltype(&dc_gpu_capabilities_get) capabilities = nullptr;
    decltype(&dc_gpu_clock_offset_range_get) range = nullptr;
    decltype(&dc_gpu_mem_offset_scale) scale = nullptr;
    decltype(&dc_gpu_memory_offset_step_units) step = nullptr;
    decltype(&dc_gpu_clock_step_khz) clock_step = nullptr;
    decltype(&dc_gpu_max_rise_khz) max_rise = nullptr;
    decltype(&dc_gpu_clock_offset_set) set_offset = nullptr;
    decltype(&dc_request_envelopes_get) envelopes = nullptr;
    decltype(&dc_gpu_vf_curve_reset) reset_curve = nullptr;
    decltype(&dc_gpu_vf_delta_snapshot) snapshot = nullptr;
    decltype(&dc_gpu_vf_deltas_apply) apply_deltas = nullptr;
    decltype(&dc_gpu_fan_set) fan_set = nullptr;
    decltype(&dc_gpu_fan_reset) fan_reset = nullptr;
    decltype(&dc_gpu_fan_restore) fan_restore = nullptr;
    decltype(&dc_gpu_voltage_boost_set) boost_set = nullptr;
    decltype(&dc_gpu_fan_state_get) fan_state = nullptr;
    decltype(&dc_gpu_fan_capabilities_get) fan_caps = nullptr;
    decltype(&dc_gpu_voltage_boost_get) boost = nullptr;
    decltype(&dc_gpu_vf_layout) curve_layout = nullptr;
    decltype(&dc_gpu_clkdom_ok) clkdom_ok = nullptr;
    decltype(&dc_gpu_clkdom_layout) clkdom_layout = nullptr;
    decltype(&dc_gpu_clkdom_domains) clkdom_domains = nullptr;
    decltype(&dc_gpu_clkdom_controls_for_ui) clkdom_controls = nullptr;
    decltype(&dc_gpu_clkdom_offset_slider_offered) clkdom_offered = nullptr;
    decltype(&dc_gpu_clkdom_offset_write_capability) clkdom_write_capability = nullptr;
    decltype(&dc_gpu_clkdom_known_offset_pattern) clkdom_known_pattern = nullptr;
    decltype(&dc_gpu_clkdom_control_label) clkdom_label = nullptr;
    decltype(&dc_gpu_clkdom_requests) clkdom_requests = nullptr;
    decltype(&dc_gpu_clkdom_offset_set) clkdom_set = nullptr;
    decltype(&dc_gpu_clkdom_is_blackwell) clkdom_blackwell = nullptr;
    decltype(&dc_gpu_clkdom_pairing) clkdom_pairing = nullptr;
    decltype(&dc_gpu_rail_offset_capability) rail_cap = nullptr;
    decltype(&dc_gpu_rail_offset_read) rail_read = nullptr;
    decltype(&dc_gpu_rail_offset_set) rail_set = nullptr;
    decltype(&dc_gpu_msvdd_offset_reset) msvdd_reset = nullptr;
    decltype(&dc_gpu_msvdd_domains_get) msvdd_domains = nullptr;
    decltype(&dc_cl_error_get) current_limit_error = nullptr;
    decltype(&dc_gpu_clkdom_flags_set) clkdom_flags_set = nullptr;
    decltype(&dc_gpu_clkdom_flags_get) clkdom_flags = nullptr;
    decltype(&dc_gpu_vf_curve_read) curve = nullptr;
    decltype(&dc_gpu_lock) lock = nullptr;
    decltype(&dc_gpu_unlock) unlock = nullptr;
    decltype(&dc_pl_bounds) power_bounds = nullptr;
    decltype(&dc_pl_nvml_bounds) power_nvml_bounds = nullptr;
    decltype(&dc_pl_read_nvml) power_read_nvml = nullptr;
    decltype(&dc_pl_set) power_set = nullptr;
    decltype(&dc_pl_set_nvml) power_set_nvml = nullptr;
    decltype(&dc_pl_message_get) power_message = nullptr;
    decltype(&dc_cl_get_current_limits) current_limits = nullptr;
    decltype(&dc_cpc_live_read) cpc_live_read = nullptr;
    decltype(&dc_cpc_live_state_get) cpc_live_state = nullptr;
    decltype(&dc_cl_power_policies_read) policy_read = nullptr;
    decltype(&dc_cl_set_power_policy) policy_set = nullptr;
    decltype(&dc_pl_stock_power_policy) policy_stock = nullptr;
    decltype(&dc_cl_policy_message_get) policy_message = nullptr;
    decltype(&dc_cl_pins_get) pins_get = nullptr;
    decltype(&dc_cl_pins_set) pins_set = nullptr;
    decltype(&dc_pl_read) power = nullptr;
    decltype(&dc_pl_nvml_constraints_read) power_constraints = nullptr;
    decltype(&dc_pl_enforced_read) enforced_power = nullptr;
    // Python native_power_limit_for_ui: read-only, Classic polls only.
    decltype(&dc_pl_native_power_limit) native_power = nullptr;
};
class TimingCudaProcess;
CoreApi core_api();
std::unique_ptr<IBackend> create_core_backend_for_test(CoreApi api);
std::unique_ptr<IBackend> create_core_backend_for_test(CoreApi api,std::unique_ptr<TimingCudaProcess> workload);
// Fresh paired read-only capture for the explicit transaction/verification hosts.
PowerWeightCapture capture_power_weights_from_core(const std::string& slot,const std::string& uuid,bool registry,bool clock_only=false,bool timing=false,bool board_ceiling=false,bool feedback=false);
}
