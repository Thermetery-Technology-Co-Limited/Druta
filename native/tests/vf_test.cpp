// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// The V/F curve and its delta table, the V/F point lock with its recovery, and the curve planners.
#include "fake_driver.h"
#include "test.h"

#include <algorithm>
#include <initializer_list>
#include <limits>

using namespace fake;

namespace {

struct Result {
    bool ok;
    std::string text;
    bool operator==(const Result& other) const { return ok == other.ok && text == other.text; }
};
std::ostream& operator<<(std::ostream& out, const Result& result) {
    return out << (result.ok ? "ok: " : "failed: ") << result.text;
}
Result take(dc_status status, const dc_outcome& out) {
    CHECK(status == DC_OK);
    return {out.ok != 0, out.message};
}

// ---- the curve ----

struct Bench {
    explicit Bench(std::vector<VfRow> rows = turing_rows(), u32 architecture = 6) : curve(card, std::move(rows)) {
        card.set_nvml_architecture(architecture);
    }
    Card card;
    Curve curve;
    Clocks clocks{card};
};
Bench pascal() { return Bench(pascal_rows(), 4); }

struct Layout {
    dc_status status;
    dc_vf_layout value;
};
Layout layout(dc_gpu* gpu, bool force = false) {
    Layout out{DC_OK, sized<dc_vf_layout>()};
    out.status = dc_gpu_vf_layout(gpu, force, &out.value);
    return out;
}
dc_vf_curve read(dc_gpu* gpu) {
    auto out = sized<dc_vf_curve>();
    CHECK(dc_gpu_vf_curve_read(gpu, &out) == DC_OK);
    return out;
}
Result apply(dc_gpu* gpu, const std::vector<dc_vf_delta>& deltas) {
    dc_outcome out{};
    const dc_status status = dc_gpu_vf_deltas_apply(gpu, deltas.data(), deltas.size(), &out);
    return take(status, out);
}
Result rephase(dc_gpu* gpu) {
    dc_outcome out{};
    const dc_status status = dc_gpu_rephase_deltas(gpu, &out);
    return take(status, out);
}

}  // namespace

TEST(vf_layout_is_probed_from_the_drivers_answers) {
    {
        Bench bench;
        dc_gpu* gpu = bench.card.open();
        const Layout found = layout(gpu);
        REQUIRE(found.status == DC_OK);
        CHECK(found.value.n_entries == 128 && found.value.gpu_count == 128 && found.value.other_count == 0);
        CHECK_EQ(found.value.freq_div, 1u);
        CHECK_EQ(std::string(found.value.notes),
                 "128 entries; 128 GPU points; GPU frequency is direct; top raw 2205 vs gfx_max 2100");
        bench.card.calls.clear();
        CHECK(layout(gpu).status == DC_OK && bench.card.calls.empty());  // cached until forced
        CHECK(layout(gpu, true).status == DC_OK && !bench.card.calls.empty());
    }
    Bench bench = pascal();
    const Layout found = layout(bench.card.open());
    REQUIRE(found.status == DC_OK);
    CHECK(found.value.n_entries == 84 && found.value.gpu_count == 80 && found.value.other_count == 4);
    CHECK(found.value.other_idx[0] == 80 && found.value.other_idx[3] == 83);
    CHECK_EQ(found.value.freq_div, 2u);
    CHECK_EQ(std::string(found.value.notes), "84 entries; 80 GPU points; 4 trailing rows (4 match mem_clocks); "
                                             "GPU frequency is GPC2CLK (halved); top raw 2278 vs gfx_max 2100");
    CHECK(bench.card.count("VfpCurve") <= 20);  // a bounded search, not one probe per row
}

TEST(vf_layout_is_whole_when_one_probe_fails) {
    for (const bool pascal_card : {false, true}) {
        std::size_t calls = 1;
        for (std::size_t at = 0; at <= calls; ++at) {
            Bench bench = pascal_card ? pascal() : Bench{};
            auto* const plain = reinterpret_cast<int(DC_CALL*)(void*, void*)>(bench.card.nvapi[id::VfpCurve]);
            std::size_t seen = 0;
            bench.card.nvapi_struct<nv::VfpCurve>(id::VfpCurve, [&](nv::VfpCurve& curve) {
                return ++seen == at ? -1 : plain(nullptr, &curve);
            });
            const Layout found = layout(bench.card.open());
            if (!at) calls = seen;
            // A failed read is reported as one; it never shortens the table.
            CHECK(found.status != DC_OK || found.value.n_entries == (pascal_card ? 84u : 128u));
            CHECK(found.status == DC_OK || at == calls);
        }
    }
}

