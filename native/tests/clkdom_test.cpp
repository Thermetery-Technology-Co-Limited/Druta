// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// The clock-control block: discovery, frequency and rail requests, retries, and the private clock names.
#include "fake_driver.h"
#include "test.h"

#include <cmath>
#include <numeric>
#include <set>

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
Result set_offset(dc_gpu* gpu, std::int64_t control, double mhz) {
    dc_outcome out{};
    const dc_status status = dc_gpu_clkdom_offset_set(gpu, control, mhz, &out);
    return take(status, out);
}
Result set_rail(dc_gpu* gpu, double mv, std::int64_t control, std::int64_t rail) {
    dc_outcome out{};
    const dc_status status = dc_gpu_rail_offset_set(gpu, mv, control, rail, &out);
    return take(status, out);
}

using List = std::vector<u32>;
List domains(dc_gpu* gpu) {
    List out(32);
    std::size_t count = 0;
    CHECK(dc_gpu_clkdom_domains(gpu, out.data(), out.size(), &count) == DC_OK);
    out.resize(count);
    return out;
}
List ui_controls(dc_gpu* gpu) {
    List out(32);
    std::size_t count = 0;
    CHECK(dc_gpu_clkdom_controls_for_ui(gpu, out.data(), out.size(), &count) == DC_OK);
    out.resize(count);
    return out;
}
struct Layout {
    bool found;
    dc_clkdom_layout value;
    std::string kind, error;
};
Layout layout(dc_gpu* gpu) {
    Layout out{false, sized<dc_clkdom_layout>(), "", ""};
    out.found = dc_gpu_clkdom_layout(gpu, &out.value) == DC_OK;
    auto error = sized<dc_clkdom_error>();
    CHECK(dc_gpu_clkdom_capability_error(gpu, &error) == DC_OK);
    if (error.has_error) out.kind = error.kind, out.error = error.text;
    return out;
}
struct Requests {
    dc_status status;
    dc_clkdom_requests value;
    std::optional<i32> khz(u32 control) const {
        for (u32 k = 0; k < value.count; ++k)
            if (value.rows[k].domain == control) return value.rows[k].freq_khz;
        return {};
    }
};
Requests requests(dc_gpu* gpu) {
    Requests out{DC_OK, sized<dc_clkdom_requests>()};
    out.status = dc_gpu_clkdom_requests(gpu, &out.value);
    return out;
}
bool retry(dc_gpu* gpu) {
    i32 changed = 0;
    CHECK(dc_gpu_retry_clock_capabilities(gpu, 0, 0, &changed) == DC_OK);
    return changed != 0;
}

struct Bench {
    explicit Bench(u32 architecture = 6) : control(card, architecture == 10) { card.set_nvml_architecture(architecture); }
    Card card;
    ClockDomains control;

    // What the driver itself answers for one control now, bypassing the core.
    List block(u32 one) {
        List words(ClockDomains::kBytes / 4);
        words[0] = ClockDomains::kVersion;
        words[2] = 1u << one;
        reinterpret_cast<int(DC_CALL*)(void*, void*)>(card.nvapi[id::ClkDomCtlGet])(nullptr, words.data());
        return words;
    }
};
List differing(const List& a, const List& b) {
    List out;
    for (u32 k = 0; k < a.size(); ++k)
        if (a[k] != b.at(k)) out.push_back(k);
    return out;
}
constexpr u32 word(std::size_t index) { return static_cast<u32>(index); }

}  // namespace

