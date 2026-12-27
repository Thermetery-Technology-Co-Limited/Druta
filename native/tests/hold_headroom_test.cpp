// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// The hold headroom: raising the voltage limits above a held V/F point, checking the raise, and undoing it.
#include "fake_driver.h"
#include "test.h"

#include <algorithm>
#include <cmath>
#include <limits>

using namespace fake;

namespace {

using Values = std::array<i32, 4>;  // reliability, alt_reliability, overvoltage, vmin in microvolts
using Terms = std::array<double, 3>;
using Words = std::vector<u32>;
enum Field : u32 { reliability, alt_reliability, overvoltage, vmin };
enum Arch : u32 { pascal = 4, turing = 6, ampere = 7, ada = 8, blackwell = 10 };

constexpr Values kZero{0, 0, 0, 0}, kMsvdd{-50000, 0, 0, 0};
constexpr double kNan = std::numeric_limits<double>::quiet_NaN(), kInf = std::numeric_limits<double>::infinity();

// The RM packet the fake driver's getter issues: 1104 bytes, records of eight words from word 20.
constexpr u32 kGet = 0x2080B213, kSet = 0x2080F214;
constexpr u32 kCommand = 14, kParams = 15, kStatus = 16, kMask = 18, kRecord0 = 20, kStride = 8;

const std::string kUntracked = ", so a crash could leave the raise untracked; no headroom applied";
const std::string kLimitsUnread = "the voltage limits could not be read right now; no headroom applied this time";
const std::string kNoPacket = "The driver did not emit a recognized rail-control packet.";
const std::string kPutBack = "core rail (NVVDD): reliability, alt-reliability restored after the hold";
const std::string kNotRestored = "headroom restore refused (NV_STATUS 0x1F)";

// One card: its limits at stock, and the boost contribution its reported reliability limit includes.
struct Model {
    u32 arch;
    Values bases;
    u32 boost_uv;
    double ceiling;  // the lowest stock limit, boost included
};
constexpr Model kTuring{turing, {1068750, 1093750, 1125000, 650000}, 25000, 1093.75};
constexpr Model kPascal{pascal, {1068750, 1093750, 1200000, 650000}, 6250, 1075};
constexpr Model kBlackwell{blackwell, {1040000, 1060000, 1200000, 800000}, 20000, 1060};

// The limits follow the stored requests, and the control getter, while the core watches D3DKMTEscape, issues
// the RM packet a real one does.
struct Bench {
    Model model;
    Card card;
    Transport transport{card};
    Lock lock{card};
    Rails rails{card};
    std::optional<Curve> curve;

    u32 live_uv = 0;                 // 0: the card gives no live reading
    std::optional<u32> live_after;   // the live reading once a SET has landed
    std::optional<u32> effective, effective_after;  // unset: the lowest limit
    std::vector<u32> set_rms;        // the RM status of each SET in turn; a refused one stores nothing
    std::function<void(Values& kept)> store;  // what the driver keeps of a SET
    std::function<void(int nth)> after_set;
    std::function<int(bool control)> before_read;  // nonzero: the getter's status
    bool emits_rail_packet = true;
    int boost_reads = 0, boost_fails_at = 0, sets = 0;

    explicit Bench(const Model& which = kTuring, Values first = kZero) : model(which) {
        card.set_nvml_architecture(model.arch);
        rails.control = {{0, first}};
        if (model.arch == blackwell) rails.control[1] = kMsvdd;
        if (model.arch == pascal) {
            rails.control_version = Rails::kV1;
            rails.control_type[0] = 1;
        }
        rails.live.clear();
        rails.boost_uv = model.boost_uv;
        sync();
        wrap(id::VoltRailsCtlGet, true);
        wrap(id::VoltRailsAbs, false);
        const auto boost = reinterpret_cast<int(DC_CALL*)(void*, void*)>(card.nvapi.at(id::VoltCtrlGet));
        card.nvapi[id::VoltCtrlGet] = bind<int(void*, void*)>([this, boost](void* gpu, void* data) {
            return ++boost_reads == boost_fails_at ? -1 : boost(gpu, data);
        });
        transport.escape = [this](u32* words, std::size_t count, const auto&) { return answer(words, count); };
    }
    // Distinct curve voltages in millivolts; the last one fills the table.
    void set_curve(const std::vector<double>& volts) {
        std::vector<VfRow> rows;
        for (u32 k = 0; k < 128; ++k)
            rows.push_back({static_cast<u32>(std::lround(volts[std::min<std::size_t>(k, volts.size() - 1)] * 1000)),
                            300000 + 15000 * k});
        curve.emplace(card, rows);
    }
    void sync() {
        for (const auto& [rail, now] : rails.control) {
            std::array<u32, 7> live{rail ? 3u : 1u, rail ? 0 : live_uv};
            for (u32 k = 0; k < 3; ++k) live[2 + k] = static_cast<u32>(model.bases[k] + now[k]);
            live[2] += rails.boost_uv;
            live[5] = effective.value_or(std::min({live[2], live[3], live[4]}));
            live[6] = static_cast<u32>(model.bases[3] + now[3]);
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
            if (control && watched()) {
                issue(static_cast<u32*>(data)[1]);
                return 0;
            }
            const int status = before_read ? before_read(control) : 0;
            return status ? status : original(gpu, data);
        });
    }
    void issue(u32 mask) {
        Words words(1104 / 4);
        words[kCommand] = emits_rail_packet ? kGet : 0x20800123;
        words[kParams] = 1036;
        words[kMask] = mask;
        druta::win::D3DKMT_ESCAPE request{};
        request.hAdapter = 111;
        request.pPrivateDriverData = words.data();
        request.PrivateDriverDataSize = static_cast<u32>(words.size() * 4);
        dc_hook_test_entry(&request);
    }
    long answer(u32* words, std::size_t count) {
        if (count != 1104 / 4 || (words[kCommand] != kGet && words[kCommand] != kSet)) return 0;
        const bool set = words[kCommand] == kSet;
        if (set && !set_rms.empty()) {
            words[kStatus] = set_rms.front();
            set_rms.erase(set_rms.begin());
        }
        for (auto& [rail, now] : rails.control) {
            if (!(words[kMask] >> rail & 1)) continue;
            u32* record = words + kRecord0 + rail * kStride + 1;
            Values asked;
            for (u32 k = 0; k < 4; ++k) asked[k] = static_cast<i32>(record[k]);
            if (set && store) store(asked);
            if (set && !words[kStatus]) now = asked;
            for (u32 k = 0; !set && k < 4; ++k) record[k] = static_cast<u32>(now[k]);
        }
        if (!set) return 0;
        ++sets;
        if (live_after) live_uv = *live_after;
        if (effective_after) effective = effective_after;
        sync();
        if (after_set) after_set(sets);
        return 0;
    }
    // Another program, or the user, changes one request.
    void change(Field field, i32 uv) {
        rails.control[0][field] = uv;
        sync();
    }
    void set_live(u32 uv) {
        live_uv = uv;
        sync();
    }
    Terms terms(u32 rail = 0) const {
        const auto& live = rails.live.at(rail);
        return {live[2] / 1000.0, live[3] / 1000.0, live[4] / 1000.0};
    }
    dc_gpu* open() { return card.open(slot(1).c_str()); }
};
// Requests that put the three ceiling limits of a Turing card at `mv`, the boost included.
Values all_at(double mv, u32 boost_uv) {
    const i32 uv = static_cast<i32>(std::lround(mv * 1000));
    return {uv - kTuring.bases[0] - static_cast<i32>(boost_uv), uv - kTuring.bases[1], uv - kTuring.bases[2], 0};
}