TEST(vf_layout_survives_a_driver_that_answers_any_width) {
    // Success for an oversized mask, every row the same placeholder: the width is still found exactly.
    Bench bench = pascal();
    void* const plain = bench.card.nvapi[id::VfpCurve];
    bench.card.nvapi_struct<nv::VfpCurve>(id::VfpCurve, [=](nv::VfpCurve& curve) {
        const int status = reinterpret_cast<int(DC_CALL*)(void*, void*)>(plain)(nullptr, &curve);
        if (status == -1)
            for (u32 k = 0; k < 128; ++k)
                if (curve.masks[k / 32] >> k % 32 & 1) curve.entries[k].u0 = 1;
        return status == -1 ? 0 : status;
    });
    dc_gpu* gpu = bench.card.open();
    const Layout found = layout(gpu);
    CHECK(found.status == DC_OK && found.value.n_entries == 84);
    // The same placeholder in the delta table is not a table of zero deltas.
    bench.card.nvapi_struct<nv::BoostTable>(id::BoostTableGet, [](nv::BoostTable& table) {
        for (u32 k = 0; k < 84; ++k) table.rows[k].w[0] = 1;
        return 0;
    });
    CHECK_EQ(apply(bench.card.open(), {{5, 15000}}), (Result{false, "Pre-write delta-table reply was incomplete"}));
    CHECK_EQ(bench.card.count("BoostTableSet"), 0u);
}

TEST(vf_incomplete_curve_is_refused_and_can_be_read_again) {
    Bench bench;
    const VfRow whole = bench.curve.rows[8];
    bench.curve.rows[8].freq_khz = 278;  // a placeholder, not a clock
    dc_gpu* gpu = bench.card.open();
    const std::string message = "driver returned an incomplete V/F curve (127 valid rows of 128); press Read curve to retry";
    const Layout found = layout(gpu);
    CHECK(found.status == DC_E_UNAVAILABLE);
    CHECK_EQ(std::string(found.value.error), message);
    CHECK_EQ(std::string(read(gpu).error), message);
    CHECK(!apply(gpu, {{3, 15000}}).ok);
    CHECK_EQ(bench.card.count("BoostTableSet"), 0u);
    bench.curve.rows[8] = whole;
    CHECK_EQ(read(gpu).count, 128u);
}

TEST(vf_curve_errors_name_the_read_that_failed) {
    {
        Bench bench;
        dc_gpu* gpu = bench.card.open();
        CHECK_EQ(read(gpu).count, 128u);
        bench.curve.get_status = -104;
        CHECK_EQ(std::string(read(gpu).error), "delta-table read failed (status -104)");
        bench.curve.get_status = 0;
        bench.curve.curve_status = -3;
        const dc_vf_curve failed = read(gpu);
        CHECK_EQ(std::string(failed.error), "curve read failed (status -3)");
        CHECK_EQ(failed.count, 0u);
        bench.card.nvapi.erase(id::VfpCurve);
        CHECK_EQ(std::string(read(bench.card.open()).error), "VF curve APIs unavailable");
    }
    Bench kepler(turing_rows(), 2);
    CHECK_EQ(std::string(read(kepler.card.open()).error), "V/F curves are not applicable on this GPU");
    CHECK_EQ(kepler.card.count("VfpCurve"), 0u);
}