TEST(clkdom_discovery_asks_one_control_at_a_time_and_only_once) {
    Bench bench;
    bench.control.accepted = 0b1000111010;  // 1, 3, 4, 5, 9
    dc_gpu* gpu = bench.card.open();
    CHECK((domains(gpu) == List{1, 3, 4, 5, 9}));
    const auto probes = bench.card.named("ClkDomCtlGet");
    REQUIRE(probes.size() == 32);
    for (u32 k = 0; k < 32; ++k) CHECK_EQ(probes[k].values[0], std::int64_t{1} << k);
    const Layout found = layout(gpu);
    CHECK(found.found && found.kind.empty());
    CHECK_EQ(std::string(found.value.name), "turing");
    CHECK_EQ(bench.card.calls.back().values[0], 2);  // validated on the lowest accepted control
    CHECK((ui_controls(gpu) == List{1, 3, 4, 5, 9}));
    const std::size_t calls = bench.card.calls.size();
    CHECK(domains(gpu).size() == 5 && layout(gpu).found);
    CHECK_EQ(bench.card.calls.size(), calls);

    dc_clkdom_probe_error errors[32]{};
    std::size_t count = 0;
    CHECK(dc_gpu_clkdom_probe_errors(gpu, errors, 32, &count) == DC_OK);
    REQUIRE(count == 27);
    CHECK(errors[0].domain == 0 && std::string(errors[0].text) == "status -1");
}

TEST(clkdom_layout_follows_the_architecture) {
    const struct {
        u32 architecture;
        const char* name;
        u32 freq;
        List controls;
    } rows[] = {
        {4, "turing", 0x10C, {0, 1, 2, 3, 5, 9}}, {6, "turing", 0x10C, {0, 1, 2, 3, 4, 5, 9}},
        {7, "turing", 0x10C, {1, 2, 3, 5, 9}},    {8, "turing", 0x10C, {1, 2, 3, 5, 9}},
        {10, "blackwell", 0x114, {1, 2, 3, 4, 8}},
    };
    for (const auto& row : rows) {
        Bench bench(row.architecture);
        dc_gpu* gpu = bench.card.open();
        const Layout found = layout(gpu);
        REQUIRE(found.found);
        CHECK_EQ(std::string(found.value.name), row.name);
        CHECK_EQ(found.value.freq_khz, row.freq);
        CHECK(ui_controls(gpu) == row.controls);
    }
    for (const u32 architecture : {2u, 3u, 5u, 9u}) {  // an answer would not prove what the fields mean
        Bench bench(architecture);
        const Layout found = layout(bench.card.open());
        CHECK(!found.found);
        CHECK_EQ(found.kind, "unsupported_layout");
        CHECK_EQ(found.error, "clock-control field layout is unknown for architecture " + std::to_string(architecture));
        CHECK_EQ(bench.card.count("ClkDomCtlGet"), 0u);
    }
}

TEST(clkdom_layout_needs_an_exact_echo) {
    {
        Bench bench;
        bench.control.echo_mask = false;
        const Layout found = layout(bench.card.open());
        CHECK_EQ(found.kind, "unavailable");
        CHECK_EQ(found.error, "no clock-control domain answered; Refresh capabilities retries discovery");
    }
    {
        Bench bench;
        dc_gpu* gpu = bench.card.open();
        CHECK_EQ(domains(gpu).size(), 10u);
        bench.control.echo_version = 0x161A4;  // the driver changes its mind after discovery
        const Layout found = layout(gpu);
        CHECK_EQ(found.kind, "unsupported_response");
        CHECK_EQ(found.error, "clock-control response did not echo the expected version and mask");
    }
    {
        Bench bench;
        bench.control.fail_after = 10;
        const Layout found = layout(bench.card.open());
        CHECK_EQ(found.kind, "read_failure");
        CHECK_EQ(found.error, "clock-control validation read failed with status -5");
        CHECK(set_offset(bench.card.gpu, 1, 45) ==
              (Result{false, "clock-domain layout is not validated for this generation/runtime ABI"}));
    }
    Bench bench;
    bench.card.nvapi.erase(id::ClkDomCtlGet);
    CHECK_EQ(layout(bench.card.open()).error,
             "clock-control getter is unavailable; Refresh capabilities retries discovery");
}