// ---- the ABI ------------------------------------------------------------------------------------

struct Result {
    i32 ok;  // DC_RAILS_HOLD_OK, _NONE (not applied) or _FAILED
    std::string message;
    bool no_set;  // the writer proved that nothing was written
    i32 key_error, aborted;
};
struct Hook {
    std::function<i32(const dc_rails_hold_record& planned, std::string& error)> answer;
    static std::int32_t DC_CALL call(void* self, const dc_rails_hold_record* planned, char* error, std::size_t room) {
        std::string why;
        const i32 out = static_cast<Hook*>(self)->answer(*planned, why);
        error[why.copy(error, room - 1)] = '\0';
        return out;
    }
};
Result result_of(const dc_rails_hold_outcome& out) {
    return {out.ok, out.message, (out.reserved & DC_RAILS_HOLD_WRITER_ISSUED_NO_SET) != 0, out.key_error, out.aborted};
}
Result apply(dc_gpu* gpu, double hold, double margin = 25, i32 rail = 0, bool xoc = false, Hook* hook = nullptr,
             u32 invalid = 0) {
    auto out = sized<dc_rails_hold_outcome>();
    auto writes = sized<dc_rails_setter_writes>();
    CHECK(dc_rails_hold_apply(gpu, hold, margin, invalid, rail, xoc, hook ? Hook::call : nullptr, hook, &out,
                              &writes) == DC_OK);
    return result_of(out);
}
Result restore(dc_gpu* gpu, bool force = false) {
    auto out = sized<dc_rails_hold_outcome>();
    auto writes = sized<dc_rails_setter_writes>();
    CHECK(dc_rails_hold_restore(gpu, force, &out, &writes) == DC_OK);
    return result_of(out);
}
dc_rails_hold_record record(dc_gpu* gpu) {
    auto out = sized<dc_rails_hold_record>();
    CHECK(dc_rails_hold_record_get(gpu, &out) == DC_OK);
    return out;
}
dc_rails_hold_state state(dc_gpu* gpu) {
    auto out = sized<dc_rails_hold_state>();
    CHECK(dc_rails_hold_state_get(gpu, &out) == DC_OK);
    return out;
}
dc_rails_limit_set limits(dc_gpu* gpu) {
    auto out = sized<dc_rails_limit_set>();
    CHECK(dc_rails_limits(gpu, &out) == DC_OK);
    return out;
}
struct Verdict {
    bool ok;
    std::string message;
};
Verdict live_ok(dc_gpu* gpu, std::optional<double> live = std::nullopt, const dc_rails_hold_record* against = nullptr) {
    dc_outcome out{};
    CHECK(dc_rails_hold_live_ok(gpu, against != nullptr, against, live.has_value(), live.value_or(0), &out) == DC_OK);
    return {out.ok != 0, out.message};
}
i32 overwritten(dc_gpu* gpu, const dc_rails_limit_set* given = nullptr) {
    std::int32_t out = -1;
    CHECK(dc_rails_hold_overwritten(gpu, given != nullptr, given, &out) == DC_OK);
    return out;
}
std::optional<double> grain(dc_gpu* gpu) {
    std::int32_t has = 0;
    double mv = 0;
    CHECK(dc_rails_hold_grain_mv(gpu, &has, &mv) == DC_OK);
    return has ? std::optional(mv) : std::nullopt;
}
// "" when the rail is available, else "transient: " or "unanswered: " and the detail.
std::string unavailable(dc_gpu* gpu, i32 rail = 0) {
    std::int32_t is = -1, kind = -1;
    char detail[512] = {};
    std::size_t needed = 0;
    CHECK(dc_rails_hold_rail_unavailable(gpu, rail, &is, &kind, detail, sizeof detail, &needed) == DC_OK);
    if (!is) return "";
    return std::string(kind == DC_RAILS_HOLD_TRANSIENT ? "transient: " : "unanswered: ") + detail;
}
bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

}  // namespace