TEST(vf_pascal_points_are_halved_and_memory_rows_kept_apart) {
    Bench bench = pascal();
    bench.curve.deltas[10] = 25314;
    dc_gpu* gpu = bench.card.open();
    const dc_vf_curve curve = read(gpu);
    REQUIRE(curve.count == 80);
    const dc_vf_point& point = curve.points[10];
    CHECK(point.idx == 10 && point.volt_mv == 512.5 && point.freq_mhz == 265.57 && point.delta_khz == 25314);
    auto other = sized<dc_vf_other_rows>();
    CHECK(dc_gpu_vf_other_rows(gpu, &other) == DC_OK);
    REQUIRE(other.count == 4);
    CHECK(other.rows[0].idx == 80 && other.rows[0].value == 405.0 && other.rows[0].memory);

    bench.curve.deltas[81] = 7000;
    CHECK_EQ(apply(gpu, {{80, 15000}}),
             (Result{false, "point index 80 is not a GPU V/F point on this card (80 GPU points of 84 entries)"}));
    dc_outcome out{};
    CHECK(dc_gpu_vf_curve_reset(gpu, &out) == DC_OK && out.ok);
    CHECK_EQ(bench.curve.deltas[10], 0);
    CHECK_EQ(bench.curve.deltas[81], 7000);  // a memory row is not part of the curve reset
}

TEST(vf_delta_write_changes_only_the_named_points) {
    Bench bench;
    // Words the core does not understand, served by the getter, must come back in the setter's table.
    void* const get = bench.card.nvapi[id::BoostTableGet];
    void* const set = bench.card.nvapi[id::BoostTableSet];
    const auto opaque = [](u32 row, u32 word) { return static_cast<i32>(0x0A000000 | row << 8 | word); };
    using Entry = int(DC_CALL*)(void*, void*);
    bench.card.nvapi_struct<nv::BoostTable>(id::BoostTableGet, [=](nv::BoostTable& table) {
        const int status = reinterpret_cast<Entry>(get)(nullptr, &table);
        for (u32 row = 0; row < 128; ++row)
            for (u32 word = 0; word < 9; ++word)
                if (word != 5) table.rows[row].w[word] = opaque(row, word);
        table.unk[3] = 0xABCD;
        table.tail[1142] = 0x1234;
        return status;
    });
    int differing = -1;
    bench.card.nvapi_struct<nv::BoostTable>(id::BoostTableSet, [=, &differing](nv::BoostTable& table) {
        differing = table.unk[3] != 0xABCD || table.tail[1142] != 0x1234;
        for (u32 row = 0; row < 128; ++row)
            for (u32 word = 0; word < 9; ++word)
                if (word != 5) differing += table.rows[row].w[word] != opaque(row, word);
        return reinterpret_cast<Entry>(set)(nullptr, &table);
    });
    bench.curve.deltas[7] = 45000;
    auto expected = bench.curve.deltas;
    dc_gpu* gpu = bench.card.open();
    CHECK_EQ(apply(gpu, {{5, 30000}, {9, -15000}, {7, 45000}}), (Result{true, "VF delta table written (2 points changed)"}));
    expected[5] = 30000;
    expected[9] = -15000;
    CHECK(bench.curve.deltas == expected);
    CHECK_EQ(differing, 0);
    CHECK_EQ(apply(gpu, {{5, 30000}}), (Result{true, "no delta changes to apply"}));
    CHECK_EQ(bench.card.count("BoostTableSet"), 1u);
}

TEST(vf_delta_write_refusals_send_nothing) {
    Bench bench;
    dc_gpu* gpu = bench.card.open();
    CHECK(apply(gpu, {{5, 1000001}}).text.find("refusing point 5: delta 1000 MHz") == 0);
    CHECK(apply(gpu, {{4, 15000}, {5, -1000001}}).text.find("refusing point 5: delta -1001 MHz") == 0);
    CHECK(!apply(gpu, {{128, 15000}}).ok);
    bench.curve.get_status = -6;
    CHECK_EQ(apply(gpu, {{5, 15000}}), (Result{false, "pre-write table read failed (status -6)"}));
    CHECK_EQ(bench.card.count("BoostTableSet"), 0u);
    bench.curve.get_status = 0;
    bench.curve.set_status = -104;
    CHECK_EQ(apply(gpu, {{5, 15000}}), (Result{false, "VF table write failed (status -104)"}));
    bench.card.nvapi.erase(id::BoostTableSet);
    CHECK_EQ(apply(bench.card.open(), {{5, 15000}}), (Result{false, "boost-table APIs unavailable"}));
}

