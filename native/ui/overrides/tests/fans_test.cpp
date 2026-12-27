// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "overrides/fans.h"

#include <algorithm>
#include <functional>

#include "fake_driver.h"
#include "test.h"

using namespace druta::ui::overrides;
using namespace druta::ui::overrides::fans;

namespace {

// Two coolers (2 and 11) behind client roles 1 and 2, and two policies (3 and
// 9) that drive them by duty. The driver packets and the decoded BIOS describe
// the same made-up settings.
constexpr int kCoolers[] = {2, 11}, kPolicies[] = {3, 9};
constexpr int kTemperatures[] = {30, 60, 90}, kLevels[] = {25, 50, 100}, kSpeeds[] = {800, 2000, 4000};
constexpr std::uint32_t kPowerInfoBytes = 54352;  // of the power GET the transport was captured from

struct Rig {
    fake::Card card;
    fake::Transport transport{card};
    std::map<std::uint32_t, Bytes> replies;  // RM command -> parameters
    std::map<std::uint32_t, int> rm_status;
    std::function<void(std::uint32_t)> before_reply = [](std::uint32_t) {};
    Image image;

    std::uint8_t* at(const Packet& packet, int row, std::size_t offset) {
        return replies[packet.command].data() + packet.first + row * packet.stride + offset;
    }
    void word(const Packet& packet, int row, std::size_t offset, std::uint32_t value) {
        std::memcpy(at(packet, row, offset), &value, 4);
    }

