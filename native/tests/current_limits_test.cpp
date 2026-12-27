// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// Current limits: the table layouts, the rows each generation names, and the
// verified write of one policy's request.
#include "rm_fixture.h"

#include <cstdlib>

using namespace fake;

namespace {

// NVML's architecture numbers.
constexpr u32 kPascal = 4, kVolta = 5, kTuring = 6, kAmpere = 7, kAda = 8, kBlackwell = 10;

// Two named rails, as this generation reports them, and a policy the core does not name.
std::map<u32, Policy> blackwell_table() {
    std::map<u32, Policy> table{{13, {0x12, 13, 1, 1, 300000, 5001000}},
                                {14, {0x12, 12, 1, 1, 120000, 5001000}},
                                {31, {0xD5, 4, 9, 1, 2, 3}}};
    table[13].request = 150000;
    table[14].request = 60000;
    table[31].request = 87654;
    return table;
}
struct Bench {
    Card card;
    RmDriver driver;
    explicit Bench(std::map<u32, Policy> table = blackwell_table(), u32 arch = kBlackwell, const char* layout = "turing")
        : driver(card, policy_abi(layout), std::move(table)) {
        card.set_nvml_architecture(arch);
    }
    dc_gpu* open() { return card.open(); }
};
void allow_xoc(dc_gpu* gpu, bool on) { CHECK(dc_gpu_clkdom_flags_set(gpu, 0, on) == DC_OK); }
bool starts(const std::string& text, const std::string& prefix) { return text.rfind(prefix, 0) == 0; }

// The SET a write of this policy must send: the GET's own words, one selector bit, one request.
std::vector<u32> expected_set(const RmDriver& driver, u32 policy, u32 value) {
    std::vector<u32> words = driver.control();
    words[driver.abi.control_mask] = 1u << policy;
    words[driver.control_word(policy)] = value;
    return words;
}
std::vector<dc_current_unavailable> unavailable(dc_gpu* gpu) {
    std::vector<dc_current_unavailable> rows(8, sized<dc_current_unavailable>());
    uint32_t count = 0;
    CHECK(dc_cl_unavailable(gpu, rows.data(), 8, &count) == DC_OK);
    rows.resize(count);
    return rows;
}
bool choice_is(dc_gpu* gpu, std::optional<u32> wanted) {
    int32_t has = 0;
    u32 choice = 0;
    return dc_rm_layout_choice_get(gpu, &has, &choice) == DC_OK && (has != 0) == wanted.has_value() &&
           (!wanted || choice == *wanted);
}

}  // namespace

// ---- tables -----------------------------------------------------------------------------------------

TEST(current_layout_catalogue) {
    for (const PolicyAbi& first : kPolicyAbis) {
        if (first.fallback) continue;
        dc_power_layout rows[DC_POWER_LAYOUTS_MAX];
        for (dc_power_layout& row : rows) row = sized<dc_power_layout>();
        uint32_t count = 0, expected = 0;
        CHECK(dc_power_layouts_lookup(first.get, first.packet, first.params, rows, DC_POWER_LAYOUTS_MAX, &count) ==
              DC_OK);
        for (const PolicyAbi& abi : kPolicyAbis) {
            if (abi.get != first.get || abi.packet != first.packet) continue;
            REQUIRE(expected < count);
            const dc_power_layout& row = rows[expected++];
            const auto got = std::vector<u32>{row.sizes[0], row.sizes[1], row.sizes[2], row.sizes[3], row.info_base,
                row.info_stride, row.status_base, row.status_stride, row.control_base, row.control_stride,
                row.has_status_mask_word ? row.status_mask_word : 1,
                row.has_control_mask_word ? row.control_mask_word : 4};
            const auto want = std::vector<u32>{abi.info, abi.status, abi.control, abi.control, abi.info_base,
                abi.info_stride, abi.status_base, abi.status_stride, abi.control_base, abi.control_stride,
                abi.status_mask, abi.control_mask};
            if (!CHECK(got == want)) std::printf("  in layout %s\n", abi.name);
            CHECK_EQ(row.has_commands != 0, abi.get == kGet26);
            const u32 old_family[] = {0x20802618, 0x20802619, 0x2080261A, 0x2080261B};
            if (row.has_commands) CHECK(std::equal(std::begin(old_family), std::end(old_family), row.commands));
        }
        CHECK_EQ(count, expected);
    }
    uint32_t count = 9;
    CHECK(dc_power_layouts_lookup(kGetA6, 54424, 54356, nullptr, 0, &count) == DC_OK);
    CHECK_EQ(count, 0u);
}