TEST(clkdom_labels_name_only_what_was_measured) {
    const struct {
        u32 architecture, control;
        const char* label;
    } rows[] = {
        {6, 1, "XBAR"}, {6, 9, "HOST"}, {6, 4, "HUB"}, {6, 6, "domain 6"}, {4, 4, "domain 4"}, {7, 1, "Crossbar"}, {7, 0, "domain 0"},
        {7, 9, "HOST?"}, {8, 9, "HOST?"}, {10, 3, "SYSCLK"}, {10, 4, "VIDEO"}, {10, 0, "control 0"},
    };
    for (const auto& row : rows) {
        Bench bench(row.architecture);
        char text[64]{};
        std::size_t needed = 0;
        CHECK(dc_gpu_clkdom_control_label(bench.card.open(), row.control, text, sizeof(text), &needed) == DC_OK);
        CHECK_EQ(std::string(text), row.label);
    }
    i32 inert = 0;
    {
        Bench pascal(4);  // GP102 stores XBAR, SYS and VIDEO offsets and ignores them
        dc_gpu* gpu = pascal.card.open();
        CHECK(dc_gpu_clkdom_delta_inert(gpu, 1, 1, &inert) == DC_OK && inert == 1);
        CHECK(dc_gpu_clkdom_delta_inert(gpu, 1, 2, &inert) == DC_OK && inert == 0);
        CHECK(dc_gpu_clkdom_offset_slider_offered(gpu, 2) == 1 && dc_gpu_clkdom_offset_slider_offered(gpu, 1) == 0);
    }
    Bench ampere(7);
    CHECK(dc_gpu_clkdom_delta_inert(ampere.card.open(), 1, 2, &inert) == DC_E_UNAVAILABLE);  // not measured
}

TEST(clkdom_requests_come_from_one_read) {
    Bench bench;
    bench.control.entries[1].freq_khz = 45000;
    bench.control.entries[9].freq_khz = -30000;
    bench.control.entries[3].msvdd_uv = 12500;
    dc_gpu* gpu = bench.card.open();
    CHECK(layout(gpu).found);
    bench.card.calls.clear();
    const Requests read = requests(gpu);
    REQUIRE(read.status == DC_OK && read.value.count == 10);
    CHECK(read.khz(1) == 45000 && read.khz(9) == -30000 && read.khz(0) == 0);
    CHECK(read.value.rows[1].mode == 9 && read.value.rows[3].msvdd_uv == 12500);
    CHECK(bench.card.calls == (std::vector<Call>{{"ClkDomCtlGet", {0x3FF}}}));
    double mhz = 0;
    CHECK(dc_gpu_clkdom_xbar_offset_mhz(gpu, &mhz) == DC_OK && mhz == 45);

    bench.control.get_status = -7;
    Requests failed = requests(gpu);
    CHECK(failed.status == DC_E_UNAVAILABLE);
    CHECK_EQ(std::string(failed.value.error), "clock-domain read failed (status -7)");
    CHECK_EQ(dc_gpu_clkdom_offset_read_pending(gpu), 1);
    bench.control.get_status = 0;
    bench.control.echo_mask = false;
    failed = requests(gpu);
    CHECK_EQ(std::string(failed.value.error), "clock-domain block did not echo its version and requested mask");
    CHECK(layout(gpu).found);  // a failed request read does not take the established controls away
}

TEST(clkdom_offset_write_changes_one_dword_of_the_drivers_block) {
    for (const u32 architecture : {6u, 10u}) {
        Bench bench(architecture);
        dc_gpu* gpu = bench.card.open();
        CHECK(layout(gpu).found);
        const List served = bench.block(1);
        bench.card.calls.clear();
        CHECK_EQ(set_offset(gpu, 1, 50),
                 (Result{true, "XBAR offset +0 -> +50 MHz (requested; the driver floors to whole clock bins)"}));
        CHECK(bench.card.calls ==
              (std::vector<Call>{{"ClkDomCtlGet", {2}}, {"ClkDomCtlGet", {2}}, {"ClkDomCtlSet", {2}}}));
        REQUIRE(bench.control.sets.size() == 1);
        CHECK((differing(served, bench.control.sets[0]) == List{word(bench.control.freq_word(1))}));
        CHECK_EQ(bench.control.entries[1].freq_khz, 50000);
        CHECK_EQ(set_offset(gpu, 1, 50), (Result{true, "XBAR offset already +50 MHz; no write needed"}));
        CHECK_EQ(bench.control.sets.size(), 1u);
    }
}

