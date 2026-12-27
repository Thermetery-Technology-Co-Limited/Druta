// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "model_inputs.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cfloat>
#include <cmath>
#include <map>

#include "registry.h"

namespace druta::ui::overrides {
namespace {

// The driver's VFE variable getters. The low half of a version cannot hold the INFO size, so both are fixed.
constexpr std::uint32_t kInfoId = 0xB9DA41D6, kControlId = 0x5D387298;
constexpr std::uint32_t kInfoVersion = 0x2F9568, kControlVersion = 0x29FC8;
constexpr std::size_t kInfoSize = 0x2B9568, kControlSize = 0x9FC8, kInfoStride = 0x2BC0, kControlStride = 0xA0;
constexpr std::size_t kMaskAt = 4, kMaskSize = 32;
constexpr int kVariables = 255;
constexpr std::uint32_t kSensedFuse = 13;  // the variable type that reads a fuse

struct Selector {
    std::uint8_t fuse, version_field;
    const char *registry_name, *label, *kind;
};
constexpr Selector kSelectors[] = {
    {0x00, 0x01, "RMHwSpeedoOverride", "Speedo", "speedo"},
    {0x10, 0x01, "RMHwSpeedo1Override", "Speedo 1", "speedo"},
    {0x1A, 0x01, "RMHwSpeedo2Override", "Speedo 2", "speedo"},
    {0x18, 0x03, "RmPmgrIddqNvvddOverride", "NVVDD IDDQ", "iddq"},
    {0x19, 0x03, "RmPmgrIddqMsvddOverride", "MSVDD IDDQ", "iddq"},
};
const Selector* selector_of(std::int64_t fuse, std::int64_t version_field) {
    for (const Selector& one : kSelectors)
        if (one.fuse == fuse && one.version_field == version_field) return &one;
    return nullptr;
}

// ---- packets --------------------------------------------------------------------------------------------

void require_info(const Bytes& info) {
    require(info.size() == kInfoSize && u32(info, 0) == kInfoVersion,
            "Unrecognized VFE info packet geometry or version echo", Fault::malformed);
    require(!(info[kMaskAt + kMaskSize - 1] & 0x80), "VFE info mask exceeds the 255-row capacity", Fault::malformed);
}
bool flag(const Bytes& info, std::size_t at, const char* name) {
    if (info[at] > 1) fail(std::string("Unrecognized ") + name + " flag " + std::to_string(info[at]));
    return info[at] != 0;
}

// A sensed-fuse row, offsets from its start in INFO: +0x23C fuse version, +0x240/0x248/0x250 evaluated, raw and
// default value (a signedness byte, then the value at +4), +0x258 override, +0x25C override present, +0x260
// ready, +0x264/0x268 mirrors of the first two values, +0x26C expected fuse version, +0x374 scale, +0x378 offset.
Json sensed_fuse(const Bytes& info, std::size_t row, int index, const Selector& selector, float low, float high) {
    require(std::isfinite(low) && std::isfinite(high) && low <= high, "Invalid reported model-input range");
    Json input{{"index", index},
               {"registry_name", selector.registry_name},
               {"label", selector.label},
               {"kind", selector.kind},
               {"fuse_id", selector.fuse},
               {"fuse_version_field_id", selector.version_field}};
    const auto value = [&](std::size_t at, const char* name, const char* signedness) {
        const bool is_signed = flag(info, row + at, "integer signedness");
        input[name] = is_signed ? Json(i32(info, row + at + 4)) : Json(u32(info, row + at + 4));
        input[signedness] = is_signed;
    };
    value(0x240, "active", "signed");
    value(0x248, "raw_hardware", "raw_hardware_signed");
    value(0x250, "default", "default_signed");
    require(u32(info, row + 0x264) == u32(info, row + 0x244) && u32(info, row + 0x268) == u32(info, row + 0x24C),
            "Active/raw fuse scalar mirrors disagree with typed values");
    input["override_present"] = flag(info, row + 0x25C, "registry override presence");
    input["cache_ready"] = flag(info, row + 0x260, "cache readiness");
    input["override"] = u32(info, row + 0x258);
    input["fuse_version"] = info[row + 0x23C];
    input["expected_fuse_version"] = info[row + 0x26C];
    input["hardware_scale_q12"] = u32(info, row + 0x374);
    input["hardware_offset"] = i32(info, row + 0x378);
    input["minimum"] = low;
    input["maximum"] = high;
    return input;
}

Bytes get(dc_gpu* gpu, std::uint32_t interface_id, Bytes packet) {
    const int status = nvapi_call(gpu, interface_id, packet);
    if (status != 0)
        fail("VFE getter returned NVAPI status " + std::to_string(status),
             status == -3 || status == -9 || status == -104 ? Fault::unsupported : Fault::transient);
    return packet;
}
Json read_once(dc_gpu* gpu) {
    GpuLock lock(gpu);
    const Json target = binding(gpu);
    require(dc_nvapi_interface_present(gpu, kInfoId) && dc_nvapi_interface_present(gpu, kControlId),
            "VFE variable getter exports are unavailable", Fault::unsupported);
    Bytes info(kInfoSize), control(kControlSize);
    put32(info, 0, kInfoVersion);
    info = get(gpu, kInfoId, std::move(info));
    require_info(info);
    put32(control, 0, kControlVersion);
    std::copy_n(info.begin() + kMaskAt, kMaskSize, control.begin() + kMaskAt);
    control = get(gpu, kControlId, std::move(control));
    return decode_model_inputs(info, control, target["slot"], target["architecture"]);
}

// ---- captured state -----------------------------------------------------------------------------------------

bool dword(const Json& value) { return integer_in(value, 0, UINT32_MAX); }
bool int32(const Json& value) { return integer_in(value, INT32_MIN, INT32_MAX); }
bool byte(const Json& value) { return integer_in(value, 0, 255); }
bool in_float_range(const Json& value) { return is_number(value) && std::fabs(value.get<double>()) <= FLT_MAX; }

void require_variable(const Json& row) {
    require(has_exactly(row, {"index", "type", "minimum", "maximum", "control_mode", "control_words"}),
            "Incomplete captured model-variable metadata");
    require(integer_in(row["index"], 0, kVariables - 1) && dword(row["type"]) && byte(row["control_mode"]),
            "Captured model-variable encoding is malformed");
    // A reversed range is kept: an unusable variable must not hide a different, valid one.
    for (const char* name : {"minimum", "maximum"})
        require(row[name].is_null() || in_float_range(row[name]), "Captured model-variable range is malformed");
    const Json& words = row["control_words"];
    require(words.is_array() && words.size() == 2 && dword(words[0]) && dword(words[1]),
            "Captured model-variable control words are malformed");
}
void require_input(const Json& row) {
    require(has_exactly(row, {"index", "registry_name", "label", "kind", "fuse_id", "fuse_version_field_id", "active",
                              "raw_hardware", "default", "signed", "raw_hardware_signed", "default_signed", "override",
                              "override_present", "cache_ready", "fuse_version", "expected_fuse_version",
                              "hardware_scale_q12", "hardware_offset", "minimum", "maximum"}),
            "Incomplete captured model-input metadata");
    for (const char* name : {"signed", "raw_hardware_signed", "default_signed", "override_present", "cache_ready"})
        require(row[name].is_boolean(), "Model-input Boolean metadata is malformed");
    require(integer_in(row["index"], 0, kVariables - 1), "Model-input index is outside the understood inventory");
    for (const char* name : {"fuse_id", "fuse_version_field_id", "fuse_version", "expected_fuse_version"})
        require(byte(row[name]), "Model-input fuse identity is malformed");
    const Selector* selector = selector_of(row["fuse_id"], row["fuse_version_field_id"]);
    require(selector && row["registry_name"] == selector->registry_name && row["label"] == selector->label &&
                row["kind"] == selector->kind,
            "Model-input identity does not match its typed fuse selector");
    for (const auto& [name, signedness] :
         {std::pair{"active", "signed"}, {"raw_hardware", "raw_hardware_signed"}, {"default", "default_signed"}})
        require(row[signedness].get<bool>() ? int32(row[name]) : dword(row[name]),
                "Model-input integer encoding is malformed");
    require(dword(row["override"]) && dword(row["hardware_scale_q12"]) && int32(row["hardware_offset"]),
            "Model-input correction or override encoding is malformed");
    require(in_float_range(row["minimum"]) && in_float_range(row["maximum"]) && row["minimum"] <= row["maximum"],
            "Model-input range is malformed");
}
bool is_digest(const Json& value) {
    return value.is_string() && value.get_ref<const std::string&>().size() == 64 &&
           value.get_ref<const std::string&>().find_first_not_of("0123456789abcdef") == std::string::npos;
}
// 1 to 255 rows, each acceptable to check, by index in increasing order.
std::map<std::int64_t, const Json*> inventory(const Json& rows, void (*check)(const Json&), const char* unavailable,
                                              const char* unordered) {
    require(rows.is_array() && !rows.empty() && rows.size() <= kVariables, unavailable);
    std::map<std::int64_t, const Json*> found;
    for (const Json& row : rows) {
        check(row);
        const std::int64_t index = row["index"];
        require(found.empty() || found.rbegin()->first < index, unordered);
        found.emplace(index, &row);
    }
    return found;
}
void require_state(const Json& state) {
    require(has_exactly(state, {"slot", "architecture", "inputs", "variables", "control_sha256", "model_static_sha256"}),
            "Incomplete captured model-input state");
    const Json& slot = state["slot"];
    std::uint32_t domain = 0, bus = 0, device = 0, function = 0;
    require(slot.is_string() && slot.get_ref<const std::string&>().find('\0') == std::string::npos &&
                dc_parse_slot(slot.get_ref<const std::string&>().c_str(), &domain, &bus, &device, &function) == DC_OK &&
                domain == 0 && device <= 31 && function <= 7,
            "Captured model-input PCI identity is malformed");
    require(integer_in(state["architecture"], 4, 10), "Captured model-input architecture is unsupported");  // Pascal up
    require(is_digest(state["control_sha256"]) && is_digest(state["model_static_sha256"]),
            "Captured model-input static/control fingerprint is missing or malformed");
    const auto inputs = inventory(state["inputs"], require_input, "Captured model inputs are unavailable",
                                  "Captured model-input indices are duplicated or unordered");
    const auto variables = inventory(state["variables"], require_variable,
                                     "Captured model-variable inventory is unavailable",
                                     "Captured model-variable indices are duplicated or unordered");
    for (const auto& [index, input] : inputs) {
        for (const auto& [other, peer] : inputs)
            require(other >= index || (*peer)["registry_name"] != (*input)["registry_name"],
                    "Captured model-input selectors are duplicated");
        const auto variable = variables.find(index);
        require(variable != variables.end() && (*variable->second)["type"] == kSensedFuse &&
                    same((*variable->second)["minimum"], (*input)["minimum"]) &&
                    same((*variable->second)["maximum"], (*input)["maximum"]),
                "Typed model input disagrees with its variable inventory");
    }
}

void require_changes(const Json& changes) {
    require(changes.is_object(), "Only understood direct model-input substitutions have effective contracts");
    for (const auto& [name, value] : changes.items()) {
        require(is_model_value(name), "Only understood direct model-input substitutions have effective contracts");
        require(integer_in(value, 1, UINT32_MAX), "Model-input requests must be positive unsigned DWORD integers");
    }
}
// A validated state with the requested substitutions active.
Json substituted(Json state, const Json& changes) {
    require(!changes.empty(), "Only understood direct model-input substitutions have effective contracts");
    for (const auto& [name, value] : changes.items()) {
        Json* row = nullptr;
        for (Json& input : state["inputs"])
            if (input["registry_name"] == name) row = &input;
        const auto set = [&](const char* flag_name) { return (*row)[flag_name] == true; };
        if (!row || !set("cache_ready") || set("signed") || set("raw_hardware_signed") || set("default_signed"))
            fail(name + ": a unique, ready unsigned model input is required");
        for (const Json& variable : state["variables"])
            if (variable["index"] == (*row)["index"] &&
                (variable["control_mode"] != 0 || variable["control_words"] != Json::array({0, 0})))
                fail(name + ": a runtime control override is already present");
        const auto in_range = [&](const Json& one) { return (*row)["minimum"] <= one && one <= (*row)["maximum"]; };
        const Json &active = (*row)["active"], &stored = (*row)["override"];
        if (!in_range(active)) fail(name + ": current active value is outside the reported range");
        if (set("override_present") && (stored == 0 || active != stored))
            fail(name + ": stored and evaluated overrides disagree; reconcile pending model settings first");
        if (!in_range(value)) fail(name + ": request must be a positive integer within the reported range");
        (*row)["active"] = (*row)["override"] = value;
        (*row)["override_present"] = true;
    }
    return state;
}

const Json& inputs_of(const Json& vfe) {
    static const Json none = Json::array();
    require(vfe.is_null() || vfe.is_object(), "The model-input capture is malformed", Fault::malformed);
    if (vfe.is_null() || !vfe.contains("inputs")) return none;
    const Json& inputs = vfe["inputs"];
    require(inputs.is_array() && std::all_of(inputs.begin(), inputs.end(),
                                             [](const Json& one) { return member(one, "registry_name").is_string(); }),
            "The model-input capture is malformed", Fault::malformed);
    return inputs;
}

}  // namespace

// ---- the capture ------------------------------------------------------------------------------------------------

Json decode_model_inputs(const Bytes& info, const Bytes& control, const std::string& slot, const Json& architecture) {
    require_info(info);
    require(control.size() == kControlSize && u32(control, 0) == kControlVersion,
            "Unrecognized VFE control packet geometry or version echo", Fault::malformed);
    require(std::equal(info.begin() + kMaskAt, info.begin() + kMaskAt + kMaskSize, control.begin() + kMaskAt),
            "VFE info and control variable masks disagree", Fault::malformed);
    Json variables = Json::array(), inputs = Json::array(), issues = Json::array();
    const auto issue = [&](const Json& index, const std::string& reason, const Json& name = nullptr) {
        issues.push_back({{"index", index}, {"reason", reason}, {"registry_name", name}});
    };
    Bytes unchanged = info;  // INFO without the words a substitution is expected to change
    for (int index = 0; index < kVariables; ++index) {
        if (!(info[kMaskAt + index / 8] >> (index % 8) & 1)) continue;
        const std::size_t row = index * kInfoStride, state = index * kControlStride;
        const std::uint32_t type = u32(info, row + 0x128);
        if (u32(control, state + 0x68) != type) {
            issue(index, "Info and control row types disagree");
            continue;
        }
        const float low = f32(control, state + 0x6C), high = f32(control, state + 0x70);
        variables.push_back({{"index", index},
                             {"type", type},
                             {"minimum", std::isfinite(low) ? Json(low) : Json()},
                             {"maximum", std::isfinite(high) ? Json(high) : Json()},
                             {"control_mode", control[state + 0x94]},
                             {"control_words", {u32(control, state + 0x98), u32(control, state + 0x9C)}}});
        if (type != kSensedFuse) continue;
        const std::uint8_t fuse = info[row + 0x77C], version_field = info[row + 0x77D];
        const Selector* selector = selector_of(fuse, version_field);
        if (!selector) {
            issue(index, "Unknown sensed-fuse selector (" + std::to_string(fuse) + ", " + std::to_string(version_field) +
                             ")");
            continue;
        }
        try {
            inputs.push_back(sensed_fuse(info, row, index, *selector, low, high));
        } catch (const Error& error) {
            issue(index, error.what(), selector->registry_name);
            continue;
        }
        // Evaluated value, override, its presence flag and the evaluated value's mirror.
        for (const auto& [at, size] : {std::pair{0x244, 4}, {0x258, 4}, {0x25C, 1}, {0x264, 4}})
            std::fill_n(unchanged.begin() + static_cast<std::ptrdiff_t>(row) + at, size, std::uint8_t{0});
    }
    for (const Selector& selector : kSelectors) {
        const auto ours = [&](const Json& input) { return input["registry_name"] == selector.registry_name; };
        if (std::count_if(inputs.begin(), inputs.end(), ours) > 1)
            for (const Json& input : inputs)
                if (ours(input)) issue(input["index"], "Ambiguous duplicate sensed-fuse selector", selector.registry_name);
    }
    const std::chrono::duration<double> now = std::chrono::system_clock::now().time_since_epoch();
    return {{"slot", slot},
            {"architecture", architecture},
            {"captured_at", now.count()},
            {"variables", std::move(variables)},
            {"inputs", std::move(inputs)},
            {"issues", std::move(issues)},
            {"info_sha256", sha256(info)},
            {"control_sha256", sha256(control)},
            {"model_static_sha256", sha256(unchanged)}};
}

Json read_model_inputs(dc_gpu* gpu) {
    try {
        return read_once(gpu);
    } catch (const Error& error) {
        if (error.fault != Fault::transient) throw;
        return read_once(gpu);
    }
}

// ---- one input and its registry value -----------------------------------------------------------------------------

const Json& model_input(const Json& vfe, const std::string& name) {
    const Json* found = nullptr;
    int matches = 0;
    for (const Json& input : inputs_of(vfe))
        if (input["registry_name"] == name) {
            found = &input;
            ++matches;
        }
    if (matches != 1 || member(*found, "cache_ready") != true || member(*found, "signed") != false)
        fail(name + ": a unique, ready unsigned model input is required");
    return *found;
}

Json compose_model_inputs(const Json& state, const Json& changes, const Json& vfe) {
    require(state.is_object(), "The registry state is malformed");
    require(changes.is_object() && !changes.empty(), "An unvalidated named registry control was selected");
    bool iddq = false;
    for (const auto& item : changes.items()) {
        require(is_model_value(item.key()), "An unvalidated named registry control was selected");
        iddq = iddq || is_iddq_value(item.key());
    }
    if (iddq) model_input_contract(vfe, changes);
    Json desired = state;
    for (const auto& [name, value] : changes.items()) {
        const Json &input = model_input(vfe, name), &low = member(input, "minimum"), &high = member(input, "maximum");
        if (!integer_in(value, 1, UINT32_MAX) || !is_number(low) || !is_number(high) || value < low || value > high)
            fail(name + ": request must be an integer within the reported model-input range");
        desired[existing_name(desired, name)] = {{"type", kDword}, {"value", value}};
    }
    return desired;
}

void validate_existing_model_inputs(const Json& state, const Json& vfe) {
    require(state.is_object(), "The registry state is malformed");
    const Json& inputs = inputs_of(vfe);
    for (const Selector& selector : kSelectors) {
        const std::string name = selector.registry_name;
        const Json& entry = entry_of(state, name);
        bool visible = false, substituted = false;
        for (const Json& input : inputs)
            if (input["registry_name"] == name) {
                visible = true;
                const Json& present = member(input, "override_present");
                substituted = substituted || (!present.is_null() && present != false);
            }
        // Without a registry value, an IDDQ input that is unusable but not substituted need not block other edits.
        if (entry.is_null() && (!visible || (is_iddq_value(name) && !substituted))) continue;
        const Json& input = model_input(vfe, name);
        const Json &present = member(input, "override_present"), &value = member(entry, "value");
        const bool agrees = entry.is_null()
                                ? present == false
                                : member(entry, "type") == kDword && present == true && !value.is_null() &&
                                      member(input, "override") == value && member(input, "active") == value;
        if (!agrees)
            fail(name + ": registry and active model input disagree; reconcile pending settings first");
    }
}

// ---- the whole-model contract -------------------------------------------------------------------------------------

Json model_input_state(const Json& vfe) {
    require(vfe.is_object(), "Fresh model-input readback is unavailable");
    Json state = Json::object();
    for (const char* name : {"slot", "architecture", "inputs", "variables", "control_sha256", "model_static_sha256"})
        state[name] = member(vfe, name);
    for (const char* name : {"inputs", "variables"}) {
        require(state[name].is_array(), "Fresh model-input inventory is malformed");
        for (const Json& row : state[name])
            require(is_integer(member(row, "index")), "Fresh model-input inventory is malformed");
        std::stable_sort(state[name].begin(), state[name].end(),
                         [](const Json& a, const Json& b) { return a["index"] < b["index"]; });
    }
    require_state(state);
    return state;
}

Json model_input_contract(const Json& vfe, const Json& changes) {
    require_changes(changes);
    if (changes.empty()) return Json::object();
    const Json before = model_input_state(vfe);
    return {{"schema", 1}, {"selected", changes}, {"before", before}, {"after", substituted(before, changes)}};
}

void validate_model_input_contract(const Json& changes, const Json& saved) {
    require_changes(changes);
    if (changes.empty() && saved == Json::object()) return;
    require(has_exactly(saved, {"schema", "selected", "before", "after"}) && same(saved["schema"], 1) &&
                saved["selected"].is_object(),
            "Malformed effective model-input contract");
    require(!changes.empty() && same(changes, saved["selected"]),
            "Saved model-input selections disagree with the requested changes");
    require_state(saved["before"]);
    require_state(saved["after"]);
    require(same(substituted(saved["before"], changes), saved["after"]),
            "Saved model-input request changes unselected metadata");
}

std::vector<std::string> verify_model_input_contract(const Json& vfe, const Json& saved, bool restore) {
    if (saved == Json::object()) return {};
    require(saved.is_object(), "Malformed effective model-input contract");
    const Json& changes = member(saved, "selected");
    validate_model_input_contract(changes, saved);
    require(same(model_input_state(vfe), saved[restore ? "before" : "after"]),
            "Evaluated model input, stored override or preserved peer metadata differs");
    std::vector<std::string> verified;
    for (const auto& item : changes.items()) verified.push_back(item.key());
    return verified;
}

std::vector<std::string> verify_named_inputs(const Json& vfe, const Json& receipt, bool restore) {
    require(receipt.is_object(), "The saved model-input receipt is malformed");
    const Json& peers = member(receipt, "model_peer_contracts");
    if (!peers.empty()) return verify_model_input_contract(vfe, peers, restore);
    std::vector<std::string> verified;
    if (!receipt.contains("named_changes")) return verified;
    const Json& changes = receipt["named_changes"];
    require(changes.is_object(), "Saved model-input changes are malformed");
    for (const auto& [name, value] : changes.items()) {
        const Json &current = model_input(vfe, name), &before = member(member(receipt, "model_contracts"), name);
        if (!before.is_object()) fail(name + ": the saved model-input contract is missing");
        const auto agrees = [&](const char* field, const Json& wanted) {
            return !wanted.is_null() && member(current, field) == wanted;
        };
        for (const char* field : {"index", "fuse_id", "fuse_version_field_id", "raw_hardware", "raw_hardware_signed",
                                  "default", "default_signed", "hardware_scale_q12", "hardware_offset"})
            if (!agrees(field, member(before, field)))
                fail(name + ": model-input identity or hardware data changed");
        if (restore ? !agrees("active", member(before, "active")) || !agrees("override", member(before, "override")) ||
                          !agrees("override_present", member(before, "override_present"))
                    : !agrees("active", value) || !agrees("override", value) || !agrees("override_present", true))
            fail(name + ": active driver readback differs from the registry request");
        verified.push_back(name);
    }
    return verified;
}

}  // namespace druta::ui::overrides