// ---- planning ---------------------------------------------------------------------------------------

TEST(hold_apply_raises_the_ceiling_and_restore_puts_it_back) {
    for (const Model& model : {kTuring, kPascal, kBlackwell}) {
        Bench bench(model);
        dc_gpu* gpu = bench.open();
        const Terms stock = bench.terms();
        const Result out = apply(gpu, model.ceiling);
        CHECK_EQ(out.ok, DC_RAILS_HOLD_OK);
        const Terms raised = bench.terms();
        CHECK_EQ(*std::min_element(raised.begin(), raised.end()), model.ceiling + 25);
        for (u32 k = 0; k < 3; ++k) CHECK_EQ(raised[k], std::max(stock[k], model.ceiling + 25));
        CHECK_EQ(bench.rails.control[0][vmin], 0);
        const auto kept = record(gpu);
        CHECK(kept.present && kept.rail == 0 && kept.hold_mv == model.ceiling && kept.margin_mv == 25 &&
              kept.ceiling_mv == model.ceiling && kept.boost_mv == model.boost_uv / 1000.0 &&
              kept.has_raised_ceiling && kept.raised_ceiling_mv == model.ceiling + 25);
        CHECK(!overwritten(gpu));
        CHECK_EQ(restore(gpu).ok, DC_RAILS_HOLD_OK);
        CHECK(bench.rails.control[0] == kZero && !record(gpu).present);
        if (model.arch == blackwell) CHECK(bench.rails.control[1] == kMsvdd);
        CHECK_EQ(restore(gpu).message, "no headroom to restore");
    }
}

TEST(hold_msvdd_headroom_is_its_own) {
    Bench bench(kBlackwell);
    dc_gpu* gpu = bench.open();
    CHECK(contains(apply(gpu, 1000, 25, 1).message,
                   "MSVDD: reliability 1005.00 mV while holding 1000.00 mV (+25 mV headroom)"));
    CHECK((bench.rails.control[1] == Values{-35000, 0, 0, 0}) && bench.rails.control[0] == kZero);
    CHECK_EQ(restore(gpu).message, "MSVDD: reliability restored after the hold");
    CHECK(bench.rails.control[1] == kMsvdd);
}

TEST(hold_above_the_ceiling_is_withheld) {
    for (const Model& model : {kTuring, kPascal, kBlackwell}) {
        Bench bench(model);
        dc_gpu* gpu = bench.open();
        const Result out = apply(gpu, model.ceiling + 6.25);
        CHECK(out.ok == DC_RAILS_HOLD_NONE && contains(out.message, "is above the voltage ceiling"));
        CHECK_EQ(apply(gpu, model.ceiling + 0.0011).ok, DC_RAILS_HOLD_NONE);
        CHECK_EQ(bench.sets, 0);
        CHECK_EQ(apply(gpu, model.ceiling + 0.0009).ok, DC_RAILS_HOLD_OK);
    }
    Bench bench;  // the card reports a lower limit than the estimate
    bench.effective = 1087500;
    bench.sync();
    const Result out = apply(bench.open(), 1093.75);
    CHECK(out.ok == DC_RAILS_HOLD_NONE && contains(out.message, "(1087.50 mV)") && bench.sets == 0);
}

TEST(hold_a_ceiling_that_already_clears_the_hold_is_left_alone) {
    Bench bench(kTuring, all_at(1175, kTuring.boost_uv));
    dc_gpu* gpu = bench.open();
    const Result out = apply(gpu, 1100);
    CHECK_EQ(out.ok, DC_RAILS_HOLD_OK);
    CHECK_EQ(out.message,
             "core rail (NVVDD): the voltage ceiling (1175.00 mV) already clears the 1100.00 mV hold by 25 mV");
    CHECK(bench.sets == 0 && !record(gpu).present);
}

