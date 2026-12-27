// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "voltage_limits.h"

#include <algorithm>
#include <set>

#include "voltage_equations.h"
#include "voltage_policy.h"

namespace druta::ui::overrides {
namespace {

constexpr std::uint32_t kBoostGet = 0x9DF23CA1, kBoostVersion = 0x10028;
constexpr std::size_t kBoostBytes = 40, kBoostPercentAt = 4;
constexpr std::int64_t kImageBytes = 16 * 1024 * 1024;
constexpr int kLastEquation = 8191, kNoEquation = 0xFFFF;

std::string role_of(const std::string& key) { return key.substr(10, key.find('.', 10) - 10); }  // OV, ALT or REL
bool ends_with(const std::string& text, const std::string& end) {
    return text.size() >= end.size() && text.compare(text.size() - end.size(), end.size(), end) == 0;
}
bool any_ends_with(const std::set<std::string>& keys, const char* end) {
    return std::any_of(keys.begin(), keys.end(), [&](const std::string& key) { return ends_with(key, end); });
}
std::vector<std::string> keys_of(const Json& object) {
    std::vector<std::string> keys;
    for (const auto& item : object.items()) keys.push_back(item.key());
    return keys;
}
const char* rail_name(const std::string& index) { return kVoltageRails[index == "0" ? 0 : 1].name; }

// The named members of field, or null when one is missing.
template <std::size_t N>
Json members(const Json& field, const char* const (&names)[N]) {
    if (!field.is_object()) return nullptr;
    Json found = Json::object();
    for (const char* name : names) {
        if (!field.contains(name)) return nullptr;
        found[name] = field[name];
    }
    return found;
}

// A voltage the image can hold exactly as a float32 of whole microvolts.
std::int64_t constant_uv(const Json& value, bool zero_allowed) {
    const auto uv = whole(value);
    require(uv && *uv >= (zero_allowed ? 0 : 1) && *uv <= INT32_MAX,
            "Voltage constants require whole microvolts in the understood positive range");
    require(static_cast<double>(static_cast<float>(*uv)) == static_cast<double>(*uv),
            "Voltage constant is not represented exactly by its BIOS float");
    return *uv;
}

Json sample(dc_gpu* gpu) {
    const Json boost = read_voltage_boost(gpu);
    Json equations = read_equations(gpu);
    const Json policy = read_voltage_policy(gpu);
    Json controls = read_rail_controls(gpu, policy);
    require(same(read_voltage_boost(gpu), boost), "Voltage boost request changed during the observation",
            Fault::transient);
    Json observation{{"equations", std::move(equations)},
                     {"policy", policy},
                     {"boost_percent", boost},
                     {"rail_control", std::move(controls)}};
    check_voltage_limits(observation);
    require(same(binding(gpu), policy["identity"]), "Voltage target changed during combined GET", Fault::identity);
    return observation;
}

// The observed state the two families hold unchanged: requests, boost and, after
// scrub() removed what the firmware recomputes, the reported policy.
void verify_peers(const Json& actual, const Json& expected, bool restore, const std::function<void(Json&)>& scrub) {
    check_voltage_policy(member(expected, "policy"));
    require(same(actual["rail_control"], member(expected, "rail_control")),
            "Retained rail control requests or opaque returned fields changed");
    require(same(actual["boost_percent"], member(expected, "boost_percent")), "Voltage boost request changed");
    Json reported = actual["policy"], wanted = expected["policy"];
    if (!restore)
        for (Json* policy : {&reported, &wanted}) scrub(*policy);
    require(same(reported, wanted), "Reported voltage limits, retained offsets or adapter identity differ");
}

// ---- OV constants and ALT addends -----------------------------------------------------------------------

constexpr const char* kCeilingBinding[]{"rail", "role", "equation", "equation_type", "next_equation",
                                        "variable_index", "output_type", "shared", "sharing_graph_complete",
                                        "offsets", "current", "units", "capability"};

Json ceiling_binding(const Json& field, const std::string& key) {
    Json value = members(field, kCeilingBinding);
    if (value.is_null()) fail(key + ": incomplete BIOS constant binding");
    const std::string role = role_of(key);
    if (value["rail"] != rail_name(rail_index(key)) || value["role"] != role ||
        !integer_in(value["equation_type"], 1, 1) || value["shared"] != false ||
        value["sharing_graph_complete"] != true || !integer_in(value["output_type"], 2, 2) || value["units"] != "uV" ||
        value["capability"] != "editable")
        fail(key + ": no independent constant equation binding");
    if (!integer_in(value["equation"], 0, kLastEquation) || !integer_in(value["next_equation"], 0, kNoEquation) ||
        !integer_in(value["variable_index"], 0, 255))
        fail(key + ": malformed equation index or variable");
    if (role == "OV") require(value["next_equation"] == kNoEquation, "OV must be a terminal constant equation");
    else require(value["next_equation"] <= kLastEquation, "ALT must add a constant to a linked REL equation");
    const Json& offsets = value["offsets"];
    require(offsets.is_array() && offsets.size() == 3 && integer_in(offsets[0], 3, kImageBytes - 4) &&
                integer_in(offsets[2], 3, kImageBytes - 4) &&
                same(offsets, {offsets[0], offsets[0].get<int>() + 4, offsets[0].get<int>() + 8}),
            "Constant equation must bind its three exact BIOS float words");
    value["current"] = constant_uv(value["current"], role == "ALT");
    return value;
}
Json ceiling_bindings(const Json& inspection, const Json& selected) {
    Json bindings = Json::object();
    for (const auto& item : selected.items()) {
        const std::string& key = item.key();
        Json binding = ceiling_binding(field_of(inspection, key), key);
        if (binding["role"] == "ALT") {
            const Json& rel = field_of(inspection, "voltage." + rail_index(key) + ".REL.maximum");
            require(member(rel, "equation") == binding["next_equation"] && member(rel, "role") == "REL" &&
                        member(rel, "rail") == binding["rail"],
                    "ALT is not linked to the selected rail's REL equation");
        }
        bindings[key] = std::move(binding);
    }
    return bindings;
}

Json derive_ceiling(const Json& before, const Json& bindings, const Json& selected) {
    check_voltage_limits(before);
    Json after = before, selections = Json::object();
    for (const auto& [key, change] : selected.items()) {
        const Json binding = ceiling_binding(member(bindings, key), key);
        const bool alt = binding["role"] == "ALT";
        const Json& row = member(before["policy"]["rails"], rail_index(key));
        if (row.is_null()) fail(key + ": selected rail has no independent limit readback");
        const std::int64_t wanted = constant_uv(change, alt), current = binding["current"].get<std::int64_t>();
        require(!alt || !before["boost_percent"].is_null(),
                "ALT needs the voltage boost request GET to preserve the shared request");
        const char* limit = alt ? "alt_reliability" : "overvoltage";
        const auto reported = row["policy_uv"][limit].get<std::int64_t>();
        require(alt || current + row["offsets_uv"][limit].get<std::int64_t>() == reported,
                "BIOS OV plus retained offset differs from the reported OV limit");
        const std::int64_t desired = reported + wanted - current;
        require(desired > 0 && desired <= UINT32_MAX, "Requested constant produces an invalid reported rail limit");
        after["policy"]["rails"][rail_index(key)]["policy_uv"][limit] = desired;
        selections[key] = {{"index", binding["equation"]},          {"before_uv", current},
                           {"after_uv", wanted},                    {"next_index", binding["next_equation"]},
                           {"variable", binding["variable_index"]}, {"output_type", 2}};
    }
    after["equations"] = project_equations(EquationEdit::constant, before["equations"], selections);
    return {{"schema", 1},
            {"selected", bindings},
            {"before", before},
            {"after", std::move(after)},
            {"equation_selections", std::move(selections)}};
}

Json plan_ceiling(dc_gpu* gpu, const Image& image, const Json& changes) {
    const Json selected = voltage_ceiling_selected(changes);
    if (selected.empty()) return Json::object();
    const Json bindings = ceiling_bindings(image.inspection, selected);
    return derive_ceiling(read_voltage_limits(gpu), bindings, selected);
}

void validate_ceiling(const Json& changes, const Json& saved) {
    const Json selected = voltage_ceiling_selected(changes);
    if (saved.is_object() && saved.empty()) {
        require(selected.empty(), "Constant voltage changes have no saved runtime contract");
        return;
    }
    require(has_exactly(saved, {"schema", "selected", "before", "after", "equation_selections"}) &&
                integer_in(saved["schema"], 1, 1) && saved["selected"].is_object() && !selected.empty() &&
                keys_of(selected) == keys_of(saved["selected"]),
            "Malformed constant voltage contract");
    for (const auto& [key, value] : saved["selected"].items()) {
        require(value.size() == std::size(kCeilingBinding), "Malformed saved constant BIOS binding");
        ceiling_binding(value, key);
    }
    require(same(derive_ceiling(saved["before"], saved["selected"], selected), saved),
            "Constant voltage contract does not preserve loaded equations and peer limits");
}
void validate_ceiling_image(const Image& image, const Json& changes, const Json& saved) {
    validate_ceiling(changes, saved);
    require(saved.empty() ||
                same(ceiling_bindings(image.inspection, voltage_ceiling_selected(changes)), saved["selected"]),
            "Constant voltage BIOS binding changed after preview");
}

std::vector<std::string> verify_ceiling(const Json& observation, const Json& saved, bool restore) {
    if (saved.empty()) return {};
    require(member(saved, "selected").is_object(), "Malformed constant voltage contract");
    check_voltage_limits(observation);
    const Json &before = member(saved, "before"), &after = member(saved, "after");
    const Json& selections = member(saved, "equation_selections");
    verify_equations(EquationEdit::constant, observation["equations"],
                     {{"schema", 1},
                      {"selected", selections},
                      {"before", member(before, "equations")},
                      {"after", member(after, "equations")}},
                     restore);
    std::set<std::string> changed, rails;
    for (const auto& [key, row] : selections.items()) {
        if (same(row["before_uv"], row["after_uv"])) continue;
        changed.insert(key);
        rails.insert(key.size() > 8 ? rail_index(key) : "");
    }
    // ALT feeds the boosted REL limit of every rail; the effective limit is the firmware's own choice.
    const bool alt = any_ends_with(changed, ".ALT.addend");
    verify_peers(observation, restore ? before : after, restore, [&](Json& policy) {
        for (auto& [index, row] : policy["rails"].items()) {
            if (alt || rails.count(index)) row["policy_uv"].erase("effective");
            if (!alt) continue;
            row.erase("boost_uv");
            row["policy_uv"].erase("reliability");
        }
    });
    return keys_of(saved["selected"]);
}

// ---- REL bounds -------------------------------------------------------------------------------------------

constexpr const char* kRelBinding[]{"rail", "role", "equation", "equation_type", "equation_offset",
                                    "sharing_graph_complete", "offsets", "current", "units", "capability",
                                    "upper_clamp_binding", "affected_rail_roots", "affected_clock_roots"};

// Every rail limit whose equation graph reaches this equation. Changing it moves all of them.
void check_rail_roots(const Json& roots, int rail, std::int64_t index) {
    constexpr const char* malformed = "Malformed REL equation or dependency binding";
    require(roots.is_array() && !roots.empty(), "REL has no complete affected rail-root manifest");
    std::set<std::pair<int, std::string>> seen;
    bool own = false;
    for (const Json& root : roots) {
        require(has_exactly(root, {"rail_index", "rail_identity", "role", "selector_offset", "equation",
                                   "dependency_indices"}),
                "Malformed affected REL rail-root record");
        require(integer_in(root["rail_index"], 0, 1), malformed);
        const int affected = root["rail_index"].get<int>();
        require(integer_in(root["rail_identity"], affected + 1, affected + 1) &&
                    (root["role"] == "REL" || root["role"] == "ALT"),
                "REL affects a rail role without an understood policy contract");
        const auto role = root["role"].get<std::string>();
        require(seen.emplace(affected, role).second, "Duplicate affected REL rail root");
        require(
            integer_in(root["selector_offset"], 0, kImageBytes - 2) && integer_in(root["equation"], 0, kLastEquation),
            malformed);
        const Json& dependencies = root["dependency_indices"];
        std::set<std::int64_t> indices;
        require(dependencies.is_array(), "Malformed affected REL root dependencies");
        for (const Json& one : dependencies) {
            require(integer_in(one, 0, kLastEquation), "Malformed affected REL root dependencies");
            require(indices.empty() || one.get<std::int64_t>() > *indices.rbegin(),
                    "Affected root does not depend on the selected REL equation");
            indices.insert(one.get<std::int64_t>());
        }
        const auto equation = root["equation"].get<std::int64_t>();
        require(indices.count(index) && indices.count(equation),
                "Affected root does not depend on the selected REL equation");
        own |= affected == rail && role == "REL" && equation == index;
    }
    require(own, "REL manifest omits its own selected rail root");
}

Json rel_binding(const Json& field, const std::string& key) {
    Json value = members(field, kRelBinding);
    require(!value.is_null(), "Incomplete REL equation-bound BIOS binding");
    require(value["rail"] == rail_name(rail_index(key)) && value["role"] == "REL" &&
                integer_in(value["equation_type"], 7, 7) && value["sharing_graph_complete"] == true &&
                value["units"] == "uV" && value["capability"] == "editable",
            "REL needs an understood multivariate voltage equation and complete dependency graph");
    require(
        integer_in(value["equation"], 0, kLastEquation) && integer_in(value["equation_offset"], 0, kImageBytes - 25),
        "Malformed REL equation or dependency binding");
    const auto offset = value["equation_offset"].get<std::int64_t>();
    require(same(value["offsets"], ends_with(key, ".value") ? Json{offset + 3, offset + 7} : Json::array({offset + 7})),
            "REL must bind exactly its selected BIOS bound floats");
    const Json& loaded = value["upper_clamp_binding"];
    require(has_exactly(loaded, {"index", "lower_uv", "before_uv", "next_index", "variable", "output_type", "variables",
                                 "coefficients"}),
            "Incomplete REL native definition binding");
    require(same(loaded["index"], value["equation"]) && same(loaded["before_uv"], value["current"]),
            "REL BIOS field and native definition binding disagree");
    require(value["affected_clock_roots"].is_array() && value["affected_clock_roots"].empty(),
            "REL has an affected clock root without an understood policy contract");
    check_rail_roots(value["affected_rail_roots"], rail_index(key) == "0" ? 0 : 1,
                     value["equation"].get<std::int64_t>());
    return value;
}
// source holds the field records by key. Two rails may share one equation; then neither can be edited alone.
Json rel_bindings(const Json& selected, const std::function<const Json&(const std::string&)>& source) {
    Json bindings = Json::object();
    std::set<std::int64_t> equations;
    for (const auto& item : selected.items()) {
        Json binding = rel_binding(source(item.key()), item.key());
        require(equations.insert(binding["equation"].get<std::int64_t>()).second,
                "Selected REL controls alias the same equation");
        bindings[item.key()] = std::move(binding);
    }
    return bindings;
}
Json rel_image_bindings(const Json& inspection, const Json& selected) {
    return rel_bindings(selected, [&](const std::string& key) -> const Json& { return field_of(inspection, key); });
}

Json derive_rel(const Json& before, const Json& bindings, const Json& selected) {
    check_voltage_limits(before);
    require(!before["boost_percent"].is_null(), "REL needs the voltage boost request GET");
    const Json checked =
        rel_bindings(selected, [&](const std::string& key) -> const Json& { return member(bindings, key); });
    bool bounds = false;
    for (const auto& item : selected.items()) bounds |= ends_with(item.key(), ".value");
    const Json& rails = before["policy"]["rails"];
    Json selections = Json::object();
    for (const auto& [key, wanted] : selected.items()) {
        require(rails.contains(rail_index(key)), "Selected REL rail has no independent policy readback");
        for (const Json& root : checked[key]["affected_rail_roots"])
            require(rails.contains(std::to_string(root["rail_index"].get<int>())),
                    "An affected REL rail has no independent policy and control readback");
        Json selection = checked[key]["upper_clamp_binding"];
        selection["after_uv"] = constant_uv(wanted, false);
        if (bounds) selection["after_lower_uv"] = selection[ends_with(key, ".value") ? "after_uv" : "lower_uv"];
        selections[key] = std::move(selection);
    }
    Json after = before;
    after["equations"] = project_equations(bounds ? EquationEdit::voltage_bounds : EquationEdit::upper_clamp,
                                           before["equations"], selections);
    // The packets are already in "before" and "after"; a third copy would exceed the receipt's size limit.
    return {
        {"schema", 1},
        {"selected", bindings},
        {"before", before},
        {"after", std::move(after)},
        {"native",
         {{"schema", 1}, {"kind", bounds ? "voltage_bounds" : "upper_clamps"}, {"selected", std::move(selections)}}}};
}

Json plan_rel(dc_gpu* gpu, const Image& image, const Json& changes) {
    const Json selected = voltage_rel_selected(changes);
    if (selected.empty()) return Json::object();
    const Json bindings = rel_image_bindings(image.inspection, selected);
    return derive_rel(read_voltage_limits(gpu), bindings, selected);
}

void validate_rel(const Json& changes, const Json& saved) {
    const Json selected = voltage_rel_selected(changes);
    if (saved.is_object() && saved.empty() && selected.empty()) return;
    require(has_exactly(saved, {"schema", "selected", "before", "after", "native"}) &&
                integer_in(saved["schema"], 1, 1) && saved["selected"].is_object() && !selected.empty() &&
                keys_of(saved["selected"]) == keys_of(selected),
            "Missing or malformed REL equation-bound contract");
    for (const Json& field : saved["selected"])
        require(field.is_object() && field.size() == std::size(kRelBinding), "Malformed saved REL BIOS binding");
    require(same(derive_rel(saved["before"], saved["selected"], selected), saved),
            "REL contract differs from its exact native projection and preserved state");
}
void validate_rel_image(const Image& image, const Json& changes, const Json& saved) {
    validate_rel(changes, saved);
    require(
        saved.empty() || same(rel_image_bindings(image.inspection, voltage_rel_selected(changes)), saved["selected"]),
        "REL BIOS binding changed after preview");
}

std::vector<std::string> verify_rel(const Json& observation, const Json& saved, bool restore) {
    if (saved.empty()) return {};
    const Json& selections = member(member(saved, "native"), "selected");
    Json changes = Json::object();
    for (const auto& [key, row] : selections.items()) changes[key] = member(row, "after_uv");
    validate_rel(changes, saved);
    check_voltage_limits(observation);
    // The contract is exact, so the equations it implies need only be compared.
    const Json& expected = saved[restore ? "before" : "after"];
    require(same(observation["equations"], expected["equations"]),
            "Loaded REL bounds or preserved peers differ from the exact request");

    std::set<std::string> rel, alt;  // rails whose reported limit follows a changed bound
    bool changed = false;
    for (const auto& [key, row] : selections.items()) {
        if (same(row["before_uv"], row["after_uv"]) &&
            (!row.contains("after_lower_uv") || same(row["after_lower_uv"], row["lower_uv"])))
            continue;
        changed = true;
        for (const Json& root : saved["selected"][key]["affected_rail_roots"])
            (root["role"] == "REL" ? rel : alt).insert(std::to_string(root["rail_index"].get<int>()));
    }
    // A nonzero boost is recomputed for all rails whenever REL or ALT is.
    const bool boosted = changed && saved["before"]["boost_percent"] != 0;
    verify_peers(observation, expected, restore, [&](Json& policy) {
        for (auto& [index, row] : policy["rails"].items()) {
            Json& limits = row["policy_uv"];
            if (boosted) row.erase("boost_uv");
            if (boosted || rel.count(index)) limits.erase("reliability");
            if (boosted || rel.count(index) || alt.count(index)) limits.erase("effective");
            if (alt.count(index)) limits.erase("alt_reliability");
        }
    });
    return keys_of(saved["selected"]);
}

}  // namespace

Json read_voltage_boost(dc_gpu* gpu) {
    const Json identity = binding(gpu);
    if (!dc_nvapi_interface_present(gpu, kBoostGet)) return nullptr;
    Bytes packet(kBoostBytes);
    put32(packet, 0, kBoostVersion);
    packet[kBoostPercentAt] = 0xFF;  // a getter that answers nothing leaves an impossible percentage
    Bytes expected = packet;
    const int status = nvapi_call(gpu, kBoostGet, packet);
    require(same(binding(gpu), identity), "Voltage boost GET failed or changed adapter", Fault::transient);
    const int percent = packet[kBoostPercentAt];
    expected[kBoostPercentAt] = packet[kBoostPercentAt];
    require(packet == expected, "Voltage boost GET changed its caller-owned layout", Fault::transient);
    // NvAPI_Status: no implementation, incompatible structure version, not supported.
    if (status == -3 || status == -9 || status == -104) return nullptr;
    require(status == 0 && percent <= 100, "Voltage boost GET failed or did not return a valid request byte",
            Fault::transient);
    return percent;
}

Json read_voltage_limits(dc_gpu* gpu) {
    return with_retry(
        gpu,
        [gpu] {
            return two_samples([gpu] { return sample(gpu); },
                               "Voltage equations, requests or reported limits changed between reads");
        },
        true);
}

void check_voltage_limits(const Json& observation) {
    require(has_exactly(observation, {"equations", "policy", "boost_percent", "rail_control"}),
            "Malformed constant voltage observation");
    check_equations(observation["equations"]);
    check_rail_controls(observation["rail_control"], observation["policy"]);
    require(same(observation["equations"]["identity"], observation["policy"]["identity"]),
            "Equation and voltage policy adapters differ");
    require(observation["boost_percent"].is_null() || integer_in(observation["boost_percent"], 0, 100),
            "Malformed captured voltage boost request byte");
}

void require_restartable(const Json& observation) {
    check_voltage_limits(observation);
    require(
        observation["boost_percent"].is_null() || observation["boost_percent"] == 0,
        "GPU restart resets the nonzero voltage boost request; set boost to 0% before applying BIOS voltage changes");
}

Json voltage_ceiling_selected(const Json& changes) {
    Json selected = rail_fields(changes, {"ALT.addend", "OV.constant"});
    require(selected.empty() || selected.size() == changes.size(),
            "Apply constant voltage ceilings separately from other BIOS fields");
    return selected;
}
Json voltage_rel_selected(const Json& changes) {
    Json selected = rail_fields(changes, {"REL.maximum", "REL.value"});
    require(selected.empty() || selected.size() == changes.size(),
            "Apply REL equation bounds separately from other BIOS fields");
    std::set<std::string> rails;
    for (const auto& item : selected.items())
        require(rails.insert(rail_index(item.key())).second, "Select only one REL operation for each equation");
    return selected;
}

Json voltage_ceiling_contract(const Json& observation, const Json& inspection, const Json& changes) {
    const Json selected = voltage_ceiling_selected(changes);
    if (selected.empty()) return Json::object();
    return derive_ceiling(observation, ceiling_bindings(inspection, selected), selected);
}
Json voltage_rel_contract(const Json& observation, const Json& inspection, const Json& changes) {
    const Json selected = voltage_rel_selected(changes);
    if (selected.empty()) return Json::object();
    return derive_rel(observation, rel_image_bindings(inspection, selected), selected);
}

const Family voltage_ceiling_family{"voltage_ceiling_contracts", "voltage_ceiling", read_voltage_limits, plan_ceiling,
                                    validate_ceiling, validate_ceiling_image, verify_ceiling, true};
const Family voltage_rel_family{"voltage_rel_contracts", "voltage_ceiling", read_voltage_limits, plan_rel,
                                validate_rel, validate_rel_image, verify_rel, true};

}  // namespace druta::ui::overrides