TEST(current_named_policies_per_generation) {
    struct Named {
        u32 policy;
        const char* label;
        u32 type, channel, normal;
    };
    const std::map<u32, std::vector<Named>> expected{
        {kPascal, {{13, "Core current", 0x0B, 11, 500000}}},
        {kTuring, {{13, "Core current", 0x0B, 19, 500000}}},
        {kAmpere, {{13, "Core current", 0x0F, 19, 500000}}},
        {kAda, {{13, "Core current", 0x0F, 19, 500000}}},
        {kBlackwell, {{13, "Core current", 0x12, 13, 500000}, {14, "Other rail current", 0x12, 12, 200000}}},
    };
    for (u32 arch = 0; arch < 16; ++arch) {
        dc_generation_policy rows[DC_GENERATION_POLICIES_MAX];
        uint32_t count = 0;
        CHECK(dc_generation_policies(1, arch, rows, DC_GENERATION_POLICIES_MAX, &count) == DC_OK);
        const auto found = expected.find(arch);
        const std::vector<Named> want = found == expected.end() ? std::vector<Named>{} : found->second;
        REQUIRE(count == want.size());
        for (uint32_t i = 0; i < count; ++i)
            CHECK(rows[i].policy == want[i].policy && std::string(rows[i].label) == want[i].label &&
                  rows[i].type == want[i].type && rows[i].channel == want[i].channel &&
                  rows[i].normal_maximum_ma == want[i].normal);
    }
    uint32_t count = 9;
    CHECK(dc_generation_policies(0, kTuring, nullptr, 0, &count) == DC_OK && count == 0);
}

// ---- reading ----------------------------------------------------------------------------------------

TEST(current_every_layout_reads_the_row_and_writes_only_its_request) {
    for (const PolicyAbi& abi : kPolicyAbis) {
        Bench bench({{2, {0, 9, 0, 1, 2, 3}}, {13, {0x0B, 19, 1, 1000, 350780, 390000}}, {31, {0xD5, 4, 9, 1, 2, 3}}},
                    kTuring, abi.name);
        RmDriver& driver = bench.driver;
        driver.policies[13].request = 300000;
        dc_gpu* gpu = bench.open();
        driver.clear();
        const auto rows = currents(gpu);
        if (!CHECK(rows.size() == 1)) {
            std::printf("  layout %s: %s\n", abi.name, current_error(gpu).c_str());
            continue;
        }
        const dc_current_row& row = rows[0];
        CHECK_EQ(std::string(row.label), "Core current");
        CHECK(row.policy == 13 && row.channel == 19);
        CHECK(row.minimum_ma == 1000 && row.maximum_ma == 390000 && row.default_ma == 350780);
        CHECK(row.normal_maximum_ma == 390000 && row.limit_ma == 300000);
        CHECK(row.requested_ma == 300000 && row.value_ma == 1000);
        CHECK(driver.sets.empty());
        // A GET carries nothing but the policy mask.
        for (const auto& [op, mask_word] :
             {std::pair{kInfo, abi.info / 4}, {kControl, abi.control_mask}, {kStatus, abi.status_mask}})
            for (std::size_t i = 0; i < driver.requests[op].size(); ++i)
                if (driver.requests[op][i] != (i == mask_word ? driver.mask() : 0)) {
                    CHECK(!"a GET sent an unexplained word");
                    break;
                }

        const std::vector<u32> wanted = expected_set(driver, 13, 299000);
        CHECK_EQ(set_current(gpu, 13, 299000).text, "Core current set to 299 A; effective limit verified");
        REQUIRE(driver.sets.size() == 1);
        CHECK(driver.sets[0].params == wanted);
    }
}

