// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// Reuse the injected CoreApi fixture. No DLL, helper or device is opened.
#define main established_core_fixture_entry
#include "core_client_test.cpp"
#undef main
#include "expert_request.h"
#include "profile_catalog.h"
#include <filesystem>
#include <fstream>
#include <limits>

namespace {
constexpr char slot[] = "0000:02:00.0";
uint16_t live_device = 0x1B02;
uint32_t top_clock = 5702;
int fan_writes = 0, backups = 0;
double voltage_point = 1093.75;

dc_status DC_CALL expert_identity(const dc_gpu* gpu, dc_gpu_identity* id) {
    const auto status = effect_identity(gpu, id);
    id->nvapi_handle = 77;
    id->nvml_has_devid = 1;
    id->nvml_devid = id->nvapi_devid = live_device;
    std::memcpy(id->name, "Fixture GPU", sizeof("Fixture GPU"));
    return status;
}
dc_status DC_CALL expert_caps(dc_gpu* gpu, dc_capabilities* caps) {
    const auto status = memory_capabilities(gpu, caps);
    if (status != DC_OK) return status;
    std::memcpy(caps->mem_type, "GDDR5X", sizeof("GDDR5X"));
    caps->mem_clock_count = 3;
    caps->mem_clocks[0] = 405; caps->mem_clocks[1] = top_clock; caps->mem_clocks[2] = 5508;
    return DC_OK;
}
dc_status DC_CALL true_scale(dc_gpu*, dc_mem_offset_scale* out) {
    out->scale = 8;
    std::memcpy(out->unit, "MHz true", sizeof("MHz true"));
    return DC_OK;
}
dc_status DC_CALL expert_memory(dc_gpu*, uint32_t type, double target, int32_t preserve, dc_outcome* out) {
    CHECK(type == 2 && preserve == 1);
    ++writes;
    current = static_cast<int>(target * 8);
    out->ok = 1;
    return DC_OK;
}
dc_status DC_CALL expert_fan(dc_gpu* gpu, int32_t value, dc_outcome* out) {
    ++fan_writes;
    return fan_set(gpu, value, out);
}
dc_status DC_CALL expert_points(dc_gpu* gpu, dc_vf_curve* curve) {
    auto status = curve_read(gpu, curve);
    if (status != DC_OK) return status;
    curve->points[0] = {3, 1000, 1900 + delta / 2000.0, delta};
    curve->points[1] = {4, voltage_point, 1900 + delta2 / 2000.0, delta2};
    return DC_OK;
}
dc_status DC_CALL expert_ramp(const dc_vf_point* points, size_t n, const dc_vfp_num* floor,
                              const dc_vfp_num* cap, const dc_vfp_num*, const dc_vfp_num* grid, dc_vfp_ramp* out) {
    CHECK(n == 2 && floor->f == 1000 && cap->f == voltage_point && grid->i == 12500);
    CHECK(points[0].freq_mhz == 1900 && points[1].freq_mhz == 1900);
    out->change_count = 1;
    out->changes[0].idx = points[1].idx;
    out->changes[0].pos = 1;
    out->changes[0].delta_khz = *grid;
    return DC_OK;
}
int mutations() {
    return writes + curve_writes + power_writes + fan_writes + boost_writes + advanced_writes +
           rail_set_calls + policy_writes + pin_writes;
}
CoreApi expert_api() {
    auto a = api();
    a.identity = expert_identity; a.lock = lock_gpu; a.unlock = unlock_gpu;
    a.capabilities = expert_caps; a.scale = true_scale; a.set_offset = expert_memory;
    a.curve = expert_points; a.max_rise = model_rise;
    a.planner.ramp = expert_ramp; a.planner.predict = test_predict;
    a.fan_set = expert_fan;
    a.power = power_read; a.power_bounds = bounds; a.power_set = power_set; a.power_message = message;
    a.policy_read = policies; a.policy_set = policy_set; a.policy_message = message;
    a.pins_get = pins_get; a.pins_set = pins_set;
    a.clkdom_flags = flags_get; a.clkdom_flags_set = flags_set;
    a.clkdom_ok = dom_ok; a.clkdom_layout = dom_layout; a.clkdom_domains = dom_list;
    a.rail_cap = rail_cap; a.rail_read = rail_read; a.rail_set = rail_set;
    a.history = std::make_shared<ProfileHistorySink>();
    a.history->save = [](const std::string&, const ProfileJson& document) {
        CHECK(board == 200000 && current == 40 && fan_level == 40 && !delta && !delta2);
        CHECK(inspect_profile(document).valid);
        ++backups;
    };
    return a;
}
void expect_success(const ActionResult& result) {
    if (!result.ok) std::fprintf(stderr, "Unexpected expert profile refusal: %s\n", result.message.c_str());
    CHECK(result.ok);
}
void exercise(const ExpertProfile& profile, bool mismatch) {
    live_device = mismatch ? 0x4321 : 0x1B02;
    auto client = create_core_backend_for_test(expert_api());
    std::string error;
    CHECK(client->open(slot, error));
    ExpertRequest target{profile, 1, slot, "GPU-A", live_device, false};
    Command preflight;
    preflight.operation = Command::Operation::preflight_catalog_profile;
    preflight.expert = std::make_shared<const ExpertRequest>(target);
    preflight.return_captured_profile = true;
    const int prior = mutations(), prior_backups = backups;
    auto refused = [&](const Command& request) {
        auto result = client->execute(request);
        CHECK(!result.ok && !result.may_have_changed && !result.captured_profile);
        CHECK(mutations() == prior && backups == prior_backups);
    };
    refused(preflight); // Opening the session leaves XOC off.
    Command xoc;
    xoc.operation = Command::Operation::set_xoc; xoc.enabled = true;
    expect_success(client->execute(xoc));
    if (mismatch) {
        refused(preflight);
        target.override_mismatch = true;
        preflight.expert = std::make_shared<const ExpertRequest>(target);
    }
    // An override must never bypass missing hardware capabilities.
    xoc_live = false; refused(preflight); xoc_live = true;
    mem_high = 1000; refused(preflight); mem_high = 2000;
    rail_raw[0] = 15000; refused(preflight); rail_raw[0] = 0;
    memory_caps_fail = 1; // A transient read can recover within preflight.
    const auto plan = client->execute(preflight);
    expect_success(plan);
    CHECK(plan.captured_profile && !plan.may_have_changed && !memory_caps_fail);
    CHECK(mutations() == prior && backups == prior_backups);
    if (!plan.captured_profile) return;
    Command apply;
    apply.operation = Command::Operation::apply_catalog_profile;
    apply.expert = preflight.expert;
    refused(apply); // No reviewed plan.
    apply.catalog_profile = plan.captured_profile;
    changed_id = true; refused(apply); changed_id = false;
    ++live_device; refused(apply); --live_device;
    ++top_clock; refused(apply); --top_clock;
    xoc_flag = 0; refused(apply); xoc_flag = 1;
    rail_raw[0] = -5000; refused(apply); rail_raw[0] = 0;
    if (mismatch) {
        auto unapproved = apply;
        target.override_mismatch = false;
        unapproved.expert = std::make_shared<const ExpertRequest>(target);
        refused(unapproved);
    }
    const auto applied = client->execute(apply);
    expect_success(applied);
    CHECK(applied.may_have_changed && backups == prior_backups + 1);
    CHECK(board == 1999000 && last_power_xoc == 1 && current == 1396 && fan_level == 100 && !fan_auto);
    CHECK(delta == 325000 && delta2 == 350000 && !advanced_writes && !rail_set_calls && !boost_writes);
    Command undo;
    undo.operation = Command::Operation::undo;
    expect_success(client->execute(undo));
    CHECK(board == 200000 && current == 40 && fan_level == 40 && !fan_auto && !delta && !delta2);
    CHECK(!client->read(false).undo_available && backups == prior_backups + 1);
    client->close();
}

// Equal absolute limits need different signed requests when the adapter
// reports different references. Voltage telemetry is not the write target.
double alternate_base = 1112.5;
bool fail_one_read = false;
dc_status DC_CALL expert_limits(dc_gpu* gpu, dc_rails_limit_set* out) {
    if (fail_one_read) {
        fail_one_read = false;
        return DC_E_UNAVAILABLE;
    }
    const auto status = rail_limits(gpu, out);
    out->rails[0].base[0] = 1093.75;
    out->rails[0].base[1] = alternate_base;
    return status;
}
void exercise_limits(const ExpertProfile& profile) {
    live_device = 0x1B02;
    voltage_point = 1100;
    auto a = expert_api();
    a.rails.lock = lock_gpu; a.rails.unlock = unlock_gpu; a.rails.identity = expert_identity;
    a.rails.limits = expert_limits; a.rails.fields = rail_fields; a.rails.initial = rail_initial;
    a.rails.hold = rail_hold; a.rails.set_raw = rail_raw_set;
    if (profile.rail_only) {
        a.planner.ramp = nullptr; // Independent of clock tuning and fan support.
        a.fan_caps = nullptr;
    }
    auto client = create_core_backend_for_test(a);
    std::string error;
    CHECK(client->open(slot, error));
    Command gate;
    if (profile.xoc) {
        gate.operation = Command::Operation::set_xoc;
        gate.enabled = true;
        expect_success(client->execute(gate));
    }
    Command preflight;
    preflight.operation = Command::Operation::preflight_catalog_profile;
    preflight.expert = std::make_shared<const ExpertRequest>(ExpertRequest{profile, 1, slot, "GPU-A", live_device});
    preflight.return_captured_profile = true;
    const int prior = mutations(), prior_rails = rail_set_calls, prior_backups = backups;
    const auto refused = [&](const Command& request) {
        const auto result = client->execute(request);
        CHECK(!result.ok && !result.may_have_changed && !result.captured_profile);
        CHECK(mutations() == prior && backups == prior_backups);
    };
    refused(preflight);
    gate.operation = Command::Operation::set_rail_mode;
    gate.enabled = true;
    expect_success(client->execute(gate));
    rail_failed_index = 0; refused(preflight); // No NVVDD.
    rail_failed_index = 1; // Missing MSVDD must not gate NVVDD.
    rail_held = 0; refused(preflight); rail_held = -1;
    fail_one_read = true;
    const auto plan = client->execute(preflight);
    expect_success(plan);
    CHECK(!fail_one_read && !plan.may_have_changed && plan.captured_profile);
    CHECK(plan.message.find("Vrel 1100 mV") != std::string::npos && plan.message.find("Alt-rel 1100 mV") != std::string::npos);
    if (!profile.rail_only) CHECK(plan.message.find("2062.5 MHz at 1100 mV") != std::string::npos);
    CHECK(mutations() == prior && backups == prior_backups);
    if (!plan.captured_profile) return;
    Command apply;
    apply.operation = Command::Operation::apply_catalog_profile;
    apply.expert = preflight.expert;
    apply.catalog_profile = plan.captured_profile;
    gate.enabled = false;
    expect_success(client->execute(gate)); refused(apply);
    gate.enabled = true;
    expect_success(client->execute(gate));
    alternate_base = std::numeric_limits<double>::quiet_NaN(); refused(apply); // Stale Alt-rel.
    alternate_base = 1100; refused(apply); // Different but valid base after review.
    alternate_base = 1112.5;
    const auto applied = client->execute(apply);
    expect_success(applied);
    CHECK(applied.may_have_changed && backups == prior_backups + 1);
    CHECK(rail_set_calls == prior_rails + 1 && rail_set_last_count == 2);
    CHECK(raw_limits[0][0] == 6250 && raw_limits[0][1] == -12500);
    CHECK(raw_limits[0][2] == 300 && raw_limits[0][3] == 400);
    CHECK(raw_limits[1][0] == 500 && raw_limits[1][1] == 600 && raw_limits[1][2] == 700 && raw_limits[1][3] == 800);
    CHECK(!advanced_writes && !boost_writes);
    if (profile.rail_only) CHECK(mutations() - prior == rail_set_calls - prior_rails);
    else CHECK(board == 1999000 && current == 1396 && fan_level == 100 && delta == 300000 && delta2 == 325000);
    Command undo;
    undo.operation = Command::Operation::undo;
    expect_success(client->execute(undo));
    CHECK(rail_set_calls == prior_rails + 2 && rail_set_last_count == 2);
    CHECK(raw_limits[0][0] == 100 && raw_limits[0][1] == 200);
    CHECK(board == 200000 && current == 40 && fan_level == 40 && !fan_auto && !delta && !delta2);
    CHECK(!client->read(false).undo_available && backups == prior_backups + 1);
    if (profile.rail_only) {
        // The driver can report success without storing the second request.
        // Retain the first change for Undo and report the partial failure.
        const auto rechecked = client->execute(preflight);
        expect_success(rechecked);
        apply.catalog_profile = rechecked.captured_profile;
        rail_ignored_field = 1;
        const auto failed = client->execute(apply);
        rail_ignored_field = -1;
        CHECK(!failed.ok && failed.may_have_changed);
        CHECK(raw_limits[0][0] == 6250 && raw_limits[0][1] == 200);
        expect_success(client->execute(undo));
        CHECK(rail_set_calls == prior_rails + 4 && rail_set_last_count == 2);
        CHECK(raw_limits[0][0] == 100 && raw_limits[0][1] == 200 && !client->read(false).undo_available);

        // An unavailable field cannot prevent a Vrel-only tune, and must
        // never be inferred from Vrel or included in the setter request.
        auto single = *preflight.expert;
        single.profile.alt_rel_uv = 0;
        alternate_base = std::numeric_limits<double>::quiet_NaN();
        preflight.expert = std::make_shared<const ExpertRequest>(single);
        const auto one = client->execute(preflight);
        expect_success(one);
        apply.expert = preflight.expert;
        apply.catalog_profile = one.captured_profile;
        expect_success(client->execute(apply));
        CHECK(rail_set_last_count == 1 && raw_limits[0][0] == 6250 && raw_limits[0][1] == 200);
        expect_success(client->execute(undo));
        CHECK(rail_set_last_count == 1 && raw_limits[0][0] == 100 && raw_limits[0][1] == 200);
        alternate_base = 1112.5;
    }
    rail_failed_index = -1;
    client->close();
}
}

