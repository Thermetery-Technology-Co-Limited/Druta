// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// The voltage-rail getters, the first-read reference, and the verified limit writes.
#include "fake_driver.h"
#include "test.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <future>
#include <limits>
#include <memory>
#include <thread>

using namespace fake;

namespace {

using Values = std::array<i32, 4>;  // reliability, alt_reliability, overvoltage, vmin in microvolts
using Words = std::vector<u32>;
enum Field : u32 { reliability, alt_reliability, overvoltage, vmin };
enum Arch : u32 { pascal = 4, volta = 5, turing = 6, ampere = 7, ada = 8, blackwell = 10 };

constexpr Values kTuring{1068750, 1093750, 1125000, 650000}, kPascal{1068750, 1093750, 1200000, 650000},
    kBlackwell{1040000, 1060000, 1200000, 800000};
constexpr Values kZero{0, 0, 0, 0}, kMsvdd{-50000, 0, 0, 0};
constexpr double kNan = std::numeric_limits<double>::quiet_NaN(), kInf = std::numeric_limits<double>::infinity();

// The RM packet the fake driver's getter issues: 1104 bytes, records of eight words from word 20.
constexpr u32 kGet = 0x2080B213, kSet = 0x2080F214;
constexpr u32 kCommand = 14, kParams = 15, kStatus = 16, kMask = 18, kBoost = 19, kRecord0 = 20, kStride = 8;

const std::string kNoPacket = "The driver did not emit a recognized rail-control packet.";
const std::string kPreserve = "Could not preserve the current native rail record: ";
const std::string kDisabled =
    "rail limit writes are disabled: nothing bounds this value but Druta, so it is off by default";
const std::string kNoBoost = "cannot preserve the current voltage boost";
const std::string kRestored = " restored to first-read values (not factory defaults)";
const std::string kPascalNote =
    "; Pascal vmin was verified at idle; a V/F point lock or P2 can hold the live voltage below this floor";

std::string stored(const std::string& rail, const std::string& wrote, int floor, int cap) {
    return rail + ": " + wrote + " mV stored; floor " + std::to_string(floor) + ", estimated cap at current boost " +
           std::to_string(cap) + " mV; absolute requests are relative to this session's quantized first read";
}

// A card whose live limits follow its own bases plus the requests, and whose control getter, while the core
// watches D3DKMTEscape, issues the RM packet a real one does.
struct Bench {
    enum class Emit { rail, unrelated, nothing, legacy972 };
    Card card;
    Transport transport{card};
    Lock lock{card};
    Rails rails{card};
    std::map<u32, Values> bases;
    bool legacy;  // the first control version, whose getter also succeeds, empty, for an absent rail

    Emit emit = Emit::rail;
    long set_status = 0;
    u32 get_rm = 0, set_rm = 0;
    std::function<void(u32 rail, Values& kept)> store;  // what the driver keeps of a SET
    std::function<void()> after_set;
    std::function<int(bool control)> before_read;            // nonzero: the getter's status
    std::function<void(bool control, u32* words)> on_reply;  // edits a successful answer
    std::function<void()> before_issue;
    int boost_reads = 0, boost_fails_at = 0;
    std::optional<u32> reply972_flip;  // a word of the 972-byte reply that comes back changed

    Bench(u32 arch, std::map<u32, Values> rail_bases, std::map<u32, Values> control, bool first_version = false)
        : bases(std::move(rail_bases)), legacy(first_version) {
        card.set_nvml_architecture(arch);
        rails.control = std::move(control);
        rails.live.clear();
        if (legacy) {
            rails.control_version = Rails::kV1;
            for (const auto& [rail, values] : rails.control) rails.control_type[rail] = rail ? 3 : 1;
        }
        sync();
        wrap(id::VoltRailsCtlGet, true);
        wrap(id::VoltRailsAbs, false);
        const auto boost = reinterpret_cast<int(DC_CALL*)(void*, void*)>(card.nvapi.at(id::VoltCtrlGet));
        card.nvapi[id::VoltCtrlGet] = bind<int(void*, void*)>([this, boost](void* gpu, void* data) {
            return ++boost_reads == boost_fails_at ? -1 : boost(gpu, data);
        });
        transport.escape = [this](u32* words, std::size_t count, const auto&) { return answer(words, count); };
    }

    void sync() {
        for (const auto& [rail, now] : rails.control) {
            std::array<u32, 7> live{rail ? 3u : 1u, 800000};
            for (u32 k = 0; k < 3; ++k) live[2 + k] = static_cast<u32>(bases.at(rail)[k] + now[k]);
            live[2] += rails.boost_uv;
            live[5] = std::min({live[2], live[3], live[4]});
            live[6] = static_cast<u32>(bases.at(rail)[3] + now[3]);
            rails.live[rail] = live;
        }
    }
    static bool watched() {
        std::int32_t installed = 0, patched = 0;
        u32 calls = 0;
        dc_hook_test_state(&installed, &patched, &calls);
        return patched != 0;
    }
    void wrap(u32 function, bool control) {
        const auto original = reinterpret_cast<int(DC_CALL*)(void*, void*)>(card.nvapi.at(function));
        card.nvapi[function] = bind<int(void*, void*)>([this, original, control](void* gpu, void* data) {
            auto* words = static_cast<u32*>(data);
            const bool writing = control && watched();
            if (writing) {
                card.log("write", {words[0], words[1]});
                if (before_issue) before_issue();
                issue(words[1]);
                if (emit != Emit::legacy972) return 0;
            } else if (before_read) {
                if (const int status = before_read(control)) {
                    card.log(control ? "VoltRailsCtlGet" : "VoltRailsAbs", {words[0], words[1]});
                    return status;
                }
            }
            int status = original(gpu, data);
            if (writing) card.calls.pop_back();
            if (control && legacy && status == -8) return 0;
            if (status == 0 && control) words[2] = static_cast<u32>(lock.boost_percent);
            if (status == 0 && on_reply) on_reply(control, words);
            return status;
        });
    }
    static Words get_packet(u32 mask) {
        Words words(1104 / 4);
        for (u32 k = 0; k < words.size(); ++k) words[k] = 0x55660000 + k;
        words[kCommand] = kGet;
        words[kParams] = 1036;
        words[kStatus] = 0;
        words[kMask] = mask;
        return words;
    }
    void issue(u32 mask) {
        if (emit == Emit::nothing) return;
        Words words = get_packet(mask);
        if (emit == Emit::unrelated) words[kCommand] = 0x20800123;
        if (emit == Emit::legacy972) {
            words.assign(972 / 4, 0);
            words[0] = 0x4E564441;
            words[2] = 972;
            words[3] = 0x4E562A2A;
            words[kCommand] = 0x20803213;
            words[kParams] = 904;
            words[17] = mask;
        }
        druta::win::D3DKMT_ESCAPE request{};
        request.hAdapter = 111;
        request.pPrivateDriverData = words.data();
        request.PrivateDriverDataSize = static_cast<u32>(words.size() * 4);
        dc_hook_test_entry(&request);
    }
    long answer(u32* words, std::size_t count) {
        if (count == 972 / 4) {
            words[11] = 1;
            words[kStatus] = get_rm;
            words[19] = 1;
            for (u32 k = 0; k < 4; ++k) words[20 + k] = static_cast<u32>(rails.control.at(0)[k]);
            if (reply972_flip) words[*reply972_flip] ^= 1;
            return 0;
        }
        if (count != 1104 / 4 || (words[kCommand] != kGet && words[kCommand] != kSet)) return 0;
        const bool set = words[kCommand] == kSet;
        words[kStatus] = set ? set_rm : get_rm;
        for (auto& [rail, now] : rails.control) {
            if (!(words[kMask] >> rail & 1)) continue;
            u32* record = words + kRecord0 + rail * kStride + 1;
            Values asked;
            for (u32 k = 0; k < 4; ++k) asked[k] = static_cast<i32>(record[k]);
            if (set && store) store(rail, asked);
            if (set) now = asked;
            for (u32 k = 0; !set && k < 4; ++k) record[k] = static_cast<u32>(now[k]);
        }
        if (!set) return 0;
        sync();
        if (after_set) after_set();
        return set_status;
    }
    // Serve NvAPI's own rail setter, as the oldest driver this card runs does.
    void direct_setter() {
        rails.after_set = [this] {
            sync();
            if (after_set) after_set();
        };
    }

