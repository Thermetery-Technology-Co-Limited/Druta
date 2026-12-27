// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "voltage_policy.h"

#include <algorithm>
#include <cmath>

#include "voltage_equations.h"

namespace druta::ui::overrides {
namespace {

constexpr std::uint32_t kRailControlGet = 0xA3070DB0;
constexpr int kIncompatibleVersion = -9, kNoImplementation = -3, kNotSupported = -104;  // NvAPI_Status

Json microvolts(double millivolts, double low, double high) {
    const double scaled = millivolts * 1000;
    require(
        std::isfinite(scaled) && std::fabs(scaled - std::nearbyint(scaled)) <= 1e-6 && scaled >= low && scaled <= high,
        "Voltage readback does not have understood microvolt units");
    return static_cast<std::int64_t>(std::nearbyint(scaled));
}
Json limit_uv(double millivolts) { return microvolts(millivolts, 0, UINT32_MAX); }
Json offset_uv(double millivolts) { return microvolts(millivolts, INT32_MIN, INT32_MAX); }

std::string rail_name(int rail, int type) {
    const VoltageRail& usual = kVoltageRails[static_cast<std::size_t>(rail)];
    return type == usual.type ? usual.name : "Rail " + std::to_string(rail);
}

Json rail_policy(int rail, int type, const dc_rails_state_set& state, const dc_rails_delta_set& deltas) {
    require(type >= 1 && type <= 8, "Rail INFO identity is not understood");
    require((state.present & deltas.present) >> rail & 1, "Rail readback is unavailable");
    const dc_rails_state_row& limits = state.rails[rail];
    const dc_rails_delta& requests = deltas.rails[rail];
    require(limits.type == static_cast<std::uint32_t>(type), "Rail status identity is not understood");
    require(requests.type >= 0, "Rail control identity is not understood");
    const Json policy{{"reliability", limit_uv(limits.reliability)},
                      {"alt_reliability", limit_uv(limits.alt_reliability)},
                      {"overvoltage", limit_uv(limits.overvoltage)},
                      {"effective", limit_uv(limits.effective)},
                      {"vmin", limit_uv(limits.vmin)}};
    for (const Json& limit : policy) require(limit != 0, "Rail policy contains an unavailable voltage");
    return {{"name", rail_name(rail, type)},
            {"type", type},
            {"control_type", requests.type},
            {"boost_uv", limit_uv(limits.boost_mv)},
            {"policy_uv", policy},
            {"offsets_uv",
             {{"reliability", offset_uv(requests.reliability)},
              {"alt_reliability", offset_uv(requests.alt_reliability)},
              {"overvoltage", offset_uv(requests.overvoltage)},
              {"vmin", offset_uv(requests.vmin)}}}};
}
Json policy_sample(dc_gpu* gpu, const std::map<int, int>* identities) {
    const Json identity = binding(gpu);
    dc_rails_state_set state{};
    dc_rails_delta_set deltas{};
    state.size = sizeof(state);
    deltas.size = sizeof(deltas);
    require(dc_rails_state(gpu, &state) == DC_OK && dc_rails_deltas(gpu, &deltas) == DC_OK,
            "Voltage policy is unavailable", Fault::transient);
    require(same(binding(gpu), identity), "Voltage policy target changed during readback", Fault::identity);
    Json rails = Json::object();
    std::string issues;
    for (int rail = 0; rail < static_cast<int>(kVoltageRails.size()); ++rail) {
        int type = kVoltageRails[static_cast<std::size_t>(rail)].type;
        if (identities) type = identities->count(rail) ? identities->at(rail) : 0;
        try {
            rails[std::to_string(rail)] = rail_policy(rail, type, state, deltas);
        } catch (const Error& error) {
            issues += (issues.empty() ? "rail " : "; rail ") + std::to_string(rail) + ": " + error.what();
        }
    }
    if (rails.empty()) fail("No understood rail policy: " + issues, Fault::transient);
    return {{"identity", identity}, {"rails", rails}};
}

// The minimum voltage may not exceed any other reported limit.
std::int64_t highest_vmin(const Json& policy_uv) {
    std::int64_t lowest = INT64_MAX;
    for (const char* name : kRailLimits)
        if (std::string(name) != "vmin") lowest = std::min(lowest, policy_uv[name].get<std::int64_t>());
    return lowest;
}

Json floor_fields(const Json& changes) { return rail_fields(changes, {"VMIN"}); }
void check_separate(const Json& changes, const Json& selected) {
    for (const auto& item : changes.items())
        require(item.key().compare(0, 8, "voltage.") != 0 || selected.contains(item.key()),
                "Apply VMIN and other voltage-equation changes in separate transactions");
}
Json plan_floor(dc_gpu* gpu, const Image& image, const Json& changes) {
    const Json selected = floor_fields(changes);
    if (selected.empty()) return Json::object();
    check_separate(changes, selected);
    return voltage_floor_contract(read_voltage_policy(gpu), image.inspection, changes);
}

void validate_floor(const Json& changes, const Json& saved) {
    const Json selected = floor_fields(changes);
    if (saved.is_object() && saved.empty()) {
        require(selected.empty(), "Selected VMIN changes have no saved contract");
        return;
    }
    require(has_exactly(saved, {"schema", "selected", "before", "after"}) && integer_in(saved["schema"], 1, 1) &&
                saved["selected"].is_object(),
            "Malformed BIOS voltage contract");
    const Json& entries = saved["selected"];
    require(!selected.empty() && selected.size() == entries.size(), "VMIN changes and saved contract disagree");
    check_voltage_policy(saved["before"]);
    Json after = saved["before"];
    for (const auto& [key, wanted] : selected.items()) {
        require(entries.contains(key), "VMIN changes and saved contract disagree");
        const Json& entry = entries[key];
        const Json& row = member(saved["before"]["rails"], rail_index(key));
        require(has_exactly(entry, {"before_bios_uv", "after_bios_uv"}) &&
                    integer_in(entry["before_bios_uv"], 1, UINT32_MAX) &&
                    integer_in(entry["after_bios_uv"], 1, UINT32_MAX) && is_number(wanted) &&
                    wanted == entry["after_bios_uv"] && !row.is_null(),
                "Malformed selected VMIN binding");
        const auto offset = row["offsets_uv"]["vmin"].get<std::int64_t>();
        require(entry["before_bios_uv"].get<std::int64_t>() + offset == row["policy_uv"]["vmin"],
                "Captured VMIN baseline disagrees");
        const auto desired = entry["after_bios_uv"].get<std::int64_t>() + offset;
        require(desired > 0 && desired <= highest_vmin(row["policy_uv"]),
                "Saved VMIN exceeds the captured upper limits");
        after["rails"][rail_index(key)]["policy_uv"]["vmin"] = desired;
    }
    require(same(after, saved["after"]), "Saved VMIN changes do not preserve peer policy");
}

std::vector<std::string> verify_floor(const Json& policy, const Json& saved, bool restore) {
    if (saved.empty()) return {};
    const Json &expected = member(saved, restore ? "before" : "after"), &selected = member(saved, "selected");
    require(expected.is_object() && selected.is_object(), "Malformed BIOS voltage contract");
    require(same(policy, expected), "Effective VMIN or preserved voltage policy differs from the exact request");
    std::vector<std::string> keys;
    for (const auto& item : selected.items()) keys.push_back(item.key());
    return keys;
}

// ---- rail CONTROL ---------------------------------------------------------------------------------------

void check_packet(const Bytes& packet, std::int64_t version, const std::string& index, const Json& policy_row) {
    const std::size_t rail = index == "0" ? 0 : 1, at = rail_row(rail);
    require(version == kRailControlV2 || version == kRailControlV1, "Rail CONTROL version is not understood",
            Fault::malformed);
    require(u32(packet, 0) == version && u32(packet, 4) == 1u << rail,
            "Rail CONTROL changed its version or singleton inventory", Fault::malformed);
    require(u32(packet, at) == policy_row["control_type"],
            "Rail CONTROL discriminator differs from its independent policy", Fault::malformed);
    for (std::size_t i = 0; i < kRailOffsets.size(); ++i)
        require(i32(packet, at + 4 + 4 * i) == policy_row["offsets_uv"][kRailOffsets[i]],
                "Rail CONTROL offsets differ from the captured policy", Fault::unstable);
}

Json controls_sample(dc_gpu* gpu, const Json& policy) {
    Json rails = Json::object();
    for (const auto& item : policy["rails"].items()) {
        Json row = rail_control(gpu, item.key(), kRailControlV2, policy);
        if (row.is_null()) row = rail_control(gpu, item.key(), kRailControlV1, policy);
        if (row.is_null())
            fail("Rail " + item.key() + " rejects both understood CONTROL layouts", Fault::unsupported);
        rails[item.key()] = std::move(row);
    }
    return {{"identity", policy["identity"]}, {"rails", rails}};
}

}  // namespace

Json rail_fields(const Json& changes, std::initializer_list<const char*> suffixes) {
    require(changes.is_object(), "Voltage changes require a field/value mapping");
    Json selected = Json::object();
    for (const auto& [key, value] : changes.items())
        if (key.size() > 10 && key.compare(0, 8, "voltage.") == 0 && (key[8] == '0' || key[8] == '1') &&
            key[9] == '.' && std::any_of(suffixes.begin(), suffixes.end(), [&](const char* one) {
                return key.compare(10, key.npos, one) == 0;
            }))
            selected[key] = value;
    return selected;
}

std::optional<std::int64_t> whole(const Json& value) {
    constexpr std::int64_t exact = std::int64_t{1} << 53;  // beyond it a float no longer holds every integer
    if (integer_in(value, -exact, exact)) return value.get<std::int64_t>();
    if (!value.is_number_float()) return std::nullopt;
    const double number = value.get<double>();
    if (!(std::fabs(number) <= static_cast<double>(exact)) || std::trunc(number) != number) return std::nullopt;
    return static_cast<std::int64_t>(number);
}

Json read_voltage_policy(dc_gpu* gpu, const std::map<int, int>* identities) {
    // Rediscovering the rail getters keeps the session's captured restore values.
    return with_retry(
        gpu,
        [&] {
            return two_samples([&] { return policy_sample(gpu, identities); },
                               "Voltage policy changed between fresh reads");
        },
        true, [](dc_gpu* stale) { dc_rails_refresh(stale); });
}

void check_voltage_policy(const Json& policy, bool any_type) {
    require(has_exactly(policy, {"identity", "rails"}), "Malformed captured voltage policy");
    check_identity(policy["identity"], "Captured voltage policy");
    require(policy["rails"].is_object() && !policy["rails"].empty(), "Malformed captured voltage rails");
    for (const auto& [index, row] : policy["rails"].items()) {
        require((index == "0" || index == "1") &&
                    has_exactly(row, {"name", "type", "control_type", "boost_uv", "policy_uv", "offsets_uv"}),
                "Malformed captured voltage rail");
        const int rail = index == "0" ? 0 : 1, usual = kVoltageRails[static_cast<std::size_t>(rail)].type;
        require(integer_in(row["type"], 1, 8) && (any_type || row["type"] == usual) &&
                    row["name"] == rail_name(rail, row["type"].get<int>()),
                "Malformed captured voltage rail identity");
        require(integer_in(row["boost_uv"], 0, UINT32_MAX) && integer_in(row["control_type"], 0, UINT32_MAX),
                "Malformed captured voltage metadata");
        const Json& limits = row["policy_uv"];
        const Json& offsets = row["offsets_uv"];
        require(
            limits.is_object() && limits.size() == kRailLimits.size() && offsets.is_object() &&
                offsets.size() == kRailOffsets.size() &&
                std::all_of(kRailLimits.begin(), kRailLimits.end(),
                            [&](const char* name) { return integer_in(member(limits, name), 1, UINT32_MAX); }) &&
                std::all_of(kRailOffsets.begin(), kRailOffsets.end(),
                            [&](const char* name) { return integer_in(member(offsets, name), INT32_MIN, INT32_MAX); }),
            "Malformed captured voltage values");
    }
}

Json voltage_floor_contract(const Json& policy, const Json& inspection, const Json& changes) {
    const Json selected = floor_fields(changes);
    if (selected.empty()) return Json::object();
    check_separate(changes, selected);
    check_voltage_policy(policy);
    Json after = policy, entries = Json::object();
    for (const auto& [key, wanted] : selected.items()) {
        const Json& field = field_of(inspection, key);
        const Json& rail = member(policy["rails"], rail_index(key));
        if (rail.is_null() || member(field, "rail") != rail["name"] || member(field, "role") != "VMIN" ||
            member(field, "equation_type") != 1 || member(field, "shared") != false || member(field, "units") != "uV" ||
            member(field, "capability") != "editable")
            fail(key + ": no independent constant-equation/rail binding");
        const auto value = whole(wanted), current = whole(member(field, "current"));
        require(value.has_value(), "VMIN requires whole microvolts");
        const auto offset = rail["offsets_uv"]["vmin"].get<std::int64_t>();
        if (!current || *current + offset != rail["policy_uv"]["vmin"])
            fail(key + ": BIOS plus retained offset differs from effective VMIN");
        if (*value + offset <= 0 || *value + offset > highest_vmin(rail["policy_uv"]))
            fail(key + ": VMIN would exceed a currently reported upper limit");
        after["rails"][rail_index(key)]["policy_uv"]["vmin"] = *value + offset;
        entries[key] = {{"before_bios_uv", field["current"]}, {"after_bios_uv", *value}};
    }
    return {{"schema", 1}, {"selected", entries}, {"before", policy}, {"after", after}};
}

const Family voltage_floor_family{"voltage_contracts", "voltage_policy",
                                  [](dc_gpu* gpu) { return read_voltage_policy(gpu); },
                                  plan_floor, validate_floor, nullptr, verify_floor, false};

Json rail_control(dc_gpu* gpu, const std::string& index, std::uint32_t version, const Json& policy) {
    require(same(binding(gpu), policy["identity"]), "Rail CONTROL target differs from the captured policy",
            Fault::identity);
    Bytes packet(kRailControlBytes);
    put32(packet, 0, version);
    put32(packet, 4, index == "0" ? 1 : 2);
    const int status = nvapi_call(gpu, kRailControlGet, packet);
    require(same(binding(gpu), policy["identity"]), "Rail CONTROL target changed during GET", Fault::identity);
    if (status == kIncompatibleVersion) return nullptr;
    if (status != 0)
        fail("Rail " + index + " CONTROL GET failed with NVAPI status " + std::to_string(status),
             status == kNoImplementation || status == kNotSupported ? Fault::unsupported : Fault::transient);
    check_packet(packet, version, index, policy["rails"][index]);
    return {{"version", version}, {"payload_hex", hex(packet)}};
}

Json read_rail_controls(dc_gpu* gpu, const Json& policy) {
    check_voltage_policy(policy);
    return with_retry(gpu, [&] {
        return two_samples([&] { return controls_sample(gpu, policy); },
                           "Raw rail CONTROL packets changed between fresh reads");
    });
}

void check_rail_controls(const Json& controls, const Json& policy) {
    check_voltage_policy(policy);
    require(has_exactly(controls, {"identity", "rails"}), "Malformed raw rail CONTROL observation");
    require(same(controls["identity"], policy["identity"]), "Raw rail CONTROL and policy identify different adapters");
    require(controls["rails"].is_object() && controls["rails"].size() == policy["rails"].size(),
            "Raw rail CONTROL must preserve exactly the independently present policy rails");
    for (const auto& [index, row] : controls["rails"].items()) {
        const Json& policy_row = member(policy["rails"], index);
        require(!policy_row.is_null(), "Raw rail CONTROL must preserve exactly the independently present policy rails");
        require(has_exactly(row, {"version", "payload_hex"}) && integer_in(row["version"], 0, UINT32_MAX),
                "Malformed raw rail CONTROL row");
        check_packet(unhex(row["payload_hex"], kRailControlBytes), row["version"].get<std::int64_t>(), index,
                     policy_row);
    }
}

}  // namespace druta::ui::overrides
