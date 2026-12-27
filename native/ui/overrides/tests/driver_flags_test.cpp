// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// The registry switches against a fake driver whose active state follows the
// registry only when a test says so.
#include "overrides/driver_flags.h"

#include <array>
#include <functional>
#include <map>
#include <utility>

#include "fake_driver.h"
#include "overrides/registry.h"
#include "test.h"

using namespace druta::ui::overrides;

namespace {

constexpr std::uint32_t kLimitsInfo = 0x2080A022, kLimitsControl = 0x2080A024, kVfHeader = 0x2080901B;
constexpr std::uint32_t kNativeTable = 0xC5DDF56E, kDomainMap = 0x1B46D4CC;

// The P-state tables of one card: GPC and DRAM can be offset in P0, a third
// clock never. The public DRAM clock is shown at half its native value.
struct Pstates {
    static constexpr std::uint32_t kIds[] = {0, 3, 8};
    std::uint32_t version = 0x31CF8;
    bool enabled = false;
    std::array<bool, 3> state_enabled{true, true, true};  // with enabled; false leaves one state behind
    int native_delta = 5000;                              // kHz, of every state's offsettable clocks

    Bytes table(bool native) const {
        const std::size_t stride = native ? 968 : 456;
        Bytes raw(native ? 0x3D98 : version & 0xFFFF);
        put32(raw, 0, native ? 0x23D98 : version);
        put32(raw, 4, 1);
        put32(raw, 8, 3);
        put32(raw, 12, native ? 3 : 2);
        put32(raw, 16, 1);
        for (std::size_t i = 0; i < 3; ++i) {
            const std::size_t at = 20 + i * stride;
            const bool editable = kIds[i] == 0 || (enabled && state_enabled[i]);
            put32(raw, at, kIds[i]);
            put32(raw, at + 4, editable);
            for (std::size_t c = 0; c < (native ? 3u : 2u); ++c) {
                const std::size_t row = at + 8 + c * 44;
                const std::uint32_t domains[] = {0, 4, 21};
                const bool on = editable && c < 2;
                put32(raw, row, domains[c]);
                put32(raw, row + 4, native ? 2 : 1);
                put32(raw, row + 8, on);
                const int scale = !native && c == 1 ? 2 : 1;
                if (c < 2 && (native || on)) {
                    put32(raw, row + 12, static_cast<std::uint32_t>(native_delta / scale));
                    put32(raw, row + 16, static_cast<std::uint32_t>(-500000 / scale));
                    put32(raw, row + 20, static_cast<std::uint32_t>(1000000 / scale));
                }
                put32(raw, row + 24, 180000);
            }
            // The core voltage: domain, (native: a type,) flag, microvolts and offset.
            const std::size_t voltage = at + (native ? 712 : 360), flag = voltage + (native ? 8 : 4);
            put32(raw, flag, editable);
            put32(raw, flag + 4, 900000);
            if (native || editable) put32(raw, flag + 8, 1000);
        }
        return raw;
    }
    Bytes map() const {
        Bytes raw(0x188);
        put32(raw, 0, version == 0x31CF8 ? 0x20188 : 0x10188);
        for (std::uint32_t domain = 0; domain < 32; ++domain) {
            const bool shown = domain == 0 || domain == 4;
            put32(raw, 8 + 12 * domain, shown ? domain : 32);
            put32(raw, 12 + 12 * domain, shown);
            put32(raw, 16 + 12 * domain, domain == 4 ? 50 : 100);
        }
        return raw;
    }
};

struct Rig {
    fake::Card card;
    fake::Transport transport{card};
    Bytes limits_info = Bytes(0x7A8C), limits_control = Bytes(0x16850);
    Bytes vf = Bytes(0x3C, 0xA5);  // what the driver writes; the rest of the packet stays as sent
    Pstates pstates;
    int public_status = 0, public_reads = 0;