    dc_gpu* open() { return card.open(slot(1).c_str()); }
    std::vector<Words> sets() const {
        std::vector<Words> out;
        std::copy_if(transport.packets.begin(), transport.packets.end(), std::back_inserter(out),
                     [](const Words& words) { return words.size() == 1104 / 4 && words[kCommand] == kSet; });
        return out;
    }
    // The rail getter calls since the last call: c control, a absolute, the mask, ' when asked at the older
    // control version, W the getter call a write watches.
    std::string reads() {
        std::string out;
        for (const Call& call : card.calls) {
            const bool control = call.name == "VoltRailsCtlGet", write = call.name == "write";
            if (!control && !write && call.name != "VoltRailsAbs") continue;
            out += (out.empty() ? "" : " ") + std::string(write ? "W" : control ? "c" : "a") +
                   std::to_string(call.values[1]) + (control && call.values[0] == Rails::kV1 ? "'" : "");
        }
        card.calls.clear();
        return out;
    }
};
struct TuringCard : Bench {
    explicit TuringCard(Values first = kZero) : Bench(turing, {{0, kTuring}}, {{0, first}}) {}
};
struct BlackwellCard : Bench {
    BlackwellCard() : Bench(blackwell, {{0, kBlackwell}, {1, kBlackwell}}, {{0, kZero}, {1, kMsvdd}}) {}
};
struct LegacyPascal : Bench {
    explicit LegacyPascal(Values first = kZero) : Bench(pascal, {{0, kPascal}}, {{0, first}}, true) {}
};

// ---- readers ------------------------------------------------------------------------------------

template <typename S>
S read(dc_gpu* gpu, dc_status(DC_CALL* entry)(dc_gpu*, S*)) {
    S out = sized<S>();
    CHECK(entry(gpu, &out) == DC_OK);
    return out;
}

dc_rails_limit_set limits(dc_gpu* gpu) { return read(gpu, dc_rails_limits); }
dc_rails_state_set state(dc_gpu* gpu) { return read(gpu, dc_rails_state); }
dc_rails_delta_set deltas(dc_gpu* gpu) { return read(gpu, dc_rails_deltas); }
dc_rails_profile_set profile(dc_gpu* gpu) { return read(gpu, dc_rails_profile); }
dc_rails_diagnosis diagnostics(dc_gpu* gpu) { return read(gpu, dc_rails_diagnostics); }
dc_rails_caches caches(dc_gpu* gpu) { return read(gpu, dc_rails_caches_get); }
dc_rails_limits_mv_set absolute(dc_gpu* gpu) { return read(gpu, dc_rails_limits_mv); }
std::string evidence(dc_gpu* gpu) {
    const auto out = read(gpu, dc_rails_writer_evidence_get);
    static constexpr const char* const kNames[] = {"untested", "recognized", "no-match"};
    return std::string(kNames[out.state[0]]) + " " + kNames[out.state[1]];
}
bool supported(dc_gpu* gpu, std::optional<i32> rail = std::nullopt) {
    std::int32_t out = -1;
    CHECK(dc_rails_limits_supported(gpu, rail.has_value(), rail.value_or(0), &out) == DC_OK && out >= 0);
    return out == 1;
}

// A rail's first-read value: no value is reported as NaN, an unknown field as infinity.
double first_read(dc_gpu* gpu, i32 rail, i32 field) {
    std::int32_t has = -1;
    double mv = 0;
    CHECK(dc_rails_stock_limit_mv(gpu, rail, field, &has, &mv) == DC_OK);
    return has == 1 ? mv : has == 0 ? kNan : kInf;
}
bool equal(const double (&got)[4], const std::array<double, 4>& expected) {
    return std::equal(expected.begin(), expected.end(), got);
}

// ---- writers ------------------------------------------------------------------------------------

struct Record {
    i32 rail;
    std::vector<std::int64_t> values;
    i32 key_kind = DC_RAILS_KEY_PLAIN;
    bool plain_ints = true;
};
dc_rails_records records(const std::vector<Record>& all, bool foreign = false) {
    auto out = sized<dc_rails_records>();
    out.foreign = foreign;
    for (const Record& one : all) {
        dc_rails_record& record = out.records[out.count++];
        record.rail = one.rail;
        record.key_kind = one.key_kind;
        record.count = static_cast<u32>(one.values.size());
        record.exact = one.plain_ints && record.count == 4 &&
                       std::all_of(one.values.begin(), one.values.end(),
                                   [](std::int64_t v) { return v >= INT32_MIN && v <= INT32_MAX; });
        std::copy_n(one.values.begin(), std::min<std::size_t>(one.values.size(), 4), record.values);
    }
    return out;
}

dc_rails_write_outcome write(dc_gpu* gpu, const dc_rails_records& all) {
    auto out = sized<dc_rails_write_outcome>();
    CHECK(dc_rails_write_records(gpu, &all, &out) == DC_OK);
    return out;
}
bool wrote(const dc_rails_write_outcome& out) { return out.ok && out.has_status && out.status == 0; }

struct Change {
    Field field;
    std::optional<double> mv;
};
struct Result {
    bool ok;
    std::string message;
    dc_rails_setter_writes writes;
};
Result set_limits(dc_gpu* gpu, i32 rail, const std::vector<Change>& changes, bool xoc = false, bool enabled = true,
                  const char* unknown = nullptr) {
    auto request = sized<dc_rails_limit_request>();
    for (const Change& one : changes) {
        request.order[request.count++] = one.field;
        request.fields[one.field] = {1, one.mv.has_value(), one.mv.value_or(0)};
    }
    request.has_unknown = unknown != nullptr;
    request.unknown = unknown;
    request.unknown_length = unknown ? static_cast<u32>(std::strlen(unknown)) : 0;
    dc_outcome out{};
    auto writes = sized<dc_rails_setter_writes>();
    CHECK(dc_rails_set_limits(gpu, rail, &request, enabled, xoc, &out, &writes) == DC_OK);
    return {out.ok != 0, out.message, writes};
}
Result set_raw(dc_gpu* gpu, i32 rail, const std::vector<std::pair<Field, i32>>& changes, bool enabled = true) {
    auto request = sized<dc_rails_raw_request>();
    for (const auto& [field, uv] : changes) {
        request.order[request.count++] = field;
        request.passed[field] = 1;
        request.uv[field] = uv;
    }
    dc_outcome out{};
    auto writes = sized<dc_rails_setter_writes>();
    CHECK(dc_rails_set_limits_raw(gpu, rail, &request, enabled, 0, &out, &writes) == DC_OK);
    return {out.ok != 0, out.message, writes};
}
Result reset(dc_gpu* gpu, std::optional<i32> rail = std::nullopt, const std::vector<Field>& fields = {},
             const char* bad = nullptr) {
    auto request = sized<dc_rails_reset_request>();
    std::string joined;
    for (const Field field : fields) {
        request.field_mask |= 1u << field;
        joined += (joined.empty() ? "" : ", ") + std::string(dc_rl_field_name(field));
    }
    request.has_fields = !fields.empty() || bad;
    request.has_bad = bad != nullptr;
    request.bad = bad;
    request.bad_length = bad ? static_cast<u32>(std::strlen(bad)) : 0;
    request.has_joined = request.has_fields && !bad;
    request.joined = joined.c_str();
    request.joined_length = static_cast<u32>(joined.size());
    dc_outcome out{};
    auto writes = sized<dc_rails_setter_writes>();
    CHECK(dc_rails_reset_limits(gpu, rail.has_value(), rail.value_or(0), &request, &out, &writes) == DC_OK);
    return {out.ok != 0, out.message, writes};
}

}  // namespace

