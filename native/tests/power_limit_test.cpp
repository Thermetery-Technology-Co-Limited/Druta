// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// The board power limit, the policies the driver derives from it, and the two
// routes a board request can take: NVML and the live client request.
#include "rm_fixture.h"

#include <cmath>

using namespace fake;

namespace {

constexpr u32 kEvery = RmDriver::kEvery;
const std::string kRestored = "; original limit restored and verified";
const std::string kHold = "a refused request can hold the clock down until the driver accepts one";
const std::string kLower = "; downstream power/current limits can be lower";
const std::string kFollow = "; the driver may recalculate other policies" + kLower;
const std::string kNotNumber = "power limit must be a finite number in whole milliwatts";
using Bound = std::pair<std::int64_t, std::int64_t>;
using Writes = std::vector<std::pair<u32, u32>>;
using Watts = std::vector<std::int64_t>;

bool starts(const std::string& text, const std::string& head) { return text.rfind(head, 0) == 0; }
bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }
bool ends(const std::string& text, const std::string& tail) {
    return text.size() >= tail.size() && text.compare(text.size() - tail.size(), tail.size(), tail) == 0;
}
bool wrote(const RmDriver& driver, const Writes& expected) {
    Writes out;
    for (const RmDriver::Write& set : driver.sets) out.push_back({set.policy, set.value});
    if (out != expected)
        for (const auto& [policy, value] : out) std::printf("  policy %u was written: %u\n", policy, value);
    return out == expected;
}
bool untouched(const RmDriver& driver) {
    return driver.sets.empty() && driver.client_sets.empty() && driver.nvml_writes().empty();
}
void pin(dc_gpu* gpu, const std::map<u32, std::int64_t>& values) {
    std::vector<u32> policies;
    std::vector<int64_t> pinned;
    for (const auto& [policy, value] : values) policies.push_back(policy), pinned.push_back(value);
    CHECK(dc_cl_pins_set(gpu, policies.data(), pinned.data(), static_cast<uint32_t>(policies.size())) == DC_OK);
}
void use_xoc(dc_gpu* gpu, bool on) { CHECK(dc_gpu_clkdom_flags_set(gpu, 0, on) == DC_OK); }

// A 260 W Turing-class board: seven policies follow its request, the others stand alone.
// The driver reports 3.125 % more than the board request as its effective limit.
const std::map<u32, Policy> kTitan = {
    {0, {0x0B, 11, 0, 20000, 5001000, 5001000}}, {1, {3, 8, 0, 1, 1001000, 1001000}},
    {2, {0, 9, 0, 100000, 260000, 320000}},      {3, {3, 3, 0, 1000, 63000, 74000}},
    {4, {3, 4, 0, 1000, 143000, 167000}},        {5, {3, 5, 0, 1000, 143000, 167000}},
    {7, {4, 3, 1, 1000, 11000, 16500}},          {8, {4, 4, 1, 1000, 17000, 33750}},
    {9, {4, 5, 1, 1000, 17000, 33750}},          {11, {9, 0, 0, 0, 0, 0}},
    {13, {0x0B, 19, 1, 1000, 350780, 390000}},   {14, {0x0B, 11, 0, 1, 5001000, 5001000}},
    {15, {0x0B, 11, 0, 1, 5001000, 5001000}},
};
const std::map<u32, Policy> kPascal = {
    {2, {0, 9, 0, 180000, 321000, 550000}},
    {13, {0x0B, 19, 1, 1000, 350780, 390000}},
    {31, {5, 27, 0, 1000, 63000, 100000}},
};
struct PolicyCard {
    Card card;
    RmDriver driver;
    dc_cl_statics limits = statics(100000, 260000, 320000);
    std::vector<u32> followers{3, 4, 5, 7, 8, 9, 13};
    explicit PolicyCard(std::map<u32, Policy> table = kTitan, const char* layout = "modern-252")
        : driver(card, policy_abi(layout), std::move(table)) {
        card.set_nvml_architecture(6);
        driver.nvml.high = 320000;
        driver.serve_nvml();
        driver.effective_of = [this](u32 index, const Policy& policy) -> u32 {
            if (index == 0 && policy.type == 0x0B) return 20000;
            const u32 value = driver.request(index);
            return index == driver.board ? static_cast<u32>(value * 1.03125) : value;
        };
        driver.coupled = [this] {
            const double share = (static_cast<double>(driver.request(2)) - 260000) / 60000;
            for (const u32 index : followers) {
                Policy& policy = driver.policies.at(index);
                const double room = static_cast<double>(policy.maximum) - policy.standard;
                policy.request = static_cast<u32>(policy.standard + std::nearbyint(share * room));
            }
        };
    }
    Board board() const { return {driver.request(2), limits}; }
    Outcome set(std::int64_t policy, std::int64_t value, bool keep = true) {
        return set_policy(card.gpu, board(), policy, value, keep);
    }
};

// The writer itself, without the checks of the policy list.
Outcome write(dc_gpu* gpu, std::int64_t policy, std::int64_t value) {
    return text_call([&](int32_t* ok, char* text, size_t size, size_t* needed) {
        return dc_cl_write_policy_limit(gpu, policy, value, ok, text, size, needed);
    });
}

struct Step {
    std::string label, message;
    bool ok;
};
std::vector<Step> max_all(dc_gpu* gpu, dc_cl_statics limits, bool xoc = false) {
    std::vector<dc_policy_step> steps(DC_PL_MAX_STEPS, sized<dc_policy_step>());
    uint32_t count = 0;
    CHECK(dc_pl_max_all(gpu, &limits, xoc, steps.data(), DC_PL_MAX_STEPS, &count) == DC_OK);
    std::vector<Step> out;
    for (uint32_t i = 0; i < count; ++i) out.push_back({steps[i].label, steps[i].message, steps[i].ok != 0});
    return out;
}
bool all_ok(const std::vector<Step>& steps) {
    bool ok = !steps.empty();
    for (const Step& step : steps)
        if (!step.ok) ok = false, std::printf("  %s: %s\n", step.label.c_str(), step.message.c_str());
    return ok;
}

}  // namespace

// ---- NVML -------------------------------------------------------------------------------------------

TEST(power_an_nvml_write_is_read_back) {
    PolicyCard bench;
    dc_gpu* gpu = bench.card.open();
    auto& nvml = bench.driver.nvml;
    Outcome out = set_power(gpu, bench.limits, 300000);
    CHECK(out.ok);
    CHECK_EQ(out.text, "power limit configured to 300 W");
    CHECK_EQ(bench.driver.request(2), 300000u);

    nvml.set_status = 4;
    out = set_power(gpu, bench.limits, 310000);
    CHECK(!out.ok && starts(out.text, "power limit failed: "));
    nvml.set_status = 0;
    nvml.reported = 305000;  // the driver keeps something else
    out = set_power(gpu, bench.limits, 310000);
    CHECK(!out.ok);
    CHECK_EQ(out.text, "power limit requested 310 W, but the driver reports a configured limit of 305 W");
    nvml.reported.reset();
    bench.driver.coupled = [&] { nvml.get_status = 9; };
    out = set_power(gpu, bench.limits, 300000);
    CHECK(!out.ok);
    CHECK_EQ(out.text, "power limit was sent, but configured-limit readback failed");
    CHECK(bench.driver.nvml_writes() == (Watts{300000, 310000, 310000, 300000}));

    out = set_power(gpu, bench.limits, 290000);  // nothing readable to verify against
    CHECK(!out.ok);
    CHECK_EQ(out.text, "configured power-limit readback is unavailable; no write issued");
    CHECK_EQ(bench.driver.nvml_writes().size(), 4u);
}

TEST(power_requests_that_cannot_be_right_are_not_sent) {
    PolicyCard bench;
    dc_gpu* gpu = bench.card.open();
    for (const bool xoc : {false, true})
        for (const std::int64_t mw : std::initializer_list<std::int64_t>{0, -1, 0xFFFFFFFF, 1LL << 40}) {
            const Outcome out = set_power(gpu, bench.limits, mw, xoc);
            CHECK(!out.ok);
            CHECK_EQ(out.text, kNotNumber);
        }
    CHECK(bench.driver.ops.empty());
    for (const auto& [mw, watts] : {std::pair<std::int64_t, std::string>{99999, "99.999"}, {320001, "320.001"},
                                    {1999000, "1999"}}) {
        const Outcome out = set_power(gpu, bench.limits, mw);
        CHECK(!out.ok);
        CHECK_EQ(out.text, "power request " + watts + " W out of [100..320] W; extended requests require XOC");
        CHECK(!set_power(gpu, bench.limits, mw, true).ok);  // no live route on this driver
    }
    CHECK(untouched(bench.driver));
}

