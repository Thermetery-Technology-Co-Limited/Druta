// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// The client power request: which policy it is, the two matching captures behind
// every reading, the write and its single compensation.
#include "rm_fixture.h"

using namespace fake;

namespace {

constexpr u32 kEvery = RmDriver::kEvery;
constexpr const char* kVerified = ". Original request restored and verified";
constexpr const char* kUnverified = ". Original request restoration was not verified";
constexpr const char* kMismatch = "Client-power request or preserved definitions did not read back exactly";
constexpr const char* kNotRestored = "ClientPowerError: Original client-power definitions and requests were not restored";

void prepare(dc_cpc_observation& out) {
    out.size = sizeof(out);
    out.metadata.size = sizeof(out.metadata);
    out.arbitration.size = sizeof(out.arbitration);
}
struct Read {
    dc_status status = DC_OK;
    dc_error error = sized<dc_error>();
    std::unique_ptr<dc_cpc_observation> seen = std::make_unique<dc_cpc_observation>();
    std::string text() const { return error.message; }
    const dc_cpc_metadata& bound() const { return seen->metadata; }
};
Read observe(dc_gpu* gpu, decltype(&dc_cpc_read) read = dc_cpc_read) {
    Read out;
    prepare(*out.seen);
    out.status = read(gpu, out.seen.get(), &out.error);
    return out;
}
struct Written {
    dc_status status = DC_OK;
    dc_error error = sized<dc_error>();
    std::unique_ptr<dc_cpc_set_result> result = std::make_unique<dc_cpc_set_result>();
    std::string text() const { return error.message; }
    const dc_cpc_rollback& rollback() const { return result->rollback; }
    std::string rollback_error() const { return result->rollback.has_error ? result->rollback.error : ""; }
};
Written request(dc_gpu* gpu, std::int64_t mw) {
    Written out;
    out.result->size = sizeof(dc_cpc_set_result);
    prepare(out.result->before);
    prepare(out.result->after);
    out.result->rollback.size = sizeof(dc_cpc_rollback);
    prepare(out.result->rollback.readback);
    out.status = dc_cpc_set_request(gpu, mw, out.result.get(), &out.error);
    return out;
}
dc_cpc_state state(dc_gpu* gpu) {
    auto out = sized<dc_cpc_state>();
    CHECK(dc_cpc_state_get(gpu, &out) == DC_OK);
    return out;
}
std::unique_ptr<dc_cpc_live_state> live(dc_gpu* gpu) {
    auto out = std::make_unique<dc_cpc_live_state>();
    out->size = sizeof(*out);
    prepare(out->last);
    CHECK(dc_cpc_live_state_get(gpu, out.get()) == DC_OK);
    return out;
}
bool same_table(const dc_cpc_observation& seen, const std::vector<u32>& control) {
    return seen.native_control_size == control.size() * 4 &&
           std::memcmp(seen.native_control, control.data(), seen.native_control_size) == 0;
}

struct Family {
    ClientCard card;
    int32_t sizes;
};
// Client rows and policies are arbitrary: nothing may assume one card's indices.
const Family kFamilies[] = {
    {{"modern", 8, 37, 31}, DC_CP_SIZES},
    {{"modern", 10, 63, 29, 0x30}, DC_CP_SIZES},
    {{"modern-252", 6, 37, 2, 0x30}, 8},  // the header names no constant for this group
    {{"ampere", 7, 3, 19, 0x30}, DC_CP_LEGACY_SIZES},
    {{"ampere", 10, 30, 1, 0x40}, DC_CP_LEGACY_SIZES},
    {{"turing", 6, 0, 17, 0x30}, DC_CP_TURING_SIZES},
    {{"info216", 6, 31, 30, 0x30}, DC_CP_INFO216_SIZES},
    {{"info200", 4, 5, 9, 0x30}, DC_CP_INFO200_SIZES},
    {{"pascal", 6, 11, 31, 0x30}, DC_CP_RM26_SIZES},
    {{"pascal", 4, 0, 1, 0x30}, DC_CP_RM26_SIZES},
    {{"extended", 6, 31, 0, 0x30}, DC_CP_RM26_EXTENDED_SIZES},
    {{"extended-128", 7, 11, 9, 0x30}, DC_CP_A612_COMPACT_SIZES},
    {{"compact", 4, 9, 11, 0x30}, DC_CP_A612_COMPACT_SIZES},
};

}  // namespace