// ---- getters ----------------------------------------------------------------------------------------

TEST(rails_each_rail_is_read_with_its_own_mask) {
    BlackwellCard bench;
    bench.rails.control[0] = {-12500, 6250, 0, 225000};
    bench.rails.live[1] = {3, 850000, 1040000, 1060000, 1200000, 1040000, 800000};
    bench.rails.boost_uv = 20000;
    dc_gpu* gpu = bench.open();
    const auto control = deltas(gpu);
    CHECK_EQ(bench.reads(), "c1 c2");  // both rails in one mask is refused by real drivers
    CHECK(control.present == 3);
    CHECK(control.rails[0].reliability == -12.5 && control.rails[0].alt_reliability == 6.25 &&
          control.rails[0].overvoltage == 0 && control.rails[0].vmin == 225);
    CHECK_EQ(control.rails[1].reliability, -50.0);
    const auto live = state(gpu);
    CHECK_EQ(bench.reads(), "a1 a2");
    CHECK(live.present == 3 && live.rails[0].type == 1 && live.rails[1].type == 3);
    const dc_rails_state_row& row = live.rails[1];
    CHECK(row.live == 850 && row.reliability == 1040 && row.alt_reliability == 1060 && row.overvoltage == 1200 &&
          row.effective == 1040 && row.vmin == 800 && row.boost_mv == 20);
    std::int32_t has = 0;
    double mv = 0;
    CHECK(dc_rails_live_mv(gpu, 1, &has, &mv) == DC_OK && has == 1 && mv == 850);
    CHECK(dc_rails_live_mv(gpu, 2, &has, &mv) == DC_OK && has == 0);
}

TEST(rails_an_absent_rail_does_not_hide_the_other) {
    for (const u32 only : {0u, 1u}) {
        Bench bench(blackwell, {{only, kBlackwell}}, {{only, kZero}});
        dc_gpu* gpu = bench.open();
        CHECK_EQ(limits(gpu).present, 1u << only);
        CHECK(supported(gpu) && supported(gpu, only) && !supported(gpu, 1 - only));
        const auto cache = caches(gpu);
        CHECK(cache.known[DC_RAILS_CONTROL] == 1u << only && cache.known[DC_RAILS_ABS] == 1u << only);
        const auto& absent = cache.diagnostics[DC_RAILS_CONTROL][1 - only];
        CHECK(absent.present && !absent.valid && absent.status == -8);
        CHECK(set_limits(gpu, only, {{vmin, 850}}).ok);
        bench.card.nvapi.erase(id::VoltRailsAbs);  // without the absolute getter the requests stay readable
        CHECK(deltas(gpu).present == 1u << only && state(gpu).present == 0);
    }
}

TEST(rails_a_transient_failure_is_retried_once_then_every_two_seconds) {
    BlackwellCard bench;
    int failures = 1;
    bench.before_read = [&](bool) { return failures > 0 ? (--failures, -1) : 0; };
    dc_gpu* gpu = bench.open();
    CHECK_EQ(deltas(gpu).present, 3u);
    CHECK_EQ(bench.reads(), "c1 c1 c2");
    CHECK_EQ(caches(gpu).diagnostics[DC_RAILS_CONTROL][0].attempts, 2);
    CHECK(dc_rails_refresh(gpu) == DC_OK);
    failures = 2;
    CHECK_EQ(deltas(gpu).present, 2u);  // rail 0 failed twice; rail 1 is unaffected
    CHECK_EQ(bench.reads(), "c1 c1 c2");
    bench.card.now += 1.999;
    CHECK_EQ(deltas(gpu).present, 2u);
    CHECK_EQ(bench.reads(), "c2");
    bench.card.now += 0.001;
    CHECK_EQ(deltas(gpu).present, 3u);
    CHECK_EQ(bench.reads(), "c1 c2");
}

TEST(rails_a_known_rail_survives_a_failed_read_without_stale_values) {
    TuringCard bench;
    dc_gpu* gpu = bench.open();
    CHECK_EQ(limits(gpu).present, 1u);
    bench.rails.control_status = bench.rails.live_status = -1;
    CHECK(limits(gpu).present == 0 && state(gpu).present == 0);
    CHECK(caches(gpu).known[DC_RAILS_CONTROL] == 1 && caches(gpu).known[DC_RAILS_ABS] == 1);
    bench.rails.control_status = bench.rails.live_status = 0;
    CHECK(limits(gpu).present == 1);  // at once: a rail that has answered is not put on the retry cadence
    CHECK(supported(gpu, 0));
}

TEST(rails_the_older_control_version_follows_only_a_version_refusal) {
    LegacyPascal bench;
    dc_gpu* gpu = bench.open();
    CHECK_EQ(deltas(gpu).present, 3u);
    CHECK_EQ(bench.reads(), "c1 c1' c2 c2'");
    deltas(gpu);
    CHECK_EQ(bench.reads(), "c1' c2'");  // the version that answered is tried first from then on
    CHECK_EQ(profile(gpu).control_version, Rails::kV1);
    CHECK(dc_rails_refresh(gpu) == DC_OK);
    bench.rails.control_status = -1;  // any other failure says nothing about the version
    CHECK_EQ(deltas(gpu).present, 0u);
    CHECK_EQ(bench.reads(), "c1 c1 c2 c2");
}

TEST(rails_a_reply_for_another_request_is_not_a_read) {
    for (const u32 word : {0u, 1u}) {
        TuringCard bench;
        bench.on_reply = [&](bool, u32* words) { words[word] ^= 2; };
        dc_gpu* gpu = bench.open();
        CHECK(deltas(gpu).present == 0 && state(gpu).present == 0);
        const auto seen = caches(gpu).diagnostics[DC_RAILS_CONTROL][0];
        CHECK(seen.present && seen.status == 0 && !seen.valid && seen.attempts == 2);
    }
    TuringCard bench;
    bench.rails.live[0] = {};  // a rail this card does not have reads as zero, never as 0 mV
    CHECK_EQ(state(bench.open()).present, 0u);
}

TEST(rails_refresh_forgets_the_getters_but_keeps_the_first_read) {
    TuringCard bench({-12500, 0, 0, 0});
    dc_gpu* gpu = bench.open();
    limits(gpu);
    CHECK(dc_rails_refresh(gpu) == DC_OK);
    const auto cache = caches(gpu);
    CHECK(!cache.has_known[0] && !cache.has_known[1] && !cache.has_version[0] && !cache.diagnostics[0][0].present &&
          !cache.has_retry[0][1]);
    CHECK_EQ(first_read(gpu, 0, reliability), 1056.25);
    CHECK(profile(gpu).has_reference[0]);
}

TEST(rails_reject_unusable_arguments_untouched) {
    TuringCard bench;
    dc_gpu* gpu = bench.open();
    dc_rails_limit_set unsized{};
    unsized.present = 77;
    CHECK(dc_rails_limits(gpu, &unsized) == DC_E_ARGUMENT && unsized.present == 77);
    CHECK(dc_rails_limits(nullptr, &unsized) == DC_E_ARGUMENT);
    auto blocks = std::make_unique<dc_rails_block_set>();
    blocks->size = sizeof *blocks;
    CHECK(dc_rails_blocks(gpu, 2, Rails::kV1, blocks.get()) == DC_E_ARGUMENT);
    auto outcome = sized<dc_rails_write_outcome>();
    for (const auto& bad : {records({{0, {0, 0, 0, 0}}, {0, {0, 0, 0, 0}}}), records({{2, {0, 0, 0, 0}}}),
                            records({{0, {0, 0, 0, 0}, 9}})})
        CHECK(dc_rails_write_records(gpu, &bad, &outcome) == DC_E_ARGUMENT);
    CHECK_EQ(bench.reads(), "");
}