TEST(current_normal_maximum_stays_inside_the_adapters_range) {
    const struct {
        u32 arch, policy;
        Policy row;
        u32 normal;
    } cases[] = {
        {kPascal, 13, {0x0B, 11, 1, 1, 204700, 218000}, 218000},
        {kTuring, 13, {0x0B, 19, 1, 1, 350780, 390000}, 390000},
        {kAmpere, 13, {0x0F, 19, 1, 1, 243000, 270000}, 270000},
        {kAda, 13, {0x0F, 19, 1, 1, 243000, 5001000}, 500000},
        {kAda, 13, {0x0F, 19, 1, 1, 650000, 900000}, 650000},  // a default above the usual ceiling
        {kBlackwell, 13, {0x12, 13, 1, 1, 300000, 5001000}, 500000},
        {kBlackwell, 14, {0x12, 12, 1, 1, 120000, 5001000}, 200000},
    };
    for (const auto& c : cases) {
        Bench bench({{c.policy, c.row}}, c.arch);
        const auto rows = currents(bench.open());
        REQUIRE(rows.size() == 1);
        CHECK_EQ(rows[0].normal_maximum_ma, c.normal);
        CHECK_EQ(rows[0].maximum_ma, c.row.maximum);
    }
}

TEST(current_layout_that_fits_is_chosen_once) {
    Bench bench(blackwell_table(), kBlackwell, "modern");  // the third layout of its power GET
    dc_gpu* gpu = bench.open();
    CHECK(choice_is(gpu, std::nullopt));
    CHECK_EQ(currents(gpu).size(), 2u);
    CHECK(choice_is(gpu, 2));
    bench.driver.clear();
    CHECK_EQ(currents(gpu).size(), 2u);
    CHECK((bench.driver.ops == std::vector<u32>{kInfo, kControl, kStatus}));
    CHECK_EQ(bench.driver.captures, 1u);
}

TEST(current_a_driver_that_refuses_every_layout_is_reported) {
    Bench bench(blackwell_table(), kBlackwell, "modern");
    bench.driver.faults[{kInfo, RmDriver::kEvery}].rm = 0x1F;
    dc_gpu* gpu = bench.open();
    CHECK(currents(gpu).empty());
    CHECK_EQ(current_error(gpu), "");  // not a failed read: this interface is not understood
    CHECK_EQ(current_error(gpu, DC_CL_ERROR),
             "no known policy-info layout fits this driver (20000-byte info: policy info layout rejected (RM 0x1F); "
             "8632-byte info: policy info layout rejected (RM 0x1F); "
             "20512-byte info: policy info layout rejected (RM 0x1F))");
    CHECK_EQ(bench.driver.count(kInfo), 3u);
    CHECK_EQ(bench.driver.count(kControl) + bench.driver.count(kSet), 0u);
}

TEST(current_a_failed_read_neither_changes_the_layout_nor_stays) {
    Bench bench(blackwell_table(), kBlackwell, "modern-252");
    dc_gpu* gpu = bench.open();
    CHECK_EQ(currents(gpu).size(), 2u);
    bench.driver.clear();
    bench.driver.faults[{kStatus, RmDriver::kEvery}].rm = 0x55;
    CHECK(currents(gpu).empty());
    CHECK_EQ(current_error(gpu), "policy request failed (NTSTATUS 0, RM 0x55)");
    CHECK(choice_is(gpu, 0));
    const Outcome refused = set_current(gpu, 13, 200000);
    CHECK(!refused.ok);
    CHECK(bench.driver.sets.empty());
    bench.driver.faults.clear();
    CHECK_EQ(currents(gpu).size(), 2u);
    CHECK_EQ(current_error(gpu), "");
}