TEST(vf_rephase_moves_off_grid_deltas_down_in_one_write) {
    Bench bench;
    dc_gpu* gpu = bench.card.open();
    CHECK_EQ(rephase(gpu), (Result{true, "all 128 deltas already share one 15 MHz phase"}));
    CHECK_EQ(bench.card.count("BoostTableSet"), 0u);
    bench.curve.deltas[3] = -1000;
    bench.curve.deltas[7] = 20000;
    bench.curve.deltas[50] = 30000;
    bench.curve.deltas[100] = 44999;
    CHECK_EQ(rephase(gpu),
             (Result{true, "re-phased 3 off-phase point(s) (idx [3, 7, 100]) onto the common 15 MHz grid"}));
    CHECK(bench.curve.deltas[3] == -15000 && bench.curve.deltas[7] == 15000 && bench.curve.deltas[50] == 30000 &&
          bench.curve.deltas[100] == 30000 && bench.curve.deltas[0] == 0);
    CHECK_EQ(bench.card.count("BoostTableSet"), 1u);

    bench.curve.get_status = -104;
    CHECK_EQ(rephase(gpu), (Result{false, "delta-table read failed (status -104)"}));
    bench.curve.get_status = 0;
    bench.curve.deltas[5] = -1000001;
    CHECK(rephase(gpu).text.find("refusing point 5: delta -1005 MHz") == 0);
    CHECK_EQ(bench.card.count("BoostTableSet"), 1u);
}

TEST(vf_rephase_uses_this_cards_own_bins) {
    Bench bench = pascal();
    bench.clocks.grid = gp102_clocks();
    bench.curve.deltas[4] = 2 * 12657 + 100;
    dc_gpu* gpu = bench.card.open();
    u32 step = 0;
    i32 measured = 0;
    CHECK(dc_gpu_clock_step_khz(gpu, &step, &measured) == DC_OK);
    CHECK_EQ(rephase(gpu),
             (Result{true, "re-phased 1 off-phase point(s) (idx [4]) onto the common 12.66 MHz grid"}));
    CHECK_EQ(bench.curve.deltas[4], static_cast<i32>(2 * step));  // table units are GPC2CLK
}

// ---- the point lock ----

namespace {

struct Held {
    Card card;  // Ampere
    Lock lock{card};
    dc_gpu* gpu = card.open();

    Result set(std::int64_t uv, std::optional<std::int64_t> domain = {}) {
        dc_outcome out{};
        const dc_status status = dc_gpu_vf_lock_set(gpu, uv, domain.has_value(), domain.value_or(0), &out);
        return take(status, out);
    }
    Result clear(std::optional<std::int64_t> domain = {}, std::optional<std::int64_t> uv = {}) {
        dc_outcome out{};
        const dc_status status =
            dc_gpu_vf_lock_clear(gpu, domain.has_value(), domain.value_or(0), uv.has_value(), uv.value_or(0), &out);
        return take(status, out);
    }
    Result recover() {
        dc_outcome out{};
        const dc_status status = dc_gpu_vf_lock_recover(gpu, &out);
        return take(status, out);
    }
    Result self_test() {
        dc_outcome out{};
        const dc_status status = dc_gpu_vf_lock_self_test(gpu, &out);
        return take(status, out);
    }
    bool pending() const { return dc_gpu_vf_lock_recovery_pending(gpu) != 0; }
};
std::vector<std::array<u32, 6>> entries(const std::vector<nv::LockEntry>& table) {
    std::vector<std::array<u32, 6>> out;
    for (const nv::LockEntry& e : table) out.push_back({e.domain, e.unk1, e.lockMode, e.unk2, e.volt_uV, e.unk3});
    return out;
}
const std::string kUnverified = "V/F lock write returned OK but its verification read failed; RECOVERY REQUIRED: "
                                "V/F lock recovery getter failed; refusing to write blind";

}  // namespace