TEST(power_the_writable_range_needs_evidence_from_the_card) {
    const dc_cl_statics unknown = sized<dc_cl_statics>();
    int64_t low = 0, high = 0;  // what a caller may display authorizes nothing
    CHECK(dc_pl_normal_bounds(&unknown, &low, &high) == DC_OK && low == 50000 && high == 400000);
    {
        PolicyCard bench;
        bench.driver.nvml.low = bench.driver.nvml.high = 0;
        dc_gpu* gpu = bench.card.open();
        const Bounds bounds = power_bounds(gpu, unknown);
        CHECK(bounds.status == DC_E_UNAVAILABLE && bounds.kind == DC_ERR_UNSUPPORTED);
        const Outcome out = set_power(gpu, unknown, 300000);
        CHECK(!out.ok);
        CHECK_EQ(out.text, "hardware power request bounds unavailable; no write issued");
        CHECK(untouched(bench.driver));
    }
    PolicyCard bench;
    bench.driver.nvml.limits_status = 9;
    dc_gpu* gpu = bench.card.open();
    const Bounds bounds = power_bounds(gpu, unknown);
    CHECK(bounds.status == DC_E_UNAVAILABLE && bounds.kind == DC_ERR_TRANSIENT);
    CHECK(!set_power(gpu, unknown, 300000).ok && untouched(bench.driver));
    bench.driver.nvml.limits_status = 0;
    CHECK(power_bounds(gpu, unknown) == (Bound{100000, 320000}));
    bench.driver.nvml.limits_status = 9;  // a range the card has reported outlives a failed read
    CHECK(set_power(gpu, unknown, 300000).ok);
}

TEST(power_the_enforced_limit_never_stands_in_for_the_request) {
    PolicyCard bench;
    bench.card.nvml_u32("nvmlDeviceGetEnforcedPowerLimit", 250000);
    dc_gpu* gpu = bench.card.open();
    int32_t has = 0;
    uint32_t mw = 0;
    CHECK(dc_pl_enforced_read(gpu, &has, &mw) == DC_OK && has && mw == 250000);
    CHECK_EQ(read_power(gpu, bench.limits).value_or(0), 260000u);
    bench.driver.nvml.get_status = 9;
    CHECK(!read_power(gpu, bench.limits));
    CHECK(dc_pl_enforced_read(gpu, &has, &mw) == DC_OK && has && mw == 250000);
}

// ---- the policy table -------------------------------------------------------------------------------

TEST(power_every_policy_of_the_table_is_listed) {
    PolicyCard bench;
    bench.driver.policies[4].request = 150000;
    bench.driver.policies[14].control_type = 7;
    dc_gpu* gpu = bench.card.open();
    pin(gpu, {{4, 155000}});
    const PolicyRead read = read_policies(gpu, bench.board());
    REQUIRE(read.status == DC_OK && read.rows.size() == kTitan.size());
    for (const auto& [index, policy] : kTitan) {
        const dc_policy_row& row = read.rows.at(index);
        CHECK(row.type == policy.type && row.channel == policy.channel && row.unit == static_cast<int32_t>(policy.unit));
        CHECK(row.minimum == policy.minimum && row.default_value == policy.standard && row.maximum == policy.maximum);
        CHECK(row.requested == bench.driver.request(index) && row.limit == bench.driver.effective(index));
        CHECK_EQ(row.value, 1000);
        CHECK_EQ(row.board != 0, index == 2);
        CHECK_EQ(row.named_current != 0, index == 13);
        CHECK_EQ(row.writable != 0, index != 2 && index != 11 && index != 13 && index != 14);
        CHECK_EQ(row.has_pinned != 0, index == 4);
    }
    CHECK_EQ(read.rows.at(4).pinned, 155000);
    CHECK(!read.rows.at(14).consistent && read.rows.at(13).consistent);
}

TEST(power_the_board_policy_is_identified_not_assumed) {
    const dc_cl_statics unknown = sized<dc_cl_statics>();
    const auto maybe = [](const PolicyRead& read) {
        std::map<u32, std::string> out;
        for (const auto& [index, row] : read.rows)
            if (row.maybe_board[0]) {
                out[index] = row.maybe_board;
                CHECK(!row.writable);
            }
        return out;
    };
    {   // Without the board's own range, the one mW request equal to the limit is the board, and stays it.
        PolicyCard bench;
        dc_gpu* gpu = bench.card.open();
        PolicyRead read = read_policies(gpu, {260000, unknown});
        CHECK(read.rows.at(2).board && maybe(read).empty());
        read = read_policies(gpu, {123, unknown});
        CHECK(read.rows.at(2).board && maybe(read).empty());
    }
    {   // Several equal requests: each may be the board, so none is offered.
        PolicyCard bench;
        const std::string reason = "its request equals the Power limit, as another policy's does";
        const PolicyRead read = read_policies(bench.card.open(), {5001000, unknown});
        CHECK(maybe(read) == (std::map<u32, std::string>{{0, reason}, {14, reason}, {15, reason}}));
        CHECK(!read.rows.at(2).board && read.rows.at(4).writable);
    }
    {
        PolicyCard bench;
        dc_gpu* gpu = bench.card.open();
        const PolicyRead read = read_policies(gpu, {{}, unknown});
        const auto rows = maybe(read);
        CHECK_EQ(rows.size(), 9u);  // every mW policy, no mA policy
        CHECK(!rows.count(8));
        const std::string reason = "NVML's power limit is unreadable right now";
        for (const auto& [index, text] : rows) CHECK_EQ(text, reason);
        const Outcome out = set_policy(gpu, {{}, unknown}, 4, 150000);
        CHECK(!out.ok);
        CHECK_EQ(out.text, "policy 4: it may be the board limit (" + reason + ")");
        CHECK(untouched(bench.driver));
    }
}

TEST(power_a_policy_write_changes_one_request_and_reports_what_moved) {
    PolicyCard bench;
    dc_gpu* gpu = bench.card.open();
    const std::vector<u32> before = bench.driver.control();
    Outcome out = bench.set(4, 150000);
    CHECK(out.ok);
    CHECK_EQ(out.text, "policy 4 set to 150 W; effective limit 150 W");
    REQUIRE(wrote(bench.driver, {{4, 150000}}));
    std::vector<u32> expected = before;
    expected[bench.driver.control_word(4)] = 150000;
    expected[4] = 1u << 4;
    CHECK(bench.driver.sets[0].params == expected);

    out = bench.set(8, 17000);
    CHECK(out.ok);
    CHECK_EQ(out.text, "policy 8 already at 17 A");
    CHECK_EQ(bench.driver.sets.size(), 1u);
    CHECK(pins(gpu) == (std::map<u32, std::int64_t>{{4, 150000}, {8, 17000}}));

    bench.driver.clear();
    bench.driver.faults[{kSet, 1}].change = [&] { bench.driver.policies[9].request = 20000; };
    out = bench.set(5, 150000, false);
    CHECK(out.ok);
    CHECK_EQ(out.text, "policy 5 set to 150 W; effective limit 150 W; the driver also changed policies 9");
    CHECK(!pins(gpu).count(5));

    CHECK_EQ(write(gpu, 2, 290000).text,
             "policy 2 set to 290 W; effective limit 299.062 W; the driver also changed policies 3, 4, 5, 7, 8, 9, 13");
}

TEST(power_policies_that_cannot_be_set_are_refused_before_a_write) {
    struct Row {
        std::int64_t policy, value;
        const char* text;
    };
    const Row rows[] = {
        {2, 290000, "policy 2: the board limit is set with the Power limit slider"},
        {11, 100000, "policy 11: it has no range to write"},
        {13, 300000, "policy 13 is set with its current-limit slider"},
        {5, 150000, "policy 5: its record type differs between the driver's blocks"},
        {9, 20000, "policy 9: its request lies outside its own range"},
        {6, 1000, "policy 6 is not in the driver's table"},
        {40, 1000, "policy 40 is not in the driver's table"},
        {-1, 1000, "policy -1 is not in the driver's table"},
        {4, 0, "policy 4 must be between 1 W and 167 W"},
        {4, 167001, "policy 4 must be between 1 W and 167 W"},
        {4, (std::int64_t{1} << 32) + 150000, "policy 4 must be between 1 W and 167 W"},
        {8, 999, "policy 8 must be between 1 A and 33.75 A"},
    };
    PolicyCard bench;
    bench.driver.policies[5].control_type = 5;
    bench.driver.policies[9].request = 40000;
    dc_gpu* gpu = bench.card.open();
    for (const Row& row : rows) {
        const Outcome out = bench.set(row.policy, row.value);
        CHECK(!out.ok);
        CHECK_EQ(out.text, row.text);
    }
    bench.driver.faults[{kInfo, kEvery}].rm = 1;
    Outcome out = bench.set(4, 150000);
    CHECK(!out.ok);
    CHECK_EQ(out.text, "policy request failed (NTSTATUS 0, RM 0x1)");
    bench.driver.clear();
    bench.driver.policies.clear();
    CHECK_EQ(set_policy(gpu, {260000, bench.limits}, 4, 150000).text, "the driver's policy mask is empty");
    CHECK(untouched(bench.driver) && pins(gpu).empty());
}