TEST(current_an_interrupted_escape_recaptures_the_transport) {
    Bench bench;
    dc_gpu* gpu = bench.open();
    CHECK_EQ(currents(gpu).size(), 2u);
    CHECK_EQ(bench.driver.captures, 1u);
    bench.driver.clear();
    bench.driver.faults[{kControl, RmDriver::kEvery}].nt = -1;
    CHECK(currents(gpu).empty());
    CHECK_EQ(current_error(gpu), "policy request failed (NTSTATUS -1, RM 0x0)");
    CHECK(choice_is(gpu, std::nullopt));
    bench.driver.faults.clear();
    CHECK_EQ(currents(gpu).size(), 2u);
    CHECK(bench.driver.captures >= 2);
}

TEST(current_an_invalid_record_hides_only_its_own_row) {
    const std::pair<const char*, std::function<void(Policy&)>> cases[] = {
        {"policy 13: invalid current record (type=0x11, channel=13, unit=1, min/default/max=1/300000/5001000)",
         [](Policy& p) { p.type = 0x11; }},
        {"policy 13: invalid current record (type=0x12, channel=13, unit=0, min/default/max=1/300000/5001000)",
         [](Policy& p) { p.unit = 0; }},
        {"policy 13: invalid current record (type=0x12, channel=13, unit=1, min/default/max=400000/300000/5001000)",
         [](Policy& p) { p.minimum = 400000; }},
        {"policy 13: invalid current record (type=0x12, channel=13, unit=1, min/default/max=1/300000/299999)",
         [](Policy& p) { p.maximum = 299999; }},
    };
    for (const auto& [message, damage] : cases) {
        Bench bench;
        damage(bench.driver.policies[13]);
        dc_gpu* gpu = bench.open();
        const auto rows = currents(gpu);
        REQUIRE(rows.size() == 1);
        CHECK_EQ(rows[0].policy, 14u);
        const auto hidden = unavailable(gpu);
        REQUIRE(hidden.size() == 1);
        CHECK_EQ(std::string(hidden[0].error), message);
        CHECK_EQ(set_current(gpu, 13, 200000).text, "policy 13: " + std::string(message) + "; nothing written");
        CHECK(bench.driver.sets.empty());
    }
}

TEST(current_a_table_whose_blocks_disagree_is_not_read) {
    const std::pair<u32, u32> damage[] = {{kControl, 3}, {kControl, 4}, {kStatus, 1}};  // header and mask words
    for (const auto& [op, word] : damage) {
        Bench bench;
        bench.driver.faults[{op, RmDriver::kEvery}].reply = [word = word](u32* packet) { packet[17 + word] ^= 1u << 14; };
        dc_gpu* gpu = bench.open();
        CHECK(currents(gpu).empty());
        CHECK_EQ(current_error(gpu, DC_CL_ERROR), "current-policy layout or mask differs from the measured ABI");
        CHECK(!set_current(gpu, 13, 200000).ok && bench.driver.sets.empty());
    }
}

TEST(current_a_renumbered_channel_is_not_called_the_core_rail) {
    Bench bench;
    bench.driver.policies[13].channel = 7;
    const auto rows = currents(bench.open());
    REQUIRE(rows.size() == 2);
    CHECK_EQ(std::string(rows[0].label), "Policy 13 current (channel 7)");
    CHECK_EQ(std::string(rows[1].label), "Other rail current");
}

TEST(current_a_policy_read_earlier_does_not_vanish_silently) {
    Bench bench;
    dc_gpu* gpu = bench.open();
    CHECK_EQ(currents(gpu).size(), 2u);
    const Policy other = bench.driver.policies[14];
    bench.driver.policies.erase(14);
    CHECK_EQ(currents(gpu).size(), 1u);
    CHECK_EQ(current_error(gpu),
             "policy 14 was read earlier this session and is now not exposed in the driver's policy mask");
    CHECK_EQ(set_current(gpu, 14, 100000).text,
             "policy 14: not exposed in the driver's policy mask; nothing written");
    bench.driver.policies[14] = other;
    CHECK_EQ(currents(gpu).size(), 2u);
    CHECK_EQ(current_error(gpu), "");
}