TEST(clkdom_offset_rounds_half_to_even) {
    const std::pair<double, i32> rows[] = {{49.5, 50000}, {50.5, 50000}, {51.5, 52000}, {-2.5, -2000}};
    Bench bench;
    dc_gpu* gpu = bench.card.open();
    for (const auto& [mhz, khz] : rows) {
        bench.control.entries[1].freq_khz = 7;
        CHECK(set_offset(gpu, 1, mhz).ok);
        CHECK_EQ(bench.control.entries[1].freq_khz, khz);
    }
}

TEST(clkdom_offset_refusals_write_nothing) {
    Bench bench;
    dc_gpu* gpu = bench.card.open();
    const struct {
        std::int64_t control;
        double mhz;
        const char* message;
    } rows[] = {
        {12, 50, "domain 12 is not one this driver accepts ([0, 1, 2, 3, 4, 5, 6, 7, 8, 9])"},
        {-1, 50, "clock domain must be an integer control index"},
        {32, 50, "clock domain must be an integer control index"},
        {1, 3e6, "clock-domain offset exceeds the signed 32-bit kHz range"},
        {1, std::nan(""), "clock-domain offset exceeds the signed 32-bit kHz range"},
    };
    for (const auto& row : rows) CHECK_EQ(set_offset(gpu, row.control, row.mhz), (Result{false, row.message}));

    bench.control.drift = true;  // another client changes the block between the two reads
    CHECK_EQ(set_offset(gpu, 1, 50),
             (Result{false, "clock-domain block changed between reads; no write issued"}));
    bench.control.drift = false;
    bench.control.fail_after = bench.control.successes + 1;
    CHECK_EQ(set_offset(gpu, 1, 50), (Result{false, "verification read failed (status -5)"}));
    bench.control.fail_after.reset();
    bench.control.echo_mask = false;
    CHECK_EQ(set_offset(gpu, 1, 50),
             (Result{false, "clock-domain block did not echo its version and requested mask"}));
    CHECK(bench.control.sets.empty());
    bench.control.echo_mask = true;
    bench.control.set_status = -3;
    CHECK_EQ(set_offset(gpu, 1, 50), (Result{false, "clock-domain write failed (status -3)"}));
    bench.card.nvapi.erase(id::ClkDomCtlSet);
    CHECK_EQ(set_offset(bench.card.open(), 1, 50), (Result{false, "per-domain clock control unavailable"}));
}

TEST(clkdom_core_rail_offset_is_bounded_and_read_back) {
    Bench bench;
    dc_gpu* gpu = bench.card.open();
    const List served = bench.block(0);
    CHECK_EQ(set_rail(gpu, 25, 0, 0),
             (Result{true, "core rail (NVVDD) stored request +0.00 -> +25.00 mV; physical voltage response is unverified"}));
    REQUIRE(bench.control.sets.size() == 1);
    CHECK((differing(served, bench.control.sets[0]) == List{word(bench.control.nvvdd_word(0))}));
    double mv = 0;
    CHECK(dc_gpu_rail_offset_read(gpu, 0, 0, &mv) == DC_OK && mv == 25);
    CHECK_EQ(set_rail(gpu, 250, 0, 0), (Result{false, "NVVDD offset 250 mV is outside Druta's -100..200 mV bound"}));
    CHECK(dc_gpu_clkdom_flags_set(gpu, 0, 1) == DC_OK);
    CHECK(set_rail(gpu, 250, 0, 0).ok);
    CHECK(!set_rail(gpu, 501, 0, 0).ok);
    CHECK(dc_gpu_clkdom_flags_set(gpu, 0, 0) == DC_OK);
    CHECK(set_rail(gpu, 240, 0, 0).ok);  // a request already stored past the bound can still be lowered
    bench.control.reassert = true;
    CHECK_EQ(set_rail(gpu, 100, 0, 0),
             (Result{false, "NVVDD request readback mismatch: requested +100, stored +240 mV"}));
    bench.control.fail_after = bench.control.successes + 2;
    CHECK_EQ(set_rail(gpu, 100, 0, 0),
             (Result{false, "NVVDD request sent, but its readback is unavailable or invalid"}));
}