TEST(vf_lock_changes_one_entry_of_the_drivers_table) {
    Held held;
    auto expected = held.lock.table;
    expected[6].lockMode = 3;
    expected[6].volt_uV = 900000;
    CHECK_EQ(held.set(900000), (Result{true, "V/F point lock set on domain 6, requested 900.00 mV - the hardware holds "
                                             "the highest V/F point at or below that"}));
    CHECK(entries(held.lock.table) == entries(expected));
    CHECK(held.card.named("VfLockSet")[0].values[1] == 0xF00D);  // the flags word goes back unchanged
    dc_vf_lock_status status{};
    CHECK(dc_gpu_vf_lock_status(held.gpu, 0, 0, &status) == DC_OK);
    CHECK(status.locked && status.lock.domain == 6 && status.lock.volt_uv == 900000 && status.lock.count == 7);

    held.lock.table[6].lockMode = 0;
    held.lock.table[2].lockMode = 3;  // a lock already held elsewhere is moved, not doubled
    CHECK(held.set(950000).ok);
    CHECK(held.lock.table[2].volt_uV == 950000 && held.lock.table[6].lockMode == 0);
}

TEST(vf_lock_refusals_send_nothing) {
    {
        Held held;
        CHECK_EQ(held.set(900000, 9), (Result{false, "V/F lock: domain 9 is not in the driver's lock table (it lists "
                                                     "[0, 1, 2, 3, 4, 5, 6])"}));
        CHECK_EQ(held.set(2000000), (Result{false, "V/F lock: 2000000 uV outside the sanity envelope [400000..1300000] "
                                                   "uV - the argument is MICROvolts"}));
        held.lock.get_status = -1;
        CHECK_EQ(held.set(900000), (Result{false, "V/F lock: getter failed, refusing to write blind"}));
        CHECK_EQ(held.clear(), (Result{false, "V/F lock: getter failed, refusing to write blind"}));
        CHECK_EQ(held.card.count("VfLockSet"), 0u);
        CHECK(!held.pending());
    }
    Held held;
    held.card.set_nvml_architecture(2);
    held.gpu = held.card.open();
    CHECK_EQ(held.set(900000),
             (Result{false, "V/F point lock unavailable: 0xE440B867 / 0x39442CFB did not both resolve"}));
}

TEST(vf_lock_that_did_not_take_is_rolled_back) {
    Held held;
    held.lock.set_status = -104;
    CHECK_EQ(held.set(900000), (Result{false, "V/F lock write failed (status -104) - needs admin; previous V/F lock "
                                              "state is confirmed restored"}));
    held.lock.set_status = 0;
    held.lock.reassert = true;
    CHECK_EQ(held.set(900000), (Result{false, "V/F lock write returned OK but the requested lock was not read back; "
                                              "previous V/F lock state is confirmed restored"}));
    CHECK(!held.pending());
}

TEST(vf_lock_recovers_after_its_readback_failed) {
    Held held;
    const auto before = entries(held.lock.table);
    held.lock.fail_get_after_set = true;
    CHECK_EQ(held.set(900000), (Result{false, kUnverified}));
    CHECK(held.pending());
    CHECK_EQ(held.set(850000), (Result{false, "V/F lock: the previous change needs recovery before another hold"}));
    CHECK(!held.recover().ok && held.pending());  // the getter is still silent
    held.lock.get_status = 0;
    CHECK_EQ(held.recover(), (Result{true, "previous V/F lock state restored and verified"}));
    CHECK(!held.pending());
    CHECK(entries(held.lock.table) == before);
    CHECK_EQ(held.recover(), (Result{true, "no V/F lock recovery is pending"}));
}

TEST(vf_lock_recovery_leaves_another_tools_request_alone) {
    Held held;
    held.lock.fail_get_after_set = true;
    held.set(900000);
    held.lock.get_status = 0;
    held.lock.table[6].volt_uV = 875000;
    CHECK_EQ(held.recover(),
             (Result{false, "V/F lock target changed concurrently; leaving its current request untouched"}));
    CHECK(held.pending());
    CHECK_EQ(held.lock.table[6].volt_uV, 875000u);
    CHECK_EQ(held.card.count("VfLockSet"), 1u);
}

TEST(vf_lock_recovery_record_can_be_carried_over) {
    Held held;
    auto record = sized<dc_vf_lock_recovery>();
    record.pending = 1;
    record.domain = 6;
    record.previous_mode = 0;
    record.previous_uv = 0;
    record.requested_mode = 3;
    record.requested_uv = 900000;
    held.lock.table[6].lockMode = 3;
    held.lock.table[6].volt_uV = 900000;
    CHECK(dc_gpu_vf_lock_recovery_set(held.gpu, &record) == DC_OK);
    auto back = sized<dc_vf_lock_recovery>();
    CHECK(dc_gpu_vf_lock_recovery_get(held.gpu, &back) == DC_OK);
    CHECK(back.pending == 1 && back.domain == 6 && back.requested_uv == 900000);
    CHECK(held.recover().ok);
    CHECK_EQ(held.lock.table[6].lockMode, 0u);
    record.size = 4;
    CHECK(dc_gpu_vf_lock_recovery_set(held.gpu, &record) == DC_E_ARGUMENT);
}

