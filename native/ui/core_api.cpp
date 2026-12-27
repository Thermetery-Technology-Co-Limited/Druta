/* Druta - Copyright (C) 2026 Thermetery Technology Co Limited
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "core_client.h"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
namespace druta::ui {
// Every core function the interface may use. Whether the current adapter and
// driver support an operation is a capability the function itself reports.
CoreApi core_api() {
    CoreApi api;
    api.history = make_profile_history_sink();
    api.clock_test_wait = [](unsigned ms) { Sleep(ms); };
    api.power_set_nvml = dc_pl_set_nvml; api.power_nvml_bounds = dc_pl_nvml_bounds;
    api.power_constraints = dc_pl_nvml_constraints_read; api.power_read_nvml = dc_pl_read_nvml;
    api.clock_classify = dc_clock_domains_classify; api.public_clocks = dc_gpu_public_clock_readings;
    api.clock_measurements = dc_gpu_clkdom_measurements; api.clock_retry = dc_gpu_retry_clock_capabilities;
    api.clkdom_write_capability = dc_gpu_clkdom_offset_write_capability;
    api.clkdom_known_pattern = dc_gpu_clkdom_known_offset_pattern;
    api.refresh_capabilities = dc_gpu_refresh_capabilities; api.clock_bind = dc_gpu_vbios_target_bind;
    api.model_inputs = dc_gpu_model_inputs_get; api.board_metadata = dc_cpc_read_metadata;
    api.reset_all = dc_gpu_reset_all; api.hold_architecture = dc_rails_hold_architecture;
    api.hold_ceiling = dc_rl_hold_headroom_ceiling_mv; api.cpc_live_read = dc_cpc_live_read;
    api.cpc_live_state = dc_cpc_live_state_get; api.abi_version = dc_abi_version; api.enumerate = dc_enumerate_gpus;
    api.open = dc_gpu_open; api.close = dc_gpu_close; api.identity = dc_gpu_identity_get;
    api.telemetry = dc_gpu_read_telemetry; api.capabilities = dc_gpu_capabilities_get;
    api.range = dc_gpu_clock_offset_range_get; api.scale = dc_gpu_mem_offset_scale;
    api.step = dc_gpu_memory_offset_step_units; api.set_offset = dc_gpu_clock_offset_set; api.lock = dc_gpu_lock;
    api.unlock = dc_gpu_unlock; api.power_bounds = dc_pl_bounds; api.power_set = dc_pl_set;
    api.power_message = dc_pl_message_get; api.current_limits = dc_cl_get_current_limits;
    api.policy_read = dc_cl_power_policies_read; api.policy_set = dc_cl_set_power_policy;
    api.policy_stock = dc_pl_stock_power_policy;
    api.policy_message = dc_cl_policy_message_get; api.pins_get = dc_cl_pins_get;
    api.current_limit_error = dc_cl_error_get; api.pins_set = dc_cl_pins_set;
    api.envelopes = dc_request_envelopes_get; api.reset_curve = dc_gpu_vf_curve_reset;
    api.clock_step = dc_gpu_clock_step_khz; api.max_rise = dc_gpu_max_rise_khz;
    api.snapshot = dc_gpu_vf_delta_snapshot; api.apply_deltas = dc_gpu_vf_deltas_apply;
    api.fan_set = dc_gpu_fan_set; api.fan_reset = dc_gpu_fan_reset; api.fan_restore = dc_gpu_fan_restore;
    api.boost_set = dc_gpu_voltage_boost_set; api.fan_state = dc_gpu_fan_state_get;
    api.fan_caps = dc_gpu_fan_capabilities_get; api.boost = dc_gpu_voltage_boost_get;
    api.clkdom_ok = dc_gpu_clkdom_ok; api.clkdom_layout = dc_gpu_clkdom_layout;
    api.clkdom_domains = dc_gpu_clkdom_domains; api.clkdom_controls = dc_gpu_clkdom_controls_for_ui;
    api.clkdom_offered = dc_gpu_clkdom_offset_slider_offered; api.clkdom_label = dc_gpu_clkdom_control_label;
    api.clkdom_requests = dc_gpu_clkdom_requests; api.clkdom_set = dc_gpu_clkdom_offset_set;
    api.clkdom_blackwell = dc_gpu_clkdom_is_blackwell; api.clkdom_pairing = dc_gpu_clkdom_pairing;
    api.rail_cap = dc_gpu_rail_offset_capability; api.rail_read = dc_gpu_rail_offset_read;
    api.rail_set = dc_gpu_rail_offset_set; api.msvdd_reset = dc_gpu_msvdd_offset_reset;
    api.msvdd_domains = dc_gpu_msvdd_domains_get; api.clkdom_flags_set = dc_gpu_clkdom_flags_set;
    api.clkdom_flags = dc_gpu_clkdom_flags_get; api.curve_layout = dc_gpu_vf_layout;
    api.curve = dc_gpu_vf_curve_read; api.power = dc_pl_read; api.enforced_power = dc_pl_enforced_read;
    api.native_power = dc_pl_native_power_limit;

    api.rails.writer_evidence = dc_rails_writer_evidence_get; api.rails.lock = dc_gpu_lock;
    api.rails.unlock = dc_gpu_unlock; api.rails.identity = dc_gpu_identity_get; api.rails.limits = dc_rails_limits;
    api.rails.fields = dc_rails_limit_fields; api.rails.profile = dc_rails_profile;
    api.rails.initial = dc_rails_initial_get; api.rails.hold = dc_rails_hold_record_get;
    api.rails.trace_size = dc_rails_setter_trace_size; api.rails.set_raw = dc_rails_set_limits_raw;
    api.rails.reset = dc_rails_reset_limits; api.rails.state = dc_rails_state;

    api.frequency.lock = dc_gpu_lock; api.frequency.unlock = dc_gpu_unlock;
    api.frequency.identity = dc_gpu_identity_get; api.frequency.architecture = dc_gpu_architecture;
    api.frequency.export_address = dc_export_address; api.frequency.capabilities = dc_gpu_capabilities_get;
    api.frequency.lockable_clocks = dc_gpu_lockable_clocks; api.frequency.clock_status = dc_gpu_clk_lock_status;
    api.frequency.clocks_lock = dc_gpu_clocks_lock; api.frequency.last_lock = dc_gpu_clocks_last_lock;
    api.frequency.clocks_reset = dc_gpu_clocks_reset; api.frequency.legacy_supported = dc_legacy_p0_supported;
    api.frequency.legacy_owned = dc_legacy_p0_owned; api.frequency.legacy_hold = dc_legacy_p0_hold;
    api.frequency.legacy_release = dc_legacy_p0_release;

    api.perf.identity = dc_gpu_identity_get; api.perf.read_group = dc_perf_read_group;

    api.arbitration.identity = dc_gpu_identity_get; api.arbitration.lock = dc_gpu_lock;
    api.arbitration.unlock = dc_gpu_unlock; api.arbitration.max_words = dc_cl_max_words;
    api.arbitration.policy_table = dc_cl_policy_table; api.arbitration.table_get = dc_cl_table_get;
    api.arbitration.geometry = dc_power_arbitration_geometry; api.arbitration.decode = dc_power_arbitration_decode;
    api.arbitration.reset_transport = dc_rm_transport_reset;

    api.power_integral.identity = dc_gpu_identity_get; api.power_integral.lock = dc_gpu_lock;
    api.power_integral.unlock = dc_gpu_unlock; api.power_integral.target_bind = dc_gpu_target_bind;
    api.power_integral.probe_architecture = dc_perf_probe_architecture; api.power_integral.abi = dc_cl_abi;
    api.power_integral.rm = dc_cl_rm; api.power_integral.legacy_board_info = dc_cl_legacy_board_info;
    api.power_integral.legacy_feedback = dc_cl_legacy_feedback_read;
    api.power_integral.transport_reset = dc_rm_transport_reset;
    api.power_integral.policy_mask_set = dc_cl_policy_mask_set;
    api.power_integral.decode = dc_power_arbitration_decode;

    api.voltage_policy.identity = dc_gpu_identity_get; api.voltage_policy.bind = dc_gpu_target_bind;
    api.voltage_policy.architecture_supported = dc_perf_probe_architecture;
    api.voltage_policy.transport = dc_perf_transport; api.voltage_policy.escape = dc_rm_escape_raw;
    api.voltage_policy.reset_transport = dc_rm_transport_reset; api.voltage_policy.lock = dc_gpu_lock;
    api.voltage_policy.unlock = dc_gpu_unlock;
    api.power_saving.transport = api.voltage_policy;
    api.clock_gating.transport = api.voltage_policy;
    api.voltage_tables.transport = api.voltage_policy;
    api.voltage_limits.transport = api.voltage_policy;
    api.voltage_evidence.target = api.voltage_policy;

    api.clock_gating.timing_power_transport = dc_rm_power_transport;

    api.voltage_tables.rails_blocks = dc_rails_blocks; api.voltage_tables.rails_state = dc_rails_state;
    api.voltage_tables.rails_deltas = dc_rails_deltas; api.voltage_tables.rails_refresh = dc_rails_refresh;
    api.voltage_tables.boost = dc_gpu_voltage_boost_get;
    api.voltage_tables.interface_present = dc_nvapi_interface_present;
    api.voltage_tables.public_set = [](dc_gpu* gpu, uint8_t* bytes, size_t length, int32_t& status, dc_error& error) {
        return dc_rails_request_packet_set(gpu, bytes, length, &status, &error);
    };

    api.voltage_limits.interface_present = dc_nvapi_interface_present;

    api.voltage_evidence.image = dc_gpu_vbios_image_get; api.voltage_evidence.peers = dc_voltage_peers_read;
    api.voltage_evidence.sha256 = dc_sha256_hex; api.voltage_evidence.blocks = dc_rails_blocks;
    api.voltage_evidence.state = dc_rails_state; api.voltage_evidence.deltas = dc_rails_deltas;
    api.voltage_evidence.caches = dc_rails_caches_get; api.voltage_evidence.refresh = dc_rails_refresh;
    api.voltage_evidence.interface_present = dc_nvapi_interface_present;

    api.planner.hard_deflatten = dc_vfp_compute_hard_deflatten; api.planner.deflatten = dc_vfp_compute_deflatten;
    api.planner.ramp = dc_vfp_compute_ramp; api.planner.rephase = dc_vfp_compute_rephase;
    api.planner.predict = dc_vfp_predict_curve;

    api.tuning.lock = dc_gpu_lock; api.tuning.unlock = dc_gpu_unlock; api.tuning.identity = dc_gpu_identity_get;
    api.tuning.vf_status = dc_gpu_vf_lock_status; api.tuning.clock_status = dc_gpu_clk_lock_status;
    api.tuning.vf_set = dc_gpu_vf_lock_set; api.tuning.vf_clear = dc_gpu_vf_lock_clear;
    api.tuning.recovery_pending = dc_gpu_vf_lock_recovery_pending; api.tuning.recover = dc_gpu_vf_lock_recover;
    api.tuning.headroom_record = dc_rails_hold_record_get; api.tuning.headroom_apply = dc_rails_hold_apply;
    api.tuning.headroom_restore = dc_rails_hold_restore; api.tuning.headroom_live = dc_rails_hold_live_ok;
    api.tuning.headroom_overwritten = dc_rails_hold_overwritten; api.tuning.limits = dc_rails_limits;
    api.tuning.initial_get = dc_rails_initial_get; api.tuning.initial_set = dc_rails_initial_set;

    api.i2c.identity = dc_gpu_identity_get; api.i2c.read = dc_i2c_read; api.i2c.write = dc_i2c_write;
    api.i2c.read_bytes = dc_i2c_read_bytes; api.i2c.controller_write = dc_i2c_controller_write;
    api.i2c.architecture = dc_gpu_architecture; api.i2c.flags = dc_gpu_clkdom_flags_get; api.i2c.lock = dc_gpu_lock;
    api.i2c.unlock = dc_gpu_unlock; api.i2c.clocks = dc_gpu_lockable_clocks; api.i2c.clamp = dc_gpu_clocks_lock;
    api.i2c.release = dc_gpu_clocks_reset; api.i2c.clock_status = dc_gpu_clk_lock_status;
    api.i2c.vf_status = dc_gpu_vf_lock_status; api.i2c.telemetry = dc_gpu_read_telemetry;

    api.i2c.verify_hold.architecture = dc_gpu_architecture; api.i2c.verify_hold.vf_status = dc_gpu_vf_lock_status;
    api.i2c.verify_hold.clock_status = dc_gpu_clk_lock_status;
    api.i2c.verify_hold.vf_entry = dc_gpu_vf_lock_entry_get; api.i2c.verify_hold.vf_set = dc_gpu_vf_lock_set;
    api.i2c.verify_hold.vf_pending = dc_gpu_vf_lock_recovery_pending;
    api.i2c.verify_hold.vf_recovery_get = dc_gpu_vf_lock_recovery_get;
    api.i2c.verify_hold.vf_recovery_set = dc_gpu_vf_lock_recovery_set;
    api.i2c.verify_hold.vf_recover = dc_gpu_vf_lock_recover; api.i2c.verify_hold.curve = dc_gpu_vf_curve_read;
    api.i2c.verify_hold.vcore = dc_gpu_read_vcore_mv; api.i2c.verify_hold.legacy_supported = dc_legacy_p0_supported;
    api.i2c.verify_hold.legacy_owned = dc_legacy_p0_owned;
    api.i2c.verify_hold.legacy_request = dc_legacy_p0_request;
    api.i2c.verify_hold.legacy_release = dc_legacy_p0_release;
    api.i2c.verify_hold.telemetry = dc_gpu_read_telemetry;
    return api;
}
}
