// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Power limits, linked currents and relationship weights over one synthetic policy table: policy 3 is of the
// class whose maximum GB20x rebuilds, policy 7 (mW) is linked to policy 9 (mA) by relationship 2.
#include "overrides/power.h"

#include <cstring>
#include <functional>

#include "rm_fixture.h"

using namespace druta::ui::overrides;
using Word = std::uint32_t;

namespace {

constexpr int kTableAt = 1000, kHeader = 0x38, kStride = 0x66, kCount = 10,
              kRelationsAt = kTableAt + kHeader + kCount * kStride;

struct BiosPolicy {
    int index, vbios_type, runtime_type, channel;
    const char* units;
    std::vector<int> limits;
};
Json word_field(const std::string& key, const char* units, const char* encoding, int width, int scale, int offset) {
    return {{"key", key}, {"units", units}, {"capability", "editable"}, {"encoding", encoding}, {"width", width},
            {"scale", scale}, {"mask", nullptr}, {"offsets", {offset}}};
}
Image image() {
    Json fields = Json::array();
    for (const BiosPolicy& policy : {BiosPolicy{3, 7, 18, 4, "mA", {7000, 99000, 500000}},
                                     {7, 13, 32, 5, "mW", {1, 500000, 900000}},
                                     {9, 11, 30, 19, "mA", {5000, 50000, 90000}}}) {
        int at = kTableAt + kHeader + policy.index * kStride + 13;
        for (std::size_t i = 0; i < 3; ++i, at += 4) {
            const char* role = i == 0 ? ".minimum" : i == 1 ? ".default" : ".maximum";
            Json field = word_field("power." + std::to_string(policy.index) + role, policy.units, "I", 4, 1, at);
            field.update({{"policy", policy.index}, {"policy_type", policy.vbios_type}, {"channel", policy.channel},
                          {"current", policy.limits[i]},
                          {"runtime_binding", {{"policy_index", policy.index}, {"vbios_type", policy.vbios_type},
                                               {"runtime_type", policy.runtime_type}, {"channel", policy.channel},
                                               {"units", policy.units}}}});
            fields.push_back(field);
        }
    }
    const int relation = kRelationsAt + 2 * 18;
    Json linked = word_field("power.7.linked_current", "mA", "I", 4, 1, kTableAt + kHeader + 7 * kStride + 61);
    linked.update({{"policy", 7}, {"current", 45000}, {"linked_policy", 9}, {"linked_relationship", 2},
                   {"linked_relationship_offset", relation},
                   {"relationship_binding", {{"kind", 1}, {"stride", 18}, {"count", 4}, {"offset", relation},
                                             {"target_policy", 9}, {"parameter_u16", 4096}}}});
    Json weight = word_field("power_relationship.2.weight", "multiplier", "H", 2, 4096, relation + 2);
    weight.update({{"current", 1.0}, {"raw", 4096}, {"relationship_index", 2}, {"relationship_kind", 1},
                   {"relationship_stride", 18}, {"relationship_count", 4}, {"relationship_offset", relation},
                   {"target_policy", 9}});
    fields.push_back(linked);
    fields.push_back(weight);
    return {{}, {{"tables", {{{"name", "power"}, {"offset", kTableAt}, {"version", 0x40}, {"header_size", kHeader},
                              {"stride", kStride}, {"count", kCount}, {"size", kRelationsAt - kTableAt}}}},
                 {"fields", fields}}};
}
Json& field(Image& target, const std::string& key) {
    for (Json& one : target.inspection["fields"])
        if (one["key"] == key) return one;
    std::abort();
}

// The driver's table built from that image. Changing a member is what a restart with another image does.
struct Rig {
    fake::Card card;
    fake::RmDriver driver{card, fake::policy_abi("modern"),
                          {{3, {18, 4, 1, 7000, 99000, 99000}},
                           {7, {32, 5, 0, 1, 500000, 900000}},
                           {9, {30, 19, 1, 5000, 50000, 90000}}}};
    Word implementation = 3;
    int arch_failures = 0;
    std::optional<float> sent;  // the linked current the PMU holds; unset: the cached one

