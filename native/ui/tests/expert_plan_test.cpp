// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "expert_plan.h"
#include "curve_profile.h"
#include "profile_catalog.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <windows.h>
using namespace druta::ui;

static unsigned checks = 0;
#define CHECK(x) do { ++checks; if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::abort(); } } while (false)

// The test curve has a flat pair, in reverse voltage order. The lower
// frequency point outside the band must keep its relative clock spacing.
static dc_status DC_CALL ramp(const dc_vf_point* points, size_t count, const dc_vfp_num* floor,
                              const dc_vfp_num* cap, const dc_vfp_num*, const dc_vfp_num* step, dc_vfp_ramp* out) {
    CHECK(count == 3 && floor->f <= points[1].volt_mv && cap->f == points[0].volt_mv);
    CHECK(points[0].freq_mhz == 1900 && points[1].freq_mhz == 1900);
    CHECK(!points[0].delta_khz && !points[1].delta_khz && !points[2].delta_khz);
    out->change_count = 1;
    out->changes[0].pos = 0;
    out->changes[0].idx = points[0].idx;
    out->changes[0].delta_khz = *step;
    return DC_OK;
}
static dc_status DC_CALL predict(const dc_vf_point*, size_t count, const dc_vfp_num* khz, const dc_vfp_num*,
                                 int64_t* real, uint32_t* order, size_t capacity) {
    CHECK(count == 3 && capacity == count);
    for (size_t i = 0; i < count; ++i) {
        order[i] = static_cast<uint32_t>(count - i - 1);
        real[i] = khz[order[i]].i;
    }
    return DC_OK;
}
static ExpertProfile tune() {
    ExpertProfile p;
    p.power_w = 1999; p.xoc = true; p.core_mhz = 2075; p.memory_mhz = 1600; p.deflatten_uv = 1093750;
    return p;
}
static LiveData adapter() {
    LiveData d;
    d.connected = true;
    std::strcpy(d.identity.uuid, "GPU-alternate");
    std::strcpy(d.identity.slot, "0000:09:00.0");
    d.memory_divisor = 4; d.timing_top_memory_mhz = 5702;
    d.controls[static_cast<size_t>(ControlId::fan)].high = 94;
    d.curve_step_khz = 12500; d.curve_model_max_rise_khz = 37500;
    d.curve_freq_div = 2; d.curve_max_abs_delta_khz = 500000;
    d.curve = {{5, 1093.75, 1910, 20000}, {2, 1000, 1895, -10000}, {7, 900, 1887.5, 0}};
    auto& layout = d.curve_layout;
    layout.size = sizeof(layout); layout.freq_div = 2; layout.n_entries = 8;
    layout.gpu_count = 3; layout.gpu_idx[0] = 2; layout.gpu_idx[1] = 5; layout.gpu_idx[2] = 7;
    layout.other_count = 1; layout.other_idx[0] = 1;
    return d;
}
static void verify_tune(const PlannerApi& api) {
    SessionSnapshot snapshot;
    snapshot.data = adapter();
    snapshot.generation = 1; snapshot.curve_revision = 1; snapshot.selected_slot = snapshot.data.identity.slot;
    auto& live = snapshot.data;
    std::string summary;
    const auto result = plan_expert_tuning(tune(), live, api, summary);
    const auto description = inspect_profile(result);
    CHECK(description.valid && description.targets.size() == 4);
    CHECK(description.uuid == live.identity.uuid && description.slot == live.identity.slot);
    const auto parts = flatten_profile_collection(result);
    CHECK(parts.size() == 2);
    const auto& controls = parts[0].document.at("controls");
    CHECK(controls.size() == 3 && controls.at("power").at("value") == 1999000);
    CHECK(controls.at("fan").at("mode") == "manual" && controls.at("fan").at("value") == 94);
    const auto& memory = controls.at("memory");
    CHECK(memory.at("scale") == 8 && memory.at("unit") == "MHz true" && memory.at("value") == 1396);
    CHECK(summary.find("2075 MHz") != std::string::npos && summary.find("1093.75 mV") != std::string::npos);
    CHECK(summary.find("+174.5 MHz") != std::string::npos);
    CHECK(live.curve[0].freq_mhz == 1910 && live.curve[1].delta_khz == -10000);
    auto custom = tune();
    auto external_cooling = live;
    external_cooling.controls[static_cast<size_t>(ControlId::fan)].high.reset();
    const auto fan_controls = [&](ExpertProfile::Fan fan) {
        custom.fan = fan;
        return flatten_profile_collection(plan_expert_tuning(custom, external_cooling, api, summary))[0].document.at("controls");
    };
    CHECK(!fan_controls(ExpertProfile::Fan::unchanged).contains("fan"));
    CHECK(fan_controls(ExpertProfile::Fan::automatic).at("fan").at("mode") == "auto");
    custom.fan_percent = 73;
    CHECK(fan_controls(ExpertProfile::Fan::manual).at("fan").at("value") == 73);

    // Verify the same native stage that catalog Apply uses, then replay the
    // recipe with these requests already active. Nothing should accumulate.
    CurveDraft draft;
    draft.observe(snapshot.generation, live.curve, true, live.curve_freq_div);
    stage_curve_profile(parts[1].document, snapshot, draft);
    CHECK(draft.dirty() && draft.draft()[0].freq_mhz == 2075 && draft.draft()[0].delta_khz == 350000);
    CHECK(draft.draft()[1].freq_mhz == 2062.5 && draft.draft()[2].freq_mhz == 2050);
    live.curve = draft.draft();
    CHECK(plan_expert_tuning(tune(), live, api, summary) == result);

    // A fractional grid must stay in kHz through both stages. Rounding to
    // whole MHz before planning would overstate the core clock here.
    live = adapter(); live.curve_step_khz = 12656; live.curve_model_max_rise_khz = 37968;
    const auto fractional = flatten_profile_collection(plan_expert_tuning(tune(), live, api, summary));
    CHECK(fractional[1].document.at("points").at(0).at("delta_khz") == 354368);
    CHECK(summary.find("2077.184 MHz") != std::string::npos);

    // A different clock phase, scale, memory baseline and lower voltage cap.
    live = adapter();
    live.curve_freq_div = live.curve_layout.freq_div = 1;
    live.curve_step_khz = 15000; live.curve_model_max_rise_khz = 45000;
    live.curve = {{5, 975, 1900, 0}, {2, 950, 1900, 0}, {7, 850, 1885, 0}};
    live.memory_divisor = 8; live.timing_top_memory_mhz = 13001;
    auto alternate = tune(); alternate.deflatten_uv = 975000;
    const auto other = flatten_profile_collection(plan_expert_tuning(alternate, live, api, summary));
    const auto& mem = other[0].document.at("controls").at("memory");
    CHECK(mem.at("value") == -402 && mem.at("scale") == 16);
    CHECK(other[1].document.at("points").at(0).at("delta_khz") == 180000);
    CHECK(summary.find("2080 MHz") != std::string::npos);
}
static void verify_captured_band(const PlannerApi& api) {
    // The real band from curve_planner_test.cpp has two flat pairs and a
    // higher voltage point beyond the profile's requested cap.
    auto live = adapter();
    live.curve = {{55,1000,1784.5,0},{56,1012.5,1797,0},{57,1025,1809.5,0},
        {58,1031.25,1822.5,0},{59,1043.75,1835,0},{60,1050,1847.5,0},
        {61,1062.5,1847.5,0},{62,1075,1860,0},{63,1081.25,1873,0},
        {64,1093.75,1873,0},{65,1100,1885.5,0}};
    live.curve_step_khz = 12656;
    live.curve_model_max_rise_khz = 37968;
    auto& layout = live.curve_layout;
    layout.n_entries = 66;
    layout.gpu_count = 11;
    for (unsigned i = 0; i < layout.gpu_count; ++i) layout.gpu_idx[i] = 55 + i;
    std::string summary;
    const auto parts = flatten_profile_collection(plan_expert_tuning(tune(), live, api, summary));
    const auto& points = parts[1].document.at("points");
    double previous = 0;
    for (unsigned i = 0; i <= 9; ++i) {
        const double mhz = live.curve[i].freq_mhz + points.at(i).at("delta_khz").get<int>() / 2000.0;
        CHECK(mhz > previous);
        previous = mhz;
    }
    CHECK(std::abs(previous - 2075) <= 12.656 / 2);
    CHECK(summary.find("1093.75 mV") != std::string::npos);
    auto raised = tune();
    raised.core_mhz = 2062;
    raised.deflatten_uv = 1100000;
    const auto planned = flatten_profile_collection(plan_expert_tuning(raised, live, api, summary));
    const auto& top = planned[1].document.at("points").at(10);
    const double actual = live.curve.back().freq_mhz + top.at("delta_khz").get<int>() / 2000.0;
    CHECK(top.at("volt_mv") == 1100 && std::abs(actual - 2062) <= 12.656 / 2);
    CHECK(summary.find("1100 mV") != std::string::npos);
}
static void verify_refusals(const PlannerApi& api) {
    auto rejects = [](const ExpertProfile& p, const LiveData& data, const PlannerApi& planner) {
        std::string summary = "previous tune";
        try { (void)plan_expert_tuning(p, data, planner, summary); }
        catch (const std::runtime_error&) { CHECK(summary.empty()); return; }
        CHECK(false);
    };
    auto d = adapter(); auto p = tune();
    ++p.deflatten_uv; rejects(p, d, api); // Never silently choose a nearby voltage.
    p = tune(); p.memory_mhz = INT32_MAX; rejects(p, d, api);
    p = tune(); p.core_mhz = 2900; rejects(p, d, api); // Editor would clamp.
    p = tune(); d.memory_divisor.reset(); rejects(p, d, api);
    d = adapter(); d.timing_top_memory_mhz.reset(); rejects(p, d, api);
    d = adapter(); d.controls[static_cast<size_t>(ControlId::fan)].high.reset(); rejects(p, d, api);
    d = adapter(); d.controls[static_cast<size_t>(ControlId::fan)].high = std::numeric_limits<double>::quiet_NaN();
    rejects(p, d, api);
    d = adapter(); d.curve[2].volt_mv = d.curve[0].volt_mv; rejects(p, d, api);
    d = adapter(); d.curve[1].volt_mv = 990; rejects(p, d, api);
    // Cap delta fits. Moving the complete ramp down would exceed the range.
    d = adapter(); d.curve_max_abs_delta_khz = 100000;
    p.core_mhz = 1850; rejects(p, d, api); p = tune();
    d = adapter(); d.curve_layout.other_idx[0] = 2; rejects(p, d, api);
    d = adapter(); d.curve_step_khz = 0; rejects(p, d, api);
    d = adapter(); auto missing = api; missing.ramp = nullptr; rejects(p, d, missing);
    missing = api; missing.predict = nullptr; rejects(p, d, missing);
}
int wmain(int argc, wchar_t** argv) {
    PlannerApi api{};
    api.ramp = ramp; api.predict = predict;
    verify_tune(api);
    verify_refusals(api);
    if (argc > 1) {
        HMODULE dll = LoadLibraryExW(argv[1], nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        CHECK(dll);
        api.ramp = reinterpret_cast<decltype(api.ramp)>(GetProcAddress(dll, "dc_vfp_compute_ramp"));
        api.predict = reinterpret_cast<decltype(api.predict)>(GetProcAddress(dll, "dc_vfp_predict_curve"));
        CHECK(api.ramp && api.predict);
        verify_tune(api);
        verify_captured_band(api);
        FreeLibrary(dll);
    }
    std::printf("expert_plan_test: %u checks passed\n", checks);
}