TEST(hold_margin_and_mode_bounds) {
    for (const bool xoc : {false, true})
        for (const double margin : {6.25, 100.0}) {  // the margin may exceed the mode's limit, the hold may not
            const double maximum = xoc ? 1500 : 1200;
            Model model = kTuring;
            model.boost_uv = 0;
            Bench bench(model, all_at(maximum, 0));
            dc_gpu* gpu = bench.open();
            CHECK_EQ(apply(gpu, maximum, margin, 0, xoc).ok, DC_RAILS_HOLD_OK);
            CHECK((bench.terms() == Terms{maximum + margin, maximum + margin, maximum + margin}));
            CHECK_EQ(restore(gpu).ok, DC_RAILS_HOLD_OK);
            const int before = bench.sets;
            bench.rails.control[0] = all_at(maximum + 6.25, 0);
            bench.sync();
            const Result past = apply(gpu, maximum + 6.25, margin, 0, xoc);
            CHECK_EQ(past.ok, DC_RAILS_HOLD_NONE);
            CHECK_EQ(past.message, std::string(xoc ? "hold 1506.25 mV exceeds Druta's 1500"
                                                   : "hold 1206.25 mV exceeds Druta's 1200") +
                                       " mV limit bound; no headroom applied");
            CHECK_EQ(bench.sets, before);
        }
    struct Refusal {
        double hold, margin;
        u32 invalid;
        const char* message;
    };
    Bench bench;
    dc_gpu* gpu = bench.open();
    for (const Refusal& one : {
             Refusal{1093.75, 100.01, 0, "headroom margin exceeds Druta's 100 mV maximum; no headroom applied"},
             Refusal{1093.75, 0, 0, "headroom margin must be positive; no headroom applied"},
             Refusal{1093.75, -1, 0, "headroom margin must be positive; no headroom applied"},
             Refusal{1093.75, kInf, 0, "hold, margin and bound must be finite; no headroom applied"},
             Refusal{1093.75, kNan, 0, "hold, margin and bound must be finite; no headroom applied"},
             Refusal{kNan, 25, 0, "the current voltage ceiling cannot be estimated; no headroom applied"},
             Refusal{0, 25, DC_RAILS_HOLD_BAD_HOLD, "hold voltage must be a number; no headroom applied"},
             Refusal{1093.75, 0, DC_RAILS_HOLD_BAD_MARGIN,
                     "hold, margin and bound must be numbers; no headroom applied"}}) {
        const Result out = apply(gpu, one.hold, one.margin, 0, false, nullptr, one.invalid);
        CHECK_EQ(out.ok, DC_RAILS_HOLD_NONE);
        CHECK_EQ(out.message, one.message);
    }
    CHECK_EQ(bench.sets, 0);
}

// ---- planning again -------------------------------------------------------------------------------------

TEST(hold_a_new_hold_replaces_the_previous_raise) {
    Bench bench;
    dc_gpu* gpu = bench.open();
    const Terms stock = bench.terms();
    apply(gpu, 1093.75);
    CHECK((bench.terms() == Terms{1118.75, 1118.75, 1125}));
    CHECK_EQ(apply(gpu, 1087.5).ok, DC_RAILS_HOLD_OK);
    CHECK((bench.terms() == Terms{1112.5, 1112.5, 1125}));
    CHECK_EQ(bench.sets, 3);  // the old raise comes off before the new one is planned
    CHECK_EQ(record(gpu).ceiling_mv, 1093.75);
    CHECK_EQ(apply(gpu, 1125).ok, DC_RAILS_HOLD_NONE);  // withheld, but the old raise is still undone
    CHECK(bench.terms() == stock && !record(gpu).present);
}

TEST(hold_a_new_hold_needs_the_previous_raise_off) {
    Bench bench;
    dc_gpu* gpu = bench.open();
    apply(gpu, 1093.75);
    bench.set_rms = {0x1F};
    CHECK_EQ(apply(gpu, 1087.5).ok, DC_RAILS_HOLD_OK);  // one refusal is retried
    CHECK_EQ(bench.sets, 4);
    bench.set_rms = {0x1F, 0x1F};
    const Result out = apply(gpu, 1093.75);
    CHECK_EQ(out.ok, DC_RAILS_HOLD_FAILED);
    CHECK_EQ(out.message, "previous headroom could not be restored first: " + kNotRestored);
    CHECK(bench.sets == 6 && record(gpu).present && record(gpu).hold_mv == 1087.5);
}

// ---- the crash marker ------------------------------------------------------------------------------------

TEST(hold_the_raise_is_recorded_before_it_is_written) {
    Bench bench;
    dc_gpu* gpu = bench.open();
    int sets_at_hook = -1;
    dc_rails_hold_record planned{};
    Hook hook{[&](const dc_rails_hold_record& plan, std::string&) {
        planned = plan;
        sets_at_hook = bench.sets;
        return DC_RAILS_HOLD_HOOK_PROCEED;
    }};
    CHECK_EQ(apply(gpu, 1093.75, 25, 0, false, &hook).ok, DC_RAILS_HOLD_OK);
    CHECK_EQ(sets_at_hook, 0);
    CHECK(planned.present && planned.rail == 0 && planned.hold_mv == 1093.75 && !planned.has_raised_ceiling);
    CHECK(planned.has_written[reliability] && planned.written_uv[reliability] == 25000 &&
          planned.has_prior[reliability] && planned.prior_uv[reliability] == 0);
    CHECK(planned.has_written[alt_reliability] && planned.written_uv[alt_reliability] == 25000);
    CHECK(!planned.has_written[overvoltage] && !planned.has_written[vmin] && planned.has_input[overvoltage]);
}

TEST(hold_an_untracked_raise_is_not_made) {
    struct Answer {
        i32 value;
        std::string error;
        const char* why;
    };
    const char* const kMarker = "the crash marker could not be written";
    Bench bench;
    dc_gpu* gpu = bench.open();
    for (const Answer& one : {Answer{DC_RAILS_HOLD_HOOK_FALSE, "", kMarker}, Answer{0, "", kMarker},
                              Answer{7, "", kMarker}, Answer{-1, "", kMarker},
                              Answer{DC_RAILS_HOLD_HOOK_RAISED, "disk full", "disk full"}}) {
        Hook hook{[&](const dc_rails_hold_record&, std::string& error) { return error = one.error, one.value; }};
        const Result out = apply(gpu, 1093.75, 25, 0, false, &hook);
        CHECK_EQ(out.ok, DC_RAILS_HOLD_NONE);
        CHECK_EQ(out.message, one.why + kUntracked);
        CHECK(state(gpu).unread && !record(gpu).present);  // the caller may try again
    }
    Hook abort{[](const dc_rails_hold_record&, std::string&) { return DC_RAILS_HOLD_HOOK_ABORT; }};
    const Result aborted = apply(gpu, 1093.75, 25, 0, false, &abort);
    CHECK(aborted.aborted && aborted.ok == DC_RAILS_HOLD_NONE && !record(gpu).present);
    CHECK_EQ(bench.sets, 0);
}