    Rig() {
        card.set_nvml_architecture(10);
        card.nvapi[0xD8265D24] = fake::bind<int(void*, void*)>([this](void*, void* data) {
            if (arch_failures && arch_failures--) return -1;
            const Word values[] = {0x1B0, implementation, 0xA1};
            std::memcpy(static_cast<char*>(data) + 4, values, sizeof(values));
            return 0;
        });
        driver.info_fill[at(0xCC, 7, 0x104, 0x34)] = 2 | 2 << 16;
        driver.info_fill[0x41CC / 4] = 1 << 2;  // the relationship mask
        relation(0) = 9 << 8;                   // type 0, target 9
        weight(4096);
        cached(45000);
        driver.faults[{fake::kStatus, fake::RmDriver::kEvery}].reply = [this](Word* words) {
            const float value = sent.value_or(static_cast<float>(cached_word()));
            std::memcpy(&words[17 + at(0x9C, 7, 0x1730, 0x148)], &value, 4);
        };
        card.open();
    }
    static std::size_t at(Word base, Word row, Word stride, Word offset) { return (base + row * stride + offset) / 4; }
    Word& relation(Word offset) { return driver.info_fill[at(0x41D0, 2, 0x24, offset)]; }
    void weight(Word raw) { relation(4) = raw << 16 | 0xBEEF; }
    Word& cached_word() { return driver.control_fill[at(0x14, 7, 0xC4, 0x28)]; }
    void cached(Word ma) { cached_word() = ma; }