TEST(vf_lock_release_touches_only_point_locks) {
    Held held;
    CHECK_EQ(held.clear(), (Result{true, "no V/F point lock was set"}));
    auto& table = held.lock.table;
    table[0].lockMode = 2;  // an NVML frequency lock, in kHz
    table[0].volt_uV = 1500000;
    table[3].lockMode = table[6].lockMode = 3;
    table[3].volt_uV = table[6].volt_uV = 900000;
    auto expected = table;
    expected[3].lockMode = expected[6].lockMode = 0;
    CHECK_EQ(held.clear(6, 850000),
             (Result{true, "this V/F request is no longer held; the current target request was left untouched"}));
    CHECK_EQ(held.clear(9),
             (Result{false, "V/F lock domain 9 is missing; refusing to assume it was released"}));
    CHECK_EQ(held.card.count("VfLockSet"), 0u);
    CHECK_EQ(held.clear(), (Result{true, "V/F point lock released (domains 3, 6)"}));
    CHECK(entries(table) == entries(expected));
    dc_vf_lock_status status{};
    CHECK(dc_gpu_vf_lock_status(held.gpu, 1, 9, &status) == DC_OK);
    CHECK_EQ(std::string(status.error), "V/F lock domain 9 is missing; its current state is unknown");
}

TEST(vf_lock_release_that_failed_says_so) {
    Held held;
    held.lock.table[6].lockMode = 3;
    held.lock.set_status = -6;
    CHECK_EQ(held.clear(), (Result{false, "V/F lock release failed (status -6) - needs admin"}));
    held.lock.set_status = 0;
    held.lock.reassert = true;
    CHECK_EQ(held.clear(), (Result{false, "V/F lock release returned OK but the card still reports a lock - another "
                                          "tool is re-asserting it"}));
    held.lock.reassert = false;
    held.lock.fail_get_after_set = true;
    CHECK_EQ(held.clear(), (Result{false, "V/F lock release was sent, but the verification read failed"}));
}

TEST(vf_lock_self_test_is_an_identity_write) {
    Held held;
    held.lock.table[0].lockMode = 2;
    held.lock.table[6].lockMode = 3;
    const auto before = entries(held.lock.table);
    CHECK_EQ(held.self_test(), (Result{true, "V/F lock self-test passed: identity write accepted, state unchanged, "
                                             "7 entries, locked ['0:mode2', '6:mode3']"}));
    CHECK(entries(held.lock.table) == before);
    held.lock.set_status = -6;
    CHECK_EQ(held.self_test(), (Result{false, "V/F lock self-test: the driver REFUSED an identity write (status -6) - "
                                              "do not use the V/F lock here"}));
    held.lock.set_status = 0;
    held.lock.fail_get_after_set = true;
    CHECK_EQ(held.self_test(),
             (Result{false, "V/F lock self-test: identity write was accepted but the getter stopped answering"}));
}

// ---- the planners ----

namespace {

dc_vfp_num whole(std::int64_t value) { return {DC_VFP_INT, 0, value, 0}; }
dc_vfp_num real(double value) { return {DC_VFP_FLOAT, 0, 0, value}; }

// Ten points 25 mV apart from 700 mV, idx 10..19: a flat pair at 1560 and a flat top at 1605.
std::vector<dc_vf_point> small_curve() {
    std::vector<dc_vf_point> points;
    for (const double mhz : {1500, 1515, 1530, 1560, 1560, 1590, 1605, 1605, 1605, 1605}) {
        const u32 k = static_cast<u32>(points.size());
        points.push_back({10 + k, 700 + 25.0 * k, mhz, 0});
    }
    return points;
}
// idx -> new delta in kHz
std::map<u32, std::int64_t> plan(const dc_vfp_change* changes, u32 count) {
    std::map<u32, std::int64_t> out;
    for (u32 k = 0; k < count; ++k) {
        CHECK_EQ(changes[k].delta_khz.kind, DC_VFP_INT);
        CHECK_EQ(changes[k].new_mhz, changes[k].old_mhz + changes[k].delta_khz.i / 1000.0);  // no delta was set before
        out[changes[k].idx] = changes[k].delta_khz.i;
    }
    return out;
}
using Plan = std::map<u32, std::int64_t>;

}  // namespace