// ---- reading ----------------------------------------------------------------------------------------

TEST(client_power_reads_the_bound_request_on_every_layout) {
    for (const Family& family : kFamilies) {
        ClientBench bench(family.card);
        bench.driver.policies[family.card.board].request = 300000;
        dc_gpu* gpu = bench.card.open();
        const Read out = observe(gpu);
        if (!CHECK(out.status == DC_OK)) {
            std::printf("  %s: %s\n", family.card.layout, out.error.message);
            continue;
        }
        const dc_cpc_metadata& bound = out.bound();
        CHECK(bound.client_index == family.card.row && bound.native_index == family.card.board);
        CHECK(bound.minimum_mw == 200000 && bound.rated_mw == 321000 && bound.maximum_mw == 550000);
        CHECK(bound.semantic_role == 1 && bound.client == 254 && std::string(bound.units) == "mW");
        CHECK_EQ(bound.stable_reads, 2);
        CHECK(std::string(bound.slot) == slot(1) && bound.architecture == family.card.arch && bound.device_id == 0x1E02);
        CHECK_EQ(out.seen->requested_mw, 300000u);
        CHECK(same_table(*out.seen, bench.driver.control()));
        CHECK_EQ(state(gpu).sizes, family.sizes);
        CHECK(bench.driver.client_sets.empty() && bench.driver.sets.empty());
    }
}

TEST(client_power_a_reading_is_two_equal_captures) {
    ClientBench bench;
    dc_gpu* gpu = bench.card.open();
    CHECK(observe(gpu).status == DC_OK);
    for (const u32 op : {kClientInfo, kClientControl, kRole, kInfo, kControl}) CHECK_EQ(bench.driver.count(op), 2u);

    bench.driver.clear();
    bench.driver.faults[{kControl, 1}].change = [&] { bench.driver.store(31, 322000); };
    Read out = observe(gpu);
    CHECK(out.status != DC_OK && out.error.kind == DC_ERR_UNSTABLE);
    CHECK_EQ(out.text(), "Client-power definitions or requests changed between fresh reads");
    bench.driver.client_request = 321000;  // the client's own record disagrees with the policy table
    out = observe(gpu);
    CHECK_EQ(out.error.kind, DC_ERR_UNSTABLE);
    CHECK_EQ(out.text(), "Client and native current requests disagree");
}

TEST(client_power_arbitration_is_optional) {
    ClientBench bench;
    bench.driver.policies[31].effective = 180000;
    dc_gpu* gpu = bench.card.open();
    Read out = observe(gpu);
    REQUIRE(out.status == DC_OK && out.seen->has_arbitration);
    const dc_arbitration_report& report = out.seen->arbitration;
    CHECK(report.available && report.policy_count == 2 && report.mask == (1u << 2 | 1u << 31));
    const dc_arbitration_row& row = report.policies[1];
    CHECK(row.available && row.requested == 321000 && row.effective == 180000);
    CHECK(row.host.output == 321000 && row.pmu.output == 180000 && row.pmu.inputs[0].client == 254);

    bench.driver.faults[{kStatus, kEvery}].rm = 0x56;
    out = observe(gpu);
    CHECK(out.status == DC_OK && !out.seen->has_arbitration);
    CHECK_EQ(std::string(out.seen->arbitration_error), "Client-power command 0x2080a619 rejected (RM 0x56)");
    CHECK(request(gpu, 551000).status == DC_OK);  // the diagnostic gates nothing
}

TEST(client_power_an_older_layout_is_tried_only_where_it_exists) {
    // A driver that refuses the modern sizes on this generation has no other known layout.
    ClientBench bench({"ampere", 8, 3, 19});
    const Read out = observe(bench.card.open());
    CHECK(out.status != DC_OK && out.error.kind == DC_ERR_UNSUPPORTED);
    CHECK((bench.driver.ops == std::vector<u32>{kClientInfo}));
}

TEST(client_power_the_oldest_records_are_not_assumed_on_newer_generations) {
    ClientBench bench({"pascal", 8, 11, 31, 0x30});
    const Read out = observe(bench.card.open());
    CHECK(out.status != DC_OK && out.error.kind == DC_ERR_UNSUPPORTED);
    CHECK_EQ(out.text(), "This client-power RM26 ABI is not qualified for this GPU generation");
    CHECK(bench.driver.ops.empty());
}