    Json read(const Family& family) { return family.read(card.gpu); }
    Json plan(const Family& family, const Json& changes, const Image& bios = image()) {
        return family.plan(card.gpu, bios, changes);
    }
    std::size_t verify(const Family& family, const Json& contract, bool restore) {
        return family.verify(read(family), contract, restore).size();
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

}  // namespace

// ---- limits -------------------------------------------------------------------------------------------

TEST(power_limit_edit_and_restore) {
    Rig rig;
    const Family& family = power_policy_family;
    const Json changes{{"power.9.maximum", 95000}, {"power.9.default", 60000}, {"clock.7.maximum", 1}};
    const Json contract = rig.plan(family, changes);
    REQUIRE(contract.size() == 2);
    const Json& entry = contract["power.9.maximum"];
    CHECK_EQ(entry["mode"].get<std::string>(), "native");
    CHECK_EQ(entry["before"].get<int>(), 90000);
    CHECK_EQ(entry["after_bounds"].dump(), R"({"default":60000,"maximum":95000,"minimum":5000})");
    family.validate(changes, contract);
    CHECK_EQ(rig.verify(family, contract, true), 2u);
    CHECK(refusal([&] { rig.verify(family, contract, false); }) != "accepted");

    rig.driver.policies[9].standard = 60000;
    rig.driver.policies[9].maximum = 95000;
    CHECK_EQ(rig.verify(family, contract, false), 2u);
    CHECK(refusal([&] { rig.verify(family, contract, true); }) != "accepted");
    rig.driver.policies[7].maximum = 800000;  // a policy that was not edited
    CHECK_EQ(refusal([&] { rig.verify(family, contract, false); }),
             "power.9.default: unselected policy 7 metadata changed");
    CHECK(rig.plan(family, {{"clock.7.maximum", 1}}).empty());
}

TEST(power_limit_rated_maximum) {
    Rig rig;
    const Family& family = power_policy_family;
    rig.arch_failures = 1;  // both structure versions of one attempt
    const Json contract = rig.plan(family, {{"power.3.default", 101000}});
    const Json& entry = contract["power.3.default"];
    CHECK_EQ(entry["mode"].get<std::string>(), "rated-maximum");
    CHECK_EQ(entry["after_bounds"].dump(), R"({"default":101000,"maximum":101000,"minimum":7000})");
    CHECK_EQ(entry["rom_after_bounds"]["maximum"].get<int>(), 500000);
    CHECK(refusal([&] { rig.plan(family, {{"power.3.maximum", 510000}}); })
              .find("edit power.3.default to change the active ceiling") != std::string::npos);
    rig.driver.policies[3].standard = rig.driver.policies[3].maximum = 101000;
    CHECK_EQ(rig.verify(family, contract, false), 1u);
}

TEST(power_limit_other_chip_families) {
    Rig rig;
    const Json change{{"power.3.default", 101000}};
    rig.implementation = 4;  // not GB20x: the driver keeps the BIOS maximum
    CHECK_EQ(refusal([&] { rig.plan(power_policy_family, change); }),
             "power.3.default: driver adapts the BIOS limits outside the understood mapping");
    rig.driver.policies[3].maximum = 500000;
    CHECK_EQ(rig.plan(power_policy_family, change)["power.3.default"]["mode"].get<std::string>(), "native");
    rig.arch_failures = 100;
    CHECK_EQ(refusal([&] { rig.plan(power_policy_family, change); }),
             "Blackwell implementation metadata could not be read; refresh and retry");
    // A policy of another class does not need the chip family.
    CHECK_EQ(rig.plan(power_policy_family, {{"power.9.default", 60000}}).size(), 1u);
}

TEST(power_limit_refusals) {
    Rig rig;
    const Family& family = power_policy_family;
    const auto plan = [&](const Json& changes, const Image& bios) {
        return refusal([&] { rig.plan(family, changes, bios); });
    };
    const Json change{{"power.9.default", 60000}};
    CHECK_EQ(plan({{"power.9.default", 90001}}, image()), "power.9.default: inconsistent power bounds");
    CHECK_EQ(plan({{"power.9.default", 60000.0}}, image()), "power.9.default: missing or invalid power bounds");
    CHECK_EQ(plan({{"power.9.default", nullptr}}, image()), "power.9.default: missing or invalid power bounds");
    CHECK_EQ(plan({{"power.8.default", 1}}, image()), "power.8.default: runtime policy or BIOS bounds are unavailable");
    Image bios = image();
    field(bios, "power.9.minimum")["runtime_binding"]["runtime_type"] = 31;
    CHECK_EQ(plan(change, bios), "power.9.default: BIOS-to-runtime policy class mapping is unavailable or differs");
    bios = image();
    field(bios, "power.9.minimum")["channel"] = 18;
    CHECK_EQ(plan(change, bios), "power.9.default: runtime policy identity differs from the BIOS field");
    bios = image();
    field(bios, "power.9.maximum")["current"] = 90001;
    CHECK_EQ(plan(change, bios), "power.9.default: driver adapts the BIOS limits outside the understood mapping");
    rig.driver.policies[9].control_type = 31;  // the driver's own records disagree
    CHECK_EQ(plan(change, image()), "power.9.default: runtime policy or BIOS bounds are unavailable");
}

TEST(power_limit_saved_contract) {
    Rig rig;
    const Family& family = power_policy_family;
    const Json changes{{"power.3.default", 101000}}, saved = rig.plan(family, changes);
    const auto tampered = [&](const char* pointer, const Json& value) {
        Json copy = saved;
        copy["power.3.default"][Json::json_pointer(pointer)] = value;
        return refusal([&] { family.validate(changes, copy); });
    };
    family.validate(changes, saved);
    CHECK_EQ(tampered("/schema", 3), "power.3.default: power policy contract identity is invalid");
    CHECK_EQ(tampered("/architecture/implementation", 4),
             "power.3.default: transformed policy architecture or class is invalid");
    CHECK_EQ(tampered("/after_bounds/maximum", 500000),
             "power.3.default: power policy contract projection is inconsistent");
    CHECK_EQ(refusal([&] { family.validate({{"power.3.default", 102000}}, saved); }),
             "power.3.default: requested value differs from the prepared power policy contract");
    CHECK_EQ(refusal([&] { family.validate(changes, Json::array()); }), "Saved power policy contracts are malformed");

    // Before schema 2 a contract was the selected limit and the policy's identity.
    const Json older{{"power.9.default", {{"type", 30}, {"channel", 19}, {"unit", "mA"}, {"before", 50000}}}};
    const Json rows = rig.read(family), edit{{"power.9.default", 60000}};
    CHECK_EQ(verify_power_policies(rows, edit, older, true).size(), 1u);
    CHECK_EQ(refusal([&] { verify_power_policies(rows, edit, older, false); }),
             "power.9.default: BIOS value 60000 loaded, but runtime policy reports 50000");
    rig.driver.policies[9].channel = 20;
    CHECK_EQ(refusal([&] { verify_power_policies(rig.read(family), edit, older, true); }),
             "power.9.default: runtime policy identity changed");
}

// ---- linked current -------------------------------------------------------------------------------------

TEST(linked_current_edit_and_restore) {
    Rig rig;
    const Family& family = linked_current_family;
    const Json changes{{"power.7.linked_current", 46000}}, saved = rig.plan(family, changes);
    CHECK_EQ(saved["selected"]["power.7.linked_current"]["before_ma"].get<int>(), 45000);
    family.validate(changes, saved);
    family.validate_image(image(), changes, saved);
    CHECK_EQ(rig.verify(family, saved, true), 1u);
    CHECK(refusal([&] { rig.verify(family, saved, false); }) != "accepted");

    rig.cached(46000);
    CHECK_EQ(rig.verify(family, saved, false), 1u);
    rig.sent = 45000.f;  // cached, but not what the PMU holds
    CHECK_EQ(refusal([&] { rig.verify(family, saved, false); }),
             "Linked cached request and PMU current disagree or were rounded");
    rig.sent.reset();
    ++rig.driver.control_fill.back();  // a byte nobody selected
    CHECK_EQ(refusal([&] { rig.verify(family, saved, false); }),
             "Linked-current identity or preserved INFO/CONTROL differs");
    CHECK(rig.plan(family, {{"power.9.default", 60000}}).empty());
}

TEST(linked_current_refusals) {
    Rig rig;
    const Family& family = linked_current_family;
    const auto plan = [&](const Json& value, const Image& bios = image()) {
        return refusal([&] { rig.plan(family, {{"power.7.linked_current", value}}, bios); });
    };
    CHECK_EQ(plan(45000.5), "Linked current requires whole milliamps");
    CHECK_EQ(plan(16777217), "Linked current needs positive, exactly float32-representable milliamps");
    CHECK_EQ(plan(90001), "Linked current lies outside the resolved target policy bounds");
    CHECK_EQ(refusal([&] { rig.plan(family, {{"power.7.linked_current", 46000}, {"power.9.default", 60000}}); }),
             "Apply linked-current edits separately from other BIOS fields");
    Image bios = image();
    field(bios, "power.7.linked_current")["offsets"][0] = 1776;
    CHECK_EQ(plan(46000, bios), "Linked-current BIOS field encoding differs");
    bios = image();
    field(bios, "power.7.linked_current")["relationship_binding"]["kind"] = 2;
    CHECK_EQ(plan(46000, bios), "Linked current requires an understood kind1 relationship");
    bios = image();
    field(bios, "power.7.linked_current")["current"] = 44000;
    CHECK_EQ(plan(46000, bios), "Loaded linked current differs from its captured BIOS value");
    rig.driver.policies[9].maximum = 80000;
    CHECK_EQ(plan(46000), "Loaded policy channel or limits differ from the BIOS binding");

    rig.driver.policies[9].maximum = 90000;
    const Json changes{{"power.7.linked_current", 46000}};
    Json saved = rig.plan(family, changes);
    std::string control = saved["after_control_hex"];
    control.back() = control.back() == '0' ? '1' : '0';
    saved["after_control_hex"] = control;
    CHECK_EQ(refusal([&] { family.validate(changes, saved); }),
             "Linked-current projection changes an unselected CONTROL byte");
}

// ---- relationship weights ---------------------------------------------------------------------------------

TEST(power_weight_edit_and_restore) {
    Rig rig;
    const Family& family = power_weight_family;
    const Json changes{{"power_relationship.2.weight", 1.25}}, saved = rig.plan(family, changes);
    CHECK_EQ(saved["selected"]["power_relationship.2.weight"]["after_raw"].get<int>(), 5120);
    family.validate(changes, saved);
    family.validate_image(image(), changes, saved);
    CHECK_EQ(rig.verify(family, saved, true), 1u);
    CHECK_EQ(refusal([&] { rig.verify(family, saved, false); }), "Unselected INFO bytes or selected weight differ");

    rig.weight(5120);
    CHECK_EQ(rig.verify(family, saved, false), 1u);
    ++rig.driver.info_fill.back();
    CHECK_EQ(refusal([&] { rig.verify(family, saved, false); }), "Unselected INFO bytes or selected weight differ");
}

TEST(power_weight_refusals) {
    Rig rig;
    const Family& family = power_weight_family;
    const auto plan = [&](const Json& changes, const Image& bios = image()) {
        return refusal([&] { rig.plan(family, changes, bios); });
    };
    const Json change{{"power_relationship.2.weight", 1.25}};
    const char* inexact = "Relationship weight must be exactly representable as unsigned Q4.12";
    CHECK_EQ(plan({{"power_relationship.2.weight", 1.1}}), inexact);
    CHECK_EQ(plan({{"power_relationship.2.weight", 16}}), inexact);
    CHECK_EQ(plan({{"power_relationship.02.weight", 1}}), "Malformed relationship weight key");
    CHECK_EQ(plan({{"power_relationship.2.weight", 1}, {"power.9.default", 1}}),
             "Apply relationship weights separately from other BIOS fields");
    Image bios = image();
    field(bios, "power_relationship.2.weight")["relationship_kind"] = 2;
    CHECK_EQ(plan(change, bios), "Relationship BIOS geometry or encoding differs");
    const char* differs = "Loaded relationship or target metadata differs from BIOS";
    rig.weight(4095);
    CHECK_EQ(plan(change), differs);
    rig.weight(4096);
    rig.driver.policies[9].maximum = 80000;
    CHECK_EQ(plan(change), differs);

    // The editor shows such a weight, but read-only and with the reason.
    bios = image();
    CHECK_EQ(annotate_power_weights(rig.card.gpu, bios.inspection), "");
    CHECK_EQ(field(bios, "power_relationship.2.weight")["capability"].get<std::string>(), "read-only");
    CHECK_EQ(field(bios, "power_relationship.2.weight")["reason"].get<std::string>(), differs);
    CHECK_EQ(field(bios, "power.9.default")["capability"].get<std::string>(), "editable");
    rig.driver.policies[9].maximum = 90000;
    bios = image();
    CHECK_EQ(annotate_power_weights(rig.card.gpu, bios.inspection), "");
    CHECK_EQ(field(bios, "power_relationship.2.weight")["capability"].get<std::string>(), "editable");
}

TEST(power_weight_policy_references) {
    Bytes packet(20512);
    CHECK_EQ(refusal([] { relationship_info(Bytes(20508)); }), "The policy INFO packet is invalid or incomplete.");
    const auto row = [&](Word index, std::uint8_t type) {
        const std::size_t at = 0xCC + index * 0x104;
        put32(packet, 4, u32(packet, 4) | 1u << index);
        packet[at] = 0x40;
        packet[at + 4] = type;
        return at;
    };
    put32(packet, 0x41CC, 0b11);
    packet[0x41D0 + 1] = 1;            // relationship 0 names policy 1
    packet[0x41D0 + 0x24 + 1] = 6;     // relationship 1 names a policy the table lacks
    const std::size_t board = row(0, 0), range = row(1, 33);
    packet[board + 0xB9] = 1;          // sums relationships 0 to 0
    put32(packet, range + 0x34, 1u << 16);  // 0 to 1
    const Json info = relationship_info(packet);
    CHECK(info["source_references"][0]["available"] == true);
    CHECK_EQ(info["source_references"][0]["relationships"].dump(), "[0]");
    CHECK_EQ(info["relationships"][1]["target_reason"].get<std::string>(),
             "The target policy is absent from the INFO mask.");
    CHECK_EQ(info["range_references"][0]["reason"].get<std::string>(),
             "A referenced relationship or target is unavailable.");
}

// ---- reading ----------------------------------------------------------------------------------------------

TEST(policy_table_reads_recover_once) {
    for (const Family* family : {&linked_current_family, &power_weight_family}) {
        Rig rig;
        const Json steady = rig.read(*family);
        CHECK_EQ(steady["identity"]["architecture"].get<int>(), 10);
        // One table rebuild between two reads settles in the next pair.
        const std::size_t next = rig.driver.count(fake::kInfo) + 1;
        rig.driver.faults[{fake::kInfo, next}].change = [&] { ++rig.driver.info_fill.back(); };
        CHECK(rig.read(*family)["info_hex"] != steady["info_hex"]);
        // A table that never settles is refused.
        rig.driver.faults[{fake::kInfo, fake::RmDriver::kEvery}].change = [&] { ++rig.driver.info_fill.back(); };
        CHECK(refusal([&] { rig.read(*family); }).find("changed between") != std::string::npos);
    }
}

TEST(policy_table_other_layouts) {
    // The driver's shorter table has no understood linked-current or relationship records.
    fake::Card card;
    fake::RmDriver driver{card, fake::policy_abi("turing"), {{9, {30, 19, 1, 5000, 50000, 90000}}}};
    card.set_nvml_architecture(6);
    card.open();
    CHECK(refusal([&] { linked_current_family.read(card.gpu); }) != "accepted");
    CHECK_EQ(refusal([&] { power_weight_family.read(card.gpu); }),
             "The policy INFO geometry or command is not understood.");
    CHECK_EQ(power_policy_family.read(card.gpu).size(), 1u);
}