TEST(clkdom_msvdd_offset_needs_the_opt_in_but_its_reset_does_not) {
    Bench bench;
    dc_gpu* gpu = bench.card.open();
    CHECK_EQ(set_rail(gpu, 10, 3, 1), (Result{false, "MSVDD offset requires the experimental XOC opt-in"}));
    CHECK(bench.control.sets.empty());
    CHECK(dc_gpu_clkdom_flags_set(gpu, 1, 1) == DC_OK);
    const List served = bench.block(3);
    CHECK_EQ(set_rail(gpu, 10, 3, 1), (Result{true, "MSVDD request stored at control 3: +10 mV; register readback "
                                                    "matched, physical voltage response is unverified"}));
    CHECK((differing(served, bench.control.sets[0]) == List{word(bench.control.msvdd_word(3))}));
    CHECK_EQ(set_rail(gpu, 501, 3, 1), (Result{false, "MSVDD offset is outside -500..500 mV"}));
    u32 written[4]{};
    std::size_t count = 0;
    CHECK(dc_gpu_msvdd_domains_get(gpu, 0, written, 4, &count) == DC_OK && count == 1 && written[0] == 3);

    CHECK(dc_gpu_clkdom_flags_set(gpu, 0, 0) == DC_OK);
    dc_outcome out{};
    CHECK(dc_gpu_msvdd_offset_reset(gpu, 3, &out) == DC_OK && out.ok);
    CHECK_EQ(bench.control.entries[3].msvdd_uv, 0);
}

TEST(clkdom_rail_capability_stays_with_the_named_control) {
    Bench bench;
    bench.control.entries[5].msvdd_uv = 20000;
    dc_gpu* gpu = bench.card.open();
    const auto capability = [&](std::int64_t rail, std::optional<std::int64_t> control) {
        auto out = sized<dc_rail_offset_capability>();
        CHECK(dc_gpu_rail_offset_capability(gpu, rail, control.has_value(), control.value_or(0), &out) == DC_OK);
        return out;
    };
    const auto chosen = capability(1, 5);
    CHECK(chosen.available && chosen.domain == 5 && chosen.value_mv == 20 && chosen.experimental);
    CHECK(capability(0, {}).domain == 0);
    for (const std::int64_t frequency_only : {4, 6}) CHECK(!capability(1, frequency_only).available);  // HUB, unknown
    const auto unknown = capability(1, 4);
    CHECK_EQ(std::string(unknown.reason), "no understood rail-offset control record answered");
    CHECK_EQ(std::string(capability(2, {}).reason), "unknown rail offset index");
}

TEST(clkdom_failed_discovery_is_retried_a_bounded_number_of_times) {
    Bench bench;
    bench.control.accepted = 0b101;  // XBAR, SYS, HUB, VIDEO and HOST do not answer yet
    dc_gpu* gpu = bench.card.open();
    CHECK((ui_controls(gpu) == List{0, 2}));
    bench.card.calls.clear();
    CHECK(!retry(gpu) && bench.card.calls.empty());  // the first call only arms the timer
    bench.card.now += 0.9;
    CHECK(!retry(gpu) && bench.card.calls.empty());
    bench.card.now += 0.1;
    CHECK(!retry(gpu));
    CHECK(bench.card.calls ==
          (std::vector<Call>{{"ClkDomCtlGet", {2}}, {"ClkDomCtlGet", {8}}, {"ClkDomCtlGet", {16}}, {"ClkDomCtlGet", {32}}, {"ClkDomCtlGet", {512}}}));
    bench.control.accepted = 0x3FF;
    bench.card.now += 2.9;
    CHECK(!retry(gpu));
    bench.card.now += 0.1;
    CHECK(retry(gpu));
    CHECK((ui_controls(gpu) == List{0, 1, 2, 3, 4, 5, 9}));
}

