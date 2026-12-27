// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "overrides/model_inputs.h"

#include <cstring>
#include <functional>

#include "fake_driver.h"
#include "test.h"

using namespace druta::ui::overrides;

namespace {

constexpr const char *kSpeedo = "RMHwSpeedoOverride", *kIddq = "RmPmgrIddqNvvddOverride";
constexpr std::size_t kInfoSize = 0x2B9568, kInfoRow = 0x2BC0, kControlSize = 0x9FC8, kControlRow = 0xA0;

// The driver's variable table: a Speedo fuse (17), an IDDQ fuse (31) and a variable of another type (200).
struct Rig {
    fake::Card card;
    Bytes info = Bytes(kInfoSize), control = Bytes(kControlSize);
    int failures = 0, status = -1, reads = 0;

    Rig() {
        fuse(17, 0x00, 0x01, 2000, 1800, 2200);
        fuse(31, 0x18, 0x03, 19000, 0, 1000000);
        type(200, 79);
        serve(0xB9DA41D6, 0x2F9568, info);
        serve(0x5D387298, 0x29FC8, control);
        card.open();
    }
    void serve(std::uint32_t id, std::uint32_t version, const Bytes& packet) {
        card.nvapi[id] = fake::bind<int(void*, void*)>([this, version, &packet](void*, void* data) {
            ++reads;
            std::uint32_t asked = 0;
            std::memcpy(&asked, data, sizeof(asked));
            if (asked != version) return -9;
            if (failures && failures--) return status;
            std::memcpy(static_cast<char*>(data) + 4, packet.data() + 4, packet.size() - 4);
            return 0;
        });
    }
    void type(int index, std::uint32_t value) {
        info[4 + index / 8] |= 1 << index % 8;
        control[4 + index / 8] |= 1 << index % 8;
        put32(info, index * kInfoRow + 0x128, value);
        put32(control, index * kControlRow + 0x68, value);
    }
    void fuse(int index, std::uint8_t id, std::uint8_t version_field, std::uint32_t value, float low, float high) {
        const std::size_t row = index * kInfoRow;
        type(index, 13);
        put_f32(control, index * kControlRow + 0x6C, low);
        put_f32(control, index * kControlRow + 0x70, high);
        info[row + 0x77C] = id;
        info[row + 0x77D] = version_field;
        info[row + 0x260] = 1;  // ready
        put32(info, row + 0x24C, value);
        put32(info, row + 0x268, value);
        evaluated(index, value);
    }
    void evaluated(int index, std::uint32_t value) {
        put32(info, index * kInfoRow + 0x244, value);
        put32(info, index * kInfoRow + 0x264, value);
    }
    // What the driver evaluates after a restart with this registry value.
    void substitute(int index, std::uint32_t value) {
        evaluated(index, value);
        put32(info, index * kInfoRow + 0x258, value);
        info[index * kInfoRow + 0x25C] = 1;
    }
    Json read() { return read_model_inputs(card.gpu); }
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

TEST(model_input_edit_and_restore) {
    Rig rig;
    const Json before = rig.read(), changes{{kSpeedo, 2100}};
    CHECK_EQ(before["variables"].size(), 3u);
    CHECK_EQ(before["inputs"].size(), 2u);
    CHECK_EQ(model_input(before, kSpeedo)["label"].get<std::string>(), "Speedo");

    // The value replaces an existing spelling of its name; everything else stays.
    const Json other{{"type", 3}, {"value", "00ff"}},
               state{{"rmhwspeedooverride", {{"type", 4}, {"value", 1900}}}, {"Other", other}};
    const Json wanted = compose_model_inputs(state, changes, before);
    CHECK_EQ(wanted.size(), 2u);
    CHECK_EQ(wanted["rmhwspeedooverride"].dump(), R"({"type":4,"value":2100})");
    CHECK(wanted["Other"] == other);

    const Json receipt{{"named_changes", changes}, {"model_contracts", {{kSpeedo, model_input(before, kSpeedo)}}}};
    CHECK_EQ(verify_named_inputs(before, receipt, true).size(), 1u);
    CHECK_EQ(refusal([&] { verify_named_inputs(before, receipt, false); }),
             "RMHwSpeedoOverride: active driver readback differs from the registry request");
    rig.substitute(17, 2100);
    CHECK_EQ(verify_named_inputs(rig.read(), receipt, false).size(), 1u);
    CHECK(refusal([&] { verify_named_inputs(rig.read(), receipt, true); }) != "accepted");
    put32(rig.info, 17 * kInfoRow + 0x24C, 2001);  // another chip's fuse
    put32(rig.info, 17 * kInfoRow + 0x268, 2001);
    CHECK_EQ(refusal([&] { verify_named_inputs(rig.read(), receipt, false); }),
             "RMHwSpeedoOverride: model-input identity or hardware data changed");
}

TEST(model_input_iddq_keeps_every_peer) {
    Rig rig;
    const Json before = rig.read(), changes{{kIddq, 19500}};
    const Json contract = model_input_contract(before, changes), receipt{{"model_peer_contracts", contract}};
    validate_model_input_contract(changes, contract);
    CHECK_EQ(verify_named_inputs(before, receipt, true).size(), 1u);
    rig.substitute(31, 19500);
    CHECK_EQ(verify_named_inputs(rig.read(), receipt, false).size(), 1u);

    const char* differs = "Evaluated model input, stored override or preserved peer metadata differs";
    ++rig.info[200 * kInfoRow + 0x900];  // a byte of a variable nobody selected
    CHECK_EQ(refusal([&] { verify_named_inputs(rig.read(), receipt, false); }), differs);
    --rig.info[200 * kInfoRow + 0x900];
    rig.substitute(17, 2100);
    CHECK_EQ(refusal([&] { verify_named_inputs(rig.read(), receipt, false); }), differs);

    Json tampered = contract;
    tampered["after"]["inputs"][0]["default"] = 1;
    CHECK_EQ(refusal([&] { validate_model_input_contract(changes, tampered); }),
             "Saved model-input request changes unselected metadata");
    CHECK_EQ(refusal([&] { validate_model_input_contract({{kIddq, 19501}}, contract); }),
             "Saved model-input selections disagree with the requested changes");
}

TEST(model_input_refusals) {
    Rig rig;
    const auto compose = [&](const Json& changes) {
        return refusal([&] { compose_model_inputs(Json::object(), changes, rig.read()); });
    };
    const char* range = "RMHwSpeedoOverride: request must be an integer within the reported model-input range";
    CHECK_EQ(compose({{kSpeedo, 2201}}), range);
    CHECK_EQ(compose({{kSpeedo, 2100.0}}), range);
    CHECK_EQ(compose({{"RmUnknown", 1}}), "An unvalidated named registry control was selected");
    CHECK_EQ(compose(Json::object()), "An unvalidated named registry control was selected");
    CHECK_EQ(compose({{"RMHwSpeedo1Override", 2000}}),
             "RMHwSpeedo1Override: a unique, ready unsigned model input is required");
    rig.control[31 * kControlRow + 0x94] = 1;
    CHECK_EQ(compose({{kIddq, 19500}}), "RmPmgrIddqNvvddOverride: a runtime control override is already present");
    rig.info[17 * kInfoRow + 0x260] = 0;
    CHECK_EQ(compose({{kSpeedo, 2100}}), "RMHwSpeedoOverride: a unique, ready unsigned model input is required");
}

TEST(model_input_pending_registry_value) {
    Rig rig;
    const Json stored{{kSpeedo, {{"type", 4}, {"value", 2100}}}};
    const char* pending =
        "RMHwSpeedoOverride: registry and active model input disagree; reconcile pending settings first";
    const auto check = [&](const Json& state) {
        return refusal([&] { validate_existing_model_inputs(state, rig.read()); });
    };
    CHECK_EQ(check(Json::object()), "accepted");
    CHECK_EQ(check(stored), pending);  // a restart would activate it
    rig.substitute(17, 2100);
    CHECK_EQ(check(stored), "accepted");
    CHECK_EQ(check(Json::object()), pending);  // removed, but still active
    CHECK_EQ(check({{kSpeedo, {{"type", 1}, {"value", 2100}}}}), pending);
}

TEST(model_input_unknown_rows_stay_apart) {
    Rig rig;
    rig.fuse(40, 0x77, 0x01, 1, 0, 1);     // a fuse without a known name
    rig.fuse(41, 0x10, 0x01, 1000, 0, 1);
    rig.info[41 * kInfoRow + 0x25C] = 2;   // Speedo 1 with a flag that is not understood
    const Json vfe = rig.read();
    CHECK_EQ(vfe["inputs"].size(), 2u);
    REQUIRE(vfe["issues"].size() == 2);
    CHECK_EQ(vfe["issues"][0]["reason"].get<std::string>(), "Unknown sensed-fuse selector (119, 1)");
    CHECK_EQ(vfe["issues"][1]["registry_name"].get<std::string>(), "RMHwSpeedo1Override");
    CHECK_EQ(model_input(vfe, kSpeedo)["active"].get<int>(), 2000);

    rig.fuse(42, 0x00, 0x01, 2000, 1800, 2200);  // a second Speedo: neither can be named
    CHECK_EQ(refusal([&] { model_input(rig.read(), kSpeedo); }),
             "RMHwSpeedoOverride: a unique, ready unsigned model input is required");
}

TEST(model_input_reading) {
    Rig rig;
    rig.failures = 1;
    CHECK_EQ(rig.read()["inputs"].size(), 2u);
    CHECK_EQ(rig.reads, 3);
    rig.failures = 2;
    CHECK_EQ(refusal([&] { rig.read(); }), "VFE getter returned NVAPI status -1");
    rig.failures = 1;
    rig.status = -9;  // the driver does not know this structure: no second attempt
    rig.reads = 0;
    CHECK_EQ(refusal([&] { rig.read(); }), "VFE getter returned NVAPI status -9");
    CHECK_EQ(rig.reads, 1);
    rig.control[4] ^= 1;
    CHECK_EQ(refusal([&] { rig.read(); }), "VFE info and control variable masks disagree");
    rig.card.nvapi.erase(0x5D387298);
    CHECK_EQ(refusal([&] { rig.read(); }), "VFE variable getter exports are unavailable");
}