TEST(current_unsupported_cards_send_nothing) {
    const std::pair<const char*, std::function<void(Bench&)>> cases[] = {
        {"another generation", [](Bench& b) { b.card.set_nvml_architecture(kVolta); }},
        {"no generation", [](Bench& b) { b.card.set_nvml_architecture(std::nullopt); }},
        {"no NVAPI", [](Bench& b) { b.card.with_nvapi = false; }},
    };
    for (const auto& [name, prepare] : cases) {
        Bench bench;
        prepare(bench);
        dc_gpu* gpu = bench.open();
        if (!CHECK(currents(gpu).empty() && !set_current(gpu, 13, 200000).ok && bench.driver.ops.empty()))
            std::printf("  with %s\n", name);
        CHECK_EQ(current_error(gpu), "NVAPI unavailable or GPU generation unsupported");
    }
    Bench empty(std::map<u32, Policy>{});
    CHECK(currents(empty.open()).empty());
    CHECK_EQ(empty.driver.count(kControl) + empty.driver.count(kStatus), 0u);
}

// ---- writing ----------------------------------------------------------------------------------------

TEST(current_requests_outside_the_mode_are_refused) {
    Bench bench;
    dc_gpu* gpu = bench.open();
    const auto text = [&](std::int64_t policy, std::int64_t ma) { return set_current(gpu, policy, ma).text; };
    const std::string normal = "Core current must be between 0.001 and 500 A in the current mode";
    for (const std::int64_t ma : {std::int64_t{0}, std::int64_t{-1}, std::int64_t{500001}, std::int64_t{1} << 32})
        CHECK_EQ(text(13, ma), normal);
    CHECK_EQ(text(14, 200001), "Other rail current must be between 0.001 and 200 A in the current mode");
    for (const std::int64_t policy : {-1, 2, 12, 31, 45})
        CHECK_EQ(text(policy, 100000), "not a supported current policy");
    CHECK(bench.driver.sets.empty() && pins(gpu).empty());

    allow_xoc(gpu, true);
    CHECK_EQ(text(13, 5001001), "Core current must be between 0.001 and 5001 A in the current mode");
    CHECK_EQ(text(13, 600000), "Core current set to 600 A; effective limit verified");
    // Leaving the extended mode keeps the value in force reachable, and nothing above it.
    allow_xoc(gpu, false);
    CHECK_EQ(text(13, 600001), "Core current must be between 0.001 and 600 A in the current mode");
    CHECK_EQ(text(13, 500000), "Core current set to 500 A; effective limit verified");
    CHECK_EQ(text(13, 500001), normal);
}

TEST(current_a_verified_value_is_pinned_unless_told_otherwise) {
    Bench bench;
    dc_gpu* gpu = bench.open();
    CHECK(set_current(gpu, 13, 200000, false).ok);
    CHECK(pins(gpu).empty());
    CHECK(set_current(gpu, 13, 300000).ok);
    CHECK((pins(gpu) == std::map<u32, std::int64_t>{{13, 300000}}));
    bench.driver.clear();
    CHECK_EQ(set_current(gpu, 14, 60000).text, "Other rail current already at 60 A");
    CHECK(bench.driver.sets.empty());
    CHECK((pins(gpu) == std::map<u32, std::int64_t>{{13, 300000}, {14, 60000}}));
}

TEST(current_an_unexplained_effective_limit_blocks_the_write) {
    Bench bench;
    bench.driver.policies[13].effective = 140000;  // 150000 requested
    dc_gpu* gpu = bench.open();
    CHECK_EQ(set_current(gpu, 13, 200000).text,
             "selected policy's stored and effective current limits disagree; nothing written");
    CHECK(bench.driver.sets.empty() && pins(gpu).empty());
}