TEST(vf_plan_peak_is_the_lowest_voltage_of_the_reachable_top) {
    const auto points = small_curve();
    auto peak = sized<dc_vfp_peak>();
    CHECK(dc_vfp_peak_info(points.data(), points.size(), nullptr, &peak) == DC_OK);
    CHECK(peak.found && peak.peak_mhz == 1605 && peak.park_idx == 16 && peak.park_mv == 850 && peak.n_at_peak == 4);
    const dc_vfp_num cap = real(850), low = real(10);
    CHECK(dc_vfp_peak_info(points.data(), points.size(), &cap, &peak) == DC_OK && peak.n_at_peak == 1);
    CHECK(dc_vfp_peak_info(points.data(), points.size(), &low, &peak) == DC_OK && !peak.found);
}

TEST(vf_plan_resolves_a_request_down_and_to_the_start_of_a_flat) {
    const auto points = small_curve();
    const auto at = [&](double mv) {
        const dc_vfp_num request = real(mv);
        u32 pos = 0;
        return dc_vfp_resolve_vf_point(points.data(), points.size(), &request, &pos) == DC_OK
                   ? static_cast<int>(points[pos].idx) : -1;
    };
    CHECK_EQ(at(690), -1);
    CHECK_EQ(at(740), 11);
    CHECK_EQ(at(810), 13);   // 1560 MHz is held at 775 mV, not 800
    CHECK_EQ(at(2000), 16);  // above the curve: the top frequency, at its lowest voltage
}

TEST(vf_plan_deflatten_makes_the_capped_point_the_unique_top) {
    const auto points = small_curve();
    const dc_vfp_num cap = real(900), ceiling = whole(1605000), extra = whole(0), step = whole(15000);
    auto out = sized<dc_vfp_deflatten>();
    CHECK(dc_vfp_compute_deflatten(points.data(), points.size(), &cap, nullptr, &extra, &step, &out) == DC_OK);
    CHECK((plan(out.changes, out.change_count) == Plan{{18, 15000}, {19, 15000}}));
    CHECK(out.boundary_idx == 18 && out.unique && !out.clamped && out.ceil_after_mhz == 1620);

    // At a ceiling the points below are lowered instead, one bin each.
    CHECK(dc_vfp_compute_deflatten(points.data(), points.size(), &cap, &ceiling, &extra, &step, &out) == DC_OK);
    CHECK((plan(out.changes, out.change_count) == Plan{{10, -15000}, {11, -15000}, {12, -15000}, {13, -30000},
                                                       {14, -15000}, {15, -30000}, {16, -30000}, {17, -15000}}));
    CHECK(out.clamped && out.unique && out.lowered == 8 && out.ceil_after_mhz == 1605);
}

TEST(vf_plan_hard_deflatten_reports_the_points_the_driver_will_lift) {
    const auto points = small_curve();
    const dc_vfp_num floor = real(800), target = whole(1700000), low = whole(1540000), step = whole(15000);
    auto out = sized<dc_vfp_hard>();
    CHECK(dc_vfp_compute_hard_deflatten(points.data(), points.size(), &floor, &target, &step, &out) == DC_OK);
    CHECK((plan(out.changes, out.change_count) ==
           Plan{{14, 135000}, {15, 105000}, {16, 90000}, {17, 90000}, {18, 90000}, {19, 90000}}));
    CHECK(out.target_mhz == 1695 && out.n_flat == 6 && out.parks_at_floor && out.park_mv == 800);
    CHECK(out.lifted_below == 4 && out.lift_max_mhz == 90 && out.has_lift_lowest && out.lift_lowest_mv == 700);
    // A target below the untouched points: the card parks under the floor and the plan says so.
    CHECK(dc_vfp_compute_hard_deflatten(points.data(), points.size(), &floor, &low, &step, &out) == DC_OK);
    CHECK(!out.parks_at_floor && out.park_mv == 775 && out.park_mhz == 1560 && out.lifted_below == 0);
}