TEST(client_power_the_chosen_layout_is_kept) {
    ClientBench bench({"turing", 6, 0, 17, 0x30});
    bench.driver.size_refusal = 0x3A;
    dc_gpu* gpu = bench.card.open();
    CHECK(observe(gpu).status == DC_OK);
    bench.driver.clear();
    CHECK(observe(gpu).status == DC_OK);
    CHECK_EQ(bench.driver.count(kClientInfo), 2u);  // no size is probed again
}

TEST(client_power_inconsistent_definitions_are_refused_before_any_write) {
    constexpr std::size_t kBody = 17, kRow = kBody + (0x24 + 0x24 * 37) / 4, kNative = kBody + (0xCC + 0x104 * 31) / 4,
                          kPeer = kBody + (0xCC + 0x104 * 2) / 4, kRequest = kBody + (0x28 + 0xC * 37) / 4,
                          kPolicy = kBody + (0x14 + 0xC4 * 31) / 4;
    const struct {
        const char* name;
        u32 op;
        std::function<void(u32*)> damage;
        int32_t kind;
    } cases[] = {
        {"client row absent from the mask", kClientInfo, [=](u32* p) { p[kBody + 2] = 0; }, DC_ERR_UNSUPPORTED},
        {"client kind bytes differ", kClientInfo, [=](u32* p) { p[kRow] ^= 0x100; }, DC_ERR_MALFORMED},
        {"client row past the understood rows", kClientInfo, [=](u32* p) { p[kBody + 3] = 1; }, DC_ERR_MALFORMED},
        {"client units", kClientInfo, [=](u32* p) { p[kRow] |= 1u << 24; }, DC_ERR_UNSUPPORTED},
        {"client role", kClientInfo, [=](u32* p) { p[kRow] ^= 6u << 16; }, DC_ERR_UNSUPPORTED},
        {"client bounds unordered", kClientInfo, [=](u32* p) { p[kRow + 1] = 600000; }, DC_ERR_MALFORMED},
        {"client selector", kClientControl, [=](u32* p) { p[kBody + 1] = 2; }, DC_ERR_MALFORMED},
        {"client owner", kClientControl, [=](u32* p) { p[kRequest + 2] ^= 3; }, DC_ERR_MALFORMED},
        {"role selector", kRole, [=](u32* p) { p[kBody] = 2; }, DC_ERR_MALFORMED},
        {"role definition", kRole, [=](u32* p) { p[kBody + 1 + 50] ^= 1; }, DC_ERR_MALFORMED},
        {"role table version", kRole, [=](u32* p) { p[kBody + 1] = 0x31; }, DC_ERR_MALFORMED},
        {"native units", kInfo, [=](u32* p) { p[kNative + 1] |= 1u << 16; }, DC_ERR_MALFORMED},
        {"native bounds", kInfo, [=](u32* p) { p[kNative + 4] = 550001; }, DC_ERR_MALFORMED},
        {"native policy absent from the mask", kInfo, [=](u32* p) { p[kBody + 1] = 1u << 2; }, DC_ERR_MALFORMED},
        {"two policies match the role", kInfo, [=](u32* p) { std::copy(p + kNative, p + kNative + 65, p + kPeer); },
         DC_ERR_MALFORMED},
        {"native mask", kControl, [=](u32* p) { p[kBody + 4] = 0; }, DC_ERR_MALFORMED},
        {"native header", kControl, [=](u32* p) { p[kBody + 3] = 254; }, DC_ERR_MALFORMED},
        {"native record type", kControl, [=](u32* p) { p[kPolicy] = 11; }, DC_ERR_MALFORMED},
        {"native request", kControl, [=](u32* p) { p[kPolicy + 1] = 321001; }, DC_ERR_UNSTABLE},
        {"reply size word", kInfo, [=](u32* p) { p[15] = 4; }, DC_ERR_MALFORMED},
        {"unsupported", kRole, [=](u32* p) { p[16] = 0x56; }, DC_ERR_UNSUPPORTED},
    };
    for (const auto& c : cases) {
        ClientBench bench;
        bench.driver.faults[{c.op, kEvery}].reply = c.damage;
        const Written out = request(bench.card.open(), 551000);
        if (!CHECK(out.status != DC_OK && out.error.kind == c.kind && !out.result->has_rollback &&
                   bench.driver.client_sets.empty()))
            std::printf("  with %s: kind %d, %s\n", c.name, out.error.kind, out.error.message);
    }
}