TEST(power_policies_of_an_unprofiled_generation_are_not_touched) {
    PolicyCard bench;
    bench.card.set_nvml_architecture(5);
    bench.card.open();
    CHECK_EQ(bench.set(4, 150000).text, "current policies are not validated for this GPU generation");
    CHECK(bench.driver.ops.empty());
}

// Each failure is undone, and a read-back that fails is never called a success.
TEST(power_a_failed_policy_write_is_undone) {
    const std::string refused = "policy request failed (NTSTATUS 0, RM 0x1)";
    const std::string unverified = "; restoration could not be verified: ";
    struct Row {
        const char* name;
        std::function<void(PolicyCard&)> arm;
        std::string text;
        Writes writes;
    };
    const Writes undone{{4, 150000}, {4, 143000}};
    const Row rows[] = {
        {"ignored", [](PolicyCard& b) { b.driver.faults[{kSet, 1}].ignore = true; },
         "control read-back disagrees" + kRestored, undone},
        {"moves other data", [](PolicyCard& b) {
             b.driver.faults[{kSet, 1}].change = [&b] { b.driver.policies[5].control_type = 7; };
         }, "control read-back changed data outside the limits" + kRestored, undone},
        {"refused", [](PolicyCard& b) { b.driver.faults[{kSet, 1}] = {1, 0, true, {}, {}}; },
         refused + kRestored, undone},
        {"unreadable afterwards", [](PolicyCard& b) { b.driver.faults[{kControl, 3}].rm = 1; },
         refused + kRestored, undone},
        {"undo ignored", [](PolicyCard& b) {
             b.driver.faults[{kControl, 3}].rm = 1;
             b.driver.faults[{kSet, 2}].ignore = true;
         }, refused + unverified + "restoration read-back disagrees", undone},
        {"undo unreadable", [](PolicyCard& b) {
             b.driver.faults[{kSet, 1}] = {1, 0, true, {}, {}};
             b.driver.faults[{kControl, 3}].rm = 1;
         }, refused + unverified + refused, undone},
        {"undo refused", [](PolicyCard& b) {
             for (const std::size_t nth : {1, 2}) b.driver.faults[{kSet, nth}] = {1, 0, true, {}, {}};
         }, refused + unverified + refused + "; policy 7 re-sent unchanged and verified, since " + kHold,
         {{4, 150000}, {4, 143000}, {7, 11000}}},
    };
    for (const Row& row : rows) {
        PolicyCard bench;
        dc_gpu* gpu = bench.card.open();
        row.arm(bench);
        const Outcome out = bench.set(4, 150000);
        CHECK(!out.ok);
        CHECK_EQ(out.text, "policy 4: " + row.text);
        if (!CHECK(wrote(bench.driver, row.writes))) std::printf("  %s\n", row.name);
        CHECK(pins(gpu).empty());
    }
    PolicyCard bench;
    dc_gpu* gpu = bench.card.open();
    CHECK(write(gpu, 4, 143000).ok);  // already there: only read
    bench.driver.faults[{kInfo, kEvery}].rm = 1;
    CHECK_EQ(write(gpu, 4, 150000).text,
             "policy 4: the policy table could not be read (" + refused + "); nothing written");
    CHECK(untouched(bench.driver));
}

// A refused SET can leave the clock held until the driver accepts one, so an unchanged
// request of another current policy follows it, unless the undo already was accepted.
TEST(power_a_refused_request_is_followed_by_an_accepted_one) {
    const std::string refused = "policy request failed (NTSTATUS 0, RM 0x1F)";
    const std::string kept = "; direct restoration skipped: previous current exceeded its reported maximum; "
                             "original limit unchanged and verified";
    struct Row {
        std::vector<u32> refusals;  // the nth SETs answered with 0x1F
        std::map<u32, u32> requests;
        std::string text;
        Writes writes;
    };
    const Row rows[] = {
        {{1}, {{8, 40000}}, "; policy 7 re-sent unchanged and verified, since " + kHold, {{8, 35000}, {7, 11000}}},
        {{1, 2}, {{8, 40000}}, "; re-sending policy 7 unchanged failed (" + refused + "); " + kHold,
         {{8, 35000}, {7, 11000}}},
        {{1}, {{7, 20000}, {8, 40000}, {9, 40000}, {13, 400000}},
         "; no other in-range current policy to re-send; " + kHold, {{8, 35000}}},
    };
    for (const Row& row : rows) {
        PolicyCard bench;
        for (const auto& [index, value] : row.requests) bench.driver.policies[index].request = value;
        for (const u32 nth : row.refusals) bench.driver.faults[{kSet, nth}] = {0x1F, 0, true, {}, {}};
        const Outcome out = write(bench.card.open(), 8, 35000);
        CHECK(!out.ok);
        CHECK_EQ(out.text, "policy 8: " + refused + kept + row.text);
        CHECK(wrote(bench.driver, row.writes));
    }
    // Nothing follows a SET the driver accepted without effect, or never evaluated.
    const RmDriver::Fault quiet[] = {{0, 0, true, {}, {}}, {0, -1073741823, true, {}, {}}};
    for (const RmDriver::Fault& fault : quiet) {
        PolicyCard bench;
        bench.driver.policies[8].request = 40000;
        bench.driver.faults[{kSet, 1}] = fault;
        const Outcome out = write(bench.card.open(), 8, 35000);
        CHECK(!out.ok && !contains(out.text, "re-sen"));
        CHECK(wrote(bench.driver, {{8, 35000}}));
    }
}

TEST(power_a_short_control_block_selects_in_its_first_word) {
    PolicyCard bench(kPascal, "pascal");
    bench.driver.coupled = {};
    bench.limits = statics(180000, 321000, 550000);
    dc_gpu* gpu = bench.card.open();
    Outcome out = bench.set(31, 64000);
    CHECK(out.ok);
    CHECK_EQ(out.text, "policy 31 set to 64 W; effective limit 64 W");
    REQUIRE(wrote(bench.driver, {{31, 64000}}));
    const std::vector<u32>& sent = bench.driver.sets[0].params;
    CHECK(sent[0] == 1u << 31 && sent[4] == bench.driver.control_fill[4]);  // word 4 is policy 0's data here
    CHECK(pins(gpu) == (std::map<u32, std::int64_t>{{31, 64000}}));

    bench.driver.clear();
    bench.driver.faults[{kSet, 1}].ignore = true;
    out = bench.set(31, 65000);
    CHECK_EQ(out.text, "policy 31: control read-back disagrees" + kRestored);
    CHECK(wrote(bench.driver, {{31, 65000}, {31, 64000}}));
}

// ---- pinned policies --------------------------------------------------------------------------------

TEST(power_pinned_policies_survive_a_board_change) {
    PolicyCard bench;
    dc_gpu* gpu = bench.card.open();
    CHECK(reapply(gpu).ok && bench.driver.ops.empty());  // no pins: nothing is read
    CHECK(bench.set(4, 150000).ok && bench.set(9, 20000).ok);
    bench.driver.clear();
    Outcome out = set_power(gpu, bench.limits, 290000);
    CHECK(out.ok);
    CHECK_EQ(out.text, "power limit configured to 290 W; the driver recalculated policies 4, 9; re-applied your values");
    CHECK(wrote(bench.driver, {{4, 150000}, {9, 20000}}));
    CHECK_EQ(bench.driver.request(5), 155000u);  // not pinned: the driver's value

    bench.driver.clear();
    out = reapply(gpu);
    CHECK(out.ok && out.text.empty() && untouched(bench.driver));

    // The board policy is never pinned: a pin on it goes once the table identifies it.
    pin(gpu, {{2, 250000}, {4, 152000}});
    out = reapply(gpu, 290000);
    CHECK(out.ok);
    CHECK_EQ(out.text, "the driver recalculated policies 4; re-applied your values");
    CHECK(pins(gpu) == (std::map<u32, std::int64_t>{{4, 152000}}));
    CHECK(wrote(bench.driver, {{4, 152000}}));
}