TEST(vf_plan_ramp_gives_each_voltage_its_own_clock) {
    const auto points = small_curve();
    const dc_vfp_num low = real(775), cap = real(900), ceiling = whole(1620000), step = whole(15000);
    auto out = sized<dc_vfp_ramp>();
    CHECK(dc_vfp_compute_ramp(points.data(), points.size(), &low, &cap, nullptr, &step, &out) == DC_OK);
    CHECK((plan(out.changes, out.change_count) == Plan{{14, 15000}, {17, 15000}, {18, 30000}}));  // nothing is lowered
    CHECK(out.rungs == 6 && out.delivered == 6 && out.top_mhz == 1635 && out.floor_cost_mhz == 0);
    CHECK(dc_vfp_compute_ramp(points.data(), points.size(), &low, &cap, &ceiling, &step, &out) == DC_OK);
    CHECK(out.clamped && out.delivered == 5 && out.top_mhz == 1620);
}

TEST(vf_plan_predicts_what_the_driver_evaluates) {
    // Never decreasing, and at most `rise` between neighbours, repaired by raising the lower one.
    const std::vector<dc_vfp_num> khz{whole(1500000), whole(1485000), whole(1500000), whole(1700000), whole(1690000)};
    const dc_vfp_num rise = whole(45000);
    std::vector<std::int64_t> out(khz.size());
    CHECK(dc_vfp_evaluate_curve_law(khz.data(), khz.size(), &rise, out.data(), out.size()) == DC_OK);
    CHECK((out == std::vector<std::int64_t>{1565000, 1610000, 1655000, 1700000, 1700000}));
}

TEST(vf_plan_rephase_rounds_down_to_the_most_common_phase) {
    const std::vector<dc_vfp_num> deltas{whole(-1000), whole(0), whole(0), whole(20000), whole(30000)};
    const dc_vfp_num step = whole(15000), zero = whole(0);
    auto out = sized<dc_vfp_rephase>();
    CHECK(dc_vfp_compute_rephase(deltas.data(), deltas.size(), &step, &out) == DC_OK);
    REQUIRE(out.change_count == 2);
    CHECK(out.phase == 0 && out.changes[0].pos == 0 && out.changes[0].delta_khz == -15000 && out.changes[1].pos == 3 &&
          out.changes[1].delta_khz == 15000);
    const std::vector<dc_vfp_num> tie{whole(5000), whole(0)};  // the first phase seen wins
    CHECK(dc_vfp_compute_rephase(tie.data(), tie.size(), &step, &out) == DC_OK);
    CHECK(out.phase == 5000 && out.change_count == 1 && out.changes[0].delta_khz == -10000);
    CHECK(dc_vfp_compute_rephase(tie.data(), tie.size(), &zero, &out) == DC_E_VFP_MOD_ZERO);
}

TEST(vf_plan_rejects_input_it_cannot_order) {
    std::vector<dc_vf_point> points(DC_VFP_POINTS + 1, dc_vf_point{0, 800, 1500, 0});
    auto peak = sized<dc_vfp_peak>();
    CHECK(dc_vfp_peak_info(points.data(), points.size(), nullptr, &peak) == DC_E_ARGUMENT);
    const std::vector<dc_vfp_num> khz{whole(1500000), whole((std::int64_t{1} << 53) + 1)};
    const dc_vfp_num rise = whole(45000);
    std::int64_t out[2]{};
    CHECK(dc_vfp_evaluate_curve_law(khz.data(), khz.size(), &rise, out, 2) == DC_E_VFP_BIG_INT);
    auto small = small_curve();
    small[2].volt_mv = std::numeric_limits<double>::quiet_NaN();
    std::vector<dc_vfp_num> values(small.size(), whole(1500000));
    std::vector<std::int64_t> evaluated(small.size());
    std::vector<u32> order(small.size());
    CHECK(dc_vfp_predict_curve(small.data(), small.size(), values.data(), &rise, evaluated.data(), order.data(),
                               order.size()) == DC_E_VFP_UNORDERED);
}
