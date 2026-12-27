// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "voltage_scaffold.h"

#include <algorithm>
#include <cstring>

#include "bios_fields.h"
#include "installed_voltage_scaffold.h"
#include "profile_io.h"
#include "voltage_equations.h"
#include "voltage_limits.h"
#include "voltage_scaffold_receipt.h"

namespace druta::ui::overrides {
namespace {

constexpr std::uint32_t kVariableInfo = 0x2080A0B1;
constexpr std::size_t kVariableInfoBytes = 0xC364;
constexpr TableShape kRails{0x30, 5, 65};
constexpr const char* kAll = "all";

struct Policy {
    const char* role;
    VbiosVoltageRole id;
    std::uint8_t selector;  // of the policy's equation in the rail's row
};
constexpr Policy kPolicies[] = {{"REL", VbiosVoltageRole::rel, 13},
                                {"ALT", VbiosVoltageRole::alt, 15},
                                {"OV", VbiosVoltageRole::ov, 17},
                                {"VMIN", VbiosVoltageRole::vmin, 19}};
const Policy& policy_of(VbiosVoltageRole id) {
    return *std::find_if(std::begin(kPolicies), std::end(kPolicies), [&](const Policy& one) { return one.id == id; });
}

using Request = std::pair<std::uint32_t, VbiosVoltageRole>;
using Requests = std::vector<Request>;
std::string key_of(const Request& request) {
    return "voltage." + std::to_string(request.first) + "." + policy_of(request.second).role + ".offset";
}
Request request_of(const Json& key) {
    if (key.is_string())
        for (std::uint32_t rail = 0; rail < 2; ++rail)
            for (const Policy& policy : kPolicies)
                if (key == key_of({rail, policy.id})) return {rail, policy.id};
    fail("Unknown voltage offset definition " + key.dump());
}

VoltageEquationPackets packets_of(const Json& equations) {
    check_equations(equations);
    const auto bytes = [&](const char* name) {
        return unhex(equations[name], equations[name].get_ref<const std::string&>().size() / 2);
    };
    const Json& identity = equations["identity"];
    const std::string slot = identity["slot"];
    VoltageEquationPackets out;
    out.target.size = sizeof(out.target);
    require(slot.size() < sizeof(out.target.slot), "Malformed adapter identity");
    std::memcpy(out.target.slot, slot.c_str(), slot.size() + 1);
    out.target.architecture = identity["architecture"];
    out.target.device_id = identity["device_id"];
    out.target.subsystem_id = identity["subsystem_id"];
    out.target.handle = 1;  // saved identities have none; the slot and the IDs are compared
    out.info = bytes("info_hex");
    out.control = bytes("control_hex");
    return out;
}

InstalledVoltageScaffoldPlan planned(const Bytes& image, const Json& equations, const Json& variables,
                                     const Requests& requests) {
    return plan_installed_voltage_scaffold(image, packets_of(equations), unhex(variables, kVariableInfoBytes), requests);
}

// {"voltage": read_voltage_limits(), "variable_info_hex"}
Json read_scaffold(dc_gpu* gpu) {
    Json limits = read_voltage_limits(gpu);
    const Json identity = limits["policy"]["identity"];
    Json variables = stable_read(
        gpu, [&] { return Json(hex(rm_get(gpu, identity, kVariableInfo, kVariableInfoBytes, "VFE variable"))); },
        "Voltage equation variables changed between reads");
    return {{"voltage", std::move(limits)}, {"variable_info_hex", std::move(variables)}};
}

Json contract_of(const Bytes& image, const Json& before, const Json& variables, const Requests& requests,
                 Json unsupported) {
    check_voltage_limits(before);
    const InstalledVoltageScaffoldPlan plan = planned(image, before["equations"], variables, requests);
    require(plan.ok, plan.message.c_str(), Fault::unsupported);
    Json asked = Json::array(), heads = Json::array();
    for (const auto& head : plan.heads) {
        const char* role = policy_of(head.role).role;
        asked.push_back({head.rail, role});
        heads.push_back({{"rail", head.rail},
                         {"role", role},
                         {"key", key_of({head.rail, head.role})},
                         {"index", head.index},
                         {"next_index", head.next},
                         {"variable", head.variable},
                         {"output_type", head.output},
                         {"selector_offset", head.selector_offset},
                         {"row_offset", head.row_offset}});
    }
    return {{"schema", 1},
            {"before", before},
            {"before_image_sha256", sha256(image)},
            {"original_image_hex", hex(image)},
            {"variable_info_hex", variables},
            {"requests", std::move(asked)},
            {"heads", std::move(heads)},
            {"unsupported", std::move(unsupported)}};
}
Bytes original_image(const Json& contract) {
    const Json& text = member(contract, "original_image_hex");
    require(text.is_string(), "Malformed voltage offset definition contract");
    return unhex(text, text.get_ref<const std::string&>().size() / 2);
}
Requests requests_of(const Json& contract) {
    Requests requests;
    for (const Json& head : contract.at("heads")) requests.push_back(request_of(member(head, "key")));
    return requests;
}

void validate_scaffold(const Json& changes, const Json& saved) {
    if (saved.is_object() && saved.empty()) {
        require(changes.empty(), "Voltage offset definitions have no saved contract");
        return;
    }
    require(has_exactly(saved, {"schema", "before", "before_image_sha256", "original_image_hex", "variable_info_hex",
                                "requests", "heads", "unsupported"}) &&
                saved["heads"].is_array() && saved["unsupported"].is_array(),
            "Malformed voltage offset definition contract");
    for (const Json& key : saved["unsupported"]) request_of(key);
    require(same(changes, scaffold_changes(saved)) &&
                same(contract_of(original_image(saved), saved["before"], saved["variable_info_hex"],
                                 requests_of(saved), saved["unsupported"]),
                     saved),
            "The voltage offset definitions do not follow from the captured BIOS and equations");
}

std::vector<std::string> verify_scaffold(const Json& observation, const Json& saved, bool restore) {
    if (saved.empty()) return {};
    const Json &now = member(observation, "voltage"), &before = member(saved, "before");
    check_voltage_limits(now);
    if (restore) {
        // The exact original image is running. Limits set since the capture were session values.
        require(same(now["equations"]["info_hex"], member(member(before, "equations"), "info_hex")) &&
                    same(now["equations"]["identity"], member(member(before, "equations"), "identity")),
                "The loaded voltage equations are not the original ones");
    } else {
        const InstalledVoltageScaffoldPlan plan = planned(original_image(saved), before["equations"],
                                                          member(observation, "variable_info_hex"), requests_of(saved));
        require(plan.ok, plan.message.c_str());
        const auto loaded = recognize_installed_voltage_scaffold(plan, *plan.planned_image,
                                                                 packets_of(now["equations"]), true);
        require(loaded.ok, loaded.message.c_str());
        for (const char* name : {"policy", "rail_control", "boost_percent"})
            require(same(now[name], before[name]),
                    "The zero offset definitions changed reported voltage policies or requests");
    }
    std::vector<std::string> keys;
    for (const Request& request : requests_of(saved)) keys.push_back(key_of(request));
    return keys;
}

bool found(const std::filesystem::path& path) {
    std::error_code error;
    const bool exists = std::filesystem::exists(path, error);
    require(!error, "The saved voltage offset definitions could not be looked up", Fault::transient);
    return exists;
}

// The saved definitions of this GPU, whoever installed them; empty when there are none that can be used.
std::optional<VoltageScaffoldReceipt> saved_scaffold(Host& host, const Target& target, dc_target bound,
                                                     std::string& problem) {
    const auto path = scaffold_profile_path(host, target.slot);
    if (!found(path)) return std::nullopt;
    try {
        return read_voltage_scaffold_receipt(path.parent_path().wstring(), bound,
                                             {target.slot, target.instance_id, target.driver_key});
    } catch (const VoltageEquationEvidenceError& error) {
        if (error.kind == VoltagePolicyAvailability::transient) fail(error.what(), Fault::transient);
        problem = error.what();
    } catch (const std::exception& error) {
        problem = readable(error);
    }
    return std::nullopt;
}

}  // namespace

const Family voltage_scaffold_family{"voltage_scaffold_contracts", "voltage_scaffold", read_scaffold, nullptr,
                                     validate_scaffold, nullptr, verify_scaffold, false};

Json scaffold_selected(const Json& asked) {
    if (asked.is_null()) return Json::object();
    if (asked == kAll) return {{kAll, 0}};
    require(asked.is_array(), "Select voltage offset definitions by name");
    Json changes = Json::object();
    for (const Json& key : asked) {
        request_of(key);
        require(!changes.contains(key.get<std::string>()), "A voltage offset definition is selected twice");
        changes[key.get<std::string>()] = 0;
    }
    return changes;
}

Json plan_scaffold(dc_gpu* gpu, const Bytes& image, const Json& asked) {
    const Json observation = read_scaffold(gpu);
    const Json &before = observation["voltage"], &variables = observation["variable_info_hex"];
    Requests requests;
    Json unsupported = Json::array();
    if (asked != kAll) {
        for (const Json& key : asked) requests.push_back(request_of(key));
        return contract_of(image, before, variables, requests, unsupported);
    }
    const BiosImage bios(image);
    const BiosTable rails = bios.table("voltage rail", 'P', 0x68, {kRails});
    require(rails.count <= 2, "This voltage rail table is not understood", Fault::unsupported);
    std::string reason = "This BIOS and driver have no voltage policy that can be offset";
    for (std::uint32_t rail = 0; rail < rails.count; ++rail) {
        for (const Policy& policy : kPolicies) {
            const Request request{rail, policy.id};
            bool supported = bios.word(rails.row(rail) + policy.selector) != 0xFFFF &&
                             before["policy"]["rails"].contains(std::to_string(rail));
            if (supported) {  // every definition needs an unused equation, so only together do they show what fits
                requests.push_back(request);
                const auto plan = planned(image, before["equations"], variables, requests);
                supported = plan.ok;
                if (!supported) {
                    requests.pop_back();
                    reason = plan.message;
                }
            }
            if (!supported) unsupported.push_back(key_of(request));
        }
    }
    require(!requests.empty(), reason.c_str(), Fault::unsupported);
    return contract_of(image, before, variables, requests, std::move(unsupported));
}

Json scaffold_changes(const Json& contract) {
    Json changes = Json::object();
    for (const Request& request : requests_of(contract)) changes[key_of(request)] = 0;
    return changes;
}

Json scaffold_patches(const Json& contract) {
    const Bytes image = original_image(contract);
    const auto plan = planned(image, contract.at("before").at("equations"), contract.at("variable_info_hex"),
                              requests_of(contract));
    require(plan.ok, plan.message.c_str());
    Json patches = Json::array();
    for (const auto& change : plan.changes)
        patches.push_back({{"offset", change.offset},
                           {"before", hex({change.before})},
                           {"after", hex({change.after})},
                           {"field_keys", {"voltage.offset.scaffold"}}});
    return {{"baseline_sha256", sha256(image)},
            {"expected_sha256", sha256(*plan.planned_image)},
            {"patches", std::move(patches)}};
}

// ---- the file of the live offset controls -------------------------------------------------------------------

std::filesystem::path scaffold_profile_path(Host& host, const std::string& slot) {
    return voltage_scaffold_receipt_path(host.directory().parent_path().wstring(), slot);
}

void require_no_profile(Host& host, const Target& target) {
    const auto path = scaffold_profile_path(host, target.slot);
    if (found(path)) fail("Saved voltage offset definitions already exist for this GPU: " + path.u8string());
}

Json scaffold_profile(const Json& receipt) {
    const Json &contract = receipt.at(voltage_scaffold_family.contracts), &saved = receipt.at("target");
    const Json& equations = contract.at("before").at("equations");
    Json profile{{"schema", 1},
                 {"slot", saved.at("slot")},
                 {"target", saved},
                 {"original_image_hex", contract.at("original_image_hex")},
                 {"before_equations", equations},
                 {"requests", contract.at("requests")},
                 {"heads", contract.at("heads")},
                 {"values", receipt.at(kScaffoldChanges)},
                 {"unsupported", contract.at("unsupported")}};
    const Target target = target_of(receipt);
    parse_voltage_scaffold_receipt(profile.dump(), packets_of(equations).target,
                                   {target.slot, target.instance_id, target.driver_key});
    return profile;
}

std::string remove_scaffold_profile(Host& host, const Json& receipt) {
    try {
        const auto path = scaffold_profile_path(host, target_of(receipt).slot);
        if (!found(path)) return "";
        const Json own = scaffold_profile(receipt);
        Json saved = read_profile(path.wstring(), voltage_scaffold_receipt_max_bytes);
        saved["values"] = own["values"];
        if (!same(saved, own)) return "the saved offset definition file belongs to another installation and was kept";
        for (int attempt = 1;; ++attempt) {
            try {
                host.remove(path);
                return "";
            } catch (const std::exception&) {
                if (attempt == 3) throw;  // another program may hold a new file for a moment
                host.pause(500);
            }
        }
    } catch (const std::exception& error) {
        return "the saved offset definition file could not be deleted: " + readable(error);
    }
}

void require_zero_offsets(dc_gpu* gpu, Host& host, const Target& target) {
    if (!found(scaffold_profile_path(host, target.slot))) return;
    const Json equations = read_equations(gpu);
    const VoltageEquationPackets loaded = packets_of(equations);
    std::string problem;
    const auto saved = saved_scaffold(host, target, loaded.target, problem);
    if (!saved) return;  // without a usable file no offset can have been set
    for (const auto& head : saved->recorded_heads) {
        Json row;
        try {
            row = equation_row(EquationEdit::constant, equations, head.index);
        } catch (const Error&) {
            continue;  // not loaded
        }
        require(member(row, "value_uv") == 0 || member(row, "next_index") != head.next,
                "A GPU restart resets the voltage policy offsets; set them to 0 mV before applying BIOS voltage changes");
    }
}

// ---- status ------------------------------------------------------------------------------------------------

ScaffoldStatus scaffold_status(dc_gpu* gpu, Host& host) {
    using State = ScaffoldStatus::State;
    const Target target = host.resolve(gpu);
    const auto installs = [](const Json& receipt) { return !member(receipt, kScaffoldChanges).empty(); };
    Json active = active_receipt(host, target);
    if (!active.is_null()) {
        if (installs(active)) {
            const bool finished = member(active, "state") == "active";
            return {State::installed,
                    finished ? "" : "The last installation or removal was not verified. Remove the definitions to finish.",
                    std::move(active), {}, {}};
        }
        for (Json parent = member(active, "parent"); parent.is_string();) {
            const Json below = load_receipt(host, std::filesystem::u8path(parent.get<std::string>()));
            if (installs(below))
                return {State::installed,
                        "Later registry or BIOS changes are active. Restore them before removing the offset definitions.",
                        nullptr, {}, {}};
            parent = member(below, "parent");
        }
        return {State::unavailable,
                "Restore the active registry and BIOS changes before installing the offset definitions.", nullptr, {}, {}};
    }
    const Bytes image = read_image(gpu);
    const auto path = scaffold_profile_path(host, target.slot);
    if (!found(path)) {
        const std::string conflict = writer_conflict(host, target);
        if (!conflict.empty()) return {State::unavailable, conflict, nullptr, {}, {}};
    }
    if (found(path)) {
        const Json observation = read_scaffold(gpu);
        const VoltageEquationPackets loaded = packets_of(observation["voltage"]["equations"]);
        std::string problem;
        if (const auto saved = saved_scaffold(host, target, loaded.target, problem)) {
            const auto result = recognize_installed_voltage_scaffold(
                saved->original_image, saved->before, unhex(observation["variable_info_hex"], kVariableInfoBytes),
                saved->requests, image, loaded);
            if (result.ok)
                return {State::installed,
                        "The offset definitions were installed by an earlier Druta version, which saved no undo.",
                        nullptr, {}, {}};
            problem = result.message;
        }
        return {State::unavailable,
                "Saved offset definitions exist but do not match the running GPU (" + problem + "): " + path.u8string(),
                nullptr, {}, {}};
    }
    try {
        const Json contract = plan_scaffold(gpu, image, kAll);
        ScaffoldStatus status{State::available, "", nullptr, {}, contract["unsupported"]};
        for (const Request& request : requests_of(contract)) status.supported.push_back(key_of(request));
        for (const Json& key : contract["unsupported"]) {
            const Request request = request_of(key);
            status.message += (status.message.empty() ? "Policies that get no offset on this GPU: rail " : ", rail ") +
                              std::to_string(request.first) + " " + policy_of(request.second).role;
        }
        return status;
    } catch (const Error& error) {
        if (error.fault == Fault::transient || error.fault == Fault::unstable || error.fault == Fault::identity) throw;
        return {State::unavailable, error.what(), nullptr, {}, {}};
    }
}

}  // namespace druta::ui::overrides