TEST(hold_a_plan_no_record_can_carry_is_refused) {
    Model model = kTuring;  // a first request at the top of its range leaves no room for the raise
    model.bases[reliability] -= INT32_MAX;
    Bench bench(model, {INT32_MAX, 0, 0, 0});
    dc_gpu* gpu = bench.open();
    int asked = 0;
    Hook hook{[&](const dc_rails_hold_record&, std::string&) { return ++asked, DC_RAILS_HOLD_HOOK_PROCEED; }};
    const Result out = apply(gpu, 1093.75, 25, 0, false, &hook);
    CHECK_EQ(out.ok, DC_RAILS_HOLD_FAILED);
    CHECK_EQ(out.message,
             "Could not preserve the current native rail record: rail 0 record values must be signed int32 integers");
    CHECK(asked == 0 && bench.sets == 0 && !record(gpu).present);
}

// ---- the live check --------------------------------------------------------------------------------------

TEST(hold_a_rail_above_the_raised_ceiling_undoes_the_raise) {
    for (const bool undo_fails : {false, true}) {
        Bench bench;
        bench.set_live(1093750);
        bench.live_after = 1125000;
        if (undo_fails) bench.set_rms = {0, 0x1F};
        dc_gpu* gpu = bench.open();
        const Result out = apply(gpu, 1093.75);
        const std::string rose = "the rail reads 1125.00 mV live, 6.25 mV above the 1118.75 mV ceiling the headroom "
                                 "raise set (this card's allowance is 3.12 mV)";
        CHECK_EQ(out.ok, undo_fails ? DC_RAILS_HOLD_FAILED : DC_RAILS_HOLD_NONE);
        CHECK_EQ(out.message, rose + (undo_fails ? "; RESTORE FAILED: " + kNotRestored : "; raise undone"));
        CHECK(state(gpu).live_trip && !state(gpu).unread);
        CHECK_EQ(record(gpu).present != 0, undo_fails);
        CHECK_EQ(restore(gpu).ok, DC_RAILS_HOLD_OK);
        CHECK(bench.rails.control[0] == kZero);
    }
}

TEST(hold_a_cards_own_reading_offset_is_measured_once) {
    Bench bench;
    bench.set_live(1106250);  // 12.5 mV above its ceiling before any raise
    bench.live_after = 1131250;
    dc_gpu* gpu = bench.open();
    const Result out = apply(gpu, 1093.75);
    CHECK_EQ(out.ok, DC_RAILS_HOLD_OK);
    CHECK(contains(out.message, "; the live rail read 12.50 mV above the ceiling before the raise; the live check "
                                "allows the same offset"));
    CHECK(record(gpu).live_offset_mv == 12.5 && state(gpu).offset_mv == 12.5);
    CHECK(live_ok(gpu, 1131.25).ok && !live_ok(gpu, 1137.5).ok);
    // The live reading lags a write, so the reading while a raise is replaced says nothing about the offset.
    bench.live_after.reset();
    bench.set_live(1093750);
    CHECK_EQ(apply(gpu, 1093.75).ok, DC_RAILS_HOLD_OK);
    CHECK_EQ(record(gpu).live_offset_mv, 12.5);
    // A fresh raise measures again, and may only tighten the check.
    restore(gpu);
    apply(gpu, 1093.75);
    CHECK_EQ(record(gpu).live_offset_mv, 0.0);
    restore(gpu);
    bench.set_live(1106250);
    apply(gpu, 1093.75);
    CHECK_EQ(state(gpu).offset_mv, 0.0);
}

TEST(hold_an_offset_beyond_the_margin_cannot_be_checked) {
    Bench bench;
    bench.set_live(1125000);
    dc_gpu* gpu = bench.open();
    const Result out = apply(gpu, 1093.75);
    CHECK_EQ(out.ok, DC_RAILS_HOLD_NONE);
    CHECK_EQ(out.message, "the rail read 31.25 mV above its ceiling before any raise - more than the 25 mV margin, "
                          "so a raise could not be checked on this card. Headroom was NOT applied.");
    CHECK_EQ(bench.sets, 0);
    CHECK_EQ(apply(gpu, 1093.75, 31.25).ok, DC_RAILS_HOLD_OK);
}

TEST(hold_the_live_check_allows_half_a_curve_step) {
    struct Steps {
        std::vector<double> volts;
        double step;
    };
    for (const Steps& one : {Steps{{800, 806.25, 812.5, 812.501, 818.75, 825}, 6.25}, Steps{{800, 805, 810, 815}, 5},
                             Steps{{800, 825, 850, 875}, 12.5}, Steps{{800, 801, 802}, 3.125},  // kept within bounds
                             Steps{{800, 806.25, 812.5, 818, 823.5}, 5.5}}) {  // a tie: the smaller step
        Bench bench;
        bench.set_curve(one.volts);
        bench.set_live(1093750);
        dc_gpu* gpu = bench.open();
        CHECK_EQ(grain(gpu).value_or(0), one.step);
        bench.card.nvapi.erase(id::VfpCurve);
        CHECK_EQ(grain(gpu).value_or(0), one.step);  // remembered
        CHECK(!contains(apply(gpu, 1093.75).message, "grain"));
        CHECK(live_ok(gpu, 1118.75 + one.step / 2).ok && !live_ok(gpu, 1118.76 + one.step / 2).ok);
    }
    Bench bench;
    dc_gpu* gpu = bench.open();
    CHECK(!grain(gpu));
    const Result out = apply(gpu, 1093.75);
    CHECK_EQ(out.message, "core rail (NVVDD): alt-reliability 1118.75, reliability 1093.75 mV while holding 1093.75 mV "
                          "(+25 mV headroom); this card gives no live rail reading, so the live check cannot run; the "
                          "V/F curve could not be read, so the live check uses a 6.25 mV grain");
    CHECK(out.ok == DC_RAILS_HOLD_OK && !record(gpu).has_grain);
    CHECK(live_ok(gpu, 1121.875).ok && !live_ok(gpu, 1121.88).ok);
    CHECK_EQ(live_ok(gpu, 0).message, "no live rail reading");
}

