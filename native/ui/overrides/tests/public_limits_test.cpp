// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "overrides/public_limits.h"

#include <functional>

#include "fake_driver.h"
#include "test.h"

using namespace druta::ui::overrides;

namespace {

Json clock_field(const std::string& key, const char* domain, int mhz) {
    return {{"key", key}, {"domain", domain}, {"units", "MHz"}, {"current", mhz}};
}
// What the fake P-state table below publishes, in the BIOS' MHz.
Image clock_image(int gpc_maximum = 1000) {
    return {{}, {{"fields", {clock_field("clock.7.minimum", "GPC", -1000), clock_field("clock.7.maximum", "GPC", gpc_maximum),
                             clock_field("clock.5.minimum", "DRAM", -500), clock_field("clock.5.maximum", "DRAM", 1500),
                             clock_field("clock.9.maximum", "XBAR", 100)}}}};
}
struct ClockRig {
    fake::Card card;
    fake::Clocks clocks{card};
    ClockRig() {
        clocks.p0[4] = {0, -500000, 1500000, 1};
        card.open();
    }
};

struct ThermalRig {
    fake::Card card;
    int status[4] = {0, 0, 3, 0};  // memory_max is not supported
    unsigned degrees[4] = {100, 97, 0, 88};
    int calls = 0, transient = 0;
    ThermalRig() {
        card.nvml["nvmlDeviceGetTemperatureThreshold"] = fake::bind<int(void*, unsigned, unsigned*)>(
            [this](void*, unsigned index, unsigned* value) {
                ++calls;
                if (transient && transient--) return 999;
                *value = degrees[index];
                return status[index];
            });
        card.open();
    }
};
const Image kThermalImage{{}, {{"fields", {{{"key", "thermal.operating.maximum"}, {"units", "C"}, {"current", 88}}}}}};

std::string refusal(const std::function<void()>& run) {
    try {
        run();
    } catch (const Error& error) {
        return error.what();
    }
    return "accepted";
}

}  // namespace

TEST(clock_range_edit_and_restore) {
    ClockRig rig;
    const Family& family = clock_range_family;
    CHECK(family.plan(rig.card.gpu, clock_image(), {{"clock.9.maximum", 200}, {"power.0.maximum", 1}}).empty());

    const Json contract =
        family.plan(rig.card.gpu, clock_image(), {{"clock.7.maximum", 1200}, {"clock.5.minimum", -400}});
    CHECK_EQ(contract["GPC"]["after"].dump(), R"({"maximum":1200000,"minimum":-1000000})");
    CHECK_EQ(contract["DRAM"]["after"].dump(), R"({"maximum":1500000,"minimum":-400000})");
    CHECK_EQ(family.verify(family.read(rig.card.gpu), contract, true).size(), 2u);
    CHECK(refusal([&] { family.verify(family.read(rig.card.gpu), contract, false); }) != "accepted");

    rig.clocks.p0[0].high = 1200000;
    rig.clocks.p0[4].low = -400000;
    CHECK_EQ(family.verify(family.read(rig.card.gpu), contract, false).size(), 2u);
    CHECK(refusal([&] { family.verify(family.read(rig.card.gpu), contract, true); }) != "accepted");
    // The untouched bound of an edited clock is part of the contract too.
    rig.clocks.p0[0].low = -900000;
    CHECK_EQ(refusal([&] { family.verify(family.read(rig.card.gpu), contract, false); }),
             "GPC: public clock range does not match the expected BIOS bounds");
}

TEST(clock_range_needs_the_drivers_own_range) {
    ClockRig rig;
    const Json change = {{"clock.7.maximum", 1200}};
    CHECK_EQ(refusal([&] { clock_range_family.plan(rig.card.gpu, clock_image(1001), change); }),
             "clock.7.maximum: driver clock range differs from the decoded BIOS range");
    rig.clocks.p0[0].flags = 0;  // the driver does not let this clock be offset
    CHECK_EQ(refusal([&] { clock_range_family.plan(rig.card.gpu, clock_image(), change); }),
             "clock.7.maximum: public P0 offset range is unavailable");
    // The other clock stays available.
    CHECK_EQ(clock_range_family.plan(rig.card.gpu, clock_image(), {{"clock.5.maximum", 1600}}).size(), 1u);
    CHECK_EQ(refusal([] {
                 const Json saved = {{"GPC", {{"identity", {{"kind", 1}}}, {"after", Json::object()}, {"keys", {"k"}}}}};
                 clock_range_family.verify({{"GPC", {{"kind", 0}}}}, saved, false);
             }),
             "GPC: public clock range identity changed");
}