// ---- the first-read reference ----------------------------------------------------------------------

TEST(rails_reference_comes_from_two_equal_samples) {
    TuringCard bench({-12500, 6250, 18750, 25000});
    bench.rails.boost_uv = 25000;
    bench.sync();
    dc_gpu* gpu = bench.open();
    const auto row = limits(gpu).rails[0];
    CHECK_EQ(bench.reads(), "c1 c2 c2 a1 a2 a2 c1 a1");
    // The reported reliability limit includes the boost contribution; the others do not.
    CHECK(row.has_base && equal(row.base, {1068.75, 1093.75, 1125, 650}));
    CHECK(equal(row.fields, {-12.5, 6.25, 18.75, 25}));
    CHECK(row.absolute_ok && row.has_effective && row.effective_mv == 1081.25 && row.boost_mv == 25);
    CHECK(equal(absolute(gpu).mv[0], {1056.25, 1100, 1143.75, 675}));
    const std::array<double, 4> first{1056.25, 1100, 1143.75, 675};
    for (u32 k = 0; k < 4; ++k) CHECK_EQ(first_read(gpu, 0, static_cast<i32>(k)), first[k]);
    CHECK(std::isinf(first_read(gpu, 0, 4)) && std::isnan(first_read(gpu, 1, vmin)));
    bench.reads();
    // Later readings, however different, neither re-anchor the reference nor replace the first read.
    bench.rails.control[0] = {-50000, 0, 0, 0};
    bench.rails.live[0][2] += 6250;
    CHECK(equal(limits(gpu).rails[0].base, {1068.75, 1093.75, 1125, 650}));
    CHECK_EQ(bench.reads(), "c1 a1");
    CHECK_EQ(first_read(gpu, 0, reliability), 1056.25);
}

TEST(rails_unstable_samples_leave_no_reference) {
    struct Drift {
        const char* what;
        void (*apply)(Bench&);
        bool referenced;
    };
    for (const Drift& drift : {
             Drift{"a request", [](Bench& b) { b.rails.control[0][3] += 1; }, false},
             Drift{"the control type", [](Bench& b) { b.rails.control_type[0] = 9; }, false},
             Drift{"a limit", [](Bench& b) { b.rails.live[0][4] += 6250; }, false},
             Drift{"the boost", [](Bench& b) { b.rails.boost_uv += 6250; }, false},
             Drift{"a lost state", [](Bench& b) { b.rails.live.clear(); }, false},
             Drift{"the live voltage", [](Bench& b) { b.rails.live[0][1] += 6250; }, true},
             Drift{"the effective limit", [](Bench& b) { b.rails.live[0][5] -= 6250; }, true}}) {
        TuringCard bench;
        bool sampled = false, drifted = false;
        bench.before_read = [&](bool control) {
            if (control && sampled && !drifted) {
                drifted = true;
                drift.apply(bench);
            }
            sampled = sampled || !control;
            return 0;
        };
        dc_gpu* gpu = bench.open();
        const bool referenced = limits(gpu).rails[0].has_base;
        if (!CHECK(drifted && referenced == drift.referenced)) std::printf("  drift: %s\n", drift.what);
        CHECK_EQ(profile(gpu).has_initial[0] != 0, drift.referenced);
        bench.before_read = nullptr;
        if (bench.rails.live.empty()) bench.sync();
        CHECK(limits(gpu).rails[0].has_base);  // the next stable pair establishes it
    }
}

TEST(rails_only_understood_generations_are_controllable) {
    for (const u32 arch : {pascal, turing, ampere, ada, blackwell}) {
        Bench bench(arch, {{0, kTuring}}, {{0, kZero}});
        CHECK(supported(bench.open(), 0));
    }
    for (const u32 arch : {u32{3}, u32{volta}, u32{9}}) {
        Bench bench(arch, {{0, kTuring}}, {{0, kZero}});
        dc_gpu* gpu = bench.open();
        CHECK(!supported(gpu, 0) && !profile(gpu).has_profile);
        CHECK_EQ(bench.reads(), "");
        const auto view = absolute(gpu);
        CHECK(view.present == 1 && std::isnan(view.mv[0][0]));  // readable, without a reference
        const auto seen = diagnostics(gpu);
        CHECK(!seen.available && seen.reason_code == DC_RAILS_REASON_UNKNOWN_ARCHITECTURE);
        CHECK_EQ(std::string(seen.reason), "Rail limit control is not yet understood for this GPU architecture.");
    }
}

TEST(rails_an_architecture_recognised_later_enables_the_rail) {
    TuringCard bench;
    bench.card.set_nvml_architecture(std::nullopt);
    dc_gpu* gpu = bench.open();
    const auto seen = diagnostics(gpu);
    CHECK(!seen.has_architecture && seen.reason_code == DC_RAILS_REASON_NO_ARCHITECTURE);
    CHECK_EQ(std::string(seen.reason), "GPU architecture could not be detected. Retry detection.");
    CHECK(!supported(gpu));
    bench.card.set_nvml_architecture(turing);
    CHECK(supported(gpu, 0));
    CHECK_EQ(first_read(gpu, 0, vmin), 650.0);
}

TEST(rails_a_control_record_without_state_follows_the_version) {
    {
        BlackwellCard current;
        current.rails.live.erase(1);
        dc_gpu* gpu = current.open();
        const auto rows = limits(gpu);
        const dc_rails_limit_row& row = rows.rails[1];
        CHECK(rows.present == 3 && !row.absolute_ok && !row.has_effective && !row.has_base && row.boost_mv == 0);
        CHECK(supported(gpu, 0) && !supported(gpu, 1));
    }
    // The older getter also succeeds for a rail the card lacks, so only the state shows that rail exists.
    {
        LegacyPascal legacy;
        CHECK_EQ(limits(legacy.open()).present, 1u);
        CHECK_EQ(deltas(legacy.card.gpu).present, 3u);
    }
}

TEST(rails_diagnostics_name_the_first_missing_step) {
    {
        BlackwellCard bench;
        bench.rails.live[1][0] = 42;  // not a rail type the core understands
        dc_gpu* gpu = bench.open();
        auto seen = diagnostics(gpu);
        CHECK(seen.available && seen.architecture == blackwell && seen.rails[0].available && !seen.rails[1].available);
        CHECK(seen.reason_code == DC_RAILS_REASON_NONE && std::string(seen.reason).empty());
        CHECK_EQ(seen.rails[1].reason_code, DC_RAILS_REASON_INVALID_STATE);
        CHECK_EQ(std::string(seen.rails[1].reason), "The driver did not return a valid rail status. Retry detection.");
        CHECK(supported(gpu, 0) && !supported(gpu, 1));
        bench.rails.control.erase(0);
        seen = diagnostics(gpu);
        CHECK(!seen.available && seen.reason_code == DC_RAILS_REASON_NO_CONTROL);
        CHECK_EQ(std::string(seen.reason), "The driver did not return this rail's control settings. Retry detection.");
    }
    {
        TuringCard drifting;
        drifting.before_read = [&](bool control) {
            if (control) ++drifting.rails.control[0][0];
            return 0;
        };
        const auto seen = diagnostics(drifting.open());
        CHECK_EQ(seen.reason_code, DC_RAILS_REASON_NO_REFERENCE);
        CHECK_EQ(std::string(seen.reason), "Waiting for stable voltage readings to establish this rail's reference.");
    }
}