TEST(power_pins_that_cannot_be_reapplied_are_reported_and_kept) {
    PolicyCard bench;
    dc_gpu* gpu = bench.card.open();
    const std::map<u32, std::int64_t> held{{4, 150000}, {5, 151000}, {8, 20000}};
    pin(gpu, held);
    const std::string refused = "policy request failed (NTSTATUS 0, RM 0x1)" + kRestored;
    for (const std::size_t nth : {1, 3}) bench.driver.faults[{kSet, nth}] = {1, 0, true, {}, {}};
    Outcome out = reapply(gpu);
    CHECK(!out.ok);
    CHECK_EQ(out.text, "the driver recalculated policies 4, 5, 8; re-applying your values FAILED: policy 4: " + refused +
                           "; policy 5: " + refused);
    CHECK(wrote(bench.driver, {{4, 150000}, {4, 143000}, {5, 151000}, {5, 143000}, {8, 20000}}));

    bench.driver.clear();
    bench.driver.faults[{kInfo, kEvery}].rm = 1;
    out = reapply(gpu);
    CHECK(!out.ok);
    CHECK_EQ(out.text, "your policy values could not be checked: policy request failed (NTSTATUS 0, RM 0x1)");
    bench.driver.clear();
    bench.driver.policies.clear();
    CHECK_EQ(reapply(gpu).text, "your policy values could not be checked: the policy mask is empty");
    CHECK(pins(gpu) == held && untouched(bench.driver));
}

// ---- back to the driver's value ---------------------------------------------------------------------

TEST(power_stock_hands_a_policy_back_to_the_driver) {
    PolicyCard bench;
    dc_gpu* gpu = bench.card.open();
    CHECK(set_power(gpu, bench.limits, 290000).ok && bench.set(4, 150000).ok && bench.set(5, 150000).ok);
    bench.driver.clear();
    Outcome out = stock(gpu, bench.limits, 4);
    CHECK(out.ok);
    CHECK_EQ(out.text, "policy 4 is back to the driver's value: 155 W; the driver recalculated policies 5; "
                       "re-applied your values");
    CHECK(wrote(bench.driver, {{4, 143000}, {5, 150000}}));  // its default, then the board limit again
    CHECK(bench.driver.nvml_writes() == Watts{290000});
    CHECK(pins(gpu) == (std::map<u32, std::int64_t>{{5, 150000}}));

    CHECK(bench.set(4, 150000).ok);
    bench.driver.clear();
    bench.driver.nvml.set_status = 4;
    out = stock(gpu, bench.limits, 4);
    CHECK(!out.ok);
    CHECK(starts(out.text, "policy 4 is at its default, but re-sending the board limit failed: power limit failed: "));
    CHECK_EQ(bench.driver.request(4), 143000u);
}

TEST(power_a_refused_stock_still_drops_the_pin) {
    PolicyCard bench;
    bench.driver.policies[14].standard = 6000000;
    bench.driver.policies[14].request = 4000000;
    dc_gpu* gpu = bench.card.open();
    const std::pair<u32, const char*> rows[] = {
        {6, "policy 6 is not in the driver's table"},
        {11, "policy 11: it has no range to write"},
        {2, "policy 2: the board limit is set with the Power limit slider"},
        {14, "policy 14: its default lies outside its own range; nothing written"},
    };
    for (const auto& [policy, text] : rows) {
        pin(gpu, {{policy, 150000}, {7, 11000}});
        const Outcome out = stock(gpu, bench.limits, policy);
        CHECK(!out.ok);
        CHECK_EQ(out.text, text);
        CHECK(pins(gpu) == (std::map<u32, std::int64_t>{{7, 11000}}));
    }
    pin(gpu, {{4, 150000}});
    bench.driver.faults[{kInfo, kEvery}].rm = 1;
    CHECK(!stock(gpu, bench.limits, 4).ok && pins(gpu).empty());
    CHECK(untouched(bench.driver));
}

TEST(power_stock_never_ends_an_extended_board_request) {
    ClientBench bench({"modern", 8, 37, 29, 0x30});
    bench.couple();
    bench.driver.policies[7].maximum = 100000;
    bench.driver.serve_nvml();
    dc_gpu* gpu = bench.card.open();
    const dc_cl_statics limits = statics(200000, 321000, 550000);
    CHECK(set_power(gpu, limits, 800000, true).ok);
    bench.driver.clear();
    Outcome out = stock(gpu, limits, 7);
    CHECK(out.ok);
    CHECK_EQ(out.text, "policy 7 is at its rated default: 80 W; board request preserved at 800 W; "
                       "host-derived policy limits were not recomputed");
    CHECK(wrote(bench.driver, {{7, 80000}}));
    CHECK(bench.driver.client_sets.empty() && bench.driver.nvml_writes().empty());

    bench.driver.clear();
    bench.driver.faults[{kSet, 1}].change = [&] { bench.driver.policies[29].request = 700000; };
    bench.driver.policies[7].request = 82000;
    out = stock(gpu, limits, 7);
    CHECK(!out.ok);
    CHECK_EQ(out.text, "policy 7 default was sent, but the board request was not preserved exactly (request changed)");

    bench.driver.clear();
    bench.driver.faults[{kClientInfo, kEvery}].rm = 0x56;
    out = stock(gpu, limits, 7);
    CHECK(!out.ok);
    CHECK_EQ(out.text, "policy default not written: live board request is unreadable");
    CHECK(untouched(bench.driver));
}

// ---- everything to its maximum ----------------------------------------------------------------------

TEST(power_max_all_raises_each_limit_to_its_own_maximum) {
    PolicyCard bench;
    bench.driver.policies[14].request = 4000000;
    bench.driver.policies[15].request = 4000000;
    bench.driver.policies[15].control_type = 7;  // read-only: its blocks disagree
    dc_gpu* gpu = bench.card.open();
    pin(gpu, {{4, 150000}});
    std::vector<Step> steps = max_all(gpu, bench.limits);
    CHECK(all_ok(steps));
    REQUIRE(!steps.empty());
    CHECK(steps[0].label == "power limit" && steps[0].message == "power limit configured to 320 W");
    for (const u32 index : {2, 3, 4, 5, 7, 8, 9, 13, 14})
        CHECK_EQ(bench.driver.request(index), kTitan.at(index).maximum);
    CHECK_EQ(bench.driver.request(15), 4000000u);
    CHECK(pins(gpu).empty());

    bench.driver.clear();
    bench.driver.faults[{kInfo, kEvery}].rm = 1;
    steps = max_all(gpu, bench.limits);
    CHECK_EQ(steps.size(), 2u);
    CHECK(steps[0].ok && steps[1].label == "power policies" && !steps[1].ok && !steps[1].message.empty());
}

TEST(power_max_all_keeps_a_named_current_inside_its_mode) {
    for (const bool xoc : {false, true}) {
        PolicyCard bench;
        bench.followers = {3, 4, 5, 7, 8, 9};
        bench.driver.policies[13].maximum = 900000;
        bench.driver.policies[13].request = 200000;
        dc_gpu* gpu = bench.card.open();
        use_xoc(gpu, xoc);
        const std::vector<Step> steps = max_all(gpu, bench.limits, xoc);
        CHECK(all_ok(steps));
        CHECK_EQ(steps.size(), 2u);
        const u32 request = bench.driver.request(13);
        CHECK(xoc ? request == 900000 : request > 200000 && request < 900000);
        CHECK_EQ(steps[1].label, "Core current");
        if (xoc) CHECK_EQ(steps[1].message, "Core current set to 900 A; effective limit verified");
    }
    // A step that fails is undone and does not end the others.
    PolicyCard bench;
    bench.driver.policies[14].request = 4000000;
    bench.driver.policies[15].request = 4000000;
    bench.driver.faults[{kSet, 1}].ignore = true;
    dc_gpu* gpu = bench.card.open();
    const std::vector<Step> steps = max_all(gpu, bench.limits);
    REQUIRE(steps.size() == 3);
    CHECK_EQ(steps[1].message, "policy 14: control read-back disagrees" + kRestored);
    CHECK(!steps[1].ok && steps[2].label == "policy 15" && steps[2].ok);
    CHECK(wrote(bench.driver, {{14, 5001000}, {14, 4000000}, {15, 5001000}}));
}

// ---- the live client request ------------------------------------------------------------------------

namespace {

const dc_cl_statics kNominal = statics(200000, 321000, 550000);
const Bound kRange{200000, 550000}, kExtended{1, DC_PL_XOC_MAX_MW};

struct LiveBench : ClientBench {
    explicit LiveBench(ClientCard kind = {}, std::vector<Identity> cards = {titan_rtx()})
        : ClientBench(kind, std::move(cards)) {
        driver.serve_nvml();
    }
    u32 request() const { return driver.request(driver.board); }
    Watts live_writes() const {
        Watts out;
        for (const RmDriver::Write& set : driver.client_sets) out.push_back(set.value);
        return out;
    }
};
// The board policy whose definition lets the driver recalculate its peers.
constexpr ClientCard kCoupled{"modern", 8, 37, 29, 0x30};

}  // namespace