TEST(client_power_an_absent_request_is_readable_but_not_writable) {
    for (const u32 prior : {0u, 0xFFFFFFFFu}) {
        ClientBench bench;
        bench.driver.policies[31].request = prior;
        dc_gpu* gpu = bench.card.open();
        const Written out = request(gpu, 551000);
        CHECK(out.status != DC_OK && out.error.kind == DC_ERR_UNSUPPORTED && bench.driver.client_sets.empty());
        const auto metadata = std::make_unique<dc_cpc_metadata>();
        metadata->size = sizeof(*metadata);
        CHECK(dc_cpc_read_metadata(gpu, metadata.get(), nullptr) == DC_OK && metadata->maximum_mw == 550000);
    }
}

// ---- writing ----------------------------------------------------------------------------------------

TEST(client_power_writes_and_restores_only_the_request_on_every_layout) {
    for (const Family& family : kFamilies) {
        ClientBench bench(family.card);
        RmDriver& driver = bench.driver;
        dc_gpu* gpu = bench.card.open();
        const std::vector<u32> before = driver.control();
        const Written raised = request(gpu, 1999000);
        if (!CHECK(raised.status == DC_OK)) {
            std::printf("  %s: %s\n", family.card.layout, raised.error.message);
            continue;
        }
        CHECK(raised.result->before.requested_mw == 321000 && raised.result->after.requested_mw == 1999000);
        REQUIRE(driver.client_sets.size() == 1);
        // The SET is the client's own GET reply with one word changed.
        std::vector<u32> wanted(raised.result->before.control_size / 4);
        std::memcpy(wanted.data(), raised.result->before.control, raised.result->before.control_size);
        wanted[driver.client_word()] = 1999000;
        CHECK(driver.client_sets[0].params == wanted);
        std::vector<u32> after = before;
        after[driver.control_word(family.card.board)] = 1999000;
        CHECK(same_table(raised.result->after, after));

        const Written back = request(gpu, 321000);
        CHECK(back.status == DC_OK && same_table(back.result->after, before));
        CHECK(driver.client_sets.size() == 2 && driver.sets.empty());
    }
}

TEST(client_power_the_reported_range_is_not_an_admission_gate) {
    for (const u32 mw : {1u, 199000u, 551000u, 0xFFFFFFFEu}) {
        ClientBench bench;
        CHECK(request(bench.card.open(), mw).status == DC_OK);
        CHECK_EQ(bench.driver.request(31), mw);
    }
    ClientBench bench;
    dc_gpu* gpu = bench.card.open();
    for (const std::int64_t mw : {std::int64_t{0}, std::int64_t{-1}, std::int64_t{0xFFFFFFFF}, std::int64_t{1} << 40}) {
        const Written out = request(gpu, mw);
        CHECK(out.status != DC_OK);
        CHECK_EQ(out.text(), DC_CPC_INVALID_REQUEST);
    }
    CHECK(bench.driver.ops.empty());
}