TEST(rails_limit_arithmetic) {
    const auto number = [](double value) { return dc_rl_value{DC_RL_FLOAT, 0, 0, 0, value}; };
    auto row = sized<dc_rl_row>();
    row.bases_kind = DC_RL_BASES_MAPPING;
    const double bases[] = {1068.75, 1093.75, 1125, 650}, now[] = {-12.5, 0, 0, 25};
    for (u32 k = 0; k < 4; ++k) {
        row.base[k] = number(bases[k]);
        row.limit[k] = number(now[k]);
    }
    row.boost_mv = number(25);
    row.type = number(1);
    dc_rl_value out{};
    CHECK(dc_rl_abs_limit_mv(&row, DC_RL_RELIABILITY, &out) == DC_OK && out.f == 1056.25);
    CHECK(dc_rl_rail_ceiling_mv(&row, &out) == DC_OK && out.f == 1081.25);  // the boost lifts reliability only
    CHECK(dc_rl_rail_floor_mv(&row, &out) == DC_OK && out.f == 675);
    row.limit[DC_RL_VMIN].kind = DC_RL_ABSENT;
    CHECK(dc_rl_abs_limit_mv(&row, DC_RL_VMIN, &out) == DC_E_RL_KEY);
    row.limit[DC_RL_VMIN].kind = DC_RL_NONE;
    CHECK(dc_rl_abs_limit_mv(&row, DC_RL_VMIN, &out) == DC_E_RL_TYPE);
    // A state is valid only with the rail's own type and four finite positive limits a u32 can carry.
    const auto valid = [&](double rail, double type, double limit) {
        for (dc_rl_value& one : row.limit) one = number(1000);
        row.limit[DC_RL_VMIN] = number(limit);
        row.type = number(type);
        const dc_rl_value which = number(rail);
        std::int32_t yes = -1;
        CHECK(dc_rl_valid_volt_rail_state(&which, &row, &yes) == DC_OK);
        return yes == 1;
    };
    CHECK(valid(0, 1, 650) && valid(1, 3, 650) && valid(0, 1, 4294967.295));
    CHECK(!valid(0, 3, 650) && !valid(1, 1, 650) && !valid(2, 1, 650));
    for (const double bad : {0.0, -1.0, kNan, kInf, 4294967.296}) CHECK(!valid(0, 1, bad));
}

// ---- the write sequence -----------------------------------------------------------------------------

TEST(rails_a_write_is_one_get_then_one_set) {
    BlackwellCard bench;
    dc_gpu* gpu = bench.open();
    const auto out = write(gpu, records({{1, {-12500, 0, 6250, INT32_MIN}}}));
    CHECK(wrote(out) && out.attributes && out.writes == 1);
    CHECK_EQ(std::string(out.result.error), "");
    CHECK(out.result.has_protocol && out.result.get_command == kGet && out.result.set_command == kSet &&
          out.result.packet_size == 1104 && out.result.getter_version == Rails::kV2);
    Words expected = Bench::get_packet(2);
    CHECK(bench.transport.packets.size() == 2 && bench.transport.packets[0] == expected);
    expected[kCommand] = kSet;
    expected[kBoost] = 25;
    const u32 record[] = {5, static_cast<u32>(-12500), 0, 6250, 0x80000000u};
    std::copy(std::begin(record), std::end(record), expected.begin() + kRecord0 + kStride);
    expected[kRecord0 + kStride + 7] = 1;
    REQUIRE(bench.sets().size() == 1);
    CHECK(bench.sets()[0] == expected);
    CHECK(bench.rails.control[0] == kZero);
}

TEST(rails_a_write_needs_every_precondition) {
    const dc_rails_records fine = records({{0, {0, 0, 0, 50000}}});
    const auto nothing = [](Bench& bench, const dc_rails_records& all) {
        const auto out = write(bench.open(), all);
        return !out.ok && !out.has_status && !out.attributes && out.writes == 0 && bench.transport.packets.empty();
    };
    {
        Bench bench(volta, {{0, kTuring}}, {{0, kZero}});
        CHECK(nothing(bench, fine));
    }
    for (const auto& all : {records({}), records({{0, {0, 0, 0, 0}}}, true), records({{1, {0, 0, 0, 0}}}),
                            records({{0, {0, 0, 0}}})}) {
        TuringCard bench;
        CHECK(nothing(bench, all));
    }
    {
        TuringCard bench;
        bench.lock.volt_get_status = -1;  // the boost shares the packet and could not be preserved
        CHECK(nothing(bench, fine));
    }
    BlackwellCard bench;
    bench.rails.live[1][0] = 42;
    CHECK(nothing(bench, records({{0, {0, 0, 0, 0}}, {1, {0, 0, 0, 0}}})));
}

TEST(rails_values_a_record_cannot_hold_are_refused_before_any_escape) {
    struct Refusal {
        Record record;
        std::string why;
    };
    const std::string integers = " record values must be signed int32 integers";
    for (const Refusal& one : {Refusal{{0, {std::int64_t{1} << 31, 0, 0, 0}}, "rail 0" + integers},
                               Refusal{{1, {0, 0, 0, -(std::int64_t{1} << 31) - 1}}, "rail 1" + integers},
                               Refusal{{0, {0, 0, 0, 1}, DC_RAILS_KEY_PLAIN, false}, "rail 0" + integers},
                               Refusal{{1, {0, 0, 0, 0}, DC_RAILS_KEY_INT},
                                       "requested_mask must exactly match the record rails"}}) {
        BlackwellCard bench;
        const auto out = write(bench.open(), records({one.record}));
        CHECK(!out.ok && !out.has_status && out.attributes);
        CHECK_EQ(std::string(out.result.error), kPreserve + one.why);
        CHECK(bench.transport.packets.empty());
    }
}

TEST(rails_pascal_floor_changes_are_verified_and_sent_twice) {
    {
        LegacyPascal bench;
        dc_gpu* gpu = bench.open();
        CHECK(!profile(gpu).settle_vmin);  // the control version is not known before the first read
        limits(gpu);
        CHECK(profile(gpu).settle_vmin);
        bench.boost_reads = 0;
        auto out = write(gpu, records({{0, {0, 0, 0, 225000}}}));
        CHECK(wrote(out) && out.writes == 2 && out.result.getter_version == Rails::kV1);
        REQUIRE(bench.sets().size() == 2);
        CHECK(bench.sets()[0] == bench.sets()[1]);
        CHECK_EQ(bench.boost_reads, 4);  // before, in each write, and between them
        CHECK(wrote(write(gpu, records({{0, {0, 0, 0, 0}}}))) && bench.sets().size() == 4);  // the stock floor too
        CHECK(wrote(write(gpu, records({{0, {-12500, 0, 0, 0}}}))) && bench.sets().size() == 5);  // the floor stays
    }
    // Neither another generation nor the current control version recomputes the floor this way.
    {
        Bench other(turing, {{0, kPascal}}, {{0, kZero}}, true);
        CHECK_EQ(write(other.open(), records({{0, {0, 0, 0, 225000}}})).writes, 1u);
    }
    Bench current(pascal, {{0, kPascal}}, {{0, kZero}});
    CHECK_EQ(write(current.open(), records({{0, {0, 0, 0, 225000}}})).writes, 1u);
}

TEST(rails_a_floor_that_did_not_settle_is_not_sent_again) {
    struct Case {
        void (*arrange)(Bench&);
        bool has_status;
        std::size_t sets;
    };
    for (const Case& one : {
             Case{[](Bench& b) { b.store = [](u32, Values& kept) { kept[3] += 6250; }; }, true, 1},
             Case{[](Bench& b) { b.after_set = [&b] { b.lock.boost_percent = 30; }; }, true, 1},
             Case{[](Bench& b) { b.after_set = [&b] { b.rails.control_status = -1; }; }, true, 1},
             Case{[](Bench& b) { b.boost_fails_at = 4; }, false, 1},
             Case{[](Bench& b) {
                      b.emit = Bench::Emit::unrelated;
                      b.card.nvapi.erase(id::VoltRailsCtlSet);
                  }, false, 0}}) {
        LegacyPascal bench;
        one.arrange(bench);
        const auto out = write(bench.open(), records({{0, {0, 0, 0, 225000}}}));
        CHECK(!out.ok && (out.has_status != 0) == one.has_status);
        CHECK_EQ(bench.sets().size(), one.sets);
        CHECK(out.attributes && out.writes == 1);
    }
}