TEST(power_ordinary_requests_use_nvml_and_leave_the_live_route_alone) {
    LiveBench bench;
    dc_gpu* gpu = bench.card.open();
    pin(gpu, {{2, 87654}});
    for (const u32 mw : {200000u, 321001u, 550000u}) {
        const Outcome out = set_power(gpu, kNominal, mw);
        CHECK(out.ok);
        CHECK_EQ(bench.request(), mw);
    }
    CHECK(bench.driver.nvml_writes() == (Watts{200000, 321001, 550000}));
    CHECK_EQ(bench.driver.count(kClientInfo), 0u);
    CHECK(bench.driver.count(kControl) > 0);  // the pins were compared

    bench.driver.faults[{kClientInfo, kEvery}].rm = 0x56;  // no live route: nothing changes
    CHECK(power_bounds(gpu, kNominal, true) == kRange);
    CHECK(set_power(gpu, kNominal, 322000, true).ok);
    CHECK_EQ(bench.driver.nvml_writes().size(), 4u);
}

TEST(power_extended_requests_need_the_users_consent_and_the_live_route) {
    LiveBench bench;
    bench.driver.policies[31].effective = 450000;
    dc_gpu* gpu = bench.card.open();
    pin(gpu, {{2, 87000}});
    CHECK(power_bounds(gpu, kNominal) == kRange);
    CHECK(power_bounds(gpu, kNominal, true) == kExtended);
    for (const std::int64_t mw : {199999, 550001, 1999000}) {
        CHECK(ends(set_power(gpu, kNominal, mw).text, " W out of [200..550] W; extended requests require XOC"));
        CHECK_EQ(bench.request(), 321000u);
    }
    CHECK(!set_power(gpu, kNominal, 1999001, true).ok && untouched(bench.driver));
    const std::pair<std::int64_t, std::string> rows[] = {{1, "0.001"}, {550001, "550.001"}, {1999000, "1999"}};
    for (const auto& [mw, watts] : rows) {
        const Outcome out = set_power(gpu, kNominal, mw, true);
        CHECK(out.ok);
        CHECK_EQ(out.text, "power request configured to " + watts + " W" + kLower);
        CHECK_EQ(bench.request(), static_cast<u32>(mw));
    }
    CHECK(bench.live_writes() == (Watts{1, 550001, 1999000}));
    CHECK(bench.driver.nvml_writes().empty() && bench.driver.sets.empty());  // the pin is not written either
}

TEST(power_the_software_envelope_never_shrinks_the_cards_range) {
    LiveBench bench;
    Policy& board = bench.driver.policies[31];
    board.minimum = bench.driver.nvml.low = 180001;
    board.maximum = bench.driver.nvml.high = 2200123;
    dc_gpu* gpu = bench.card.open();
    const dc_cl_statics limits = statics(180001, 321000, 2200123);
    CHECK(power_bounds(gpu, limits, true) == (Bound{1, 2200123}));
    CHECK(power_bounds(gpu, limits) == (Bound{180001, 2200123}));
}

TEST(power_the_live_request_wins_over_a_stale_nvml_reading) {
    LiveBench bench;
    bench.driver.nvml.reported = 321000;  // readable, and never echoes a client SET
    dc_gpu* gpu = bench.card.open();
    CHECK_EQ(read_power(gpu, kNominal).value_or(0), 321000u);
    CHECK(set_power(gpu, kNominal, 999000, true).ok);
    CHECK_EQ(read_power(gpu, kNominal).value_or(0), 999000u);

    // The extended request outlives the user's consent: it can stay or end, not move outside.
    CHECK(power_bounds(gpu, kNominal) == kRange);
    CHECK(!set_power(gpu, kNominal, 900000).ok);
    CHECK_EQ(set_power(gpu, kNominal, 999000).text, "power request already configured to 999 W");
    CHECK_EQ(bench.driver.client_sets.size(), 1u);
    bench.driver.faults[{kClientInfo, kEvery}].nt = -1;  // no fresh reading of the owner
    CHECK(!read_power(gpu, kNominal));
    CHECK(power_bounds(gpu, kNominal) == kRange);
    CHECK(!set_power(gpu, kNominal, 540000).ok);
    bench.driver.faults.clear();
    CHECK(set_power(gpu, kNominal, 540000).ok);
    CHECK_EQ(read_power(gpu, kNominal).value_or(0), 540000u);
    CHECK(bench.live_writes() == (Watts{999000, 540000}) && bench.driver.nvml_writes().empty());
}

TEST(power_a_card_with_partial_nvml_uses_the_live_route) {
    const std::vector<std::vector<const char*>> missing = {
        {"nvmlDeviceGetPowerManagementLimit"},
        {"nvmlDeviceSetPowerManagementLimit"},
        {"nvmlDeviceGetPowerManagementLimit", "nvmlDeviceSetPowerManagementLimit"},
    };
    for (const auto& names : missing) {
        LiveBench bench;
        for (const char* name : names) bench.card.nvml.erase(name);
        dc_gpu* gpu = bench.card.open();
        CHECK_EQ(read_power(gpu, kNominal).value_or(0), 321000u);
        CHECK(set_power(gpu, kNominal, 322001).ok);
        CHECK(bench.live_writes() == Watts{322001} && bench.driver.nvml_writes().empty());
    }
    LiveBench bench;
    bench.card.nvml.erase("nvmlDeviceGetPowerManagementLimit");
    bench.driver.faults[{kClientInfo, 1}].nt = bench.driver.faults[{kClientInfo, 2}].nt = -1;
    dc_gpu* gpu = bench.card.open();
    const Outcome out = set_power(gpu, kNominal, 600000, true);
    CHECK(!out.ok && contains(out.text, "no write issued"));
    CHECK_EQ(bench.driver.count(kClientInfo), 2u);  // one probe and its retry
    CHECK(untouched(bench.driver));
}

TEST(power_a_failed_live_write_is_undone_and_never_sent_through_nvml) {
    for (const RmDriver::Fault& fault : {RmDriver::Fault{0, 0, true, {}, {}}, RmDriver::Fault{0x55, 0, false, {}, {}}}) {
        LiveBench bench;
        bench.driver.faults[{kClientSet, 1}] = fault;
        const Outcome out = set_power(bench.card.open(), kNominal, 600000, true);
        CHECK(!out.ok && starts(out.text, "live power request failed: "));
        CHECK(ends(out.text, "Original request restored and verified"));
        CHECK(bench.live_writes() == (Watts{600000, 321000}) && bench.driver.nvml_writes().empty());
        CHECK_EQ(bench.request(), 321000u);
    }
    {
        LiveBench bench;
        bench.driver.faults[{kClientSet, 1}].rm = 0x55;
        bench.driver.faults[{kClientSet, 2}] = {0x56, 0, true, {}, {}};
        const Outcome out = set_power(bench.card.open(), kNominal, 600000, true);
        CHECK(!out.ok && contains(out.text, "restoration was not verified"));
        CHECK(bench.live_writes() == (Watts{600000, 321000}) && bench.driver.nvml_writes().empty());
    }
    for (const u32 absent : {0u, 0xFFFFFFFFu}) {  // a request that could not be put back
        LiveBench bench;
        bench.driver.policies[31].request = absent;
        dc_gpu* gpu = bench.card.open();
        CHECK(power_bounds(gpu, kNominal, true) == kRange);
        const Outcome out = set_power(gpu, kNominal, 600000, true);
        CHECK(!out.ok && contains(out.text, "no write"));
        CHECK(untouched(bench.driver));
    }
}

TEST(power_pins_follow_a_live_request_that_moves_other_policies) {
    LiveBench bench(kCoupled);
    bench.couple();
    dc_gpu* gpu = bench.card.open();
    pin(gpu, {{2, 50000}, {7, 80000}, {29, 555000}});
    Outcome out = set_power(gpu, kNominal, 600000, true);
    CHECK(out.ok);
    CHECK_EQ(out.text, "power request configured to 600 W" + kFollow +
                           "; the driver recalculated policies 2, 7; re-applied your values");
    CHECK(wrote(bench.driver, {{2, 50000}, {7, 80000}}));
    CHECK(pins(gpu) == (std::map<u32, std::int64_t>{{2, 50000}, {7, 80000}}));  // never one on the board
    CHECK(bench.live_writes() == Watts{600000});
}

// ---- currents a board request lifts above their own maximum -----------------------------------------

namespace {

// Peers that follow the board request in proportion, without regard to their own range.
struct DerivedBench : LiveBench {
    std::map<u32, u32> named;  // the generation's named currents and their derived requests at 600 W
    explicit DerivedBench(u32 arch) : LiveBench({"modern", arch, 37, 29, 0x30}) {
        std::map<u32, Policy>& table = driver.policies;
        table[2] = {3, 12, 1, 1000, 20000, 23000};
        table[7] = {10, 12, 0, 1000, 80000, 85000};
        table[8] = {4, 12, 1, 1000, 10000, 40000};
        const std::map<u32, std::pair<u32, u32>> core{
            {4, {0x0B, 11}}, {6, {0x0B, 19}}, {7, {0x0F, 19}}, {8, {0x0F, 19}}, {10, {0x12, 13}}};
        table[13] = {core.at(arch).first, core.at(arch).second, 1, 1000, 150000, 190000};
        named = {{13, derive(150000, 600000)}};
        if (arch == 10) {
            table[14] = {0x12, 12, 1, 1000, 100000, 120000};
            named[14] = derive(100000, 600000);
        }
        for (auto& [index, policy] : table) policy.version = 0x30;
        driver.coupled = [this] {
            for (auto& [index, policy] : driver.policies)
                if (index != 29) policy.request = derive(policy.standard, request());
        };
    }
    static u32 derive(u32 standard, u32 mw) { return static_cast<u32>(std::uint64_t{standard} * mw / 321000); }
};
const std::string kReturned = "; returned current policies above their own maximum to it: ";

}  // namespace