    explicit Rig(bool stop = true) {
        for (const Packet* packet : {&kCoolerInfo, &kCoolerControl, &kPolicyInfo, &kPolicyControl, &kRoutes})
            replies[packet->command] = Bytes(packet->bytes);
        const auto head = [&](const Packet& packet, std::size_t offset, std::uint32_t value) {
            put32(replies[packet.command], offset, value);
        };
        for (const Packet* packet : {&kCoolerInfo, &kCoolerControl}) head(*packet, 4, 1 << 2 | 1 << 11);
        for (const Packet* packet : {&kPolicyInfo, &kPolicyControl}) head(*packet, 4, 1 << 3 | 1 << 9);
        head(kRoutes, 4, 1 << 0 | 1 << 1);
        head(kCoolerInfo, 0xC, 1 << 2 | 1 << 11);
        head(kCoolerInfo, 0x10, 0xFFFF0B02);  // client roles 1..4
        head(kPolicyInfo, 12, 2);
        Json fields = Json::array(), policies = Json::array(), routes = Json::array();
        const Json roles = {{"1", 2}, {"2", 11}, {"3", nullptr}, {"4", nullptr}};
        const auto field = [&](const std::string& key, const char* units, const Json& current) {
            fields.push_back({{"key", key}, {"units", units}, {"current", current}});
        };
        for (const int cooler : kCoolers) {
            *at(kCoolerInfo, cooler, 0) = *at(kCoolerControl, cooler, 0) = 3;
            *at(kCoolerInfo, cooler, 0xE) = 1;  // driven by duty
            word(kCoolerInfo, cooler, 0x18, 26000);
            word(kCoolerControl, cooler, 8, 750);
            word(kCoolerControl, cooler, 0xC, 4200);
            word(kCoolerControl, cooler, 0x18, 65536 / 4);
            word(kCoolerControl, cooler, 0x1C, 65536);
            const std::string row = "fan." + std::to_string(cooler) + ".";
            field(row + "level_minimum", "%", 25);
            field(row + "level_maximum", "%", 100);
            field(row + "rpm_minimum", "RPM", 750);
            field(row + "rpm_maximum", "RPM", 4200);
            field(row + "pwm_hz", "Hz", 26000);
            for (std::size_t i = fields.size() - 5; i < fields.size(); ++i) fields[i]["client_id_to_index"] = roles;
        }
        for (int i = 0; i < 2; ++i) {
            const int policy = kPolicies[i], flags = stop ? 6 : 0;
            *at(kPolicyInfo, policy, 0) = *at(kPolicyControl, policy, 0) = 2;
            *at(kPolicyInfo, policy, 1) = 7;
            *at(kPolicyInfo, policy, 13) = 1;  // the curve's level is the active coordinate
            *at(kPolicyInfo, policy, 14) = *at(kPolicyInfo, policy, 15) = *at(kPolicyControl, policy, 0x48) = stop;
            *at(kPolicyInfo, policy, 16) = 90;
            *at(kPolicyInfo, policy, 18) = 4;
            const std::string row = std::to_string(policy) + ".";
            for (int point = 0; point < 3; ++point) {
                const std::size_t offset = 0x24 + point * 12;
                word(kPolicyControl, policy, offset, kTemperatures[point] * 256);
                word(kPolicyControl, policy, offset + 4, kLevels[point] * 65536 / 100);
                word(kPolicyControl, policy, offset + 8, kSpeeds[point]);
                const std::string prefix = "fan_curve." + row + std::to_string(point) + ".";
                field(prefix + "temperature", "C", kTemperatures[point]);
                field(prefix + "level", "%", kLevels[point]);
                field(prefix + "rpm", "RPM", kSpeeds[point]);
            }
            word(kPolicyControl, policy, 0x4C, 40 * 256);
            word(kPolicyControl, policy, 0x50, 45 * 256);
            word(kPolicyControl, policy, 0x54, 10);
            word(kPolicyControl, policy, 0x58, 20);
            word(kPolicyControl, policy, 0x5C, 1);
            field("fan_stop." + row + "low", "C", 40);
            field("fan_stop." + row + "high", "C", 45);
            policies.push_back({{"index", policy},
                                {"selector_raw", 7},
                                {"flags", flags},
                                {"thermal_offset_q8", 0},
                                {"stop_word_44", 90},
                                {"stop_selector_46", 4}});
            *at(kRoutes, i, 0) = *at(kRoutes, i, 1) = 1;
            *at(kRoutes, i, 2) = static_cast<std::uint8_t>(kCoolers[i]);
            word(kRoutes, i, 8, 1u << policy);
            routes.push_back({{"index", i},
                              {"kind", 1},
                              {"cooler_index", kCoolers[i]},
                              {"word", 0},
                              {"policy_mask_a", 1u << policy},
                              {"policy_mask_b", 0}});
        }
        field("fan.zero_rpm", "bool", stop);
        fields.back()["capability"] = "editable";
        fields.back()["policy_indices"] = kPolicies;
        image.inspection = {{"fields", std::move(fields)},
                            {"fan_policy_binding",
                             {{"version", 32},
                              {"policies", std::move(policies)},
                              {"routes", std::move(routes)},
                              {"client_id_to_index", roles}}}};

        transport.escape = [this](fake::u32* words, std::size_t count, const auto&) -> long {
            const auto reply = replies.find(words[14]);
            if (reply == replies.end() || (count - 17) * 4 != reply->second.size()) return -1;
            before_reply(words[14]);
            // CONTROL returns nothing for rows its request does not name.
            const bool control = words[14] == kCoolerControl.command || words[14] == kPolicyControl.command;
            if (words[18] != (control ? u32(reply->second, 4) : 0)) return -1;
            words[11] = 1;
            words[16] = rm_status[words[14]];
            std::memcpy(words + 17, reply->second.data(), reply->second.size());
            return 0;
        };
        for (const fake::u32 getter : {0x35AED5E8u, 0x814B209Fu}) card.nvapi_u32(getter, 0);
        dc_rm_transport captured{};
        captured.size = sizeof(captured);
        captured.captured = 1;
        captured.header_count = 17;
        captured.header[0] = 0x4E564441;
        captured.header[1] = 0x10002;
        captured.header[2] = 68 + kPowerInfoBytes;
        captured.header[3] = 0x4E562A2A;
        captured.header[4] = 0x0500002B;
        captured.header[14] = 0x2080A612;
        captured.header[15] = kPowerInfoBytes;
        dc_rm_transport_set(card.open(), DC_TRANSPORT_POWER, &captured);
    }