TEST(rails_verification_names_the_first_disagreement) {
    LegacyPascal bench({-12500, 6250, 18750, 225000});
    dc_gpu* gpu = bench.open();
    const auto verify = [&](const dc_rails_records& all, std::optional<i32> boost = 25) {
        auto out = sized<dc_rails_verify_result>();
        CHECK(dc_rails_verify_records(gpu, &all, boost.has_value(), boost.value_or(0), &out) == DC_OK);
        CHECK_EQ(out.has_back != 0, out.error[0] == 0);
        return std::string(out.error);
    };
    const std::string changed = "rail write changed the voltage boost setting";
    const std::string incomplete = "write issued but the rail read-back is incomplete";
    const auto same = records({{0, {-12500, 6250, 18750, 225000}}});
    CHECK_EQ(verify(same), "");
    CHECK_EQ(verify(records({{0, {-12500, 6250, 18751, 225000}}})),
             "rail 0 read-back disagrees: wanted [-12500, 6250, 18751, 225000], got [-12500, 6250, 18750, 225000]");
    CHECK_EQ(verify(same, 30), changed);
    CHECK_EQ(verify(same, std::nullopt), changed);
    CHECK_EQ(verify(records({{1, {0, 0, 0, 0}}})), incomplete);
    CHECK_EQ(verify(records({{0, {-12500, 6250, 18750, 225000}}}, true)), incomplete);
    bench.rails.control_status = -1;
    CHECK_EQ(verify(same), incomplete);
}

TEST(rails_writer_evidence_is_kept_per_rail) {
    BlackwellCard bench;
    dc_gpu* gpu = bench.open();
    CHECK_EQ(evidence(gpu), "untested untested");
    bench.emit = Bench::Emit::unrelated;
    write(gpu, records({{0, {-12500, 0, 0, 0}}}));
    CHECK_EQ(evidence(gpu), "no-match untested");
    bench.emit = Bench::Emit::rail;
    bench.set_rm = 0x57;  // a refused SET still shows which packet carries the request
    write(gpu, records({{1, {-12500, 0, 0, 0}}}));
    CHECK_EQ(evidence(gpu), "no-match recognized");
    write(gpu, records({{0, {0, 0, 0, 0}}, {1, {0, 0, 0, 0}}}));  // a joint write singles out neither rail
    CHECK_EQ(evidence(gpu), "no-match recognized");
    CHECK(dc_rails_refresh(gpu) == DC_OK);
    bench.emit = Bench::Emit::nothing;
    write(gpu, records({{0, {-12500, 0, 0, 0}}}));  // no traffic at all proves nothing
    CHECK_EQ(evidence(gpu), "untested untested");
}

namespace {

// The oldest control version on a driver whose RM packet is unknown: the core may use NvAPI's own setter.
struct DirectCard : Bench {
    static constexpr std::size_t kRow = 0x48 / 4, kRowStride = 0x54 / 4;
    std::map<u32, std::array<i32, 2>> opaque{{0, {-1125, 775}}, {1, {700, -820}}};  // words after the requests

    explicit DirectCard(u32 arch, Values first = kZero)
        : Bench(arch, {{0, arch == pascal ? kPascal : kTuring}, {1, arch == pascal ? kPascal : kTuring}},
                {{0, first}, {1, {-6250, 2500, 0, 0}}}, true) {
        emit = arch == pascal ? Emit::unrelated : Emit::legacy972;
        direct_setter();
        on_reply = [this](bool control, u32* words) {
            const u32 rail = words[1] - 1;
            if (control)
                for (u32 k = 0; k < 2; ++k) words[kRow + rail * kRowStride + 5 + k] = static_cast<u32>(opaque[rail][k]);
        };
    }
};

}  // namespace

TEST(rails_direct_write_changes_only_the_requested_field) {
    for (const u32 arch : {pascal, turing, ampere}) {
        DirectCard bench(arch, {-6250, 0, 0, 0});
        dc_gpu* gpu = bench.open();
        const Result out = set_raw(gpu, 0, {{alt_reliability, -12500}});
        if (!CHECK(out.ok)) std::printf("  arch %u: %s\n", arch, out.message.c_str());
        Words expected(Rails::kBytes / 4);
        const u32 head[] = {Rails::kV1, 1, 25};
        const i32 row[] = {1, -6250, -12500, 0, 0, -1125, 775};
        std::copy(std::begin(head), std::end(head), expected.begin());
        for (u32 k = 0; k < 7; ++k) expected[DirectCard::kRow + k] = static_cast<u32>(row[k]);
        CHECK(bench.rails.sets == std::vector<Words>{expected});
        CHECK((bench.rails.control[1] == Values{-6250, 2500, 0, 0}));
        CHECK(!out.writes.result.has_protocol && bench.sets().empty());
        CHECK_EQ(evidence(gpu), "recognized untested");
    }
}

TEST(rails_direct_write_requires_an_exact_read_back) {
    for (void (*const change)(DirectCard&) : {
             +[](DirectCard& b) { b.rails.control[0][1] = 0; }, +[](DirectCard& b) { b.opaque[0][1] = 100; },
             +[](DirectCard& b) { b.rails.control[1][1] = 0; }, +[](DirectCard& b) { b.lock.boost_percent = 30; }}) {
        DirectCard bench(pascal);
        bench.after_set = [&] { change(bench); };
        dc_gpu* gpu = bench.open();
        const Result out = set_raw(gpu, 0, {{alt_reliability, -12500}});
        CHECK(!out.ok && bench.rails.sets.size() == 1);
        CHECK_EQ(out.message,
                 "Legacy V1 rail SET returned success, but the request, peer or boost readback differs.");
        CHECK_EQ(evidence(gpu), "untested untested");
    }
    {
        DirectCard refused(pascal);
        refused.rails.set_status = -5;
        CHECK_EQ(set_raw(refused.open(), 0, {{alt_reliability, -12500}}).message,
                 "Legacy V1 rail SET returned NVAPI status -5.");
    }
    {
        DirectCard unknown(pascal);  // a word outside the understood record: its meaning is unknown
        const auto reply = unknown.on_reply;
        unknown.on_reply = [&](bool control, u32* words) {
            reply(control, words);
            if (control) words[4] = 7;
        };
        CHECK_EQ(set_raw(unknown.open(), 0, {{alt_reliability, -12500}}).message,
                 "Legacy V1 rail reply does not match the qualified NVVDD layout. No SET issued.");
        CHECK(unknown.rails.sets.empty());
    }
}

TEST(rails_direct_write_is_not_a_general_fallback) {
    const auto refused = [](DirectCard& bench) {
        const Result out = set_raw(bench.open(), 0, {{alt_reliability, -12500}});
        return !out.ok && bench.rails.sets.empty();
    };
    for (const u32 word : {11u, 17u, 20u}) {  // the 972-byte reply must match the public record
        DirectCard bench(ampere);
        bench.reply972_flip = word;
        CHECK(refused(bench));
    }
    {
        DirectCard bench(ampere);
        bench.emit = Bench::Emit::unrelated;
        CHECK(refused(bench));
    }
    struct Failure {
        Bench::Emit emit;
        u32 get_rm, set_rm;
        long set_status;
    };
    for (const Failure& one : {Failure{Bench::Emit::rail, 0x57, 0, 0}, Failure{Bench::Emit::rail, 0, 0x57, 0},
                               Failure{Bench::Emit::rail, 0, 0, -1}, Failure{Bench::Emit::nothing, 0, 0, 0}}) {
        DirectCard bench(pascal);
        bench.emit = one.emit;
        bench.get_rm = one.get_rm;
        bench.set_rm = one.set_rm;
        bench.set_status = one.set_status;
        CHECK(refused(bench));
    }
}