    Rig() {
        limits_info[0] = limits_control[0] = 0x21;
        for (const std::size_t row : {std::size_t{4}, std::size_t{300}}) {
            limits_info[4 + row / 8] = limits_control[4 + row / 8] = static_cast<std::uint8_t>(1 << row % 8);
            limits_info[0x288 + 0x3C * row] = limits_control[0x50 + 0xB4 * row] = 6;
            std::memcpy(&limits_info[0x288 + 0x3C * row + 2], "LIMIT", 6);
        }
        limits(true, false);
        vf[0] = 0xFF;
        put32(vf, 4, 0);
        for (std::size_t at = 8; at < 14; ++at) vf[at] = 0;
        vf[0x38] = 0;
        enforce(true, true);

        for (const std::uint32_t getter : {0x4D2C0A9Cu, 0xA59BE705u})
            card.nvapi[getter] = fake::bind<int(void*, void*)>([](void*, void*) { return -1; });
        const auto serve = [this](std::uint32_t interface_id, std::function<Bytes()> packet) {
            card.nvapi[interface_id] = fake::bind<int(void*, void*)>([packet](void*, void* data) {
                const Bytes answer = packet();
                if (std::memcmp(data, answer.data(), 4) != 0) return -9;
                std::memcpy(data, answer.data(), answer.size());
                return 0;
            });
        };
        serve(kNativeTable, [this] { return pstates.table(true); });
        serve(kDomainMap, [this] { return pstates.map(); });
        card.nvapi[fake::id::Pstates20Get] = fake::bind<int(void*, void*)>([this](void*, void* data) {
            const Bytes answer = pstates.table(false);
            if (std::memcmp(data, answer.data(), 4) != 0) return -9;
            ++public_reads;
            std::memcpy(data, answer.data(), answer.size());
            return public_status;
        });
        transport.escape = [this](fake::u32* words, std::size_t count, const auto&) -> long {
            const std::map<fake::u32, std::pair<const Bytes*, std::size_t>> answers{
                {kLimitsInfo, {&limits_info, 0x7A8C}},
                {kLimitsControl, {&limits_control, 0x16850}},
                {kVfHeader, {&vf, 0x83C}}};
            const auto answer = answers.find(words[14]);
            if (answer == answers.end() || answer->second.second != 4 * (count - 17)) return -1;
            std::memcpy(words + 17, answer->second.first->data(), answer->second.first->size());
            words[11] = 1;
            return 0;
        };
        dc_rm_transport captured{};
        captured.size = sizeof(captured);
        captured.captured = 1;
        captured.header_count = 17;
        const fake::u32 header[17] = {0x4E564441, 0x10002, 68 + 54352, 0x4E562A2A, 0x0500002B, 0, 0, 0, 0,
                                      0,          0,       0,          0,          0,          0x2080A612, 54352};
        std::copy(std::begin(header), std::end(header), captured.header);
        dc_rm_transport_set(card.open(), DC_TRANSPORT_POWER, &captured);
    }
    void limits(bool cache, bool skip_updates) {
        limits_control[0x4C] = skip_updates;
        limits_control[0x4D] = cache;
    }
    void enforce(bool monotonicity, bool smoothening) {
        vf[0xA] = monotonicity;
        vf[0xB] = smoothening;
    }
};

std::string refusal(const std::function<void()>& run) {
    try {
        run();
    } catch (const Error& error) {
        return error.what();
    }
    return "accepted";
}
bool contains(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

Json entry(std::uint32_t value) { return {{"type", kDword}, {"value", value}}; }
const Json kPeer{{"type", 1}, {"value", "text"}};

// An edit in a restart cycle: the composed value, and the driver counts as
// restored before apply changes it and as edited afterwards, never as both.
Json round_trip(Rig& rig, const RegistryFlagGroup& group, const Json& registry, const Json& changes,
                const Json& expected, const std::function<void()>& apply) {
    const Json seen = group.read(rig.card.gpu);
    const Json saved = group.contract(changes, seen);
    CHECK_EQ(saved.size(), changes.size());
    if (group.validate) group.validate(changes, saved);
    CHECK_EQ(group.compose(registry, changes, seen).dump(), expected.dump());
    CHECK_EQ(group.verify(group.read(rig.card.gpu), saved, true).size(), changes.size());
    CHECK(refusal([&] { group.verify(group.read(rig.card.gpu), saved, false); }) != "accepted");
    apply();
    CHECK_EQ(group.verify(group.read(rig.card.gpu), saved, false).size(), changes.size());
    CHECK(refusal([&] { group.verify(group.read(rig.card.gpu), saved, true); }) != "accepted");
    CHECK(group.contract(Json::object(), Json()).empty());
    return saved;
}

}  // namespace

TEST(override_perf_limit_flags_edit_and_restore) {
    Rig rig;
    const RegistryFlagGroup& group = perf_limit_flags;
    // The name keeps the case it is stored with; the bits of the other flags and other values stay.
    const Json registry{{"rmperflimitsoverride", entry(0x8)}, {"Other", kPeer}};
    const Json changes{{"perf_limits.cache", false}, {"perf_limits.skip_updates", true}},
        edited{{"rmperflimitsoverride", entry(0x6)}, {"Other", kPeer}};
    const Json saved = round_trip(rig, group, registry, changes, edited, [&] { rig.limits(false, true); });
    rig.limits_info[0x288 + 0x3C * 300] = rig.limits_control[0x50 + 0xB4 * 300] = 7;  // another limit's type
    const auto verify = [&](const Json& contract) {
        return refusal([&] { group.verify(group.read(rig.card.gpu), contract, false); });
    };
    CHECK_EQ(verify(saved), "PERF limits identity, inventory or untouched flags changed");

    // One switch alone: the other one is part of what must not change.
    rig.limits(true, false);
    const Json one = group.contract({{"perf_limits.cache", false}}, group.read(rig.card.gpu));
    rig.limits(false, true);
    CHECK_EQ(verify(one), "PERF limits identity, inventory or untouched flags changed");
    rig.limits(false, false);
    CHECK_EQ(verify(one), "accepted");
}

TEST(override_perf_limit_flags_reconcile_the_present_value) {
    Rig rig;  // cache on, skip-updates off
    const Json seen = perf_limit_flags.read(rig.card.gpu), change{{"perf_limits.cache", false}};
    const auto present = [&](std::uint32_t value) {
        const Json registry{{"RmPerfLimitsOverride", entry(value)}};
        return refusal([&] { perf_limit_flags.compose(registry, change, seen); });
    };
    for (const std::uint32_t value : {0u, 0x8u, 0x9u, 0x1u}) CHECK_EQ(present(value), "accepted");
    CHECK(contains(present(0x4), "registry and active flags disagree"));    // cleared, not restarted yet
    CHECK(contains(present(0xC), "reserved field encoding"));
    CHECK(contains(present(0x18), "undecoded bits are set"));
    CHECK(contains(present(0x40), "registry and active flags disagree"));  // this card has no such flag
    const Json text{{"RmPerfLimitsOverride", {{"type", 1}, {"value", "8"}}}};
    CHECK(contains(refusal([&] { perf_limit_flags.validate_existing(text, seen); }), "not an understood DWORD"));
    CHECK_EQ(refusal([&] { perf_limit_flags.contract({{"perf_limits.cache", 1}}, seen); }),
             "Only Boolean PERF limits cache or skip-updates flags can be changed");
}

TEST(override_perf_limit_flags_need_a_settled_understood_group) {
    Rig rig;
    const Json change{{"perf_limits.cache", false}};
    const auto contract = [&] {
        return refusal([&] { perf_limit_flags.contract(change, perf_limit_flags.read(rig.card.gpu)); });
    };
    rig.limits_control[0x4C] = 2;
    CHECK_EQ(contract(), "PERF limits flags must have Boolean driver readback");
    rig.limits(true, false);
    rig.limits_control[0x50 + 0xB4 * 4] = 7;  // INFO still says 6
    CHECK_EQ(contract(), "PERF limits INFO and CONTROL row types disagree");
    rig.limits_control[0x50 + 0xB4 * 4] = 6;
    CHECK_EQ(contract(), "accepted");
    // The cache flag moves between the two samples of a read.
    const auto escape = rig.transport.escape;
    int controls = 0;
    rig.transport.escape = [&, escape](fake::u32* words, std::size_t count, const auto& request) {
        if (words[14] == kLimitsControl) rig.limits(controls++ == 0, false);
        return escape(words, count, request);
    };
    CHECK_EQ(contract(), "PERF limits identity, inventory or flags changed between reads; retry");
}

TEST(override_clock_vf_flags_edit_and_restore) {
    Rig rig;
    const RegistryFlagGroup& group = clock_vf_flags;
    const Json changes{{"clock_vf.monotonicity", false}, {"clock_vf.smoothening", false}},
        edited{{"RMClkVfOverride", entry(0xF)}, {"Other", kPeer}};
    const Json saved =
        round_trip(rig, group, {{"Other", kPeer}}, changes, edited, [&] { rig.enforce(false, false); });
    rig.vf[9] ^= 1;  // a header flag nobody selected
    CHECK_EQ(refusal([&] { group.verify(group.read(rig.card.gpu), saved, false); }),
             "Clock VF target, header or untouched policy changed");
    CHECK_EQ(refusal([&] { group.validate({{"clock_vf.monotonicity", false}}, saved); }),
             "Clock VF selected changes and contracts disagree");
    Json turned = saved;
    turned["clock_vf.smoothening"]["after"] = true;
    CHECK_EQ(refusal([&] { group.validate(changes, turned); }),
             "Clock VF contracts do not match the selected changes and captured state");
}

TEST(override_clock_vf_flags_reconcile_the_present_value) {
    Rig rig;  // both enforced
    const Json seen = clock_vf_flags.read(rig.card.gpu), change{{"clock_vf.monotonicity", false}};
    const auto compose = [&](std::uint32_t value) {
        std::string result;
        const std::string refused = refusal(
            [&] { result = clock_vf_flags.compose({{"RMClkVfOverride", entry(value)}}, change, seen).dump(); });
        return refused == "accepted" ? result : refused;
    };
    CHECK_EQ(compose(0x4), Json({{"RMClkVfOverride", entry(0x7)}}).dump());  // the other policy's encoding stays
    CHECK(contains(compose(0x3), "registry and active policies disagree"));
    CHECK(contains(compose(0x15), "unsupported high-bit consumers are set"));
    // Without a value the driver's default is enforcement, so a runtime change cannot be told from it.
    rig.enforce(false, true);
    const Json runtime = clock_vf_flags.read(rig.card.gpu);
    CHECK(contains(refusal([&] { clock_vf_flags.compose(Json::object(), change, runtime); }), "disagree"));
    CHECK_EQ(refusal([&] { clock_vf_flags.validate_existing(Json::object(), runtime); }), "accepted");
}

TEST(override_clock_vf_flags_read_only_the_understood_header) {
    const auto read = [](std::size_t at, std::uint8_t value) {
        Rig rig;
        rig.vf[at] = value;
        return refusal([&] { clock_vf_flags.read(rig.card.gpu); });
    };
    CHECK_EQ(read(0xA, 0), "accepted");
    CHECK_EQ(read(0xA, 2), "Clock VF header flags are not canonical or the duplicate flag disagrees");
    CHECK_EQ(read(0x38, 1), "Clock VF header flags are not canonical or the duplicate flag disagrees");
    CHECK_EQ(read(0, 0xA5), "Clock VF group identifier was not overwritten or empty mask changed");
    CHECK_EQ(read(14, 0), "Clock VF response changed an unrecognized reserved header field");
}

TEST(override_all_pstate_flags_edit_and_restore) {
    for (const std::uint32_t version : {0x31CF8u, 0x21CF8u, 0x11C94u}) {
        Rig rig;
        rig.pstates.version = version;
        const Json saved = round_trip(rig, all_pstate_flags, {{"Other", kPeer}}, {{"pstates.all_editable", true}},
                                      {{"RMEnableOverclockingAllPstates", entry(1)}, {"Other", kPeer}},
                                      [&] { rig.pstates.enabled = true; });
        rig.pstates.native_delta = 6000;  // an offset the user set meanwhile
        CHECK_EQ(refusal([&] { all_pstate_flags.verify(all_pstate_flags.read(rig.card.gpu), saved, false); }),
                 "All-state editability or preserved adapter/state metadata differs from expected readback");
    }
}

TEST(override_all_pstate_flags_removal) {
    // Turning it off removes the value; nothing can turn off a driver's own default.
    Rig rig;
    rig.pstates.enabled = true;
    round_trip(rig, all_pstate_flags, {{"rmenableoverclockingallpstates", entry(1)}, {"Other", kPeer}},
               {{"pstates.all_editable", false}}, {{"Other", kPeer}}, [&] { rig.pstates.enabled = false; });
    rig.pstates.enabled = true;
    const Json seen = all_pstate_flags.read(rig.card.gpu);
    CHECK_EQ(refusal([&] { all_pstate_flags.compose(Json::object(), {{"pstates.all_editable", false}}, seen); }),
             "Editability is already enabled by the driver default; removing an override cannot disable it");
    CHECK(all_pstate_flags.contract({{"pstates.all_editable", true}}, seen).empty());
    rig.pstates.enabled = false;
    CHECK(contains(refusal([&] {
                       all_pstate_flags.validate_existing({{"RMEnableOverclockingAllPstates", entry(1)}},
                                                          all_pstate_flags.read(rig.card.gpu));
                   }),
                   "registry and active editability disagree"));
}

TEST(override_all_pstate_flags_read) {
    Rig rig;
    rig.pstates.enabled = true;
    rig.pstates.state_enabled = {true, true, false};
    const Json mixed = all_pstate_flags.read(rig.card.gpu);  // readable, but not a state the value can explain
    CHECK(mixed["enabled"].is_null() && mixed["issues"].size() == 1);
    CHECK(refusal([&] { all_pstate_flags.contract({{"pstates.all_editable", true}}, mixed); }) != "accepted");

    rig.public_status = -1;
    rig.public_reads = 0;
    CHECK_EQ(refusal([&] { all_pstate_flags.read(rig.card.gpu); }), "NVAPI Pstates20 read failed: status -1");
    CHECK_EQ(rig.public_reads, 3);
    rig.public_status = 0;
    rig.card.nvapi.erase(kNativeTable);
    rig.public_reads = 0;
    CHECK(refusal([&] { all_pstate_flags.read(rig.card.gpu); }) != "accepted");
    CHECK_EQ(rig.public_reads, 1);
}