TEST(power_an_unnamed_current_never_stays_above_its_maximum) {
    for (const u32 arch : {4u, 8u, 10u}) {
        DerivedBench bench(arch);
        dc_gpu* gpu = bench.card.open();
        const Outcome out = set_power(gpu, kNominal, 600000, true);
        CHECK(out.ok);
        CHECK_EQ(out.text, "power request configured to 600 W" + kFollow + kReturned + "policy 2 to 23 A");
        CHECK(wrote(bench.driver, {{2, 23000}}));
        for (const auto& [index, value] : bench.named) CHECK_EQ(bench.driver.request(index), value);
        CHECK_EQ(bench.driver.request(7), DerivedBench::derive(80000, 600000));  // a power policy
        CHECK(pins(gpu).empty());
        CHECK_EQ(bench.request(), 600000u);

        bench.driver.clear();  // the same request without XOC writes nothing by itself
        const std::string matched = "power request already configured to 600 W";
        CHECK_EQ(set_power(gpu, kNominal, 600000).text, matched);
        CHECK(untouched(bench.driver));
        bench.driver.policies[2].request = 30000;  // left there by something else
        CHECK_EQ(set_power(gpu, kNominal, 600000).text, matched + kReturned + "policy 2 to 23 A");
        CHECK(wrote(bench.driver, {{2, 23000}}) && bench.driver.client_sets.empty());
    }
    for (const u32 arch : {6u, 7u}) {  // these generations keep the driver's own values
        DerivedBench bench(arch);
        CHECK(set_power(bench.card.open(), kNominal, 600000, true).ok);
        CHECK(bench.driver.sets.empty());
        CHECK_EQ(bench.driver.request(2), DerivedBench::derive(20000, 600000));
    }
}

TEST(power_returning_a_current_keeps_pins_and_reports_refusals) {
    {
        DerivedBench bench(8);
        bench.driver.policies[3] = {9, 12, 1, 1000, 30000, 35000, {}, {}, {}, 0x30};
        dc_gpu* gpu = bench.card.open();
        pin(gpu, {{2, 21000}});
        const Outcome out = set_power(gpu, kNominal, 600000, true);
        CHECK(out.ok);
        CHECK_EQ(out.text, "power request configured to 600 W" + kFollow +
                               "; the driver recalculated policies 2; re-applied your values" + kReturned +
                               "policy 3 to 35 A");
        CHECK(wrote(bench.driver, {{2, 21000}, {3, 35000}}));
        CHECK(pins(gpu) == (std::map<u32, std::int64_t>{{2, 21000}}));
    }
    DerivedBench bench(8);
    for (std::size_t nth = 1; nth < 6; ++nth) bench.driver.faults[{kSet, nth}] = {0x1F, 0, true, {}, {}};
    const Outcome out = set_power(bench.card.open(), kNominal, 600000, true);
    CHECK(!out.ok && contains(out.text, "policy 2: policy request failed (NTSTATUS 0, RM 0x1F)"));
    CHECK_EQ(bench.request(), 600000u);  // the board request itself stands
    CHECK_EQ(bench.driver.client_sets.size(), 1u);
}

// ---- the effective board limit ----------------------------------------------------------------------

TEST(power_the_effective_limit_is_the_bound_policys_own_status) {
    struct Limit {
        std::optional<u32> mw;
        std::string error;
    };
    const auto effective = [](dc_gpu* gpu) {
        dc_cl_statics limits = kNominal;
        char text[2048] = "";
        size_t needed = 0;
        int32_t has = 0;
        uint32_t mw = 0;
        CHECK(dc_pl_native_power_limit(gpu, &limits, &has, &mw, text, sizeof(text), &needed) == DC_OK);
        return Limit{has ? std::optional<u32>(mw) : std::nullopt, text};
    };
    LiveBench bench;
    Policy& board = bench.driver.policies[31];
    dc_gpu* gpu = bench.card.open();
    for (const u32 mw : {321000u, 7424u, 0u}) {
        board.effective = mw;
        const Limit out = effective(gpu);
        CHECK(out.mw == mw && out.error.empty());
    }
    const std::size_t status = 17 + (156 + 31 * 5936) / 4;
    const auto fails = [&](const char* text) {
        const Limit out = effective(gpu);
        CHECK(!out.mw);
        CHECK_EQ(out.error, text);
        bench.driver.clear();
        board.request.reset();
    };
    bench.driver.faults[{kStatus, kEvery}].reply = [=](u32* words) { words[status] = 3; };
    fails("native effective power status does not match the bound milliwatt policy");
    bench.driver.faults[{kStatus, kEvery}].reply = [=](u32* words) { words[status + 1] = 0xFFFFFFFF; };
    fails("native effective power status is missing or malformed");
    bench.driver.faults[{kControl, 2}].change = [&] { board.request = 322000; };  // after the request was read
    fails("native power definitions or configured requests changed during status read");
    bench.driver.faults[{kClientInfo, kEvery}].rm = 0x56;
    fails("Client-power command 0x2080a630 rejected (RM 0x56)");
    CHECK(bench.driver.client_sets.empty());
}

// ---- arbitration: which client holds a policy down --------------------------------------------------

namespace {

struct Inputs {
    u32 method;
    std::vector<std::pair<u32, u32>> clients;  // client, value
    u32 output;
};
// One table read of the 20512/397048/13876-byte layout: a 45 A request the driver lowered to 36.002 A.
struct Arbitration {
    dc_power_layout layout = sized<dc_power_layout>();
    std::vector<u32> info = std::vector<u32>(20512 / 4), control = std::vector<u32>(13876 / 4),
                     status = std::vector<u32>(397048 / 4);
    std::unique_ptr<dc_arbitration_report> report = std::make_unique<dc_arbitration_report>();
    static std::size_t info_word(u32 p) { return (0xCC + p * 0x104) / 4; }
    static std::size_t control_word(u32 p) { return (0x14 + p * 0xC4) / 4; }
    static std::size_t status_word(u32 p, u32 offset = 0) { return (0x9C + p * 0x1730 + offset) / 4; }

    explicit Arbitration(const std::vector<u32>& policies = {9}) {
        dc_power_layout layouts[DC_POWER_LAYOUTS_MAX];
        for (dc_power_layout& entry : layouts) entry.size = sizeof(entry);
        uint32_t count = 0;
        CHECK(dc_power_layouts_lookup(kGetA6, 54420, 54352, layouts, DC_POWER_LAYOUTS_MAX, &count) == DC_OK);
        for (uint32_t i = 0; i < count; ++i)
            if (layouts[i].sizes[0] == 20512) layout = layouts[i];
        u32 mask = 0;
        for (const u32 p : policies) {
            mask |= 1u << p;
            info[info_word(p)] = 0x40;
            info[info_word(p) + 1] = 30 | 9 << 8 | 1 << 16;
            control[control_word(p)] = 30;
            control[control_word(p) + 1] = 45000;
            const u32 state[] = {30, 36002, 889, 0};
            std::copy(std::begin(state), std::end(state), status.begin() + static_cast<std::ptrdiff_t>(status_word(p)));
            vector(p, 0x40, {0, {{254, 45000}}, 45000});
            vector(p, 0xE0, {0, {{254, 45000}, {2, 36002}, {7, 45000}}, 36002});
        }
        info[1] = status[1] = control[4] = mask;
        control[3] = 255;
    }
    void vector(u32 p, u32 offset, const Inputs& in) {
        u32* words = &status[status_word(p, offset)];
        words[0] = in.method | static_cast<u32>(in.clients.size()) << 8;
        words[1] = in.output;
        words[2] = 45000;
        for (std::size_t i = 0; i < in.clients.size(); ++i) {
            words[3 + 2 * i] = in.clients[i].first;
            words[4 + 2 * i] = in.clients[i].second;
        }
    }
    const dc_arbitration_report& decode() {
        const auto block = [](const std::vector<u32>& w) {
            return dc_arbitration_words{w.data(), static_cast<uint32_t>(w.size()), 1, 1};
        };
        const dc_arbitration_words i = block(info), c = block(control), s = block(status);
        *report = sized<dc_arbitration_report>();
        CHECK(dc_power_arbitration_decode(&layout, &i, &c, &s, report.get()) == DC_OK);
        return *report;
    }
    std::string refusal() {
        CHECK(!decode().available && !report->has_mask && report->policy_count == 0);
        return report->reason;
    }
};

}  // namespace