int main() {
    const auto& profiles = expert_profiles();
    const auto found = std::find_if(profiles.begin(), profiles.end(), [](const ExpertProfile& p) {
        return p.name() == "[AIR] Jiacheng's Titan Xp Thermetery internal binning";
    });
    CHECK(found != profiles.end());
    if (found == profiles.end()) return 1;
    curve_div = 2; test_clock_step = 12500; delta = delta2 = 0; pin_present = false;
    exercise(*found, false);
    exercise(*found, true);
    std::ifstream input(std::filesystem::path(__FILE__).parent_path() / "fixtures" / "expert-rail-only.json");
    const auto examples = parse_expert_catalog(std::string(std::istreambuf_iterator<char>(input), {}));
    const auto& dummy = examples.front();
    CHECK(dummy.rail_only && dummy.device_id == 0x1B02 && !dummy.xoc);
    CHECK(dummy.vrel_uv == 1100000 && dummy.alt_rel_uv == 1100000);
    exercise_limits(dummy);
    const auto combined = std::find_if(profiles.begin(), profiles.end(), [](const ExpertProfile& p) {
        return p.device_id == 0x1B02 && p.core_mhz == 2062 && p.deflatten_uv == 1100000 &&
               p.vrel_uv == 1100000 && p.alt_rel_uv == 1100000;
    });
    CHECK(combined != profiles.end());
    if (combined != profiles.end()) exercise_limits(*combined);
    std::printf("expert_client_test: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