TEST(rails_another_handle_waits_for_the_whole_sequence) {
    LegacyPascal bench;
    dc_gpu* gpu = bench.open();
    dc_gpu* other = nullptr;
    REQUIRE(dc_gpu_open(slot(1).c_str(), &other) == DC_OK);
    const std::thread::id self = std::this_thread::get_id();
    std::atomic<bool> competing{false}, entered{false};
    std::thread competitor;
    bool early = true;
    bench.before_issue = [&] { entered = entered || std::this_thread::get_id() != self; };
    bench.before_read = [&](bool) {
        if (competing || std::this_thread::get_id() != self) return 0;
        std::promise<void> started;
        competing = true;
        competitor = std::thread([&] {
            started.set_value();
            auto request = sized<dc_rail_write_request>();
            request.control_version = Rails::kV1;
            request.rail_mask = request.record_count = 1;
            request.boost = 25;
            auto result = sized<dc_rail_write_result>();
            dc_rail_write_locked(other, &request, &result);
        });
        started.get_future().wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        early = entered;
        return 0;
    };
    CHECK(wrote(write(gpu, records({{0, {0, 0, 0, 225000}}}))));
    competitor.join();
    CHECK(competing && !early && entered);
    REQUIRE(bench.sets().size() == 3);  // two for the floor, then the competitor's
    CHECK(bench.sets()[0] == bench.sets()[1]);
    CHECK(bench.rails.control[0] == kZero);
    dc_gpu_close(other);
}

// ---- the setters ------------------------------------------------------------------------------------

TEST(rails_setter_stores_the_named_limits) {
    {
        TuringCard bench;
        dc_gpu* gpu = bench.open();
        CHECK_EQ(set_limits(gpu, 0, {{vmin, 700}}, false, false).message,
                 kDisabled);
        CHECK(bench.reads().empty() && bench.transport.packets.empty());
        Result out = set_limits(gpu, 0, {{vmin, 700}, {overvoltage, {}}, {reliability, 1100}, {alt_reliability, 1150}});
        CHECK(out.ok && out.writes.calls == 1 && out.writes.attributes);
        CHECK_EQ(out.message, stored("core rail (NVVDD)",
                                     "alt_reliability 1150, overvoltage 1125, reliability 1100, vmin 700", 700, 1100));
        CHECK((bench.rails.control[0] == Values{31250, 56250, 0, 50000}));
    }
    {
        BlackwellCard msvdd;
        msvdd.rails.boost_uv = 25000;
        msvdd.sync();
        const Result out = set_limits(msvdd.open(), 1, {{vmin, 850}});
        CHECK_EQ(out.message, stored("MSVDD", "vmin 850", 850, 1015));  // 1040 - 50 + the 25 mV boost
        CHECK((msvdd.rails.control[1] == Values{-50000, 0, 0, 50000}) && msvdd.rails.control[0] == kZero);
    }
    {
        LegacyPascal old;
        dc_gpu* gpu = old.open();
        CHECK_EQ(set_limits(gpu, 0, {{vmin, 700}}).message,
                 stored("core rail (NVVDD)", "vmin 700", 700, 1069) + kPascalNote);
        CHECK_EQ(set_limits(gpu, 0, {{reliability, 1100}}).message,
                 stored("core rail (NVVDD)", "reliability 1100", 700, 1094));
    }
}

TEST(rails_setter_bounds) {
    struct Request {
        std::vector<Change> changes;
        bool xoc;
        std::string refused;  // empty: accepted
    };
    const std::string normal = " mV is outside Druta's 650-1200 mV bound";
    const std::string xoc = " mV is outside Druta's 650-1500 mV bound";
    TuringCard bench;
    dc_gpu* gpu = bench.open();
    for (const Request& one : {
             Request{{{reliability, 1200.5}}, false, "reliability 1200" + normal},
             Request{{{reliability, 649.5}}, false, "reliability 650" + normal},
             Request{{{reliability, 1501.5}}, true, "reliability 1502" + xoc},
             Request{{{vmin, 600}, {reliability, 1300}}, false, "vmin 600" + normal},
             Request{{{reliability, 1300}, {vmin, 600}}, false, "reliability 1300" + normal},
             Request{{{vmin, {}}, {reliability, 1300}}, false, "reliability 1300" + normal},
             Request{{{vmin, kNan}}, false, "vmin nan" + normal},
             Request{{{vmin, -kInf}}, true, "vmin -inf" + xoc},
             Request{{{overvoltage, 1200}, {vmin, 650}}, false, ""},
             Request{{{overvoltage, 1500}}, true, ""}}) {
        const std::size_t before = bench.sets().size();
        const Result out = set_limits(gpu, 0, one.changes, one.xoc);
        CHECK_EQ(out.ok, one.refused.empty());
        if (!one.refused.empty()) CHECK_EQ(out.message, one.refused);
        CHECK_EQ(bench.sets().size() - before, std::size_t{one.refused.empty() ? 1u : 0u});
    }
}

TEST(rails_setter_bounds_include_what_the_card_already_has) {
    {
        TuringCard above({200000, 0, 0, 0});  // 1268.75 mV, from another tool or an earlier XOC session
        dc_gpu* gpu = above.open();
        CHECK_EQ(set_limits(gpu, 0, {{reliability, 1300}}).message,
                 "reliability 1300 mV is outside Druta's 650-1269 mV bound");
        CHECK(set_limits(gpu, 0, {{reliability, 1268.75}}).ok);
        CHECK(set_limits(gpu, 0, {{reliability, 1250}}).ok);
        CHECK_EQ(set_limits(gpu, 0, {{reliability, 1268.75}}).message,
                 "reliability 1269 mV is outside Druta's 650-1250 mV bound");
    }
    {
        TuringCard below({0, 0, 0, -50000});  // first read at 600 mV
        dc_gpu* gpu = below.open();
        CHECK(set_limits(gpu, 0, {{vmin, 610}}).ok);
        CHECK_EQ(set_limits(gpu, 0, {{vmin, 595}}).message, "vmin 595 mV is outside Druta's 600-1200 mV bound");
        below.rails.control[0][3] = -60000;  // and another tool lowers it afterwards
        below.sync();
        CHECK_EQ(set_limits(gpu, 0, {{vmin, 585}}).message, "vmin 585 mV is outside Druta's 590-1200 mV bound");
        CHECK(set_limits(gpu, 0, {{vmin, 595}}).ok);
    }
}

TEST(rails_setter_rounds_exact_halves_to_even) {
    TuringCard bench;
    dc_gpu* gpu = bench.open();
    struct Half {
        Field field;
        double mv;
        i32 uv;
    };
    for (const Half& one : {Half{vmin, 650.1875, 188}, Half{reliability, 1068.6875, -62},
                            Half{overvoltage, 1125.0625, 62}, Half{alt_reliability, 1093.5625, -188}}) {
        CHECK(set_limits(gpu, 0, {{one.field, one.mv}}).ok);
        CHECK_EQ(bench.rails.control[0][one.field], one.uv);
    }
}

TEST(rails_setter_refusals_write_nothing) {
    const std::string unavailable = "rail limit runtime getters are unavailable or structurally inconsistent";
    {
        TuringCard bench;
        dc_gpu* gpu = bench.open();
        CHECK_EQ(set_limits(gpu, 1, {{vmin, 700}}).message, unavailable);
        CHECK_EQ(set_limits(gpu, -1, {}, false, true, "bogus").message, unavailable);
        CHECK_EQ(set_limits(gpu, 0, {{vmin, 700}}, false, true, "alpha, zeta").message,
                 "not a rail limit: alpha, zeta");
        bench.lock.volt_get_status = -1;
        CHECK_EQ(set_limits(gpu, 0, {{vmin, 700}}).message, kNoBoost);
        CHECK(bench.transport.packets.empty());
    }
    // A read that fails only for the setter itself, after the support check has read the rail.
    for (const i32 rail : {0, 1}) {
        BlackwellCard flaky;
        dc_gpu* gpu = flaky.open();
        limits(gpu);
        int reads = 0;
        flaky.before_read = [&](bool control) { return control && ++reads > (rail ? 3 : 2) ? -1 : 0; };
        CHECK_EQ(set_limits(gpu, rail, {{vmin, 850}}).message,
                 rail ? "rail 1 is not present on this GPU" : "cannot read the current limits");
        CHECK(flaky.transport.packets.empty());
    }
}