TEST(hold_the_raised_ceiling_comes_from_the_read_back) {
    struct Case {
        double margin;
        std::optional<u32> effective_after;
        bool state_unread;
        double raised;
    };
    for (const Case& one : {Case{7, 1106250, false, 1106.25},      // the card enforces a little more than estimated
                            Case{25, 1200000, false, 1125},        // far above the estimate: one step at most
                            Case{25, 1112500, false, 1118.75},     // below it: the estimate stands
                            Case{25, 1200000, true, 1118.75}}) {  // no reading: the hold plus the margin
        Bench bench;
        bench.effective_after = one.effective_after;
        bench.after_set = [&](int) { bench.rails.live_status = one.state_unread ? -1 : 0; };
        dc_gpu* gpu = bench.open();
        CHECK_EQ(apply(gpu, 1093.75, one.margin).ok, DC_RAILS_HOLD_OK);
        CHECK_EQ(record(gpu).raised_ceiling_mv, one.raised);
    }
    Bench bench;
    auto given = sized<dc_rails_hold_record>();
    given.present = 1;
    given.keys = DC_RAILS_HOLD_KEY_HOLD | DC_RAILS_HOLD_KEY_MARGIN;
    given.hold_mv = 1093.75;
    given.margin_mv = 25;
    given.has_raised_ceiling = 1;
    given.raised_ceiling_mv = kNan;
    dc_gpu* gpu = bench.open();
    CHECK(live_ok(gpu, 1118.75, &given).ok && !live_ok(gpu, 1300, &given).ok);
    given.keys = DC_RAILS_HOLD_KEY_HOLD;
    given.has_raised_ceiling = 0;
    CHECK_EQ(live_ok(gpu, 1300, &given).message, "no bound to check against");
    CHECK_EQ(live_ok(gpu, 1300).message, "no active raise");
}

// ---- reads and writes that fail ----------------------------------------------------------------------------

TEST(hold_failed_reads_are_transient_and_write_nothing) {
    struct Case {
        int live_reads;  // absolute-state reads that still succeed after the reference is known
        const char* message;
    };
    for (const Case& one : {Case{0, kLimitsUnread.c_str()},
                            Case{2, "the rail's absolute state could not be read right now; no headroom applied this "
                                    "time"}}) {
        Bench bench;
        dc_gpu* gpu = bench.open();
        limits(gpu);
        int reads = 0;
        bench.before_read = [&](bool control) { return !control && ++reads > one.live_reads ? -1 : 0; };
        const Result out = apply(gpu, 1093.75);
        CHECK_EQ(out.ok, DC_RAILS_HOLD_NONE);
        CHECK_EQ(out.message, one.message);
        CHECK(state(gpu).unread && bench.sets == 0);
        bench.before_read = nullptr;
        CHECK_EQ(apply(gpu, 1093.75).ok, DC_RAILS_HOLD_OK);
        CHECK(!state(gpu).unread);
    }
    Bench bench;
    dc_gpu* gpu = bench.open();
    CHECK_EQ(apply(gpu, 1093.75, 25, 1).message, kLimitsUnread);
    bench.lock.volt_get_status = -1;
    const Result out = apply(gpu, 1093.75);
    CHECK_EQ(out.message, "cannot preserve the current voltage boost right now; no headroom applied");
    CHECK(out.ok == DC_RAILS_HOLD_NONE && state(gpu).unread && bench.sets == 0);
}

TEST(hold_a_refused_write_is_rolled_back) {
    Bench bench;
    bench.set_rms = {0x1F};
    dc_gpu* gpu = bench.open();
    Result out = apply(gpu, 1093.75);
    CHECK_EQ(out.ok, DC_RAILS_HOLD_FAILED);
    CHECK_EQ(out.message, "driver refused the headroom write (NV_STATUS 0x1F); limits restored");
    CHECK(!out.no_set && !record(gpu).present && bench.rails.control[0] == kZero);
    bench.set_rms = {0x1F, 0x1F};
    out = apply(gpu, 1093.75);
    CHECK_EQ(out.message, "driver refused the headroom write (NV_STATUS 0x1F); RESTORE FAILED: " + kNotRestored);
    CHECK(out.ok == DC_RAILS_HOLD_FAILED && record(gpu).present);  // kept, so the exit path can try again
    CHECK_EQ(restore(gpu, true).ok, DC_RAILS_HOLD_OK);
    CHECK(!record(gpu).present);
}