TEST(clkdom_retry_budget_ends_and_refresh_restores_it) {
    Bench bench;
    bench.control.accepted = 0;
    dc_gpu* gpu = bench.card.open();
    CHECK(!layout(gpu).found);
    for (int k = 0; k < 10; ++k, bench.card.now += 1) retry(gpu);
    bench.card.calls.clear();
    bench.control.accepted = 0x3FF;
    for (int k = 0; k < 100; ++k, bench.card.now += 10) CHECK(!retry(gpu));
    CHECK(bench.card.calls.empty());
    CHECK(dc_gpu_refresh_capabilities(gpu, nullptr) == DC_OK);
    CHECK(layout(gpu).found);
}

TEST(clkdom_one_failed_read_recovers_without_a_refresh) {
    {
        Bench bench;
        bench.control.accepted = 0x3FF | 1u << 31;
        bench.control.fail_after = 11;  // discovery ends on a success; the validation read fails
        bench.control.fail_times = 1;
        dc_gpu* gpu = bench.card.open();
        CHECK(!layout(gpu).found);
        retry(gpu);
        bench.card.now += 1;
        CHECK(retry(gpu));
        CHECK(layout(gpu).found);
    }
    Bench bench;
    dc_gpu* gpu = bench.card.open();
    CHECK(layout(gpu).found);
    bench.control.fail_after = bench.control.successes;
    bench.control.fail_times = 1;
    CHECK(requests(gpu).status == DC_E_UNAVAILABLE);
    CHECK_EQ(dc_gpu_clkdom_offset_read_pending(gpu), 1);
    retry(gpu);
    bench.card.now += 1;
    CHECK(retry(gpu));
    CHECK_EQ(dc_gpu_clkdom_offset_read_pending(gpu), 0);
}

// ---- the compact version-1 block of older drivers ----

namespace {

struct Compact {
    static constexpr u32 kVersion = 0x10964, kBytes = 0x964, kHeader = 0x64, kStride = 0x48;
    static constexpr std::size_t word(u32 control, u32 offset) { return (kHeader + control * kStride + offset) / 4; }
    explicit Compact(u32 architecture) {
        card.set_nvml_architecture(architecture);
        for (u32 d = 0; d < 32; ++d) mode[d] = architecture == 4 ? 4 : d == 0 ? 8 : 9;
        card.nvapi[id::ClkDomCtlGet] = bind<int(void*, void*)>([this](void*, void* data) {
            auto* words = static_cast<u32*>(data);
            versions.insert(words[0]);
            if (words[0] != kVersion) return v2_status;
            if (!words[2] || words[2] & ~accepted) return -1;
            if (echo_only) return 0;
            for (u32 d = 0; d < 32; ++d) {
                if (!(words[2] >> d & 1)) continue;
                for (u32 k = 0; k < kStride / 4; ++k) words[word(d, 4 * k)] = 0xAC000000 | d << 8 | k;
                words[word(d, 0)] = mode[d];
                words[word(d, 0x2C)] = static_cast<u32>(khz[d]);
            }
            served.assign(words, words + kBytes / 4);
            return 0;
        });
        card.nvapi[id::ClkDomCtlSet] = bind<int(void*, void*)>([this](void*, void* data) {
            const auto* words = static_cast<const u32*>(data);
            sets.emplace_back(words, words + kBytes / 4);
            for (u32 d = 0; d < 32 && !reassert; ++d)
                if (words[2] >> d & 1) khz[d] = static_cast<i32>(words[word(d, 0x2C)]);
            return 0;
        });
    }
    Card card;
    u32 accepted = 0b1000101111;  // 0, 1, 2, 3, 5, 9
    int v2_status = -9;           // "incompatible structure version"
    bool echo_only = false, reassert = false;
    u32 mode[32];
    i32 khz[32]{};
    List served;
    std::vector<List> sets;
    std::set<u32> versions;
};

}  // namespace