TEST(current_a_stored_but_ineffective_write_is_restored) {
    Bench bench;
    dc_gpu* gpu = bench.open();
    CHECK_EQ(currents(gpu).size(), 2u);
    bench.driver.policies[13].effective = 150000;  // the limit in force never moves
    const std::vector<u32> original = expected_set(bench.driver, 13, 150000);
    const Outcome out = set_current(gpu, 13, 200000);
    CHECK(!out.ok);
    CHECK_EQ(out.text, "effective current-policy read-back disagrees; original current limit restored and verified");
    REQUIRE(bench.driver.sets.size() == 2);
    CHECK_EQ(bench.driver.sets[0].value, 200000u);
    CHECK(bench.driver.sets[1].params == original);
    CHECK(pins(gpu).empty());
}

TEST(current_a_write_that_moves_other_data_is_never_called_verified) {
    Bench bench;
    dc_gpu* gpu = bench.open();
    bench.driver.faults[{kSet, 1}].change = [&] { bench.driver.control_fill[900] ^= 1; };
    const Outcome out = set_current(gpu, 13, 200000);
    CHECK(!out.ok);
    CHECK_EQ(out.text, "current-policy control read-back disagrees; "
                       "restoration could not be verified: restoration read-back disagrees");
    CHECK_EQ(bench.driver.sets.size(), 2u);
    CHECK_EQ(bench.driver.request(13), 150000u);
}

TEST(current_a_refused_write_is_undone_and_its_hold_released) {
    // The driver keeps the clock down after a refused request until it accepts one.
    const std::string refused = "policy request failed (NTSTATUS 0, RM 0x1F)";
    Bench bench;
    dc_gpu* gpu = bench.open();
    bench.driver.faults[{kSet, 1}].rm = 0x1F;
    bench.driver.faults[{kSet, 1}].ignore = true;
    CHECK_EQ(set_current(gpu, 13, 200000).text, refused + "; original current limit restored and verified");
    CHECK_EQ(bench.driver.sets.size(), 2u);

    bench.driver.clear();
    for (std::size_t nth : {1, 2}) {
        bench.driver.faults[{kSet, nth}].rm = 0x1F;
        bench.driver.faults[{kSet, nth}].ignore = true;
    }
    const std::string hold = "a refused request can hold the clock down until the driver accepts one";
    CHECK_EQ(set_current(gpu, 13, 200000).text, refused + "; restoration could not be verified: " + refused +
                                                    "; policy 14 re-sent unchanged and verified, since " + hold);
    REQUIRE(bench.driver.sets.size() == 3);
    CHECK(bench.driver.sets[2].policy == 14 && bench.driver.sets[2].value == 60000);

    bench.driver.clear();
    bench.driver.faults[{kSet, RmDriver::kEvery}] = {0x1F, 0, true, {}, {}};
    CHECK_EQ(set_current(gpu, 13, 200000).text, refused + "; restoration could not be verified: " + refused +
                                                    "; re-sending policy 14 unchanged failed (" + refused + "); " + hold);
    CHECK_EQ(bench.driver.sets.size(), 3u);
    CHECK(pins(gpu).empty());
}

TEST(current_a_failed_read_back_restores_the_original) {
    for (const u32 op : {kInfo, kControl, kStatus}) {
        Bench bench;
        dc_gpu* gpu = bench.open();
        CHECK_EQ(currents(gpu).size(), 2u);
        const std::vector<u32> original = expected_set(bench.driver, 13, 150000);
        bench.driver.faults[{kSet, 1}].change = [&bench, op = op] {
            bench.driver.faults[{op, bench.driver.count(op) + 1}].rm = 0x55;
        };
        const Outcome out = set_current(gpu, 13, 200000);
        CHECK(!out.ok && pins(gpu).empty());
        CHECK_EQ(out.text, "policy request failed (NTSTATUS 0, RM 0x55); original current limit restored and verified");
        REQUIRE(bench.driver.sets.size() == 2);
        CHECK(bench.driver.sets[1].params == original);
    }
}

// ---- a request the driver derived above the policy's maximum -----------------------------------------