TEST(rails_setter_reports_a_write_that_did_not_take) {
    struct Case {
        void (*arrange)(Bench&);
        std::string message;
        std::size_t sets;
    };
    for (const Case& one : {
             Case{[](Bench& b) { b.boost_fails_at = 2; }, "the rails request was not seen - nothing was written", 0},
             Case{[](Bench& b) { b.set_rm = 0xABC; b.store = [](u32, Values& kept) { kept = kZero; }; },
                  "driver refused the write (NV_STATUS 0xABC)", 1},
             // the driver answers success and keeps its old value
             Case{[](Bench& b) { b.store = [](u32, Values& kept) { kept = kZero; }; },
                  "rail 0 read-back disagrees: wanted [0, 0, 0, 50000], got [0, 0, 0, 0]", 1},
             Case{[](Bench& b) { b.store = [](u32, Values& kept) { kept[0] = 1000; }; },
                  "rail 0 read-back disagrees: wanted [0, 0, 0, 50000], got [1000, 0, 0, 50000]", 1},
             Case{[](Bench& b) { b.after_set = [&b] { b.lock.boost_percent = 40; }; },
                  "rail write changed the voltage boost setting", 1},
             Case{[](Bench& b) { b.after_set = [&b] { b.rails.control_status = -1; }; },
                  "write issued but the rail read-back is incomplete", 1}}) {
        TuringCard bench;
        one.arrange(bench);
        const Result out = set_limits(bench.open(), 0, {{vmin, 700}});
        CHECK(!out.ok);
        CHECK_EQ(out.message, one.message);
        CHECK_EQ(bench.sets().size(), one.sets);
    }
    {
        TuringCard bench;
        bench.emit = Bench::Emit::unrelated;
        const Result out = set_limits(bench.open(), 0, {{vmin, 700}});
        CHECK(!out.ok && out.message.rfind(kNoPacket, 0) == 0 && out.writes.result.observed_count == 1);
    }
    // A write to one rail that moves the other one is not accepted either.
    {
        BlackwellCard both;
        both.after_set = [&] { both.rails.control[1] = kZero; };
        CHECK_EQ(set_limits(both.open(), 0, {{vmin, 850}}).message,
                 "rail 1 read-back disagrees: wanted [-50000, 0, 0, 0], got [0, 0, 0, 0]");
    }
}

TEST(rails_raw_setter_replays_exact_microvolts) {
    const std::string unreferenced = "selected rail has no readable current-card reference";
    {
        TuringCard bench;
        dc_gpu* gpu = bench.open();
        CHECK(set_raw(gpu, 0, {{vmin, 62}, {reliability, -1}}).ok);
        CHECK((bench.rails.control[0] == Values{-1, 0, 0, 62}));
        CHECK_EQ(set_raw(gpu, 0, {{vmin, -60000}}).message, "vmin 590 mV is outside Druta's 650-1200 mV bound");
        CHECK_EQ(set_raw(gpu, 0, {{vmin, INT32_MAX}}).message, "vmin 2148134 mV is outside Druta's 650-1200 mV bound");
        CHECK_EQ(set_raw(gpu, 1, {{vmin, 0}}).message, unreferenced);
        CHECK_EQ(set_raw(gpu, 0, {{vmin, 1}}, false).message, kDisabled);
        CHECK_EQ(bench.sets().size(), std::size_t{1});
    }
    {
        TuringCard drifting;
        drifting.before_read = [&](bool control) {
            if (control) ++drifting.rails.control[0][0];
            return 0;
        };
        CHECK_EQ(set_raw(drifting.open(), 0, {{vmin, 1}}).message, unreferenced);
    }
}

TEST(rails_reset_returns_to_the_first_read) {
    const Values found{6250, 0, 0, 12500};
    {
        TuringCard bench(found);
        dc_gpu* gpu = bench.open();
        CHECK(set_limits(gpu, 0, {{vmin, 700}, {reliability, 1100}, {overvoltage, 1150}}).ok);
        Result out = reset(gpu, 0, {vmin});
        CHECK(out.ok);
        CHECK_EQ(out.message, "core rail (NVVDD) vmin" + kRestored);
        CHECK((bench.rails.control[0] == Values{31250, 0, 25000, 12500}));
        CHECK_EQ(reset(gpu, {}, {reliability, vmin}).message, "core rail (NVVDD) reliability, vmin" + kRestored);
        CHECK((bench.rails.control[0] == Values{6250, 0, 25000, 12500}));
        CHECK_EQ(reset(gpu, 0).message, "core rail (NVVDD) limits" + kRestored);
        CHECK(bench.rails.control[0] == found);
        CHECK_EQ(reset(gpu).message, "rail limits" + kRestored);
    }
    // Two rails: one verified write each, in the order they were first read.
    {
        BlackwellCard both;
        both.rails.live[0][0] = 9;
        dc_gpu* gpu = both.open();
        limits(gpu);
        both.rails.live[0][0] = 1;
        limits(gpu);
        CHECK(profile(gpu).order_count == 2 && profile(gpu).order[0] == 1);
        CHECK(set_limits(gpu, 0, {{vmin, 850}}).ok && set_limits(gpu, 1, {{vmin, 850}}).ok);
        both.transport.packets.clear();
        const Result out = reset(gpu);
        CHECK(out.ok);
        CHECK_EQ(out.message, "MSVDD limits" + kRestored + "; core rail (NVVDD) limits" + kRestored);
        CHECK(both.rails.control[0] == kZero && both.rails.control[1] == kMsvdd);
        CHECK(both.sets().size() == 2 && both.sets()[0][kMask] == 2 && both.sets()[1][kMask] == 1);
    }
}

TEST(rails_reset_failures_are_reported) {
    const std::string absent = "requested rail is not present on this GPU";
    {
        TuringCard bench;
        dc_gpu* gpu = bench.open();
        CHECK_EQ(reset(gpu, 1).message, absent);
        CHECK_EQ(reset(gpu, 1, {}, "zeta").message, absent);
        CHECK_EQ(reset(gpu, 0, {vmin}, "alpha, zeta").message, "not a rail limit: alpha, zeta");
        bench.emit = Bench::Emit::unrelated;
        CHECK_EQ(reset(gpu, 0).message, "reset refused (NV_STATUS 0x0)");
        bench.emit = Bench::Emit::rail;
        bench.set_rm = 0xABC;
        CHECK_EQ(reset(gpu, 0).message, "reset refused (NV_STATUS 0xABC)");
        bench.lock.volt_get_status = -1;
        CHECK_EQ(reset(gpu, 0).message, kNoBoost);
    }
    {
        Bench unknown(volta, {{0, kTuring}}, {{0, kZero}});
        CHECK_EQ(reset(unknown.open()).message, "no readable initial rail state is available for restoration");
    }
    // One rail failing fails the whole reset, and the other rail is still restored.
    {
        BlackwellCard both;
        dc_gpu* gpu = both.open();
        CHECK(set_limits(gpu, 0, {{vmin, 850}}).ok);
        both.boost_reads = 0;
        both.boost_fails_at = 4;  // each rail's reset reads the boost three times
        const Result out = reset(gpu);
        CHECK(!out.ok);
        CHECK_EQ(out.message, "core rail (NVVDD) limits" + kRestored + "; " + kNoBoost);
        CHECK(both.rails.control[0] == kZero);
    }
}