TEST(clkdom_older_drivers_use_the_compact_block) {
    for (const u32 architecture : {4u, 6u}) {
        Compact old(architecture);
        const u32 control = architecture == 4 ? 2 : 1;  // the one with a measured effect
        dc_gpu* gpu = old.card.open();
        const Layout found = layout(gpu);
        REQUIRE(found.found);
        CHECK(found.value.version == Compact::kVersion && found.value.header == Compact::kHeader &&
              found.value.stride == Compact::kStride && found.value.freq_khz == 0x2C);
        CHECK_EQ(found.value.has_nvvdd_uv, architecture == 4 ? 1 : 0);
        CHECK_EQ(found.value.has_msvdd_uv, 0);
        CHECK(set_offset(gpu, control, -45).ok);
        REQUIRE(old.sets.size() == 1);
        CHECK_EQ(old.khz[control], -45000);
        CHECK(requests(gpu).khz(control) == -45000);
        CHECK(set_offset(gpu, control, 0).ok);
        CHECK((differing(old.sets[0], old.sets[1]) == List{word(Compact::word(control, 0x2C))}));
        CHECK_EQ(old.sets[0][Compact::word(control, 0x44)], 0xAC000011u | control << 8);  // opaque words kept
    }
    Compact old(4);
    dc_gpu* gpu = old.card.open();
    old.reassert = true;
    CHECK_EQ(set_offset(gpu, 2, 10), (Result{false, "clock-domain request sent, but V1 readback differs"}));
}

TEST(clkdom_compact_block_needs_an_explicit_version_rejection) {
    {
        Compact old(4);
        old.v2_status = -1;  // some other failure says nothing about the version
        CHECK(!layout(old.card.open()).found);
        CHECK((old.versions == std::set<u32>{ClockDomains::kVersion}));
    }
    {
        Compact old(7);
        CHECK(!layout(old.card.open()).found);
        CHECK((old.versions == std::set<u32>{ClockDomains::kVersion}));
    }
    Compact old(6);
    old.echo_only = true;  // status 0 with nothing filled in
    dc_gpu* gpu = old.card.open();
    CHECK(!layout(gpu).found);
    CHECK(!set_offset(gpu, 1, 45).ok);
    CHECK(old.sets.empty());
}

// ---- the private clock rows and their names ----

namespace {

struct Clock {
    u32 domain, prog_khz, flags, meas_khz, source;
};
List payload(const std::vector<Clock>& clocks) {
    List words(DC_PRIV_CLK_WORDS);
    for (const Clock& c : clocks) {
        words[2 * c.domain] = c.prog_khz;
        words[2 * c.domain + 1] = c.flags;
        words[64 + 7 * c.domain] = c.meas_khz;
        words[65 + 7 * c.domain] = c.source;
    }
    return words;
}
// domain -> "NAME grade scale"
std::map<u32, std::string> names(const List& words, std::optional<u32> core, std::optional<u32> memory,
                                 std::optional<u32> architecture) {
    auto out = sized<dc_clock_domains>();
    CHECK(dc_clock_domains_classify(words.data(), words.size(), core.has_value(), core.value_or(0), memory.has_value(),
                                    memory.value_or(0), architecture.has_value(), architecture.value_or(0), &out) == DC_OK);
    std::map<u32, std::string> found;
    for (u32 k = 0; k < out.count; ++k) {
        const dc_clock_domain_row& row = out.rows[k];
        found[row.domain] = std::string(row.name) + " " + row.grade + " " + std::to_string(row.scale);
    }
    return found;
}
const std::vector<Clock> kTuring{{0, 1935000, 0x11, 1920000, 32}, {1, 1600500, 0x11, 1601000, 0},
                                 {2, 1695000, 0x11, 1695000, 0},  {4, 7000500, 0x13, 7000500, 32},
                                 {6, 1080000, 0x01, 1080000, 32}, {31, 3, 0, 3, 32}};
const std::vector<Clock> kPascal{{4, 5005000, 0x13, 5005000, 32}, {15, 3796000, 0x11, 3795000, 32},
                                 {16, 3670000, 0x11, 3668000, 15}, {31, 3, 0, 3, 32}};

}  // namespace