TEST(hold_a_write_that_did_not_take_is_forced_back) {
    struct Case {
        void (*first)(Values& kept);
        const char* got;
    };
    for (const Case& one : {Case{[](Values& kept) { kept[1] += 6250; }, "[25000, 31250, 0, 0]"},
                            Case{[](Values& kept) { kept = kZero; }, "[0, 0, 0, 0]"}}) {  // success, not applied
        Bench bench;
        bench.store = [&](Values& kept) {
            if (!bench.sets) one.first(kept);
        };
        dc_gpu* gpu = bench.open();
        const Result out = apply(gpu, 1093.75);
        CHECK_EQ(out.ok, DC_RAILS_HOLD_FAILED);
        CHECK_EQ(out.message, std::string("headroom write not verified (rail 0 read-back disagrees: wanted "
                                          "[25000, 25000, 0, 0], got ") + one.got + "); limits restored");
        CHECK(bench.sets == 2 && bench.rails.control[0] == kZero && !record(gpu).present);
    }
    // Pascal confirms a floor change before sending it again. Here another tool moves the floor as the raise is
    // written, and the first SET lands elsewhere.
    Bench bench(kPascal);
    dc_gpu* gpu = bench.open();
    limits(gpu);
    bool moved = true;
    bench.before_read = [&](bool) {
        if (!moved) bench.change(vmin, -6250);
        moved = true;
        return 0;
    };
    bench.store = [&](Values& kept) { kept[1] += bench.sets ? 0 : 6250; };
    Hook hook{[&](const dc_rails_hold_record&, std::string&) { return moved = false, DC_RAILS_HOLD_HOOK_PROCEED; }};
    const Result out = apply(gpu, kPascal.ceiling, 25, 0, false, &hook);
    CHECK_EQ(out.ok, DC_RAILS_HOLD_FAILED);
    CHECK_EQ(out.message, "the headroom write was issued but not confirmed; limits restored");
    CHECK(!out.no_set && !record(gpu).present);
}

TEST(hold_a_write_the_driver_never_saw_leaves_no_record) {
    Bench bench;
    bench.emits_rail_packet = false;
    dc_gpu* gpu = bench.open();
    Result out = apply(gpu, 1093.75);
    CHECK(out.ok == DC_RAILS_HOLD_FAILED && contains(out.message, kNoPacket) && out.no_set);
    CHECK(bench.sets == 0 && !record(gpu).present);
    bench.emits_rail_packet = true;
    bench.boost_reads = 0;
    bench.boost_fails_at = 2;  // the writer's own read: it stops before the packet
    out = apply(gpu, 1093.75);
    CHECK_EQ(out.message, "the rails request was not seen - nothing was written");
    CHECK(out.ok == DC_RAILS_HOLD_FAILED && !record(gpu).present);
}

// ---- what is left on the card ------------------------------------------------------------------------------

TEST(hold_overwritten_notices_a_lowered_plan) {
    Bench bench;
    dc_gpu* gpu = bench.open();
    CHECK_EQ(overwritten(gpu), 0);  // no raise
    apply(gpu, 1093.75);
    CHECK_EQ(overwritten(gpu), 0);
    bench.change(overvoltage, 25000);  // a limit the raise left alone may rise
    CHECK_EQ(overwritten(gpu), 0);
    bench.change(overvoltage, -25000);
    CHECK_EQ(overwritten(gpu), 1);
    bench.change(overvoltage, 0);
    bench.change(reliability, 0);
    CHECK_EQ(overwritten(gpu), 1);
    auto given = sized<dc_rails_limit_set>();
    CHECK_EQ(overwritten(gpu, &given), 0);  // nothing readable proves nothing
    given.present = 1;
    CHECK_EQ(overwritten(gpu, &given), 1);
    given.rails[0].fields[reliability] = kNan;
    CHECK_EQ(overwritten(gpu, &given), 0);
    given.rails[0].fields[reliability] = kInf;
    CHECK_EQ(overwritten(gpu, &given), 2);
}

TEST(hold_restore_leaves_what_others_changed) {
    Bench bench;
    dc_gpu* gpu = bench.open();
    apply(gpu, 1093.75);
    bench.change(alt_reliability, 56250);
    CHECK_EQ(restore(gpu).message, "core rail (NVVDD): reliability restored after the hold");
    CHECK((bench.rails.control[0] == Values{0, 56250, 0, 0}));
    bench.change(alt_reliability, 0);
    apply(gpu, 1093.75);
    bench.change(alt_reliability, 31250);
    CHECK_EQ(restore(gpu, true).message, kPutBack);  // forced: the rollback of a write that went wrong
    CHECK(bench.rails.control[0] == kZero);
    apply(gpu, 1093.75);
    bench.rails.control[0] = kZero;
    bench.sync();
    const int before = bench.sets;
    const Result out = restore(gpu);
    CHECK_EQ(out.message, "headroom limits were changed since; nothing of ours to restore");
    CHECK(out.ok == DC_RAILS_HOLD_OK && !record(gpu).present && bench.sets == before);
}