namespace {

int32_t confirmed = 0;
std::vector<u32> asked;
int32_t DC_CALL confirm(void*, uint32_t policy, uint32_t requested, uint32_t effective, const uint32_t*, uint32_t info,
                        const uint32_t*, uint32_t control) {
    asked = {policy, requested, effective, info, control};
    return confirmed;
}
std::map<u32, Policy> derived_table() {
    std::map<u32, Policy> table{{2, {0, 9, 0, 100000, 280000, 320000}}, {13, {0x0B, 19, 1, 1000, 350780, 390000}}};
    table[13].request = 517000;  // a raised board limit scaled it past the maximum
    table[13].effective = 390000;
    return table;
}

}  // namespace

TEST(current_a_derived_clamp_needs_confirmation) {
    Bench bench(derived_table(), kTuring);
    dc_gpu* gpu = bench.open();
    confirmed = 0;
    CHECK(currents(gpu, confirm).empty());
    CHECK((asked == std::vector<u32>{13, 517000, 390000, bench.driver.abi.info / 4, bench.driver.abi.control / 4}));
    CHECK(!set_current(gpu, 13, 300000, true, confirm).ok);
    CHECK(bench.driver.sets.empty());

    confirmed = 1;
    const auto rows = currents(gpu, confirm);
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].requested_ma == 517000 && rows[0].limit_ma == 390000 && rows[0].maximum_ma == 390000);
    CHECK_EQ(set_current(gpu, 13, 390001, true, confirm).text,
             "Core current must be between 1 and 390 A in the current mode");
    bench.driver.faults[{kSet, 1}].change = [&] { bench.driver.policies[13].effective.reset(); };
    CHECK_EQ(set_current(gpu, 13, 300000, true, confirm).text, "Core current set to 300 A; effective limit verified");
}

TEST(current_a_derived_request_above_the_maximum_is_never_sent_back) {
    Bench bench(derived_table(), kTuring);
    dc_gpu* gpu = bench.open();
    confirmed = 1;
    bench.driver.faults[{kSet, 1}] = {0x55, 0, true, {}, {}};
    const Outcome out = set_current(gpu, 13, 300000, true, confirm);
    CHECK(!out.ok);
    CHECK(starts(out.text, "policy request failed (NTSTATUS 0, RM 0x55); direct restoration skipped: "
                           "previous current exceeded its reported maximum; "
                           "original current limit unchanged and verified"));
    for (const auto& set : bench.driver.sets) CHECK(set.value <= 390000);
}

// ---- the raw table command ---------------------------------------------------------------------------

TEST(current_raw_write_must_select_one_supported_policy) {
    Bench bench;
    dc_gpu* gpu = bench.open();
    CHECK_EQ(currents(gpu).size(), 2u);
    bench.driver.clear();
    const auto send = [&](u32 mask, bool any_live, u32 command = 0x2080E61B, std::size_t trim = 0) {
        std::vector<u32> params = bench.driver.control(), out(dc_cl_max_words());
        params[4] = mask;
        params.resize(params.size() - trim);
        auto error = sized<dc_error>();
        uint32_t count = 0;
        const dc_status status = dc_cl_rm(gpu, command, params.data(), static_cast<uint32_t>(params.size()), 1,
                                          bench.driver.mask(), any_live, out.data(), dc_cl_max_words(), &count, &error);
        return status == DC_OK ? std::string() : std::string(error.message);
    };
    CHECK_EQ(send(1u << 13 | 1u << 14, false), "current-policy write must select one generation-supported rail");
    CHECK_EQ(send(1u << 31, false), "current-policy write must select one generation-supported rail");
    CHECK_EQ(send(1u << 5, true), "current-policy write must select one policy the validated table lists");
    CHECK_EQ(send(1u << 13, false, 0x2080E633), "unvalidated current-policy command");
    CHECK_EQ(send(1u << 13, false, 0x2080E61B, 1), "unexpected current-policy buffer size");
    CHECK(bench.driver.ops.empty());
    CHECK_EQ(send(1u << 31, true), "");
    REQUIRE(bench.driver.sets.size() == 1);
    CHECK_EQ(bench.driver.sets[0].policy, 31u);
}