TEST(client_power_a_failed_write_is_compensated_once) {
    const struct {
        const char* name;
        RmDriver::Fault fault;
        int32_t kind;
        const char* message;
    } cases[] = {
        {"ignored", {0, 0, true, {}, {}}, DC_ERR_READBACK, kMismatch},
        {"refused", {0x55, 0, false, {}, {}}, DC_ERR_TRANSIENT, "Client-power command 0x2080e633 rejected (RM 0x55)"},
        {"unsupported", {0x56, 0, true, {}, {}}, DC_ERR_UNSUPPORTED,
         "Client-power command 0x2080e633 rejected (RM 0x56)"},
        {"interrupted", {0, -4, false, {}, {}}, DC_ERR_TRANSIENT, "Client-power escape failed (NT -4, completion 1)"},
        {"never completed", {0, 0, false, {}, [](u32* p) { p[11] = 0; }}, DC_ERR_TRANSIENT,
         "Client-power escape failed (NT 0, completion 0)"},
        {"another envelope", {0, 0, false, {}, [](u32* p) { p[15] = 4; }}, DC_ERR_MALFORMED,
         "Client-power response changed its transport envelope"},
        {"another request echoed", {0, 0, false, {}, [](u32* p) { p[17 + 9] ^= 0x400; }}, DC_ERR_MALFORMED,
         "Client-power SET changed the requested packet"},
    };
    for (const auto& c : cases) {
        ClientBench bench;
        dc_gpu* gpu = bench.card.open();
        const std::vector<u32> original = bench.driver.control();
        bench.driver.faults[{kClientSet, 1}] = c.fault;
        const Written out = request(gpu, 551000);
        const bool ok = out.status != DC_OK && out.error.kind == c.kind &&
                        out.text() == std::string(c.message) + kVerified;
        if (!CHECK(ok)) std::printf("  %s: kind %d, %s\n", c.name, out.error.kind, out.error.message);
        CHECK(out.rollback().attempted && out.rollback().verified && !out.rollback().has_error);
        CHECK(out.rollback().has_readback && same_table(out.rollback().readback, original));
        REQUIRE(bench.driver.client_sets.size() == 2);
        CHECK_EQ(bench.driver.client_sets[1].value, 321000u);
        CHECK_EQ(bench.driver.request(31), 321000u);
    }
}

TEST(client_power_a_change_beside_the_request_is_not_called_restored) {
    const std::pair<const char*, std::function<void(RmDriver&)>> cases[] = {
        {"native definitions", [](RmDriver& d) { d.info_fill.back() ^= 1; }},
        {"native requests", [](RmDriver& d) { d.control_fill.back() ^= 1; }},
        {"unknown peer", [](RmDriver& d) { d.policies[2].request = 1; }},
    };
    for (const auto& [name, change] : cases) {
        ClientBench bench;
        dc_gpu* gpu = bench.card.open();
        bench.driver.faults[{kClientSet, 1}].change = [&, change = change] { change(bench.driver); };
        const Written out = request(gpu, 551000);
        if (!CHECK(out.error.kind == DC_ERR_READBACK && out.text() == std::string(kMismatch) + kUnverified))
            std::printf("  with %s: %s\n", name, out.error.message);
        CHECK(out.rollback().attempted && !out.rollback().verified);
        CHECK_EQ(out.rollback_error(), kNotRestored);
        CHECK_EQ(bench.driver.request(31), 321000u);  // the request itself did go back
    }
}

TEST(client_power_a_failed_compensation_is_reported_and_not_repeated) {
    ClientBench bench;
    dc_gpu* gpu = bench.card.open();
    bench.driver.faults[{kClientSet, 1}].rm = 0x55;
    bench.driver.faults[{kClientSet, 2}] = {0x1F, 0, true, {}, {}};
    const Written out = request(gpu, 551000);
    CHECK_EQ(out.text(), std::string("Client-power command 0x2080e633 rejected (RM 0x55)") + kUnverified);
    CHECK_EQ(out.rollback_error(),
             std::string("ClientPowerError: Client-power command 0x2080e633 rejected (RM 0x1f); ") + kNotRestored);
    CHECK_EQ(bench.driver.client_sets.size(), 2u);
    CHECK(out.rollback().has_readback && out.rollback().readback.requested_mw == 551000);
}

TEST(client_power_an_interrupted_verification_is_read_again_not_written_again) {
    ClientBench bench;
    dc_gpu* gpu = bench.card.open();
    bench.driver.faults[{kClientInfo, 3}].nt = -1;  // the first read after the SET
    const Written out = request(gpu, 551000);
    CHECK(out.status == DC_OK && out.result->after.requested_mw == 551000);
    CHECK_EQ(bench.driver.client_sets.size(), 1u);

    bench.driver.store(31, 321000);
    bench.driver.clear();
    bench.driver.faults[{kClientInfo, 3}].nt = -1;
    bench.driver.faults[{kClientInfo, 4}].nt = -1;
    const Written lost = request(gpu, 551000);
    CHECK_EQ(lost.text(), std::string("Client-power escape failed (NT -1, completion 1)") + kVerified);
    CHECK_EQ(bench.driver.client_sets.size(), 2u);
    CHECK_EQ(bench.driver.request(31), 321000u);
}