TEST(power_arbitration_names_what_holds_a_policy_down) {
    Arbitration table;
    const dc_arbitration_report& report = table.decode();
    REQUIRE(report.available && report.mask == 1u << 9 && report.policy_count == 1);
    const dc_arbitration_row& row = report.policies[0];
    CHECK(row.available && row.policy == 9 && row.type == 30 && row.channel == 9 && std::string(row.unit) == "mA");
    CHECK(row.requested == 45000 && row.effective == 36002 && row.value == 889 && row.delta == 0);
    CHECK(row.host.output == 45000 && row.host.count == 1 && row.host.inputs[0].client == 254);
    CHECK(row.pmu.output == 36002 && row.pmu.count == 3 && row.pmu.inputs[1].client == 2 && row.pmu.consistent == 1);
    CHECK(std::string(row.pmu.method) == "minimum");
    REQUIRE(row.observation_count == 1);
    CHECK_EQ(std::string(row.observations[0]), "The returned PMU arbitration output differs from the host output.");

    table.status[table.status_word(9) + 3] = static_cast<u32>(-125);
    CHECK_EQ(table.decode().policies[0].delta, -125);
    const std::pair<Inputs, u32> methods[] = {
        {{0, {{0, 9}, {1, 3}, {2, 8}}, 3}, 3},
        {{1, {{0, 9}, {1, 3}, {2, 8}}, 9}, 9},
        {{2, {{0, 0xFFFFFFFF}, {1, 2}}, 1}, 1},  // 32-bit arithmetic, as the driver's
    };
    for (const auto& [inputs, computed] : methods) {
        table.vector(9, 0xE0, inputs);
        const dc_arbitration_vector& pmu = table.decode().policies[0].pmu;
        CHECK(pmu.available && pmu.has_computed_output && pmu.computed_output == computed && pmu.consistent == 1);
    }
    table.vector(9, 0xE0, {0, {{254, 5}}, 998});
    CHECK_EQ(table.decode().policies[0].pmu.consistent, 0);
    table.vector(9, 0xE0, {0, {}, 456});
    const dc_arbitration_vector& idle = table.decode().policies[0].pmu;
    CHECK(idle.available && !idle.has_computed_output && idle.consistent == -1);
}

TEST(power_arbitration_hides_only_what_it_does_not_understand) {
    const std::pair<Inputs, const char*> vectors[] = {
        {{3, {{254, 1}}, 1}, "Arbitration method 3 is not understood."},
        {{0, std::vector<std::pair<u32, u32>>(9, {1, 1}), 1}, "The arbitration input count exceeds its eight slots."},
        {{0, {{254, 1}, {254, 2}}, 1}, "The arbitration structure repeats a client identifier."},
    };
    for (const auto& [inputs, reason] : vectors) {
        Arbitration table;
        table.vector(9, 0xE0, inputs);
        const dc_arbitration_row& row = table.decode().policies[0];
        CHECK(row.available && row.host.available && !row.pmu.available);
        CHECK_EQ(std::string(row.pmu.reason), reason);
    }
    const auto first = [](u32 version, u32 control_type) {
        Arbitration table({4, 29});
        table.info[table.info_word(4)] = version;
        table.control[table.control_word(4)] = control_type;
        const dc_arbitration_report& report = table.decode();
        CHECK(report.policy_count == 2 && report.policies[1].available);
        return std::string(report.policies[0].available ? "" : report.policies[0].reason);
    };
    CHECK_EQ(first(0x30, 30), "");
    for (const u32 version : {0x20u, 0x50u})
        CHECK_EQ(first(version, 30), "The policy row does not declare an understood V3 or V4 table format.");
    CHECK_EQ(first(0x40, 17), "The policy types disagree between INFO, CONTROL and STATUS.");

    const char* disagree = "The INFO, CONTROL and STATUS occupancy masks or control header disagree.";
    { Arbitration table; table.status[1] = 1; CHECK_EQ(table.refusal(), disagree); }
    { Arbitration table; table.control[3] = 254; CHECK_EQ(table.refusal(), disagree); }
    { Arbitration table; table.info.pop_back(); CHECK(ends(table.refusal(), " packet has an unexpected length.")); }
    { Arbitration table; table.layout.status_stride += 4;
      CHECK_EQ(table.refusal(), "This policy packet geometry has not been traced for arbitration diagnostics."); }
    { Arbitration table; table.layout.sizes[0] -= 4;
      CHECK_EQ(table.refusal(), "The policy packet sizes do not match the understood arbitration layout."); }
    { Arbitration table({}); CHECK(table.decode().available && table.decode().policy_count == 0); }

    uint8_t bytes[0x4F] = {};
    dc_arbitration_vector out{};
    CHECK(dc_power_arbitration_vector(bytes, sizeof(bytes), 0, &out) == DC_OK && !out.available);
    CHECK_EQ(std::string(out.reason), "The arbitration structure is truncated.");
}

// ---- several cards behind one Windows adapter -------------------------------------------------------

namespace {

// Two linked cards at buses 1 and 2. Windows lists only the primary's address; the
// secondary is reached through the same adapter with its own RM object.
struct LinkedBench : LiveBench {
    using Luid = std::pair<u32, u32>;
    struct Replay {
        u32 adapter, object;
    };
    static constexpr u32 kPrimary = 0x1111, kSecondary = 0x2222, kOther = 111, kShared = 12;
    static constexpr u32 kLogicalFromPhysical = 0xADD604D1, kLogicalInfo = 0x842B066E;  // NVAPI interfaces
    static constexpr std::uintptr_t kLogical = 0x3000;
    static constexpr Luid kLuid{0xABC, 0xFEDCBA98};
    static std::vector<Identity> pair() {
        Identity second = titan_rtx();
        second.bus = 2;
        second.uuid = "GPU-bbbb";
        return {titan_rtx(), second};
    }

    std::map<std::uintptr_t, u32> objects{{kNvapiHandle, kPrimary}, {kNvapiHandle + 1, kSecondary}};
    std::vector<std::uintptr_t> members{kNvapiHandle, kNvapiHandle + 1};
    Luid luid = kLuid;
    int link_status = 0, failing_lookups = 0;
    std::vector<Luid> adapter_luids{{123, 0}, kLuid};
    std::function<long(u32*)> peer = [](u32*) { return 0L; };  // edits the primary's captured GET
    std::function<bool()> peer_answers = [] { return true; };
    u32 envelope = 0x0500002B;  // of the primary's packet
    std::vector<Replay> replays;

    explicit LinkedBench(u32 selected = kSecondary) : LiveBench({"modern", 6, 37, 31}, pair()) {
        driver.object = selected;
        driver.wire.adapters = {{kOther, 8, 0, 0}, {kShared, 1, 0, 0}};
        const auto driver_answer = driver.wire.escape;
        driver.wire.escape = [=](u32* words, std::size_t count, const druta::win::D3DKMT_ESCAPE& request) {
            if (words[14] == kGetA6) {
                words[5] = words[11] = 1;
                words[16] = 0;
                return words[13] == kPrimary ? peer(words) : 0L;
            }
            replays.push_back({request.hAdapter, words[13]});
            return request.hAdapter == kShared ? driver_answer(words, count, request) : -1L;
        };
        card.nvapi[RmDriver::kPowerPolInfo] = bind<int(void*, void*)>([this](void* handle, void*) {
            const u32 object = objects.at(reinterpret_cast<std::uintptr_t>(handle));
            const bool primary = reinterpret_cast<std::uintptr_t>(handle) == kNvapiHandle;
            if (primary && !peer_answers()) return 0;
            std::vector<u32> packet = driver.power_get();
            packet[13] = object;
            if (primary) packet[4] = envelope;
            driver.issue(packet);
            return 0;
        });
        card.nvapi[kLogicalFromPhysical] =
            bind<int(void*, void**)>([this](void* handle, void** out) {
                if (!objects.count(reinterpret_cast<std::uintptr_t>(handle))) return -1;
                *out = reinterpret_cast<void*>(kLogical);
                return 0;
            });
        card.nvapi_struct<nv::LogicalGpuData>(kLogicalInfo, [this](nv::LogicalGpuData& data) {
            if (data.version != 0x10000 + sizeof(data) || !data.os_adapter_id) return -1;
            const u32 id[] = {luid.first, luid.second};
            std::memcpy(data.os_adapter_id, id, sizeof(id));
            data.count = static_cast<u32>(members.size());
            for (std::size_t i = 0; i < std::min<std::size_t>(members.size(), 64); ++i)
                data.handles[i] = reinterpret_cast<void*>(members[i]);
            if (failing_lookups) return --failing_lookups, -1;
            return link_status;  // a failed call can leave a plausible answer
        });
        const auto enumerate = reinterpret_cast<druta::win::KmtFn>(card.gdi.at("D3DKMTEnumAdapters2"));
        card.gdi["D3DKMTEnumAdapters2"] = bind_kmt([=](void* data) {
            const long status = enumerate(data);
            auto& request = *static_cast<druta::win::D3DKMT_ENUMADAPTERS2*>(data);
            const std::size_t count = request.pAdapters ? request.NumAdapters : 0;
            for (std::size_t i = 0; i < std::min(count, adapter_luids.size()); ++i) {
                request.pAdapters[i].LuidLow = adapter_luids[i].first;
                request.pAdapters[i].LuidHigh = static_cast<i32>(adapter_luids[i].second);
            }
            return status;
        });
    }
    void add_card() {
        Identity third = titan_rtx();
        third.bus = 8;
        third.uuid = "GPU-cccc";
        card.cards.push_back(third);
        objects[kNvapiHandle + 2] = 0x3333;
    }
    bool only(u32 object) const {
        return !replays.empty() && std::all_of(replays.begin(), replays.end(), [=](const Replay& replay) {
            return replay.adapter == kShared && replay.object == object;
        });
    }
};

}  // namespace

