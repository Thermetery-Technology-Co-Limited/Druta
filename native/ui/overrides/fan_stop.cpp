// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The zero-RPM switch. The BIOS keeps a support and a default flag per policy;
// the loaded policies show both and the current state. When none is enabled yet,
// whether the platform supports stopping is unknown until the driver has
// accepted the edit, and the receipt says so.
#include "fans.h"

#include <algorithm>

namespace druta::ui::overrides {
namespace {

using namespace fans;

constexpr const char* kKey = "fan.zero_rpm";
struct Named {
    const char* name;
    const Packet& packet;
};
constexpr Named kPackets[] = {{"policy_info", kPolicyInfo},
                              {"policy_control", kPolicyControl},
                              {"routes", kRoutes},
                              {"cooler_info", kCoolerInfo},
                              {"cooler_control", kCoolerControl}};
// Offsets of the support, default and current flags in a policy's INFO and CONTROL rows.
constexpr std::size_t kSupport = 14, kDefault = 15, kCurrent = 0x48;
// CONTROL words that a stop needs when the policy does not select its own (255).
constexpr std::size_t kAncillary = 0x54;

const Json& layout() {
    static const Json value = [] {
        Json packets;
        for (const Named& one : kPackets)
            packets[one.name] = {{"command", command_name(one.packet)}, {"bytes", one.packet.bytes}};
        return Json{{"group", "fan_stop_global"}, {"capacity", kCapacity}, {"packets", std::move(packets)}};
    }();
    return value;
}

bool boolean(const Json& value) {
    require(value.is_boolean() || integer_in(value, 0, 1), "Global fan stop requires a boolean");
    return value == true || value == 1;
}
bool selected(const Json& changes) {
    require(changes.is_object(), "Fan-stop changes must be a mapping");
    if (!changes.contains(kKey)) return false;
    boolean(changes[kKey]);
    for (const auto& [key, value] : changes.items())
        require(key == kKey || (key.rfind("fan.", 0) != 0 && key.rfind("fan_stop.", 0) != 0 &&
                                key.rfind("fan_curve.", 0) != 0),
                "Apply global fan stop separately from other fan settings");
    return true;
}
std::vector<int> affected(const Json& value) {
    std::vector<int> indices;
    require(value.is_array() && !value.empty(), "Global fan-stop affected policy inventory is invalid");
    for (const Json& index : value) {
        require(integer_in(index, 0, kCapacity - 1) && (indices.empty() || index > indices.back()),
                "Global fan-stop affected policy inventory is invalid");
        indices.push_back(index);
    }
    return indices;
}

// ---- the raw state -----------------------------------------------------------------------------------------

struct Decoded {
    Json policies, coolers;
};
Decoded decode_state(const Json& state) {
    require(has_exactly(state, {"identity", "layout", "raw"}), "Fan-stop state has invalid shape");
    require(same(state["layout"], layout()), "Fan-stop packet layout is unrecognized");
    require(state["raw"].is_object() && state["raw"].size() == std::size(kPackets),
            "Fan-stop state omits raw packet peers");
    Decoded decoded;
    try {
        require_identity(state["identity"], "Fan stop");
        const auto raw = [&](const Named& one) { return unhex(member(state["raw"], one.name), one.packet.bytes); };
        const Bytes routes = raw(kPackets[2]);
        decoded.policies = decode_policies(raw(kPackets[0]), raw(kPackets[1]), &routes);
        decoded.coolers = decode_coolers(raw(kPackets[3]), raw(kPackets[4]));
        stamp(decoded.coolers, state["identity"]);
        cooler_shape(decoded.coolers);
    } catch (const Error& error) {
        fail(std::string("Fan-stop state cannot be decoded: ") + error.what(), error.fault);
    }
    require(decoded.policies["policy_layout"] == 2 && decoded.policies["mask"] != 0,
            "Fan stop requires loaded policy layout2 and routing");
    return decoded;
}

const Json& state_of(const Json& observation) {
    require(same(member(observation, "stable_reads"), 2), "Fan stop needs two stable fresh raw reads");
    const Json& state = member(observation, "state");
    decode_state(state);
    return state;
}

Json read_once(dc_gpu* gpu) {
    const Json identity = binding(gpu);
    std::vector<Bytes> packets;
    for (const Named& one : kPackets) {
        // A CONTROL GET asks for the rows its INFO, read just before, reported.
        const bool control = &one.packet == &kPolicyControl || &one.packet == &kCoolerControl;
        packets.push_back(get(gpu, identity, one.packet, "Fan-stop", control ? u32(packets.back(), 4) : 0));
        if (&one.packet == &kPolicyInfo)
            require(u32(packets.back(), 4) != 0, "Fan-stop policy inventory is empty", Fault::unsupported);
        if (&one.packet == &kPolicyInfo || &one.packet == &kCoolerInfo)
            require(u32(packets.back(), 4) >> kCapacity == 0, "Fan-stop inventory is out of bounds", Fault::malformed);
    }
    Json raw;
    for (std::size_t i = 0; i < packets.size(); ++i) raw[kPackets[i].name] = hex(packets[i]);
    const Json state = {{"identity", identity}, {"layout", layout()}, {"raw", std::move(raw)}};
    decode_state(state);
    return {{"state", state}, {"stable_reads", 2}};
}
Json read_stop(dc_gpu* gpu) {
    const auto sample = [gpu] {
        return stable_read(gpu, [gpu] { return read_once(gpu); }, "Fan-stop raw configuration changed between reads");
    };
    try {
        return sample();
    } catch (const Error& error) {
        // Whole packets are compared, live words included, so one disagreement deserves a second look.
        if (error.fault != Fault::unstable) throw;
        return sample();
    }
}

// Every affected policy has all three flags equal to enabled, a route to known
// coolers and, for a transition that involves stopping, usable thresholds.
Decoded require_rows(const Json& state, const std::vector<int>& indices, bool enabled, bool stopping) {
    Decoded decoded = decode_state(state);
    const auto rows = indexed(decoded.policies["entries"], "Fan-stop policy"),
               coolers = indexed(decoded.coolers["entries"], "Fan-stop cooler");
    for (const int index : indices) {
        const auto found = rows.find(index);
        require(found != rows.end() && (*found->second)["issues"].empty(),
                "Global fan stop selects an unknown or malformed policy");
        const Json& row = *found->second;
        for (const char* flag : {"stop_support_flag_raw", "stop_default_enabled_raw", "stop_current_enabled_raw"})
            require(row[flag] == (enabled ? 1 : 0), "Global fan-stop support/default/current flags disagree");
        require(!row["routes"].empty(), "Global fan stop selects an unrouted policy");
        for (const Json& route : row["routes"]) {
            const auto cooler = coolers.find(route["cooler_index"].get<int>());
            require(cooler != coolers.end(), "Global fan-stop policy routes to an unknown cooler");
            const Json &target = *cooler->second, &type = target["type"];
            require((type == 2 || type == 3) && target["control_type"] == type && !target["client_ids"].empty(),
                    "Global fan-stop policy routes to an unknown cooler");
        }
        if (!stopping) continue;
        const Bytes ctl = unhex(row["control_hex"], kPolicyControl.stride);
        const bool ancillary = row["stop_selector_46_raw"] == 255 ||
                               (u32(ctl, kAncillary) <= u32(ctl, kAncillary + 4) && u32(ctl, kAncillary + 8) != 0);
        require(row["stop_low_q8"] <= row["stop_high_q8"] && row["stop_word_44_raw"] != 0 && ancillary,
                "Fan-stop enable requires valid thresholds and ancillary values on every affected policy");
    }
    return decoded;
}

// state with nothing but the three flags of each affected policy changed.
Json project(Json state, const std::vector<int>& indices, bool enabled) {
    Bytes info = unhex(state["raw"]["policy_info"], kPolicyInfo.bytes),
          control = unhex(state["raw"]["policy_control"], kPolicyControl.bytes);
    for (const int index : indices) {
        const std::size_t row = kPolicyInfo.first + index * kPolicyInfo.stride;
        info[row + kSupport] = info[row + kDefault] = enabled;
        control[kPolicyControl.first + index * kPolicyControl.stride + kCurrent] = enabled;
    }
    state["raw"]["policy_info"] = hex(info);
    state["raw"]["policy_control"] = hex(control);
    return state;
}

// ---- the contract ----------------------------------------------------------------------------------------------

void validate_stop(const Json& changes, const Json& saved) {
    const bool chosen = selected(changes);
    require(saved.is_object() && saved.size() == (chosen ? 1u : 0u) && saved.contains(kKey) == chosen,
            "Global fan-stop receipt does not cover the selected field");
    if (!chosen) return;
    const Json& receipt = saved[kKey];
    require(has_exactly(receipt, {"schema", "kind", "unit", "selected_fields", "affected_indices", "before", "after",
                                  "platform_support_before", "before_state", "after_state"}),
            "Malformed global fan-stop receipt");
    require(same(receipt["schema"], 1) && receipt["kind"] == "fan_stop_global" && receipt["unit"] == "bool" &&
                receipt["selected_fields"] == Json::array({kKey}) && same(receipt["after"], boolean(changes[kKey])) &&
                receipt["before"].is_boolean(),
            "Fan-stop receipt identity or requested value differs");
    const bool before = receipt["before"], after = receipt["after"];
    const std::vector<int> indices = affected(receipt["affected_indices"]);
    require(receipt["platform_support_before"] == (before ? "validated_by_loaded_support" : "not_observed"),
            "Fan-stop receipt invents platform-capability evidence");
    require_rows(receipt["before_state"], indices, before, before || after);
    require_rows(receipt["after_state"], indices, after, before || after);
    require(same(receipt["after_state"], project(receipt["before_state"], indices, after)),
            "Fan-stop receipt changes bytes beyond its exact support/default/current projection");
}
void validate_stop_image(const Image& image, const Json&, const Json& saved) {
    if (saved.contains(kKey))
        require(same(member(field_of(image.inspection, kKey), "policy_indices"),
                     member(saved[kKey], "affected_indices")),
                "Saved zero-RPM contract omits an affected BIOS policy");
}

Json plan_stop(dc_gpu* gpu, const Image& image, const Json& changes) {
    if (!selected(changes)) return Json::object();
    Json observation;
    try {
        observation = read_stop(gpu);
    } catch (const Error& error) {
        fail(std::string("Fan-stop metadata is unavailable: ") + error.what(), error.fault);
    }
    return fan_stop_contract(observation, image.inspection, changes);
}

std::vector<std::string> verify_stop(const Json& observation, const Json& saved, bool restore) {
    require(saved.is_object(), "Fan-stop contracts must be a mapping");
    if (saved.empty()) return {};
    const Json& after = member(member(saved, kKey), "after");
    require(after.is_boolean(), "Malformed fan-stop contract");
    validate_stop({{kKey, after}}, saved);
    require(same(state_of(observation), saved[kKey][restore ? "before_state" : "after_state"]),
            "Fan-stop flags, identity, routing or opaque peer bytes differ from the expected active state");
    return {kKey};
}

}  // namespace

Json fan_stop_contract(const Json& observation, const Json& inspection, const Json& changes) {
    if (!selected(changes)) return Json::object();
    const Json& state = state_of(observation);
    const Json& field = field_of(inspection, kKey);
    require(member(field, "capability") == "editable" && member(field, "units") == "bool",
            "BIOS global fan stop is not editable");
    const std::vector<int> indices = affected(member(field, "policy_indices"));
    const bool before = boolean(member(field, "current")), after = boolean(changes[kKey]);
    const Decoded decoded = require_rows(state, indices, before, before || after);
    const auto bios = bios_policies(inspection, decoded.policies, decoded.coolers["client_id_to_index"]);
    const auto rows = indexed(decoded.policies["entries"], "Fan-stop policy");
    require(bios.size() == indices.size(), "Global fan-stop ownership or cooler role map differs");
    for (const int index : indices) {
        require(bios.count(index) == 1, "Global fan-stop ownership or cooler role map differs");
        require_bios_policy(*bios.at(index), *rows.at(index), inspection, kKey);
    }
    Json contract = {{kKey,
                      {{"schema", 1},
                       {"kind", "fan_stop_global"},
                       {"unit", "bool"},
                       {"selected_fields", Json::array({kKey})},
                       {"affected_indices", indices},
                       {"before", before},
                       {"after", after},
                       {"platform_support_before", before ? "validated_by_loaded_support" : "not_observed"},
                       {"before_state", state},
                       {"after_state", project(state, indices, after)}}}};
    validate_stop(changes, contract);
    return contract;
}

const Family fan_stop_family{"fan_stop_contracts", "fan_stop",          read_stop,   plan_stop,
                             validate_stop,        validate_stop_image, verify_stop, false};

}  // namespace druta::ui::overrides