TEST(client_power_another_transport_is_never_written) {
    ClientBench bench;
    bool changed = false;
    bench.card.nvapi[RmDriver::kPowerPolInfo] = bind<int(void*, void*)>([&](void*, void*) {
        std::vector<u32> packet = bench.driver.power_get();
        if (changed) {
            packet.resize(11748 / 4);
            packet[2] = 11748;
            packet[15] = 11680;
        }
        bench.driver.issue(packet);
        return 0;
    });
    dc_gpu* gpu = bench.card.open();
    bench.driver.faults[{kClientSet, 1}] = {0x55, 0, false, [&] { changed = true; }, {}};
    const Written out = request(gpu, 551000);
    CHECK_EQ(out.text(), std::string("Client-power command 0x2080e633 rejected (RM 0x55)") + kUnverified);
    CHECK(!out.rollback().attempted && !out.rollback().verified && !out.rollback().has_readback);
    CHECK_EQ(out.rollback_error(), "ClientPowerError: Client-power transport changed; create a fresh controller");
    CHECK_EQ(bench.driver.client_sets.size(), 1u);
}

// ---- peers the driver recalculates with the board request --------------------------------------------

namespace {

ClientCard coupled_card(u32 version = 0x30) { return {"modern", 8, 37, 29, version}; }
// Peers the user moved away from what the driver derives at 321 W.
void pin_peers(ClientBench& bench) {
    bench.driver.policies[2].request = 51000;
    bench.driver.policies[7].request = 81000;
}
std::vector<std::pair<u32, u32>> writes(const RmDriver& driver) {
    std::vector<std::pair<u32, u32>> out;
    for (const auto& set : driver.sets) out.emplace_back(set.policy, set.value);
    return out;
}

}  // namespace

TEST(client_power_v3_peers_may_follow_the_board_and_v4_peers_may_not) {
    ClientBench bench(coupled_card());
    bench.couple();
    const Written out = request(bench.card.open(), 551000);
    CHECK(out.status == DC_OK && bench.driver.sets.empty());
    CHECK(bench.driver.request(2) == 60000 && bench.driver.request(7) == 90000);
    bench.card.close();

    bench.driver.store(29, 321000);
    bench.driver.clear();
    bench.driver.policies[29].version = 0x40;
    const Written strict = request(bench.card.open(), 551000);
    CHECK_EQ(strict.text(), std::string(kMismatch) + kVerified);
    CHECK_EQ(bench.driver.request(29), 321000u);
}

TEST(client_power_only_understood_peers_may_follow_the_board) {
    const std::pair<const char*, std::function<void(Policy&)>> cases[] = {
        {"units", [](Policy& p) { p.unit = 9; }},
        {"record version", [](Policy& p) { p.version = 0x31; }},
        {"record type", [](Policy& p) { p.control_type = 0xFE; }},
        {"no range", [](Policy& p) { p.maximum = 0; }},
    };
    for (const auto& [name, damage] : cases) {
        ClientBench bench(coupled_card());
        bench.couple();
        damage(bench.driver.policies[2]);
        const Written out = request(bench.card.open(), 551000);
        if (!CHECK(out.text() == std::string(kMismatch) + kVerified))
            std::printf("  with %s: %s\n", name, out.error.message);
        CHECK(bench.driver.sets.empty() && bench.driver.request(29) == 321000);
    }
}

TEST(client_power_compensation_restores_the_peers_the_user_had_moved) {
    ClientBench bench(coupled_card());
    bench.couple();
    pin_peers(bench);
    dc_gpu* gpu = bench.card.open();
    const std::vector<u32> original = bench.driver.control();
    bench.driver.faults[{kClientSet, 1}].rm = 0x55;
    const Written out = request(gpu, 551000);
    CHECK_EQ(out.text(), std::string("Client-power command 0x2080e633 rejected (RM 0x55)") + kVerified);
    CHECK((writes(bench.driver) == std::vector<std::pair<u32, u32>>{{2, 51000}, {7, 81000}}));
    CHECK(bench.driver.control() == original && same_table(out.rollback().readback, original));
    CHECK(pins(gpu).empty());  // a restoration is not the user's choice
}

