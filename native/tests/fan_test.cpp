// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// Fan duty and policy through NVML, the NVAPI client coolers and the classic cooler.
#include "fake_driver.h"
#include "test.h"

#include <initializer_list>

using namespace fake;

namespace {

using Values = std::vector<std::int64_t>;

struct Result {
    bool ok;
    std::string text;
    bool operator==(const Result& other) const { return ok == other.ok && text == other.text; }
};
std::ostream& operator<<(std::ostream& out, const Result& result) {
    return out << (result.ok ? "ok: " : "failed: ") << result.text;
}
Result set(dc_gpu* gpu, i32 percent) {
    dc_outcome out{};
    CHECK(dc_gpu_fan_set(gpu, percent, &out) == DC_OK);
    return {out.ok != 0, out.message};
}
Result reset(dc_gpu* gpu) {
    dc_outcome out{};
    CHECK(dc_gpu_fan_reset(gpu, &out) == DC_OK);
    return {out.ok != 0, out.message};
}
Result restore(dc_gpu* gpu, const dc_fan_snapshot& saved) {
    dc_outcome out{};
    CHECK(dc_gpu_fan_restore(gpu, &saved, &out) == DC_OK);
    return {out.ok != 0, out.message};
}
dc_fan_snapshot snapshot(dc_gpu* gpu) {
    auto state = sized<dc_fan_state>();
    auto saved = sized<dc_fan_snapshot>();
    if (!CHECK(dc_gpu_fan_state_get(gpu, &state) == DC_OK)) return saved;
    saved.is_mapping = 1;
    std::memcpy(saved.source, state.source, sizeof(saved.source));
    saved.count = state.count;
    for (u32 k = 0; k < state.count; ++k) {
        const dc_fan_row& row = state.fans[k];
        saved.fans[k] = {1, row.manual, 1, row.id, 1, static_cast<i32>(row.level), 1, row.policy};
    }
    return saved;
}
struct Bounds {
    std::string source;
    bool manual, automatic;
    u32 low, high;
    bool operator==(const Bounds& o) const {
        return source == o.source && manual == o.manual && automatic == o.automatic && low == o.low && high == o.high;
    }
};
Bounds bounds(dc_gpu* gpu) {
    auto out = sized<dc_fan_capabilities>();
    CHECK(dc_gpu_fan_capabilities_get(gpu, &out) == DC_OK);
    return {out.source, out.manual != 0, out.automatic != 0, out.min, out.max};
}
void remove_nvml_setters(Card& card) {
    card.nvml.erase("nvmlDeviceSetFanSpeed_v2");
    card.nvml.erase("nvmlDeviceSetDefaultFanSpeed_v2");
}
void remove_nvml_fans(Card& card) {
    remove_nvml_setters(card);
    card.nvml.erase("nvmlDeviceGetFanControlPolicy_v2");
    card.nvml.erase("nvmlDeviceGetTargetFanSpeed");
}

// The three interfaces a card may offer, each alone.
enum class Way { Nvml, Client, Classic };
constexpr Way kWays[] = {Way::Nvml, Way::Client, Way::Classic};
struct Bench {
    explicit Bench(Way way) : fans(card, way == Way::Classic) {
        if (way != Way::Nvml) remove_nvml_fans(card);
    }
    Card card;
    Fans fans;
};

}  // namespace

TEST(fan_capabilities_follow_the_interface_that_can_write) {
    {
        Bench bench(Way::Nvml);
        CHECK((bounds(bench.card.open()) == Bounds{"nvml", true, true, 30, 100}));  // the coolers' own minimum
    }
    {
        Bench bench(Way::Client);
        CHECK((bounds(bench.card.open()) == Bounds{"nvapi_client", true, true, 30, 100}));
    }
    {
        Bench bench(Way::Classic);
        CHECK((bounds(bench.card.open()) == Bounds{"nvapi_cooler", true, true, 30, 100}));
    }
    {
        Bench bench(Way::Client);
        bench.card.nvapi.erase(id::FanCoolersControl);
        bench.card.nvapi.erase(id::FanCoolersSetControl);
        CHECK((bounds(bench.card.open()) == Bounds{"nvml", false, false, 25, 100}));
        CHECK_EQ(set(bench.card.gpu, 60), (Result{false, "NVAPI fan controls not available"}));
    }
}

TEST(fan_manual_duty_reaches_every_fan) {
    {
        Bench bench(Way::Nvml);
        CHECK_EQ(set(bench.card.open(), 60), (Result{true, "fans set to manual 60%"}));
        CHECK(bench.card.calls == (std::vector<Call>{{"SetFanSpeed", {0, 60}}, {"SetFanSpeed", {1, 60}}}));
        i32 manual = 0;
        CHECK(dc_gpu_fan_manual_get(bench.card.gpu, &manual) == DC_OK && manual == 1);
    }
    {
        Bench bench(Way::Client);  // the driver's own opaque words travel back unchanged
        CHECK_EQ(set(bench.card.open(), 60), (Result{true, "fans set to manual 60%"}));
        CHECK(bench.card.calls ==
              (std::vector<Call>{{"FanCoolersSetControl", {5, 60, 1, 0x5A5A0005, 7, 60, 1, 0x5A5A0007}}}));
    }
    {
        Bench bench(Way::Classic);
        CHECK_EQ(set(bench.card.open(), 60), (Result{true, "fans set to manual 60%"}));
        CHECK(bench.card.calls == (std::vector<Call>{{"CoolerLevelsSet", {0, 60, 1}}}));
    }
}