TEST(power_a_linked_card_is_reached_only_through_its_own_object) {
    {
        LinkedBench bench;
        dc_gpu* gpu = bench.card.open(slot(2).c_str());
        CHECK(power_bounds(gpu, kNominal) == kRange);
        CHECK(power_bounds(gpu, kNominal, true) == kExtended);
        CHECK(set_power(gpu, kNominal, 1999000, true).ok);
        CHECK_EQ(read_power(gpu, kNominal).value_or(0), 1999000u);
        CHECK(bench.only(LinkedBench::kSecondary) && bench.live_writes() == Watts{1999000});
        CHECK(bench.driver.nvml_writes().empty() && bench.driver.wire.open_adapters.empty());

        // The internal route is not lent to a caller's own escape.
        std::vector<u32> packet = bench.driver.power_get();
        const dc_escape_fields fields{987, 0, 1, 0, 0};
        auto error = sized<dc_error>();
        int32_t ntstatus = 0;
        CHECK(dc_rm_escape_raw(gpu, reinterpret_cast<uint8_t*>(packet.data()), packet.size() * 4, &fields, &ntstatus,
                               &error) != DC_OK);
    }
    {   // The read-only performance tables take the same proven route.
        LinkedBench bench;
        for (const u32 getter : {0x1CAC3865u, 0x69DE2C54u})  // only their presence matters
            bench.card.nvapi[getter] = bench.card.nvapi[RmDriver::kPowerPolInfo];
        dc_gpu* gpu = bench.card.open(slot(2).c_str());
        CHECK(power_bounds(gpu, kNominal, true) == kExtended);
        std::vector<u32> asked;
        const auto answer = bench.driver.wire.escape;
        bench.driver.wire.escape = [&](u32* words, std::size_t count, const druta::win::D3DKMT_ESCAPE& request) {
            if (dc_perf_get_allowed(words[14], words[15])) {  // refused: only its way there is of interest
                asked.push_back(words[14]);
                CHECK(request.hAdapter == LinkedBench::kShared && words[13] == LinkedBench::kSecondary);
                words[16] = 0x56;
                return 0L;
            }
            return answer(words, count, request);
        };
        auto result = std::make_unique<dc_perf_group_result>();
        result->size = sizeof(*result);
        result->snapshot.size = sizeof(result->snapshot);
        auto error = sized<dc_error>();
        dc_perf_read_group(gpu, "cf_policy", 1, result.get(), &error);
        CHECK(!asked.empty());
    }
    {   // Another node order, and a third card that is not linked.
        LinkedBench bench;
        std::reverse(bench.members.begin(), bench.members.end());
        bench.add_card();
        CHECK(power_bounds(bench.card.open(slot(2).c_str()), kNominal, true) == kExtended);
        CHECK(bench.only(LinkedBench::kSecondary));
    }
    {   // The primary has an address of its own and needs no link.
        LinkedBench bench(LinkedBench::kPrimary);
        dc_gpu* gpu = bench.card.open(slot(1).c_str());
        CHECK(power_bounds(gpu, kNominal, true) == kExtended);
        bench.link_status = -1;
        CHECK(set_power(gpu, kNominal, 600000, true).ok);
        CHECK(bench.only(LinkedBench::kPrimary));
    }
}

TEST(power_an_unproven_link_never_receives_a_request) {
    using Link = LinkedBench;
    const std::pair<const char*, std::function<void(Link&)>> rows[] = {
        {"another LUID high word", [](Link& b) { b.luid.second = 0; }},
        {"empty LUID", [](Link& b) { b.luid = {0, 0}; }},
        {"LUID on two adapters", [](Link& b) { b.adapter_luids = {Link::kLuid, Link::kLuid}; }},
        {"not linked", [](Link& b) { b.members = {kNvapiHandle + 1}; }},
        {"unknown member", [](Link& b) { b.members.push_back(kNvapiHandle + 2); }},
        {"selected card not a member", [](Link& b) {
             b.add_card();
             b.members = {kNvapiHandle, kNvapiHandle + 2};
         }},
        {"repeated member", [](Link& b) { b.members = {kNvapiHandle + 1, kNvapiHandle + 1}; }},
        {"too many members", [](Link& b) { b.members.assign(65, kNvapiHandle); }},
        {"adapter at an unrelated address", [](Link& b) { b.driver.wire.adapters[1].bus = 7; }},
        {"another adapter at the address", [](Link& b) { b.driver.wire.adapters[0].bus = 2; }},
        {"no logical information", [](Link& b) { b.link_status = -1; }},
        {"object shared with the peer", [](Link& b) { b.objects[kNvapiHandle] = Link::kSecondary; }},
        {"peer sends no GET", [](Link& b) { b.peer_answers = [] { return false; }; }},
        {"peer envelope differs", [](Link& b) { b.envelope = 0; }},
        {"peer GET incomplete", [](Link& b) { b.peer = [](u32* w) { w[11] = 0; return 0L; }; }},
        {"peer reply flags", [](Link& b) { b.peer = [](u32* w) { w[5] = 2; return 0L; }; }},
        {"peer refused", [](Link& b) { b.peer = [](u32* w) { w[16] = 0x23; return 0L; }; }},
        {"peer escape failed", [](Link& b) { b.peer = [](u32*) { return -1L; }; }},
    };
    for (const auto& [name, arm] : rows) {
        LinkedBench bench;
        arm(bench);
        dc_gpu* gpu = bench.card.open(slot(2).c_str());
        const bool refused = CHECK(power_bounds(gpu, kNominal, true) == kRange) &
                             CHECK(!set_power(gpu, kNominal, 1999000, true).ok) &
                             CHECK(bench.replays.empty() && untouched(bench.driver));
        if (!refused) std::printf("  %s\n", name);
        CHECK(bench.driver.wire.open_adapters.empty());
    }
}

TEST(power_a_link_is_proven_again_before_every_write) {
    LinkedBench bench;
    dc_gpu* gpu = bench.card.open(slot(2).c_str());
    bench.link_status = -1;
    CHECK(power_bounds(gpu, kNominal, true) == kRange);
    bench.link_status = 0;
    CHECK(power_bounds(gpu, kNominal, true) == kExtended);
    bench.luid = {0xBEE, 0};
    CHECK(!set_power(gpu, kNominal, 1999000, true).ok);
    CHECK(untouched(bench.driver));
    bench.luid = LinkedBench::kLuid;

    // Between the preflight and the SET the link moves, or cannot be read once: nothing is
    // sent, not even an undo.
    const std::function<void()> changes[] = {
        [&] { std::reverse(bench.members.begin(), bench.members.end()); },
        [&] { bench.failing_lookups = 1; },
    };
    for (const auto& change : changes) {
        bench.driver.clear();
        bench.driver.faults[{kStatus, 1}].change = change;
        auto result = std::make_unique<dc_cpc_set_result>();
        result->size = sizeof(*result);
        result->rollback.size = sizeof(result->rollback);
        for (dc_cpc_observation* seen : {&result->before, &result->after, &result->rollback.readback}) {
            seen->size = sizeof(*seen);
            seen->metadata.size = sizeof(seen->metadata);
            seen->arbitration.size = sizeof(seen->arbitration);
        }
        auto error = sized<dc_error>();
        CHECK(dc_cpc_set_request(gpu, 1999000, result.get(), &error) == DC_E_FAILED && !result->has_rollback);
        CHECK(bench.driver.count(kStatus) == 1 && untouched(bench.driver));
        CHECK_EQ(bench.failing_lookups, 0);
    }
}