TEST(client_power_a_peer_that_cannot_be_restored_is_reported) {
    ClientBench bench(coupled_card());
    bench.couple();
    pin_peers(bench);
    dc_gpu* gpu = bench.card.open();
    bench.driver.faults[{kClientSet, 1}].rm = 0x55;
    bench.driver.faults[{kSet, 1}] = {0x1, 0, true, {}, {}};
    const Written out = request(gpu, 551000);
    CHECK(out.text().find(kUnverified) != std::string::npos);
    CHECK_EQ(out.rollback_error(), "ClientPowerError: Policy 2 restoration failed: policy 2: policy request failed "
                                   "(NTSTATUS 0, RM 0x1); original limit restored and verified");
    CHECK_EQ(out.rollback().readback.requested_mw, 321000u);
}

TEST(client_power_peer_restoration_stops_when_the_target_changes) {
    const std::pair<int32_t, const char*> cases[] = {
        {DC_CPC_TEST_LOOKUP_CHANGED, "ClientPowerError: GPU binding changed before peer restoration"},
        {DC_CPC_TEST_LOOKUP_FAIL, "ClientPowerError: GPU binding changed; create a fresh PERF reader"},
    };
    for (const auto& [mode, message] : cases) {
        bool seen = false;
        // The lookup before the second peer write is found by counting up to it.
        for (u32 nth = 1; nth < 400 && !seen; ++nth) {
            ClientBench bench(coupled_card());
            bench.couple();
            pin_peers(bench);
            dc_gpu* gpu = bench.card.open();
            bench.driver.faults[{kClientSet, 1}].rm = 0x55;
            CHECK(dc_hook_test_cpc_binding(gpu, nth, mode) == DC_OK);
            const Written out = request(gpu, 551000);
            if (writes(bench.driver) != std::vector<std::pair<u32, u32>>{{2, 51000}}) continue;
            seen = true;
            CHECK_EQ(out.rollback_error(), message);
            CHECK(out.rollback().attempted && !out.rollback().verified);
        }
        CHECK(seen);
    }
}

// ---- the observation the controls work from ------------------------------------------------------------

TEST(client_power_live_state_separates_transient_from_definite_failures) {
    ClientBench bench;
    dc_gpu* gpu = bench.card.open();
    CHECK(!live(gpu)->has_last && !live(gpu)->has_error && live(gpu)->board_policy == -1);
    CHECK(observe(gpu, dc_cpc_live_read).status == DC_OK);
    CHECK(live(gpu)->has_last && live(gpu)->last.requested_mw == 321000 && live(gpu)->board_policy == 31);

    bench.driver.faults[{kClientInfo, kEvery}].rm = 0x55;
    CHECK(observe(gpu, dc_cpc_live_read).status != DC_OK);  // the kept observation is never returned
    CHECK(live(gpu)->has_last && live(gpu)->error_kind == DC_ERR_TRANSIENT);
    CHECK_EQ(std::string(live(gpu)->error), "Client-power command 0x2080a630 rejected (RM 0x55)");

    bench.driver.faults[{kClientInfo, kEvery}].rm = 0x56;
    CHECK(observe(gpu, dc_cpc_live_read).status != DC_OK);
    CHECK(!live(gpu)->has_last && live(gpu)->error_kind == DC_ERR_UNSUPPORTED && live(gpu)->board_policy == 31);

    bench.driver.faults.clear();
    CHECK(observe(gpu, dc_cpc_live_read).status == DC_OK);
    CHECK(live(gpu)->has_last && !live(gpu)->has_error);

    CHECK(dc_gpu_refresh_capabilities(gpu, nullptr) == DC_OK);
    CHECK(!live(gpu)->has_last && !state(gpu).has_transport_key);
    CHECK(observe(gpu, dc_cpc_live_read).status == DC_OK);
    CHECK(bench.driver.client_sets.empty());
}

TEST(client_power_a_transient_first_read_is_retried_once) {
    ClientBench bench;
    bench.driver.faults[{kClientInfo, 1}].nt = -1;
    dc_gpu* gpu = bench.card.open();
    CHECK(observe(gpu).status == DC_OK);
    bench.driver.clear();
    bench.driver.faults[{kClientInfo, kEvery}].nt = -1;
    const Read out = observe(gpu);
    CHECK(out.status != DC_OK && out.error.kind == DC_ERR_TRANSIENT);
    CHECK_EQ(bench.driver.count(kClientInfo), 2u);
}