TEST(fan_duty_is_kept_inside_the_reported_range) {
    Bench bench(Way::Nvml);
    dc_gpu* gpu = bench.card.open();
    CHECK_EQ(set(gpu, 140), (Result{true, "fans set to manual 100%"}));
    bench.card.calls.clear();
    CHECK_EQ(set(gpu, 10),
             (Result{false, "fan 10% below hardware minimum 25% - use Auto for the zero-RPM idle curve"}));
    CHECK(bench.card.calls.empty());
}

TEST(fan_reset_returns_every_interface_to_automatic) {
    const std::vector<Call> expected[] = {
        {{"SetDefaultFanSpeed", {0}}, {"SetDefaultFanSpeed", {1}}},
        {{"FanCoolersSetControl", {5, 0, 0, 0x5A5A0005, 7, 0, 0, 0x5A5A0007}}},
        {{"CoolerRestore", {0}}},
    };
    for (const Way way : kWays) {
        Bench bench(way);
        dc_gpu* gpu = bench.card.open();
        set(gpu, 60);
        bench.card.calls.clear();
        CHECK_EQ(reset(gpu), (Result{true, "fans returned to automatic"}));
        CHECK(bench.card.calls == expected[static_cast<int>(way)]);
        i32 manual = 1;
        CHECK(dc_gpu_fan_manual_get(gpu, &manual) == DC_OK && manual == 0);
    }
}

TEST(fan_write_waits_for_a_driver_that_settles_late) {
    for (const Way way : kWays) {
        Bench bench(way);
        dc_gpu* gpu = bench.card.open();
        set(gpu, 60);
        const dc_fan_snapshot saved = snapshot(gpu);
        set(gpu, 80);
        bench.card.calls.clear();
        bench.fans.settle_after = 10;
        CHECK_EQ(restore(gpu, saved), (Result{true, "fan control state restored"}));
        CHECK(!bench.card.sleeps.empty() && bench.card.sleeps.size() < 20);
        for (const u32 wait : bench.card.sleeps) CHECK_EQ(wait, 100u);
        CHECK_EQ(bench.card.calls.size(), way == Way::Nvml ? 2u : 1u);  // polled, never written again
    }
}

TEST(fan_write_that_never_reads_back_is_a_failure) {
    for (const Way way : {Way::Client, Way::Classic}) {
        Bench bench(way);
        bench.fans.settle_after = 1000;
        CHECK_EQ(set(bench.card.open(), 60),
                 (Result{false, "fan write accepted but requested policy/level did not read back"}));
        CHECK(bench.card.sleeps == std::vector<u32>(20, 100));
        CHECK_EQ(bench.card.calls.size(), 1u);
    }
    // A driver that takes the level and stays automatic has not accepted a manual request.
    Bench bench(Way::Client);
    bench.card.nvapi_struct<nv::FanCoolersControl>(id::FanCoolersSetControl, [&](nv::FanCoolersControl& control) {
        for (std::size_t k = 0; k < bench.fans.client.size(); ++k) bench.fans.client[k].level = control.entries[k].level;
        return 0;
    });
    CHECK(!set(bench.card.open(), 60).ok);
    CHECK_EQ(bench.fans.client[0].level, 60u);
}

TEST(fan_driver_errors_name_each_fan) {
    Bench bench(Way::Nvml);
    dc_gpu* gpu = bench.card.open();
    bench.fans.set_status = 4;
    CHECK_EQ(set(gpu, 60),
             (Result{false, "fan0:Insufficient Permissions; fan1:Insufficient Permissions (needs admin)"}));
    bench.fans.set_status = 3;
    CHECK_EQ(reset(gpu), (Result{false, "fan0:Not Supported; fan1:Not Supported"}));
    bench.card.nvml.erase("nvmlErrorString");  // the raw status still identifies the failure
    bench.fans.set_status = 4;
    CHECK_EQ(set(bench.card.open(), 60), (Result{false, "fan0:4; fan1:4 (needs admin)"}));

    bench.card.nvml_u32("nvmlDeviceGetNumFans", 0, 15);
    bench.card.nvapi.erase(id::FanCoolersControl);
    bench.card.calls.clear();
    CHECK_EQ(set(bench.card.open(), 60), (Result{false, "fan count unavailable; cannot select fans to control"}));
    CHECK(bench.card.calls.empty());
}

