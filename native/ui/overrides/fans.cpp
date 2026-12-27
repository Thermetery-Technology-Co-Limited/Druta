// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "fans.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <set>

namespace druta::ui::overrides {
namespace fans {

std::string command_name(const Packet& packet) {
    char text[16];
    std::snprintf(text, sizeof(text), "0x%08X", packet.command);
    return text;
}
std::vector<int> rows_in(std::uint32_t mask) {
    std::vector<int> rows;
    for (int index = 0; index < kCapacity; ++index)
        if (mask >> index & 1) rows.push_back(index);
    return rows;
}
Bytes row_of(const Bytes& bytes, const Packet& packet, int index) {
    const auto at = bytes.begin() + static_cast<std::ptrdiff_t>(packet.first + index * packet.stride);
    return {at, at + static_cast<std::ptrdiff_t>(packet.stride)};
}
Bytes get(dc_gpu* gpu, const Json& identity, const Packet& packet, const char* what, std::uint32_t mask) {
    Bytes request(packet.bytes);
    put32(request, 4, mask);
    return rm_get(gpu, identity, packet.command, packet.bytes, what, &request);
}

void stamp(Json& observation, const Json& identity) {
    observation["slot"] = identity.at("slot");
    observation["architecture"] = identity.at("architecture");
    observation["identity"] = identity;
    observation["stable_reads"] = 2;
}
void require_identity(const Json& identity, const std::string& what) {
    if (!has_exactly(identity, {"slot", "architecture", "device_id", "subsystem_id"}))
        fail(what + " has no exact adapter identity");
    std::uint32_t domain = 0, bus = 0, device = 0, function = 0;
    const Json& slot = identity.at("slot");
    if (!slot.is_string() ||
        dc_parse_slot(slot.get_ref<const std::string&>().c_str(), &domain, &bus, &device, &function) != DC_OK ||
        domain != 0 || bus > 255 || device > 31 || function > 7)
        fail(what + " has an invalid PCI address");
    if (!integer_in(identity.at("architecture"), 0, UINT32_MAX) || !integer_in(identity.at("device_id"), 0, 0xFFFF) ||
        !integer_in(identity.at("subsystem_id"), 0, UINT32_MAX))
        fail(what + " has an invalid adapter identity");
    // NVML's Pascal to Blackwell and later generations, the ones with these inventories.
    if (!integer_in(identity.at("architecture"), 4, 10)) fail(what + " requires a Pascal-or-later architecture");
}
void require_stamp(const Json& observation, const std::string& what) {
    const Json& identity = member(observation, "identity");
    require_identity(identity, what);
    if (!same(member(observation, "slot"), identity.at("slot")) ||
        !same(member(observation, "architecture"), identity.at("architecture")))
        fail(what + " disagrees with its adapter identity");
    if (!same(member(observation, "stable_reads"), 2)) fail(what + " needs two stable fresh reads");
}

std::optional<Key> split_key(const std::string& key, const std::string& group) {
    const std::string prefix = group + ".";
    if (key.compare(0, prefix.size(), prefix) != 0) return std::nullopt;
    const std::size_t dot = key.find('.', prefix.size());
    if (dot == std::string::npos) return std::nullopt;
    const std::string digits = key.substr(prefix.size(), dot - prefix.size());
    if (digits.empty() || digits.find_first_not_of("0123456789") != std::string::npos ||
        (digits.size() > 1 && digits[0] == '0'))
        return std::nullopt;
    return Key{digits.size() > 9 ? INT32_MAX : std::stoi(digits), key.substr(dot + 1)};
}
Json without(Json values, const std::vector<std::string>& keys) {
    for (const std::string& key : keys) values.erase(key);
    return values;
}
std::map<int, const Json*> indexed(const Json& rows, const char* what) {
    if (!rows.is_array()) fail(std::string(what) + " rows are unavailable");
    std::map<int, const Json*> result;
    for (const Json& row : rows) {
        const Json& index = member(row, "index");
        if (!integer_in(index, 0, kCapacity - 1) || !result.emplace(index.get<int>(), &row).second)
            fail(std::string(what) + " contains invalid or duplicate indices");
    }
    return result;
}
void require_unique_fields(const Json& inspection) {
    std::set<std::string> seen;
    for (const Json& field : member(inspection, "fields"))
        require(member(field, "key").is_string() && seen.insert(field["key"]).second,
                "BIOS inspection fields are invalid or duplicated");
}

std::int64_t whole(const Json& value, std::int64_t low, std::int64_t high, const std::string& what) {
    const double number = is_number(value) ? value.get<double>() : NAN;
    if (!(number >= low && number <= high && number == std::floor(number)))
        fail(what + " needs a whole value in " + std::to_string(low) + ".." + std::to_string(high));
    return static_cast<std::int64_t>(number);
}
std::int64_t duty_q16(std::int64_t percent) { return percent * 65536 / 100 + (percent * 65536 % 100 > 50); }

}  // namespace fans

namespace {

using namespace fans;

struct Role {
    const char *name, *source, *units, *raw_units;
    std::int64_t low, high, raw_high;  // of the BIOS value, and of the driver's
};
constexpr Role kRoles[] = {
    {"level_minimum", "duty_minimum_q16", "%", "q16_fraction", 0, 100, 65536},
    {"level_maximum", "duty_maximum_q16", "%", "q16_fraction", 0, 100, 65536},
    {"rpm_minimum", "rpm_minimum", "RPM", "RPM", 0, 65535, 65535},
    {"rpm_maximum", "rpm_maximum", "RPM", "RPM", 0, 65535, 65535},
    {"pwm_hz", "pwm_frequency_hz", "Hz", "Hz", 1, 0xFFFFFF, 0xFFFFFF},
};
constexpr const Role& kPwm = kRoles[4];

std::string field_key(int index, const Role& role) { return "fan." + std::to_string(index) + "." + role.name; }

const Json& layout() {
    static const Json value = {{"group", "fan2x"},
                               {"capacity", kCapacity},
                               {"info_command", command_name(kCoolerInfo)},
                               {"control_command", command_name(kCoolerControl)},
                               {"info_bytes", kCoolerInfo.bytes},
                               {"control_bytes", kCoolerControl.bytes},
                               {"info_offset", kCoolerInfo.first},
                               {"info_stride", kCoolerInfo.stride},
                               {"control_offset", kCoolerControl.first},
                               {"control_stride", kCoolerControl.stride}};
    return value;
}

std::uint32_t inventory(std::uint32_t mask) {
    require(mask >> kCapacity == 0, "Fan2X inventory mask has an unrecognized geometry", Fault::malformed);
    return mask;
}
std::uint32_t saved_inventory(const Json& text) { return inventory(u32(unhex(text, 4), 0)); }

void require_roles(const Json& roles, std::uint32_t mask) {
    require(has_exactly(roles, {"1", "2", "3", "4"}), "Fan2X needs the four client-role mapping entries");
    std::set<int> targets;
    for (const Json& index : roles) {
        if (index.is_null()) continue;
        require(integer_in(index, 0, kCapacity - 1) && mask >> index.get<int>() & 1,
                "Fan2X client-role mapping is outside the inventory");
        require(targets.insert(index.get<int>()).second, "Fan2X client-role mapping has duplicate targets");
    }
}

bool understood_type(const Json& row) { return member(row, "type") == 2 || member(row, "type") == 3; }

// {role: value} of a row whose bounds are all understood, or null.
Json bounds_of(const Json& row) {
    if (!understood_type(row) || member(row, "type") != member(row, "control_type")) return {};
    Json bounds;
    for (const Role& role : kRoles) {
        if (&role == &kPwm) continue;
        const Json& value = member(row, role.source);
        if (!integer_in(value, role.low, role.raw_high)) return {};
        bounds[role.name] = value;
    }
    const bool ordered =
        bounds["level_minimum"] < bounds["level_maximum"] && bounds["rpm_minimum"] <= bounds["rpm_maximum"];
    return ordered ? bounds : Json();
}

// The PWM frequency comes from INFO alone, so it stays available on a row whose
// CONTROL half is not understood. The routing selectors are kept raw.
Json pwm_shape(const Json& entries) {
    Json bindings = Json::object(), values = Json::object();
    for (const Json& row : entries) {
        const Json &value = member(row, kPwm.source), &selector = member(row, "info_control_selector_raw"),
                   &gpio = member(row, "info_gpio_function_raw"), &function = member(row, "info_pwm_function_raw");
        if (!understood_type(row) || !integer_in(value, kPwm.low, kPwm.raw_high) || !integer_in(selector, 0, 255) ||
            !integer_in(gpio, 0, UINT32_MAX) || !integer_in(function, 0, UINT32_MAX))
            continue;
        const int index = row["index"];
        bindings[std::to_string(index)] = {{"type", row["type"]},
                                           {"control_selector_raw", selector},
                                           {"gpio_function_raw", gpio},
                                           {"pwm_function_raw", function}};
        values[field_key(index, kPwm)] = value;
    }
    return {{"bindings", std::move(bindings)}, {"values", std::move(values)}};
}

Json capture_coolers(dc_gpu* gpu) {
    const Json identity = binding(gpu);
    for (const std::uint32_t getter : {0x35AED5E8u, 0x814B209Fu})
        require(dc_nvapi_interface_present(gpu, getter) != 0, "ClientFanCoolers getter export is unavailable",
                Fault::unsupported);
    const Bytes info = get(gpu, identity, kCoolerInfo, "Fan2X");
    const Bytes control = get(gpu, identity, kCoolerControl, "Fan2X", inventory(u32(info, 4)));
    Json observation = decode_coolers(info, control);
    stamp(observation, identity);
    return observation;
}

// ---- the contract ---------------------------------------------------------------------------------------

struct Selected {
    std::string key;
    int index;
    const Role* role;
};
std::optional<Selected> parse(const std::string& key) {
    const auto parts = split_key(key, "fan");
    if (parts)
        for (const Role& role : kRoles)
            if (parts->role == role.name) return Selected{key, parts->index, &role};
    return std::nullopt;
}
std::vector<Selected> selection(const Json& changes) {
    require(changes.is_object(), "Fan changes must be a mapping");
    std::vector<Selected> selected;
    for (const auto& [key, value] : changes.items()) {
        if (key.rfind("fan.", 0) != 0 || key == "fan.zero_rpm") continue;
        const auto parsed = parse(key);
        require(parsed.has_value(), "Selected fan field has no established runtime semantics");
        selected.push_back(*parsed);
    }
    return selected;
}

std::int64_t driver_value(const Role& role, const Json& value) {
    const std::int64_t number = whole(value, role.low, role.high, std::string("Fan2X ") + role.name);
    return role.high == 100 ? duty_q16(number) : number;
}

Json merged(const Json& shape) {
    Json values = shape.at("bounds");
    values.update(shape.at("pwm").at("values"));
    return values;
}
bool client_visible(const Json& state, int index) {
    return index < kCapacity && saved_inventory(state.at("client_mask_hex")) >> index & 1 &&
           !client_ids(state.at("client_id_to_index"), index).empty();
}
// The part of a receipt that follows from its key.
Json receipt_of(const Selected& field, const std::vector<std::string>& keys) {
    return {{"schema", 1},
            {"kind", field.role == &kPwm ? "fan2x_pwm" : "fan2x_bound"},
            {"index", field.index},
            {"role", field.role->name},
            {"unit", field.role->raw_units},
            {"selected_fields", keys}};
}

Json plan_bounds(dc_gpu* gpu, const Image& image, const Json& changes) {
    if (selection(changes).empty()) return Json::object();
    Json observation;
    try {
        observation = read_coolers(gpu);
    } catch (const Error& error) {
        fail(std::string("Fan2X metadata is unavailable: ") + error.what(), error.fault);
    }
    return fan_bounds_contract(observation, image.inspection, changes);
}

// These contracts repeat the untouched driver state, so only an observation can
// judge them, and refusing a saved one here would also block its undo.
void accept_saved(const Json&, const Json&) {}

std::vector<std::string> verify_bounds(const Json& observation, const Json& saved, bool restore) {
    require(saved.is_object(), "Fan2X contracts must be a mapping");
    if (saved.empty()) return {};
    const Json shape = cooler_shape(observation), values = merged(shape);
    std::vector<std::string> keys;
    for (const auto& [key, receipt] : saved.items()) keys.push_back(key);
    const Json& unchanged = member(saved.begin().value(), "unchanged");
    const bool has_pwm = unchanged.is_object() && unchanged.contains("pwm");
    for (const auto& [key, receipt] : saved.items()) {
        const auto field = parse(key);
        require(field && has_exactly(receipt, {"schema", "kind", "index", "role", "unit", "before", "after",
                                               "selected_fields", "unchanged"}),
                "Unknown or malformed Fan2X contract");
        const Json expected = receipt_of(*field, keys);
        for (const auto& [name, value] : expected.items())
            require(same(receipt.at(name), value), "Malformed Fan2X contract identity or selected fields");
        for (const char* when : {"before", "after"})
            require(integer_in(receipt.at(when), field->role->low, field->role->raw_high),
                    "Malformed Fan2X contract bounds");
        require(same(receipt.at("unchanged"), unchanged), "Fan2X contracts disagree about their unchanged peers");
        require(client_visible(shape.at("state"), field->index), "Fan2X contract selects an unmapped or hidden row");
        require(field->role != &kPwm || has_pwm, "Fan2X PWM contract omits its routing and peer metadata");
    }
    // Receipts written before PWM was understood have no "pwm" member.
    require(has_pwm ? has_exactly(unchanged, {"state", "bounds", "pwm"}) : has_exactly(unchanged, {"state", "bounds"}),
            "Malformed Fan2X unchanged-state contract");
    require(same(unchanged.at("state"), shape.at("state")), "Fan2X target, inventory or role mapping changed");
    require(same(unchanged.at("bounds"), without(shape.at("bounds"), keys)),
            "Fan2X untouched peer bounds changed or are unavailable");
    if (has_pwm) {
        const Json &pwm = unchanged.at("pwm"), &active = shape.at("pwm");
        require(has_exactly(pwm, {"bindings", "values"}), "Malformed Fan2X PWM peer contract");
        require(same(pwm.at("bindings"), active.at("bindings")), "Fan2X PWM routing identity or availability changed");
        require(same(pwm.at("values"), without(active.at("values"), keys)),
                "Fan2X untouched peer PWM frequency changed or is unavailable");
    }
    for (const auto& [key, receipt] : saved.items())
        if (!same(member(values, key), receipt.at(restore ? "before" : "after")))
            fail(key + ": Fan2X metadata differs from the expected active value");
    return keys;
}

}  // namespace

namespace fans {

std::vector<int> client_ids(const Json& roles, int index) {
    std::vector<int> ids;
    for (const auto& [role, target] : roles.items())
        if (target == index) ids.push_back(std::stoi(role));
    return ids;
}

Json decode_coolers(const Bytes& info, const Bytes& control) {
    require(info.size() == kCoolerInfo.bytes && control.size() == kCoolerControl.bytes,
            "Unexpected Fan2X parameter geometry", Fault::malformed);
    const std::uint32_t mask = inventory(u32(info, 4)), clients = inventory(u32(info, 0xC));
    require(mask == u32(control, 4) && info[0] == control[0],
            "Fan2X INFO and CONTROL group identifiers or masks disagree", Fault::malformed);
    require(!(clients & ~mask), "Fan2X client mask is outside the inventory", Fault::malformed);
    Json roles;
    for (int id = 0; id < 4; ++id)
        roles[std::to_string(id + 1)] = info[0x10 + id] == 255 ? Json() : Json(info[0x10 + id]);
    require_roles(roles, mask);

    Json entries = Json::array();
    for (const int index : rows_in(mask)) {
        const Bytes raw = row_of(info, kCoolerInfo, index), ctl = row_of(control, kCoolerControl, index);
        Json issues = Json::array();
        Json row = {{"index", index},
                    {"type", raw[0]},
                    {"control_type", ctl[0]},
                    {"client_ids", client_ids(roles, index)},
                    {"client_visible", (clients >> index & 1) != 0},
                    {"info_hex", hex(raw)},
                    {"control_hex", hex(ctl)}};
        if (understood_type(row)) {
            row["info_gpio_function_raw"] = u32(raw, 8);
            row["info_control_selector_raw"] = raw[0xE];
            row["info_pwm_function_raw"] = u32(raw, 0x14);
            row["pwm_frequency_hz"] = u32(raw, 0x18);
            if (!integer_in(row["pwm_frequency_hz"], kPwm.low, kPwm.raw_high))
                issues.push_back("PWM frequency is outside its nonzero unsigned BIOS-24-bit range");
        }
        if (raw[0] != ctl[0]) {
            issues.push_back("INFO and CONTROL row types disagree");
        } else if (understood_type(row)) {
            row["rpm_minimum"] = u32(ctl, 8);
            row["rpm_maximum"] = u32(ctl, 0xC);
            row["control_override_flag_raw"] = ctl[0x10];
            row["control_request_raw"] = u32(ctl, 0x14);
            row["duty_minimum_q16"] = u32(ctl, 0x18);
            row["duty_maximum_q16"] = u32(ctl, 0x1C);
            if (bounds_of(row).is_null())
                issues.push_back("Bounds are outside the traced duty Q16 / unsigned BIOS-word ranges");
        } else {
            issues.push_back("Row type has no established semantic decoder");
        }
        row["issues"] = std::move(issues);
        entries.push_back(std::move(row));
    }
    Json observation = layout();
    observation["group_id"] = info[0];
    observation["mask_hex"] = hex({info.begin() + 4, info.begin() + 8});
    observation["client_mask_hex"] = hex({info.begin() + 0xC, info.begin() + 0x10});
    observation["client_id_to_index"] = std::move(roles);
    observation["entries"] = std::move(entries);
    return observation;
}

Json cooler_shape(const Json& observation) {
    require(observation.is_object(), "Fan2X observation is unavailable");
    for (const auto& [name, value] : layout().items())
        require(same(member(observation, name), value), "Fan2X observation has an unrecognized layout");
    require_stamp(observation, "Fan2X observation");
    const std::uint32_t mask = saved_inventory(member(observation, "mask_hex")),
                        clients = saved_inventory(member(observation, "client_mask_hex"));
    require(!(clients & ~mask), "Fan2X client mask is outside the inventory");
    const Json &roles = member(observation, "client_id_to_index"), &group = member(observation, "group_id");
    require_roles(roles, mask);
    require(integer_in(group, 0, 255), "Fan2X group identity is invalid");

    const Json& entries = member(observation, "entries");
    const auto rows = indexed(entries, "Fan2X inventory");
    Json bounds = Json::object(), row_types = Json::array(), bound_indices = Json::array();
    std::vector<int> present;
    for (const auto& [index, entry] : rows) {
        const Json &row = *entry, &selector = member(row, "info_control_selector_raw");
        require(integer_in(member(row, "type"), 0, 255) && integer_in(member(row, "control_type"), 0, 255),
                "Fan2X inventory contains an invalid row");
        require(same(member(row, "client_visible"), (clients >> index & 1) != 0) &&
                    same(member(row, "client_ids"), client_ids(roles, index)),
                "Fan2X row disagrees with its client-role mapping");
        require(selector.is_null() || integer_in(selector, 0, 255), "Fan2X row has an invalid control selector");
        // The inventory identity in saved receipts holds the selector only for
        // a row whose INFO and CONTROL agree.
        const bool matched = understood_type(row) && row["type"] == row["control_type"];
        row_types.push_back({index, row["type"], row["control_type"], matched ? selector : Json()});
        const Json understood = bounds_of(row);
        if (!understood.is_null()) bound_indices.push_back(index);
        for (const Role& role : kRoles)
            if (understood.contains(role.name)) bounds[field_key(index, role)] = understood[role.name];
        present.push_back(index);
    }
    require(present == rows_in(mask), "Fan2X typed inventory differs from its mask");
    return {{"state",
             {{"identity", observation["identity"]},
              {"layout", layout()},
              {"group_id", group},
              {"mask_hex", observation["mask_hex"]},
              {"client_mask_hex", observation["client_mask_hex"]},
              {"client_id_to_index", roles},
              {"row_types", std::move(row_types)},
              {"bound_indices", std::move(bound_indices)}}},
            {"bounds", std::move(bounds)},
            {"pwm", pwm_shape(entries)}};
}

Json read_coolers(dc_gpu* gpu) {
    return stable_read(gpu, [gpu] { return capture_coolers(gpu); },
                       "Fan2X identity, inventory, bounds or PWM metadata changed between reads; retry", cooler_shape);
}

}  // namespace fans

Json fan_bounds_contract(const Json& observation, const Json& inspection, const Json& changes) {
    const std::vector<Selected> selected = selection(changes);
    if (selected.empty()) return Json::object();
    require_unique_fields(inspection);
    const Json shape = cooler_shape(observation), values = merged(shape);
    const Json& state = shape.at("state");
    Json after = values;
    std::vector<std::string> keys;
    for (const Selected& field : selected) {
        keys.push_back(field.key);
        if (!values.contains(field.key) || !client_visible(state, field.index))
            fail(field.key + ": selected Fan2X row has no understood client-visible metadata");
        // A bound is meaningful only with its three peers; the PWM frequency stands alone.
        for (const Role& peer : kRoles) {
            if ((&peer == &kPwm) != (field.role == &kPwm)) continue;
            const std::string peer_key = field_key(field.index, peer);
            const Json& bios = field_of(inspection, peer_key);
            if (member(bios, "units") != peer.units)
                fail(field.key + ": BIOS fan metadata or units are unavailable");
            if (!same(member(bios, "client_id_to_index"), state.at("client_id_to_index")))
                fail(field.key + ": BIOS and runtime client-role mappings disagree");
            if (driver_value(peer, member(bios, "current")) != values.at(peer_key))
                fail(field.key + ": driver fan metadata differs from the decoded BIOS value");
        }
        after[field.key] = driver_value(*field.role, changes.at(field.key));
    }
    for (const Selected& field : selected) {
        if (field.role == &kPwm) continue;
        const std::string row = "fan." + std::to_string(field.index) + ".";
        require(after[row + "level_minimum"] < after[row + "level_maximum"] &&
                    after[row + "rpm_minimum"] <= after[row + "rpm_maximum"],
                "Selected Fan2X minimum exceeds its maximum");
    }
    const Json& pwm = shape.at("pwm");
    const Json unchanged = {{"state", state},
                            {"bounds", without(shape.at("bounds"), keys)},
                            {"pwm", {{"bindings", pwm.at("bindings")}, {"values", without(pwm.at("values"), keys)}}}};
    Json contract;
    for (const Selected& field : selected) {
        Json receipt = receipt_of(field, keys);
        receipt["before"] = values.at(field.key);
        receipt["after"] = after.at(field.key);
        receipt["unchanged"] = unchanged;
        contract[field.key] = std::move(receipt);
    }
    return contract;
}

const Family fan_bounds_family{"fan_contracts", "fan_bounds", read_coolers,  plan_bounds,
                               accept_saved,    nullptr,      verify_bounds, false};

}  // namespace druta::ui::overrides
