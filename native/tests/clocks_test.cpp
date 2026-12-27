// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// Clock offsets, the NVML frequency lock, the clock grid and the V/F curve.
#include "fake_driver.h"
#include "test.h"

#include <algorithm>
#include <cstdlib>

using namespace fake;

namespace {

struct Bench {
    Card card;
    Curve curve{card};
    Clocks clocks{card};
    Bench() { card.set_nvml_architecture(6); }
};
dc_outcome offset(dc_gpu* gpu, u32 type, double mhz, bool preserve = true) {
    dc_outcome out{};
    CHECK(dc_gpu_clock_offset_set(gpu, type, mhz, preserve, &out) == DC_OK);
    return out;
}
struct Step {
    u32 khz = 0;
    int32_t measured = -1;
};
Step step(dc_gpu* gpu) {
    Step out;
    CHECK(dc_gpu_clock_step_khz(gpu, &out.khz, &out.measured) == DC_OK);
    return out;
}
std::string words(const dc_outcome& out) { return out.message; }

}  // namespace

TEST(clocks_grid_comes_from_the_supported_clocks) {
    Bench bench;
    dc_gpu* gpu = bench.card.open();
    REQUIRE(gpu);
    CHECK_EQ(step(gpu).khz, 15000u);
    CHECK_EQ(step(gpu).measured, 1);
    u32 rise = 0;
    CHECK(dc_gpu_max_rise_khz(gpu, &rise) == DC_OK && rise == 45000);
    dc_mem_offset_scale scale{};
    CHECK(dc_gpu_mem_offset_scale(gpu, &scale) == DC_OK);
    CHECK_EQ(scale.scale, 8u);
    CHECK_EQ(std::string(scale.unit), "MHz true");
    bench.clocks.grid = gp102_clocks();
    gpu = bench.card.open();
    CHECK(step(gpu).khz >= 12600 && step(gpu).khz <= 12700);
    CHECK_EQ(step(gpu).measured, 1);
}

TEST(clocks_grid_falls_back_when_nothing_qualifies) {
    Bench bench;
    bench.clocks.grid = {2100, 2085, 2070};
    bench.card.nvapi.erase(id::VfpCurve);
    dc_gpu* gpu = bench.card.open();
    CHECK_EQ(step(gpu).khz, 15000u);
    CHECK_EQ(step(gpu).measured, 0);
}

TEST(clocks_core_offset_is_verified_and_keeps_the_curve_shape) {
    Bench bench;
    dc_gpu* gpu = bench.card.open();
    const dc_outcome out = offset(gpu, 0, 60);
    CHECK_EQ(words(out), "core offset set to +60 MHz; V/F shape kept");
    CHECK(out.ok);
    CHECK_EQ(bench.clocks.offsets[0].offset, 60);
    CHECK(std::all_of(bench.curve.deltas.begin(), bench.curve.deltas.end(), [](i32 d) { return d == 60000; }));
    const auto writes = bench.card.named("SetClockOffsets");
    REQUIRE(writes.size() == 1);
    CHECK((writes[0].values == std::vector<std::int64_t>{nv::nvml_ver<nv::ClockOffset>(1), 0, 0, 60}));
}

TEST(clocks_core_offset_snaps_to_the_grid) {
    Bench bench;
    CHECK_EQ(words(offset(bench.card.open(), 0, 52, false)), "core offset set to +45 MHz");
    CHECK_EQ(words(offset(bench.card.open(), 0, -52.9, false)), "core offset set to -45 MHz");
    CHECK_EQ(bench.card.count("BoostTableSet"), 0u);
    bench.clocks.grid = gp102_clocks();
    CHECK_EQ(words(offset(bench.card.open(), 0, 60, false)), "core offset set to +64 MHz");  // 5 bins of 12.657
}

TEST(clocks_unverified_core_write_restores_the_curve) {
    Bench bench;
    bench.clocks.apply = false;
    bench.curve.deltas[100] = 45000;
    const auto before = bench.curve.deltas;
    const dc_outcome out = offset(bench.card.open(), 0, 15);
    CHECK(!out.ok);
    CHECK(words(out).find("the driver reported +0 MHz") != std::string::npos);
    CHECK(bench.curve.deltas == before);
    CHECK_EQ(bench.card.count("SetClockOffsets"), 1u);  // never retried
    CHECK_EQ(bench.card.count("Pstates20Set"), 0u);
}