TEST(clock_range_read_recovers_once_and_accepts_the_old_table) {
    ClockRig rig;
    int failures = 1, reads = 0;
    rig.card.nvapi[fake::id::Pstates20Get] = fake::bind<int(void*, void*)>([&](void*, void* data) {
        auto& table = *static_cast<fake::nv::Pstates20V1*>(data);
        if (table.version != fake::nv::nvapi_ver<fake::nv::Pstates20V1>(1)) return -9;
        ++reads;
        if (failures && failures--) return -1;
        table.num_pstates = table.num_clocks = 1;
        table.pstates[0].clocks[0] = {0, 1, 1, {0, -5000, 7000}, {}};
        return 0;
    });
    CHECK_EQ(clock_range_family.read(rig.card.gpu).dump(),
             R"({"GPC":{"domain":0,"flags":1,"kind":1,"maximum":7000,"minimum":-5000}})");
    CHECK_EQ(reads, 2);
    failures = 9;
    CHECK_EQ(refusal([&] { clock_range_family.read(rig.card.gpu); }), "NVAPI Pstates20 read failed: status -1");
    CHECK_EQ(reads, 4);
    rig.card.nvapi.erase(fake::id::Pstates20Get);
    CHECK_EQ(refusal([&] { clock_range_family.read(rig.card.gpu); }), "NVAPI Pstates20 is unavailable");
}

TEST(thermal_edit_and_restore) {
    ThermalRig rig;
    const Family& family = thermal_family;
    rig.transient = 1;
    const Json contract = family.plan(rig.card.gpu, kThermalImage, {{"thermal.operating.maximum", 85.0}});
    CHECK_EQ(rig.calls, 5);  // one bounded retry
    CHECK_EQ(contract.dump(),
             R"({"thermal.operating.maximum":{"after":85,"before":88,"unchanged":{"shutdown":100,"slowdown":97}}})");
    CHECK_EQ(family.verify(family.read(rig.card.gpu), contract, true).size(), 1u);
    rig.degrees[3] = 85;
    CHECK_EQ(family.verify(family.read(rig.card.gpu), contract, false).size(), 1u);
    CHECK(refusal([&] { family.verify(family.read(rig.card.gpu), contract, true); }) != "accepted");
    rig.degrees[0] = 101;
    CHECK_EQ(refusal([&] { family.verify(family.read(rig.card.gpu), contract, false); }),
             "shutdown: temperature-threshold readback differs from the expected value");
}

TEST(thermal_refusals) {
    ThermalRig rig;
    const auto plan = [&](const Json& wanted) {
        return refusal([&] { thermal_family.plan(rig.card.gpu, kThermalImage, {{"thermal.operating.maximum", wanted}}); });
    };
    for (const Json& wanted : {Json(85.5), Json(true), Json("85"), Json(1e300)})
        CHECK_EQ(plan(wanted), "Operating-temperature readback requires a whole Celsius value");
    rig.degrees[3] = 87;
    CHECK_EQ(plan(85), "The driver operating-temperature limit differs from the decoded BIOS value");
    rig.status[3] = 3;
    CHECK_EQ(plan(85), "Operating-temperature metadata is unavailable: 3");
    rig.card.nvml.erase("nvmlDeviceGetTemperatureThreshold");
    rig.card.open();
    CHECK_EQ(plan(85), "Operating-temperature metadata is unavailable: The absolute temperature-threshold getter is "
                       "unavailable");
    CHECK_EQ(refusal([] { thermal_family.verify({}, {{"thermal.other", Json::object()}}, false); }),
             "Unknown thermal readback contract");
}
