// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// Clock offsets, the NVML frequency lock, the clock grid and the V/F curve.
#include "fake_driver.h"
#include "test.h"

#include <algorithm>
#include <cmath>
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

TEST(clocks_curve_reads_that_fail_do_not_cost_the_shape) {
    // Two failed reads at any point of the change: before it, or between the write and its check.
    std::size_t reads = 1;
    for (std::size_t at = 0; at <= reads; ++at) {
        Bench bench;
        bench.curve.deltas[100] = 45000;
        auto* const plain = reinterpret_cast<int(DC_CALL*)(void*, void*)>(bench.card.nvapi[id::BoostTableGet]);
        std::size_t seen = 0;
        bench.card.nvapi_struct<nv::BoostTable>(id::BoostTableGet, [&](nv::BoostTable& table) {
            const auto now = ++seen;
            return at && now >= at && now < at + 2 ? -1 : plain(nullptr, &table);
        });
        const dc_outcome out = offset(bench.card.open(), 0, 60);
        if (!at) reads = seen;
        CHECK_EQ(words(out), "core offset set to +60 MHz; V/F shape kept");
        CHECK(out.ok && bench.curve.deltas[100] == 105000 && bench.curve.deltas[99] == 60000);
    }
    CHECK(reads >= 3);
    // Maxwell exports the curve interfaces but has no curve, so nothing is said about one.
    {
        Bench bench;
        bench.card.set_nvml_architecture(3);
        bench.curve.get_status = -1;
        const dc_outcome out = offset(bench.card.open(), 2, 100);
        CHECK(out.ok && words(out).find("curve") == std::string::npos);
    }
    // A curve that never answers is not passed over in silence.
    Bench bench;
    bench.curve.get_status = -1;
    const dc_outcome out = offset(bench.card.open(), 0, 60);
    CHECK(out.ok);
    CHECK_EQ(words(out), "core offset set to +60 MHz; the V/F curve could not be read first, so check that its shape is unchanged");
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

TEST(clocks_grid_can_come_from_a_sparse_curve) {
    // The curve skips bins and is rounded to whole MHz; one step still explains every row.
    std::vector<u32> bins{0, 0, 3, 8, 16, 19, 22, 24, 31, 32, 35};
    for (u32 bin = 36; bin < 65; ++bin) bins.push_back(bin);
    bins.push_back(64);
    Bench bench;
    bench.clocks.grid.clear();
    bench.curve.rows.clear();
    for (const u32 bin : bins)
        bench.curve.rows.push_back({500000 + 6250 * static_cast<u32>(bench.curve.rows.size()),
                                    1000 * static_cast<u32>(std::lround((412500 + 18500.0 * bin) / 1000))});
    dc_gpu* gpu = bench.card.open();
    CHECK(step(gpu).khz >= 18490 && step(gpu).khz <= 18510);
    CHECK_EQ(step(gpu).measured, 0);  // inferred, never claimed as enumerated by the driver
}

TEST(clocks_grid_ignores_a_curve_that_does_not_prove_one) {
    std::vector<u32> bins{0, 3, 8, 15};
    for (u32 bin = 16; bin < 34; ++bin) bins.push_back(bin);
    std::vector<VfRow> regular;
    for (const u32 bin : bins)
        regular.push_back({500000 + 6250 * static_cast<u32>(regular.size()), 300000 + 12500 * bin});
    Bench bench;
    bench.clocks.grid.clear();
    bench.curve.rows = regular;
    bench.curve.rows[1].freq_khz += 5000;  // no single step explains it
    CHECK_EQ(step(bench.card.open()).khz, 15000u);
    bench.curve.rows = regular;
    for (u32 k = 0; k < regular.size(); ++k) bench.curve.rows[k].freq_khz = 300000 + 30000 * k;  // could be any divisor
    CHECK_EQ(step(bench.card.open()).khz, 15000u);

    bench.curve.rows = regular;
    bench.curve.deltas[3] = 30000;  // the user's own shape
    dc_gpu* gpu = bench.card.open();
    CHECK_EQ(step(gpu).khz, 15000u);
    bench.curve.deltas[3] = 0;
    CHECK_EQ(step(gpu).khz, 15000u);  // cached until the capabilities are refreshed
    CHECK(dc_gpu_refresh_capabilities(gpu, nullptr) == DC_OK);
    CHECK_EQ(step(gpu).khz, 12500u);
}

TEST(clocks_lockable_rows_follow_each_memory_clock) {
    Bench bench;
    dc_gpu* gpu = bench.card.open();
    std::size_t count = 0;
    CHECK(dc_gpu_lockable_clocks(gpu, nullptr, 0, &count) == DC_OK);
    REQUIRE(count == 4);
    std::vector<dc_clock_row> rows(count);
    CHECK(dc_gpu_lockable_clocks(gpu, rows.data(), 1, &count) == DC_E_BUFFER);
    REQUIRE(dc_gpu_lockable_clocks(gpu, rows.data(), rows.size(), &count) == DC_OK);
    CHECK_EQ(rows[0].mem_mhz, 405u);
    CHECK_EQ(rows[0].count, 1u);
    CHECK_EQ(rows[3].mem_mhz, 7001u);
    CHECK_EQ(rows[3].count, 100u);
}

TEST(clocks_memory_offset_is_in_the_reported_unit) {
    Bench bench;
    dc_gpu* gpu = bench.card.open();
    CHECK_EQ(words(offset(gpu, 2, 100)), "mem offset set to +100 MHz true");
    CHECK_EQ(bench.clocks.offsets[2].offset, 800);
    CHECK_EQ(words(offset(gpu, 2, 0.125)), "mem offset set to +0.125 MHz true");
    CHECK_EQ(bench.clocks.offsets[2].offset, 1);
    CHECK_EQ(words(offset(gpu, 2, 100.0625)),
             "mem offset +100.062 MHz true is not representable; use multiples of 0.125 MHz true");
    CHECK_EQ(bench.clocks.offsets[2].offset, 1);

    bench.card.nvapi.erase(id::RamType);  // an unknown memory type keeps the driver's own unit
    dc_mem_offset_scale scale{};
    CHECK(dc_gpu_mem_offset_scale(bench.card.open(), &scale) == DC_OK);
    CHECK_EQ(scale.scale, 2u);
    CHECK_EQ(std::string(scale.unit), "MHz eff");
}

TEST(clocks_offset_requests_outside_the_reported_range_are_refused) {
    Bench bench;
    dc_gpu* gpu = bench.card.open();
    const struct {
        u32 type;
        double mhz;
        const char* message;
    } rows[] = {
        {0, 2000, "core offset +1995 MHz out of range [-1000..1000]"},
        {2, -300, "mem offset -300 MHz true out of range [-250..750]"},
        {1, 0, "clock offset type must be 0 (core) or 2 (memory)"},
        {0, std::nan(""), "clock offset must be a finite number"},
        {0, 1e12, "clock offset exceeds the driver's signed 32-bit range"},
    };
    for (const auto& row : rows) {
        const dc_outcome out = offset(gpu, row.type, row.mhz);
        CHECK(!out.ok);
        CHECK_EQ(words(out), row.message);
    }
    bench.clocks.offsets.erase(2);
    bench.clocks.p0.erase(4);
    bench.card.nvapi.erase(id::Pstates20Get);
    CHECK_EQ(words(offset(bench.card.open(), 2, 10)), "memory offset range/readback is unavailable; no write issued");
    CHECK_EQ(bench.card.count("SetClockOffsets") + bench.card.count("Pstates20Set"), 0u);
}

TEST(clocks_offset_already_stored_is_not_sent_again) {
    Bench bench;
    dc_gpu* gpu = bench.card.open();
    offset(gpu, 0, 60);
    bench.card.calls.clear();
    CHECK_EQ(words(offset(gpu, 0, 60)), "core offset set to +60 MHz");
    CHECK_EQ(bench.card.count("SetClockOffsets") + bench.card.count("BoostTableSet"), 0u);
}

TEST(clocks_pstate_table_serves_only_a_driver_without_the_nvml_setter) {
    Bench bench;
    bench.clocks.set_status = 3;  // not supported: another setter may be tried
    CHECK_EQ(words(offset(bench.card.open(), 0, 60, false)), "core offset set to +60 MHz (NVAPI Pstates20)");
    auto writes = bench.card.named("Pstates20Set");
    REQUIRE(writes.size() == 1);
    CHECK((writes[0].values == std::vector<std::int64_t>{nv::nvapi_ver<nv::Pstates20V2>(3), 1, 1, 0, 0, 60000}));

    bench.card.calls.clear();
    bench.clocks.set_status = 4;  // a refusal is final
    bench.clocks.p0[0].value = 0;
    CHECK_EQ(words(offset(bench.card.open(), 0, 90, false)), "core offset failed: Insufficient Permissions");
    CHECK_EQ(bench.card.count("Pstates20Set"), 0u);

    bench.card.nvml.erase("nvmlDeviceGetClockOffsets");
    bench.card.nvml.erase("nvmlDeviceSetClockOffsets");
    bench.clocks.pstates_set_status = -6;
    CHECK_EQ(words(offset(bench.card.open(), 0, 90, false)), "core offset failed: NVAPI status -6");
    bench.clocks.p0[0].flags = 0;
    CHECK_EQ(words(offset(bench.card.gpu, 0, 90, false)), "P0 core clock offset is not editable");
    CHECK_EQ(bench.card.count("Pstates20Set"), 1u);

    bench.card.nvapi.erase(id::Pstates20Set);
    CHECK_EQ(words(offset(bench.card.open(), 0, 60)), "clock offset setter is unavailable");
}

TEST(clocks_offset_is_confirmed_by_the_pstate_table_when_nvml_reads_stale) {
    Bench bench;
    bench.curve.deltas[100] = 45000;
    const auto before = bench.curve.deltas;
    bench.card.nvml["nvmlDeviceSetClockOffsets"] = bind<int(void*, void*)>([&](void*, void* data) {
        bench.clocks.p0[0].value = static_cast<nv::ClockOffset*>(data)->off * 1000;
        return 0;
    });
    dc_gpu* gpu = bench.card.open();
    dc_outcome out = offset(gpu, 0, 60);
    CHECK(out.ok);
    CHECK_EQ(words(out), "core offset set to +60 MHz (verified by NVAPI Pstates20); V/F shape kept");
    CHECK_EQ(bench.clocks.offsets[0].offset, 0);
    auto range = dc_offset_range{};
    CHECK(dc_gpu_clock_offset_range_get(gpu, 0, &range) == DC_OK && range.current == 60);
    CHECK(offset(gpu, 0, 0).ok);
    CHECK(bench.curve.deltas == before);
}

TEST(clocks_offset_is_not_written_over_readings_that_disagree) {
    Bench bench;
    bench.clocks.p0[0].value = 30000;  // NVML says 0
    dc_gpu* gpu = bench.card.open();
    auto range = dc_offset_range{7, 7, 7, 7};
    CHECK(dc_gpu_clock_offset_range_get(gpu, 0, &range) == DC_E_UNAVAILABLE && range.current == 7);
    CHECK_EQ(words(offset(gpu, 0, 60)), "core offset readbacks disagree or are unavailable. No write issued");
    CHECK_EQ(bench.card.count("SetClockOffsets"), 0u);
}

TEST(clocks_offset_range_is_read_fresh) {
    Bench bench;
    dc_gpu* gpu = bench.card.open();
    auto range = dc_offset_range{};
    CHECK(dc_gpu_clock_offset_range_get(gpu, 0, &range) == DC_OK);
    CHECK(range.present == 1 && range.low == -1000 && range.high == 1000 && range.current == 0);
    bench.clocks.offsets[0] = {15, -500, 700};
    bench.clocks.p0[0] = {15000, -500000, 700000, 1};
    CHECK(dc_gpu_clock_offset_range_get(gpu, 0, &range) == DC_OK);
    CHECK(range.low == -500 && range.high == 700 && range.current == 15);

    bench.card.nvml.erase("nvmlDeviceGetClockOffsets");  // kHz are cut towards zero
    bench.clocks.p0 = {{0, {-1999, -1501, 2501, 1}}, {4, {-1999, -1501, 2501, 1}}};
    gpu = bench.card.open();
    CHECK(dc_gpu_clock_offset_range_get(gpu, 0, &range) == DC_OK);
    CHECK(range.low == -1 && range.high == 2 && range.current == -1);
    CHECK(dc_gpu_clock_offset_range_get(gpu, 2, &range) == DC_OK);
    CHECK(range.low == -3 && range.high == 5 && range.current == -3);
    CHECK(dc_gpu_clock_offset_range_get(gpu, 1, &range) == DC_E_ARGUMENT);
}

TEST(clocks_frequency_lock_snaps_down_to_enumerated_clocks) {
    Bench bench;
    dc_gpu* gpu = bench.card.open();
    const auto lock = [&](std::int64_t low, std::int64_t high) {
        dc_outcome out{};
        CHECK(dc_gpu_clocks_lock(gpu, low, high, &out) == DC_OK);
        return words(out);
    };
    const auto last = [&] {
        u32 low = 0, high = 0;
        return dc_gpu_clocks_last_lock(gpu, &low, &high) == DC_OK ? std::make_pair(low, high) : std::make_pair(0u, 0u);
    };
    CHECK_EQ(lock(1000, 1500), "GPU clock locked to [990..1500] MHz (snapped down from [1000..1500]: "
                               "the driver would have rounded UP to a clock you did not ask for)");
    CHECK((bench.card.named("SetGpuLockedClocks")[0].values == std::vector<std::int64_t>{990, 1500}));
    CHECK(last() == std::make_pair(990u, 1500u));
    CHECK_EQ(lock(990, 1500), "GPU clock locked to [990..1500] MHz");

    bench.card.calls.clear();
    CHECK_EQ(lock(1500, 1000), "lock: min 1500 > max 1000 MHz");
    CHECK_EQ(lock(500, 1500), "lock: values must be within [615..2100] MHz");
    CHECK(bench.card.calls.empty());
    bench.clocks.lock_status = 4;
    CHECK_EQ(lock(990, 1500), "lock failed: Insufficient Permissions (needs admin)");
    CHECK(last() == std::make_pair(0u, 0u));  // a failed request is not remembered
}

TEST(clocks_frequency_lock_release_reports_the_driver) {
    Bench bench;
    const auto release = [&](bool pascal_noop) {
        dc_outcome out{};
        CHECK(dc_gpu_clocks_reset(bench.card.open(), pascal_noop, &out) == DC_OK);
        return std::string(out.ok ? "ok: " : "failed: ") + out.message;
    };
    CHECK_EQ(release(false), "ok: GPU clock lock released");
    bench.clocks.reset_status = 3;
    CHECK_EQ(release(true), "failed: reset failed: Not Supported");  // Turing has the lock
    bench.card.set_nvml_architecture(4);
    CHECK_EQ(release(false), "failed: reset failed: Not Supported");
    CHECK_EQ(release(true), "ok: NVML frequency lock is not applicable to Pascal; nothing to reset");
    bench.clocks.reset_status = 4;
    CHECK_EQ(release(true), "failed: reset failed: Insufficient Permissions");
    bench.card.nvml.erase("nvmlDeviceResetGpuLockedClocks");
    CHECK_EQ(release(true), "failed: ResetGpuLockedClocks not available");
}

namespace {

std::string lock_status(dc_gpu* gpu) {
    dc_clk_lock_status out{};
    CHECK(dc_gpu_clk_lock_status(gpu, &out) == DC_OK);
    if (out.locked) return std::to_string(out.min_mhz) + ".." + std::to_string(out.max_mhz);
    return *out.error ? out.error : "unlocked";
}

}  // namespace

TEST(clocks_frequency_lock_state_separates_unlocked_from_unknown) {
    using Table = std::vector<nv::LockEntry>;
    const auto frequency = [](Table& table, u32 low, u32 high) {
        table[1].lockMode = table[0].lockMode = 2;
        table[1].volt_uV = low;
        table[0].volt_uV = high;
    };
    const struct {
        const char* expected;
        std::function<void(Table&)> change;
    } rows[] = {
        {"unlocked", [](Table&) {}},
        {"300..1500", [&](Table& t) { frequency(t, 300000, 1500000); }},
        {"frequency-lock range has invalid units or bounds", [&](Table& t) { frequency(t, 300000, 1500500); }},
        {"frequency-lock range has invalid units or bounds", [&](Table& t) { frequency(t, 1500000, 300000); }},
        {"frequency-lock domains have an unsupported or conflicting mode",
         [&](Table& t) { frequency(t, 300000, 1500000); t[1].lockMode = 0; }},
        {"frequency-lock table repeats a domain", [](Table& t) { t[3].domain = 0; }},
        {"frequency-lock domains are missing; current ownership is unknown", [](Table& t) { t.erase(t.begin() + 1); }},
        {"frequency-lock table has an invalid count", [](Table& t) { t.clear(); }},
    };
    Card card;  // Ampere: the table alone decides
    Lock lock{card};
    dc_gpu* gpu = card.open();
    const Table stock = lock.table;
    for (const auto& row : rows) {
        lock.table = stock;
        row.change(lock.table);
        CHECK_EQ(lock_status(gpu), row.expected);
    }
    lock.get_status = -1;
    CHECK_EQ(lock_status(gpu), "frequency-lock getter failed; current ownership is unknown");
}

TEST(clocks_turing_reads_the_separate_legacy_frequency_request) {
    Card card;
    card.set_nvml_architecture(6);
    Lock lock{card};
    Transport transport{card};
    u32 mode = 2, minimum = 1200000, maximum = 1500000, unit = 1, rm = 0;
    transport.escape = [&](u32* words, std::size_t count, const druta::win::D3DKMT_ESCAPE& request) -> long {
        CHECK_EQ(count, 21u);
        CHECK_EQ(words[14], 0x20802077u);
        CHECK_EQ(words[15], 16u);
        CHECK_EQ(request.hAdapter, 111u);  // the adapter at the paired PCI slot
        u32* records;
        std::memcpy(&records, &words[19], sizeof(records));
        CHECK_EQ(records[0], 0x4Cu);
        CHECK_EQ(records[82], 0x4Bu);
        const u32 khz[] = {minimum, maximum};
        for (int k = 0; k < 2; ++k) {
            records[82 * k + 1] = mode;
            records[82 * k + 3] = khz[k];
            records[82 * k + 4] = unit;
        }
        words[16] = rm;
        return 0;
    };
    dc_gpu* gpu = card.open();
    const auto seed = [&] {
        auto header = sized<dc_rm_transport>();
        header.captured = 1;
        header.header_count = 17;
        header.fields.hAdapter = 9;
        CHECK(dc_rm_transport_set(gpu, DC_TRANSPORT_LEGACY_CLK, &header) == DC_OK);
    };
    seed();
    CHECK_EQ(lock_status(gpu), "1200..1500");  // though every BoostLock entry reads unlocked
    auto tick = sized<dc_telemetry>();
    CHECK(dc_gpu_read_telemetry(gpu, &tick) == DC_OK && tick.present & DC_T_CLK_LOCK);
    CHECK(tick.clk_lock_min_mhz == 1200 && tick.clk_lock_max_mhz == 1500);
    mode = 0;
    CHECK_EQ(lock_status(gpu), "unlocked");
    unit = 0;  // neither an explicit unit nor the captured inactive form
    CHECK_EQ(lock_status(gpu), "legacy frequency-lock state is unreadable or ambiguous");
    mode = 2;
    unit = 1;
    rm = 0x23;
    CHECK_EQ(lock_status(gpu), "legacy frequency-lock state is unreadable or ambiguous");
    auto cached = sized<dc_rm_transport>();
    CHECK(dc_rm_transport_get(gpu, DC_TRANSPORT_LEGACY_CLK, &cached) == DC_OK && !cached.captured);
    CHECK(transport.open_adapters.empty());

    rm = 0;
    card.set_nvml_architecture(7);
    gpu = card.open();
    seed();
    transport.packets.clear();
    CHECK_EQ(lock_status(gpu), "unlocked");
    tick = sized<dc_telemetry>();
    CHECK(dc_gpu_read_telemetry(gpu, &tick) == DC_OK && !(tick.present & DC_T_CLK_LOCK));
    CHECK(transport.packets.empty());  // the legacy request exists on Turing only
}

TEST(clocks_voltage_boost_keeps_the_reserved_words) {
    Card card;
    Lock lock{card};
    dc_gpu* gpu = card.open();
    const auto reserved = lock.boost_unknown;
    const auto set = [&](std::int64_t percent) {
        dc_outcome out{};
        CHECK(dc_gpu_voltage_boost_set(gpu, percent, &out) == DC_OK);
        return words(out);
    };
    CHECK_EQ(set(40), "core voltage boost set to 40% (ceiling unlock)");
    i32 percent = 0;
    CHECK(dc_gpu_voltage_boost_get(gpu, &percent) == DC_OK && percent == 40);
    CHECK(lock.boost_unknown == reserved);
    CHECK_EQ(set(101), "voltage boost 101% out of [0..100]");
    lock.volt_set_status = -6;
    CHECK_EQ(set(50), "voltage set failed (status -6) - needs admin");
    lock.volt_get_status = -1;
    CHECK_EQ(set(50), "voltage GetControl failed (cannot read-modify-write)");
    CHECK_EQ(card.count("VoltCtrlSet"), 2u);
    card.nvapi.erase(id::VoltCtrlSet);
    gpu = card.open();
    CHECK_EQ(set(50), "voltage-control APIs unavailable");
}