TEST(fan_mixed_policies_are_not_reported_as_one) {
    Bench bench(Way::Nvml);
    bench.fans.nvml = {{1, 41}, {0, 42}};
    i32 manual = 7;
    CHECK(dc_gpu_fan_manual_get(bench.card.open(), &manual) == DC_E_UNAVAILABLE);
    CHECK_EQ(manual, 7);
}

TEST(fan_restore_returns_each_interface_to_its_snapshot) {
    {
        Bench bench(Way::Nvml);
        bench.fans.nvml = {{1, 55}, {0, 42}};
        dc_gpu* gpu = bench.card.open();
        const dc_fan_snapshot saved = snapshot(gpu);
        CHECK_EQ(std::string(saved.source), "nvml");
        set(gpu, 80);
        bench.card.calls.clear();
        CHECK_EQ(restore(gpu, saved), (Result{true, "fan control state restored"}));
        CHECK(bench.card.calls == (std::vector<Call>{{"SetFanSpeed", {0, 55}}, {"SetDefaultFanSpeed", {1}}}));
    }
    {
        Bench bench(Way::Client);
        bench.fans.client = {{5, 65, 1}, {7, 0, 0}};
        dc_gpu* gpu = bench.card.open();
        const dc_fan_snapshot saved = snapshot(gpu);
        CHECK_EQ(std::string(saved.source), "nvapi_client");
        set(gpu, 80);
        bench.card.calls.clear();
        CHECK_EQ(restore(gpu, saved), (Result{true, "fan control state restored"}));
        CHECK(bench.card.calls ==
              (std::vector<Call>{{"FanCoolersSetControl", {5, 65, 1, 0x5A5A0005, 7, 0, 0, 0x5A5A0007}}}));
    }
    {
        Bench bench(Way::Classic);
        dc_gpu* gpu = bench.card.open();
        const dc_fan_snapshot automatic = snapshot(gpu);
        CHECK_EQ(std::string(automatic.source), "nvapi_cooler");
        set(gpu, 66);
        const dc_fan_snapshot manual = snapshot(gpu);
        bench.card.calls.clear();
        CHECK_EQ(restore(gpu, automatic), (Result{true, "fan control state restored"}));
        CHECK_EQ(restore(gpu, manual), (Result{true, "fan control state restored"}));
        CHECK(bench.card.calls == (std::vector<Call>{{"CoolerRestore", {0}}, {"CoolerLevelsSet", {0, 66, 1}}}));
    }
}

TEST(fan_restore_through_another_interface_keeps_each_fans_request) {
    Bench bench(Way::Nvml);
    bench.fans.nvml = {{1, 55}, {0, 41}};
    dc_gpu* gpu = bench.card.open();
    const dc_fan_snapshot saved = snapshot(gpu);
    remove_nvml_setters(bench.card);
    gpu = bench.card.open();
    CHECK_EQ(restore(gpu, saved), (Result{true, "fan control state restored"}));
    const auto writes = bench.card.named("FanCoolersSetControl");
    REQUIRE(writes.size() == 1);
    CHECK_EQ(writes[0].values[0], 5);
    CHECK(bench.fans.client[0].level == 55 && bench.fans.client[0].mode == 1);
    CHECK_EQ(bench.fans.client[1].mode, 0u);
}

TEST(fan_restore_refuses_a_snapshot_it_cannot_apply) {
    Bench bench(Way::Nvml);
    dc_gpu* gpu = bench.card.open();
    const dc_fan_snapshot good = snapshot(gpu);
    struct Row {
        const char* message;
        std::function<void(dc_fan_snapshot&)> damage;
    };
    const Row rows[] = {
        {"fan control state unavailable", [](dc_fan_snapshot& s) { s.is_mapping = 0; }},
        {"fan count changed; refusing to restore another layout", [](dc_fan_snapshot& s) { s.count = 1; }},
        {"fan snapshot has an unknown control source",
         [](dc_fan_snapshot& s) { std::memcpy(s.source, "other", 6); }},
        {"fan snapshot has an unknown policy", [](dc_fan_snapshot& s) { s.fans[1].has_manual = 0; }},
        {"fan IDs changed; refusing to restore another layout", [](dc_fan_snapshot& s) { s.fans[1].id = 9; }},
        {"fan snapshot has an invalid requested level", [](dc_fan_snapshot& s) { s.fans[1].level_valid = 0; }},
        {"fan 0 request outside [25..100]%",
         [](dc_fan_snapshot& s) { s.fans[0].manual = 1; s.fans[0].policy = 1; s.fans[0].level = 10; }},
        {"non-default automatic fan policy cannot be restored safely",
         [](dc_fan_snapshot& s) { s.fans[0].policy = 3; }},
    };
    for (const Row& row : rows) {
        dc_fan_snapshot damaged = good;
        row.damage(damaged);
        CHECK_EQ(restore(gpu, damaged), (Result{false, row.message}));
    }
    CHECK(bench.card.calls.empty());  // none of them wrote
}