    Json plan(const Family& family, const Json& changes) { return family.plan(card.gpu, image, changes); }
    std::vector<std::string> verify(const Family& family, const Json& contract, bool restore) {
        return family.verify(family.read(card.gpu), contract, restore);
    }
    Json& field(const std::string& key) {
        for (Json& one : image.inspection["fields"])
            if (one["key"] == key) return one;
        std::abort();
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

}  // namespace

// ---- cooler bounds and PWM --------------------------------------------------------------------------------------

TEST(fan_bounds_edit_and_restore) {
    Rig rig;
    CHECK(rig.plan(fan_bounds_family, {{"fan.zero_rpm", false}, {"power.0.maximum", 1}}).empty());
    const Json contract = rig.plan(fan_bounds_family, {{"fan.2.level_minimum", 30}, {"fan.11.pwm_hz", 25000}});
    CHECK_EQ(contract["fan.2.level_minimum"]["before"], 16384);
    CHECK_EQ(contract["fan.2.level_minimum"]["after"], 19661);  // 30% in Q16, rounded
    CHECK_EQ(contract["fan.11.pwm_hz"]["kind"], "fan2x_pwm");
    CHECK_EQ(rig.verify(fan_bounds_family, contract, true).size(), 2u);
    CHECK(contains(refusal([&] { rig.verify(fan_bounds_family, contract, false); }), "expected active value"));

    rig.word(kCoolerControl, 2, 0x18, 19661);
    rig.word(kCoolerInfo, 11, 0x18, 25000);
    CHECK_EQ(rig.verify(fan_bounds_family, contract, false).size(), 2u);
    rig.word(kCoolerControl, 11, 8, 751);
    CHECK_EQ(refusal([&] { rig.verify(fan_bounds_family, contract, false); }),
             "Fan2X untouched peer bounds changed or are unavailable");
}

TEST(fan_bounds_refusals) {
    Rig rig;
    const auto plan = [&](const Json& changes) { return refusal([&] { rig.plan(fan_bounds_family, changes); }); };
    CHECK_EQ(plan({{"fan.2.level_minimum", 25.5}}), "Fan2X level_minimum needs a whole value in 0..100");
    CHECK_EQ(plan({{"fan.2.level_minimum", 100}}), "Selected Fan2X minimum exceeds its maximum");
    CHECK_EQ(plan({{"fan.2.rpm_minimum", 4000}, {"fan.2.rpm_maximum", 3000}}),
             "Selected Fan2X minimum exceeds its maximum");
    CHECK_EQ(plan({{"fan.2.colour", 1}}), "Selected fan field has no established runtime semantics");
    CHECK(contains(plan({{"fan.4.level_minimum", 30}}), "no understood client-visible metadata"));
    CHECK(contains(plan({{"fan.99999999999.level_minimum", 30}}), "no understood client-visible metadata"));
    // An unknown row type hides that cooler only.
    *rig.at(kCoolerInfo, 11, 0) = *rig.at(kCoolerControl, 11, 0) = 9;
    CHECK(contains(plan({{"fan.11.level_minimum", 30}}), "no understood client-visible metadata"));
    CHECK_EQ(plan({{"fan.2.level_minimum", 30}}), "accepted");
    rig.word(kCoolerControl, 2, 8, 749);
    CHECK_EQ(plan({{"fan.2.level_minimum", 30}}),
             "fan.2.level_minimum: driver fan metadata differs from the decoded BIOS value");
    // The PWM frequency does not depend on the bounds.
    CHECK_EQ(plan({{"fan.2.pwm_hz", 25000}}), "accepted");
    rig.card.nvapi.erase(0x35AED5E8);
    CHECK(contains(plan({{"fan.2.pwm_hz", 25000}}), "getter export is unavailable"));
}

TEST(fan_bounds_receipts_are_checked) {
    Rig rig;
    const Json contract = rig.plan(fan_bounds_family, {{"fan.2.rpm_minimum", 800}});
    const auto verify = [&](const std::function<void(Json&)>& tamper) {
        Json saved = contract;
        tamper(saved["fan.2.rpm_minimum"]);
        return refusal([&] { rig.verify(fan_bounds_family, saved, true); });
    };
    CHECK_EQ(verify([](Json&) {}), "accepted");
    CHECK_EQ(verify([](Json& one) { one["unchanged"].erase("pwm"); }), "accepted");  // an older receipt
    CHECK_EQ(verify([](Json& one) { one["before"] = 750.0; }), "Malformed Fan2X contract bounds");
    CHECK_EQ(verify([](Json& one) { one["schema"] = true; }), "Malformed Fan2X contract identity or selected fields");
    CHECK_EQ(verify([](Json& one) { one["unchanged"]["bounds"].erase("fan.11.rpm_minimum"); }),
             "Fan2X untouched peer bounds changed or are unavailable");
    CHECK_EQ(verify([](Json& one) { one["unchanged"]["state"]["identity"]["device_id"] = 1; }),
             "Fan2X target, inventory or role mapping changed");
    CHECK_EQ(verify([](Json& one) { one = 5; }), "Unknown or malformed Fan2X contract");
    CHECK_EQ(refusal([&] { fan_bounds_family.verify({}, contract, true); }), "Fan2X observation is unavailable");
}

// ---- curves --------------------------------------------------------------------------------------------------------

TEST(fan_curve_edit_and_restore) {
    Rig rig;
    const Json changes = {{"fan_curve.3.1.level", 60}, {"fan_curve.3.0.temperature", 32.5}, {"fan_stop.3.high", 47}};
    const Json contract = rig.plan(fan_curve_family, changes);
    CHECK_EQ(contract["fan_curve.3.1.level"]["after"], 39322);
    CHECK_EQ(contract["fan_curve.3.1.level"]["output_mode"].dump(),
             R"({"coordinate":"level","selected_active":true,"selector_raw":1})");
    CHECK_EQ(contract["fan_curve.3.0.temperature"]["after"], 8320);
    CHECK_EQ(refusal([&] { fan_curve_family.validate(changes, contract); }), "accepted");
    CHECK_EQ(rig.verify(fan_curve_family, contract, true).size(), 3u);
    CHECK(refusal([&] { rig.verify(fan_curve_family, contract, false); }) != "accepted");

    rig.word(kPolicyControl, 3, 0x24 + 12 + 4, 39322);
    rig.word(kPolicyControl, 3, 0x24, 8320);
    rig.word(kPolicyControl, 3, 0x50, 47 * 256);
    CHECK_EQ(rig.verify(fan_curve_family, contract, false).size(), 3u);
    rig.word(kPolicyControl, 9, 0x24, 31 * 256);
    CHECK_EQ(refusal([&] { rig.verify(fan_curve_family, contract, false); }),
             "Fan-policy untouched peer metadata changed");
}

TEST(fan_curve_refusals) {
    Rig rig;
    const auto plan = [&](const Json& changes) { return refusal([&] { rig.plan(fan_curve_family, changes); }); };
    CHECK_EQ(plan({{"fan_curve.3.1.temperature", 30}}),
             "Fan curve temperatures must rise strictly and level/RPM cannot decrease");
    CHECK_EQ(plan({{"fan_curve.3.0.level", 20}}),
             "Fan curve coordinate must remain inside every routed cooler's bounds");
    CHECK_EQ(plan({{"fan_stop.3.low", 45}}), "Fan-stop temperatures must remain strictly ordered");
    CHECK_EQ(plan({{"fan_curve.3.1.temperature", 60.01}}), "Fan-policy temperature must use steps of 1/32 C");
    CHECK_EQ(plan({{"fan_curve.3.1.temperature", 111}}), "Fan-policy temperature is outside the understood range");
    CHECK(contains(plan({{"fan_curve.3.1.level", 60}, {"fan.zero_rpm", true}}), "apply those separately"));
    CHECK(contains(plan({{"fan_stop.16.low", 41}}), "no understood runtime values"));
    CHECK(rig.plan(fan_curve_family, {{"fan.zero_rpm", false}}).empty());

    // The cooler runs by RPM while the policy commands a duty.
    *rig.at(kCoolerInfo, 2, 0xE) = 2;
    CHECK_EQ(plan({{"fan_curve.3.1.level", 60}}), "Fan-policy output mode and routed cooler mode disagree");
    CHECK_EQ(plan({{"fan_curve.3.1.temperature", 61}}), "accepted");
    *rig.at(kPolicyInfo, 3, 5) = 1;
    CHECK(contains(plan({{"fan_curve.3.1.temperature", 61}}), "policy identity or mode differ"));
    rig.image.inspection["fan_policy_binding"]["policies"][0]["flags"] = 6 | 8;
    CHECK(contains(plan({{"fan_curve.3.2.temperature", 91}}), "its stored temperature is ignored"));
}

TEST(fan_curve_reads_without_routes_but_does_not_edit) {
    Rig rig;
    rig.rm_status[kRoutes.command] = 0x56;
    const Json observation = fan_curve_family.read(rig.card.gpu);
    CHECK_EQ(observation["routing_available"], false);
    CHECK_EQ(observation["entries"].size(), 2u);
    CHECK(observation["cooler_error"].is_null());
    CHECK_EQ(refusal([&] { rig.plan(fan_curve_family, {{"fan_curve.3.1.level", 60}}); }),
             "Fan-policy layout or routing is unavailable");
    rig.rm_status[kCoolerInfo.command] = 0x1F;
    CHECK(fan_curve_family.read(rig.card.gpu)["cooler"].is_null());
}

TEST(fan_curve_receipts_are_hostile_input) {
    Rig rig;
    const Json changes = {{"fan_curve.3.1.level", 60}};
    const Json contract = rig.plan(fan_curve_family, changes);
    const auto validate = [&](const std::function<void(Json&)>& tamper) {
        Json saved = contract;
        tamper(saved["fan_curve.3.1.level"]);
        return refusal([&] { fan_curve_family.validate(changes, saved); });
    };
    CHECK_EQ(validate([](Json&) {}), "accepted");
    CHECK_EQ(validate([](Json& one) { one["after"] = 39321; }),
             "Fan-policy receipt identity or requested value differs");
    CHECK_EQ(validate([](Json& one) { one["before"] = 32769; }),
             "Fan-policy receipt value does not match its BIOS encoding");
    CHECK_EQ(validate([](Json& one) { one["unchanged"]["values"].erase("fan_stop.9.low"); }),
             "Fan-policy receipt omits understood peer values");
    CHECK_EQ(validate([](Json& one) { one["unchanged"]["state"]["policy_rows"][0]["index"] = 1000; }),
             "Receipt policy contains invalid or duplicate indices");
    CHECK_EQ(validate([](Json& one) { one["unchanged"]["state"]["routing_rows"][0]["policy_mask_a"] = 0; }),
             "Fan-policy receipt selects an unrouted policy");
    CHECK_EQ(validate([](Json& one) { one["unchanged"]["cooler"]["bounds"].clear(); }),
             "Selected fan-curve coordinate has unavailable cooler bounds");
    CHECK_EQ(validate([](Json& one) { one["output_mode"]["coordinate"] = "rpm"; }),
             "Fan-policy receipt output-coordinate binding differs");
    CHECK_EQ(refusal([&] { fan_curve_family.validate(changes, Json::object()); }),
             "Fan-policy receipt does not match the selected fields");
}

// ---- zero RPM ---------------------------------------------------------------------------------------------------------

TEST(fan_stop_edit_and_restore) {
    Rig rig;
    const Json changes = {{"fan.zero_rpm", false}};
    const Json contract = rig.plan(fan_stop_family, changes);
    CHECK_EQ(contract["fan.zero_rpm"]["affected_indices"].dump(), "[3,9]");
    CHECK_EQ(contract["fan.zero_rpm"]["platform_support_before"], "validated_by_loaded_support");
    fan_stop_family.validate(changes, contract);
    fan_stop_family.validate_image(rig.image, changes, contract);
    CHECK_EQ(rig.verify(fan_stop_family, contract, true).size(), 1u);
    for (const int policy : kPolicies)
        *rig.at(kPolicyInfo, policy, 14) = *rig.at(kPolicyInfo, policy, 15) = *rig.at(kPolicyControl, policy, 0x48) = 0;
    CHECK_EQ(rig.verify(fan_stop_family, contract, false).size(), 1u);
    // Bytes nobody understands are part of the expected state.
    *rig.at(kPolicyControl, 9, 0x20) = 1;
    CHECK(contains(refusal([&] { rig.verify(fan_stop_family, contract, false); }), "opaque peer bytes differ"));
}

TEST(fan_stop_refusals) {
    Rig rig(false);
    const auto plan = [&](const Json& changes) { return refusal([&] { rig.plan(fan_stop_family, changes); }); };
    const Json enable = {{"fan.zero_rpm", true}};
    const Json contract = rig.plan(fan_stop_family, enable);
    CHECK_EQ(contract["fan.zero_rpm"]["platform_support_before"], "not_observed");
    CHECK_EQ(plan({{"fan.zero_rpm", 2}}), "Global fan stop requires a boolean");
    CHECK_EQ(plan({{"fan.zero_rpm", true}, {"fan_stop.3.low", 41}}),
             "Apply global fan stop separately from other fan settings");
    rig.word(kPolicyControl, 9, 0x5C, 0);
    CHECK(contains(plan(enable), "ancillary values on every affected policy"));
    rig.word(kPolicyControl, 9, 0x5C, 1);
    rig.field("fan.zero_rpm")["policy_indices"] = {3};
    CHECK_EQ(plan(enable), "Global fan-stop ownership or cooler role map differs");
    rig.field("fan.zero_rpm")["policy_indices"] = kPolicies;
    rig.field("fan_curve.9.1.level")["current"] = 51;
    CHECK(contains(plan(enable), "differs from the decoded BIOS value"));
}

TEST(fan_stop_receipts_change_only_the_flags) {
    Rig rig;
    const Json changes = {{"fan.zero_rpm", false}};
    Json saved = rig.plan(fan_stop_family, changes);
    rig.field("fan.zero_rpm")["policy_indices"] = {3};
    CHECK_EQ(refusal([&] { fan_stop_family.validate_image(rig.image, changes, saved); }),
             "Saved zero-RPM contract omits an affected BIOS policy");
    std::string control = saved["fan.zero_rpm"]["after_state"]["raw"]["policy_control"];
    control[2 * (kPolicyControl.first + 3 * kPolicyControl.stride + 0x20)] = '1';
    saved["fan.zero_rpm"]["after_state"]["raw"]["policy_control"] = control;
    CHECK(contains(refusal([&] { fan_stop_family.validate(changes, saved); }), "beyond its exact"));
    saved["fan.zero_rpm"]["after_state"]["raw"]["policy_control"] = "00";
    CHECK(contains(refusal([&] { fan_stop_family.validate(changes, saved); }), "cannot be decoded"));
}

TEST(fan_stop_read_takes_a_second_look) {
    Rig rig;
    int reads = 0, live_changes = 1;
    rig.before_reply = [&](std::uint32_t command) {
        if (command == kPolicyControl.command && reads++ < live_changes) ++*rig.at(kPolicyControl, 3, 0x20);
    };
    fan_stop_family.read(rig.card.gpu);
    CHECK_EQ(reads, 2);
    reads = 0, live_changes = 2;
    fan_stop_family.read(rig.card.gpu);
    CHECK_EQ(reads, 4);
    reads = 0, live_changes = 100;
    CHECK_EQ(refusal([&] { fan_stop_family.read(rig.card.gpu); }),
             "Fan-stop raw configuration changed between reads");
    CHECK_EQ(reads, 4);
}