TEST(hold_a_failed_restore_keeps_the_record) {
    struct Case {
        void (*arrange)(Bench&);
        std::string message;
    };
    const std::string packet_status = kNoPacket + " Nothing was written. Getter status: 0. Copy rail diagnostics for "
                                                  "this driver.";
    for (const Case& one : {
             Case{[](Bench& b) { b.rails.control_status = -1; }, "cannot read the current limits to restore headroom"},
             Case{[](Bench& b) { b.lock.volt_get_status = -1; },
                  "cannot preserve the current voltage boost; headroom left in place"},
             Case{[](Bench& b) { b.set_rms = {0x1F}; }, kNotRestored},
             Case{[](Bench& b) { b.emits_rail_packet = false; }, packet_status},
             Case{[](Bench& b) { b.boost_fails_at = b.boost_reads + 2; }, "the rails request was not seen"},
             Case{[](Bench& b) { b.store = [](Values& kept) { kept[3] = 1000; }; },
                  "headroom restore not verified: rail 0 read-back disagrees: wanted [0, 0, 0, 0], got [0, 0, 0, "
                  "1000]"}}) {
        Bench bench;
        dc_gpu* gpu = bench.open();
        apply(gpu, 1093.75);
        one.arrange(bench);
        const Result out = restore(gpu);
        CHECK_EQ(out.ok, DC_RAILS_HOLD_FAILED);
        CHECK_EQ(out.message, one.message);
        CHECK(record(gpu).present);
    }
}

TEST(hold_an_incomplete_record_is_reported_not_guessed) {
    struct Case {
        u32 keys;
        bool has_prior;
        i32 error;
    };
    for (const Case& one : {Case{DC_RAILS_HOLD_KEY_PRIOR | DC_RAILS_HOLD_KEY_WRITTEN, false, 1 + vmin},
                            Case{DC_RAILS_HOLD_KEY_WRITTEN, false, DC_RAILS_HOLD_KEY_ERROR_PRIOR},
                            Case{DC_RAILS_HOLD_KEY_PRIOR, true, DC_RAILS_HOLD_KEY_ERROR_WRITTEN}}) {
        Bench bench;
        dc_gpu* gpu = bench.open();
        auto given = sized<dc_rails_hold_record>();
        given.present = 1;
        given.keys = one.keys;
        given.has_written[vmin] = (one.keys & DC_RAILS_HOLD_KEY_WRITTEN) != 0;
        given.has_prior[vmin] = one.has_prior;
        CHECK(dc_rails_hold_record_set(gpu, &given) == DC_OK);
        CHECK_EQ(restore(gpu).key_error, one.error);
        CHECK(bench.sets == 0 && record(gpu).present);
    }
}

TEST(hold_the_users_own_changes_update_the_record) {
    const auto reset = [](dc_gpu* gpu, u32 fields) {
        auto request = sized<dc_rails_reset_request>();
        request.has_fields = request.has_joined = fields != 0;
        request.field_mask = fields;
        request.joined = "";
        dc_outcome out{};
        auto writes = sized<dc_rails_setter_writes>();
        return dc_rails_reset_limits(gpu, 1, 0, &request, &out, &writes) == DC_OK && out.ok;
    };
    Bench bench;
    dc_gpu* gpu = bench.open();
    apply(gpu, 1093.75);
    CHECK(reset(gpu, 1u << vmin) && record(gpu).present);  // the raise is still there
    CHECK(reset(gpu, 0) && !record(gpu).present);          // every raised field went back to its first read
    // The user picks the raised value itself: it is theirs from then on, and restore keeps it.
    apply(gpu, 1093.75);
    auto request = sized<dc_rails_limit_request>();
    request.count = 1;
    request.order[0] = alt_reliability;
    request.fields[alt_reliability] = {1, 1, 1118.75};
    dc_outcome out{};
    auto writes = sized<dc_rails_setter_writes>();
    CHECK(dc_rails_set_limits(gpu, 0, &request, 1, 0, &out, &writes) == DC_OK && out.ok);
    CHECK_EQ(record(gpu).prior_uv[alt_reliability], 25000);
    CHECK_EQ(restore(gpu).ok, DC_RAILS_HOLD_OK);
    CHECK((bench.rails.control[0] == Values{0, 25000, 0, 0}));
}

// ---- availability -------------------------------------------------------------------------------------------

TEST(hold_a_failed_read_is_not_an_unsupported_rail) {
    const auto supported = [](dc_gpu* gpu) {
        std::int32_t out = -2;
        CHECK(dc_rails_hold_architecture(gpu, &out) == DC_OK);
        return out;
    };
    {
        Bench bench;
        dc_gpu* gpu = bench.open();
        CHECK_EQ(unavailable(gpu), "");
        CHECK(contains(unavailable(gpu, 1), "unanswered: "));
        bench.rails.control_status = bench.rails.live_status = -1;
        const std::string why = "transient: The driver did not return this rail's control settings. Retry detection. "
                                "(VoltRailsCtlGet status -1; VoltRailsAbs status -1)";
        CHECK_EQ(unavailable(gpu), why);
        CHECK(dc_rails_refresh(gpu) == DC_OK);
        CHECK_EQ(unavailable(gpu), why);  // detecting again does not forget that the rail once answered
        bench.rails.control_status = bench.rails.live_status = 0;
        CHECK_EQ(unavailable(gpu), "");   // read again at once, not after the retry pause
    }
    {
        Bench bench;
        bench.rails.control_status = bench.rails.live_status = -104;
        CHECK_EQ(unavailable(bench.open()).rfind("unanswered: ", 0), std::size_t{0});
        bench.card.nvapi.erase(id::VoltRailsCtlGet);
        CHECK(contains(unavailable(bench.open()), "(VoltRailsCtlGet not exported; VoltRailsAbs status -104)"));
    }
    for (const auto& [arch, expected] :
         {std::pair<u32, i32>{pascal, 1}, {turing, 1}, {ampere, 1}, {ada, 1}, {blackwell, 1}, {3, 0}, {9, 0},
          {99, -1}}) {
        Bench bench;
        bench.card.set_nvml_architecture(arch);
        CHECK_EQ(supported(bench.open()), expected);
    }
}