TEST(clkdom_clock_names_are_earned_against_public_readings) {
    auto turing = names(payload(kTuring), 1935, 7000, 6);
    CHECK_EQ(turing[0], "GPC confirmed 1");
    CHECK_EQ(turing[1], "XBAR confirmed 1");
    CHECK_EQ(turing[2], "SYSCLK likely 1");
    CHECK_EQ(turing[4], "MEM confirmed 1");
    CHECK_EQ(turing[6], " unnamed 1");
    CHECK_EQ(turing[31], "PCIe link gen likely 1");
    auto blind = names(payload(kTuring), {}, 7000, {});  // neither a core reading nor an architecture
    CHECK_EQ(blind[0], "GPC likely 1");
    CHECK_EQ(blind[4], "MEM confirmed 1");
    auto pascal = names(payload(kPascal), 1898, 5005, 4);  // the graphics clock is published doubled
    CHECK_EQ(pascal[15], "GPC2CLK confirmed 2");
    CHECK_EQ(pascal[16], "XBAR2CLK likely 2");
    CHECK_EQ(pascal[0], " unpopulated 1");
}

TEST(clkdom_clock_rows_carry_both_readings) {
    auto out = sized<dc_clock_domains>();
    const List words = payload(kTuring);
    Card card;
    dc_gpu* gpu = card.open();
    CHECK(dc_gpu_clock_domains(gpu, words.data(), 1, 1935, 1, 7000, &out) == DC_OK);
    REQUIRE(out.count > 0);
    const dc_clock_domain_row& gpc = out.rows[0];
    CHECK(gpc.domain == 0 && gpc.has_delta_mhz && gpc.prog_mhz == 1935 && gpc.meas_mhz == 1920 && gpc.delta_mhz == -15);
    CHECK(gpc.srcid == 32 && gpc.flags == 0x11);
    card.nvapi_u32(id::AllClocksPriv, 0, -1);
    CHECK(dc_gpu_clock_domains(gpu, nullptr, 1, 1935, 1, 7000, &out) == DC_E_UNAVAILABLE);
}

TEST(clkdom_controls_pair_with_the_clocks_they_move) {
    const auto pairs = [](dc_gpu* gpu, const List& live) {
        dc_clkdom_pair out[32]{};
        std::size_t count = 0;
        CHECK(dc_gpu_clkdom_pairing(gpu, 1, live.data(), live.size(), out, 32, &count) == DC_OK);
        std::map<u32, u32> found;
        for (std::size_t k = 0; k < count; ++k) found[out[k].control] = out[k].domain;
        return found;
    };
    using Pairs = std::map<u32, u32>;
    {
        Bench bench;
        dc_gpu* gpu = bench.card.open();
        CHECK((pairs(gpu, {4}) == Pairs{}));  // too idle to tell; not remembered
        CHECK((pairs(gpu, {0, 1, 2}) == Pairs{{1, 1}, {3, 2}, {5, 21}, {9, 5}}));
    }
    Bench ampere(7);
    CHECK((pairs(ampere.card.open(), {}) == Pairs{{1, 1}, {2, 4}, {3, 2}, {5, 21}, {9, 5}}));
}

TEST(clkdom_blackwell_counters_are_checked_for_plausibility) {
    Bench bench(10);
    std::map<u32, u32> counters{{0, 2610000}, {1, 999}, {2, 2100000}, {4, 14800000}};
    bench.card.nvapi[id::ClkMeasureFreq] = bind<int(void*, void*)>([&](void*, void* data) {
        auto* words = static_cast<u32*>(data);
        if (words[1] == 2) return -5;
        words[2] = counters.at(words[1]);
        return 0;
    });
    dc_clkdom_measurement rows[8]{};
    std::size_t count = 0;
    CHECK(dc_gpu_clkdom_measurements(bench.card.open(), rows, 8, &count) == DC_OK);
    REQUIRE(count == 4);
    CHECK(std::string(rows[0].name) == "gpc" && rows[0].has_value && rows[0].value_khz == 2610000);
    CHECK(std::string(rows[1].name) == "xbar" && !rows[1].has_value);  // below 1 MHz is not a clock
    CHECK(std::string(rows[2].name) == "sys" && !rows[2].has_value);   // one failure leaves the others
    CHECK(std::string(rows[3].name) == "memory" && rows[3].value_khz == 14800000);
}
