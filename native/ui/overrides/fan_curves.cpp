// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "fans.h"

#include <algorithm>
#include <set>

namespace druta::ui::overrides {
namespace {

using namespace fans;

// Offsets in an INFO and a CONTROL policy row. Temperatures are Q8 C, duty Q16.
constexpr std::size_t kStopSupport = 14, kStopDefault = 15, kStopCurrent = 0x48, kStopLow = 0x4C, kStopHigh = 0x50,
                      kPoints = 0x24, kPointStride = 12;
constexpr std::int64_t kMaximumQ8 = 110 * 256;

// The mode and identity of a policy row, with the encodings a receipt may hold.
struct Meta {
    const char* name;
    std::int64_t low, high;
};
constexpr Meta kMeta[] = {
    {"policy_selector_raw", 0, 255},
    {"point2_thermal_relative_flag", 0, 1},
    {"flag4_raw", 0, 1},
    {"point2_thermal_offset_q8", -32768 * 8, 32767 * 8},
    {"curve_unit_selector_raw", 0, 1},
    {"stop_support_flag_raw", 0, 1},
    {"stop_default_enabled_raw", 0, 1},
    {"stop_current_enabled_raw", 0, 1},
    {"stop_word_44_raw", 0, 65535},
    {"stop_selector_46_raw", 0, 255},
};
// A route's members, their BIOS counterparts and largest encodings.
struct RouteMember {
    const char *name, *bios;
    std::int64_t high;
};
constexpr RouteMember kRouteMembers[] = {{"route_kind_raw", "kind", 255},
                                         {"cooler_index", "cooler_index", kCapacity - 1},
                                         {"word_04_raw", "word", 65535},
                                         {"policy_mask_a", "policy_mask_a", 0xFFFF},
                                         {"policy_mask_b", "policy_mask_b", 0xFFFF}};

const Json& layout() {
    static const Json value = {{"group", "fan_policy_v20"},
                               {"capacity", kCapacity},
                               {"info_command", command_name(kPolicyInfo)},
                               {"control_command", command_name(kPolicyControl)},
                               {"routing_command", command_name(kRoutes)},
                               {"info_bytes", kPolicyInfo.bytes},
                               {"control_bytes", kPolicyControl.bytes},
                               {"routing_bytes", kRoutes.bytes}};
    return value;
}

std::string stop_key(int index, const char* role) { return "fan_stop." + std::to_string(index) + "." + role; }
std::string point_key(int index, int point, const std::string& role) {
    return "fan_curve." + std::to_string(index) + "." + std::to_string(point) + "." + role;
}
bool is_coordinate(const std::string& role) { return role == "level" || role == "rpm"; }

// Every editable value of a decoded row, in driver units.
Json values_of(const Json& row) {
    const int index = row.at("index");
    Json values = {{stop_key(index, "low"), row.at("stop_low_q8")}, {stop_key(index, "high"), row.at("stop_high_q8")}};
    for (const Json& point : row.at("curve")) {
        const int number = point.at("point");
        values[point_key(index, number, "temperature")] = point.at("temperature_q8");
        values[point_key(index, number, "level")] = point.at("duty_q16");
        values[point_key(index, number, "rpm")] = point.at("rpm");
    }
    return values;
}

// ---- BIOS and requested values -----------------------------------------------------------------------------

std::int64_t temperature_q8(const Json& value, double low, double high, const std::string& what) {
    const double degrees = is_number(value) ? value.get<double>() : -1;
    if (!(degrees >= low && degrees <= high)) fail(what + " is outside the understood range");
    if (degrees * 32 != static_cast<double>(static_cast<std::int64_t>(degrees * 32)))
        fail(what + " must use steps of 1/32 C");
    return static_cast<std::int64_t>(degrees * 256);
}
// An unchanged BIOS value may lie outside what an edit accepts.
std::int64_t stored_value(const std::string& units, const Json& value) {
    if (units == "C") return temperature_q8(value, 0, 65535 / 32.0, "Stored fan-policy temperature");
    if (units == "%") return duty_q16(whole(value, 0, 100, "Stored fan-policy level"));
    return whole(value, 0, 65535, "Stored fan-policy rpm");
}
std::int64_t requested_value(const std::string& role, const Json& value) {
    if (role == "level") return duty_q16(whole(value, 0, 100, "Fan-policy level"));
    if (role == "rpm") return whole(value, 0, 32767, "Fan-policy rpm");
    return temperature_q8(value, role == "temperature" ? 0 : 1 / 32.0, 110, "Fan-policy temperature");
}
// The request that a saved driver value came from. Not every raw value has one.
Json request_of(const std::string& role, const Json& raw) {
    require(integer_in(raw, 0, role == "level" ? 65536 : role == "rpm" ? 32767 : kMaximumQ8),
            "Fan-policy receipt has an invalid raw value");
    const std::int64_t number = raw.get<std::int64_t>();
    const Json value = role == "level" ? Json((number * 100 + 32768) / 65536)
                       : role == "rpm" ? Json(number)
                                       : Json(static_cast<double>(number) / 256);
    require(requested_value(role, value) == number, "Fan-policy receipt value does not match its BIOS encoding");
    return value;
}

// ---- the driver's state --------------------------------------------------------------------------------------

// Rebuilds a packet from its saved header and rows; the rows must be the ones its mask names.
Bytes rebuild(const Packet& packet, const Json& header, const Json& rows, const char* text) {
    Bytes bytes = unhex(header, packet.first);
    bytes.resize(packet.bytes);
    std::vector<int> present;
    for (const auto& [index, row] : indexed(rows, "Fan-policy inventory")) {
        const Bytes raw = unhex(member(*row, text), packet.stride);
        std::copy(raw.begin(), raw.end(),
                  bytes.begin() + static_cast<std::ptrdiff_t>(packet.first + index * packet.stride));
        present.push_back(index);
    }
    require(u32(bytes, 4) >> kCapacity == 0 && present == rows_in(u32(bytes, 4)),
            "Fan-policy rows disagree with their inventory");
    return bytes;
}

struct Policies {
    Json state, values, decoded;
};
// Decodes the saved packets again; the decoded members of an observation are only for display.
Policies policy_shape(const Json& observation) {
    require(same(member(observation, "layout"), layout()), "Fan-policy observation has an unrecognized layout");
    require_stamp(observation, "Fan policy");
    const Json &entries = member(observation, "entries"), &routing = member(observation, "routing_available");
    const Bytes info = rebuild(kPolicyInfo, member(observation, "info_header_hex"), entries, "info_hex"),
                control = rebuild(kPolicyControl, member(observation, "control_header_hex"), entries, "control_hex");
    require(routing.is_boolean(), "Fan-routing availability is invalid");
    Bytes routes;
    if (routing.get<bool>())
        routes = rebuild(kRoutes, member(observation, "routing_header_hex"), member(observation, "routing_entries"),
                         "raw_hex");
    Policies shape{{}, Json::object(), decode_policies(info, control, routes.empty() ? nullptr : &routes)};

    Json rows = Json::array(), readable = Json::array(), route_rows = Json::array();
    for (const Json& row : shape.decoded["entries"]) {
        Json identity = {{"index", row["index"]}, {"type", row["type"]}, {"control_type", row["control_type"]}};
        if (row.contains("curve")) {
            for (const Meta& meta : kMeta) identity[meta.name] = row[meta.name];
            readable.push_back(row["index"]);
            shape.values.update(values_of(row));
        }
        rows.push_back(std::move(identity));
    }
    for (const Json& route : shape.decoded["routing_entries"]) {
        Json identity = {{"index", route["index"]}, {"type", route["type"]}};
        if (route["type"] == 1)
            for (const RouteMember& part : kRouteMembers) identity[part.name] = route[part.name];
        route_rows.push_back(std::move(identity));
    }
    shape.state = {{"layout", layout()},
                   {"identity", observation["identity"]},
                   {"group_id", shape.decoded["group_id"]},
                   {"mask", shape.decoded["mask"]},
                   {"policy_layout", shape.decoded["policy_layout"]},
                   {"auxiliary_mask_raw", shape.decoded["auxiliary_mask_raw"]},
                   {"readable_indices", std::move(readable)},
                   {"policy_rows", std::move(rows)},
                   {"routing_available", routing},
                   {"routing_group_id", routes.empty() ? Json() : Json(routes[0])},
                   {"routing_mask", routes.empty() ? Json() : Json(u32(routes, 4))},
                   {"routing_rows", std::move(route_rows)}};
    return shape;
}
Json policy_coolers(const Json& observation) {
    try {
        return cooler_shape(member(observation, "cooler"));
    } catch (const Error& error) {
        fail(std::string("Fan-policy cooler routing is unavailable: ") + error.what(), error.fault);
    }
}

Json capture_policies(dc_gpu* gpu) {
    const Json identity = binding(gpu);
    const Bytes info = get(gpu, identity, kPolicyInfo, "Fan policy");
    const std::uint32_t mask = u32(info, 4);
    require(mask != 0, "The driver has no fan-policy inventory", Fault::unsupported);
    require(mask >> kCapacity == 0, "Policy inventory exceeds capacity", Fault::malformed);
    const Bytes control = get(gpu, identity, kPolicyControl, "Fan policy", mask);
    // The curves are worth showing without the routes; an edit needs both.
    Bytes routes;
    try {
        routes = get(gpu, identity, kRoutes, "Fan policy");
    } catch (const Error& error) {
        if (error.fault != Fault::unsupported && error.fault != Fault::transient) throw;
    }
    Json observation = decode_policies(info, control, routes.empty() ? nullptr : &routes);
    observation["layout"] = layout();
    stamp(observation, identity);
    return observation;
}
Json read_policies(dc_gpu* gpu) {
    Json observation = stable_read(gpu, [gpu] { return capture_policies(gpu); },
                                   "Fan-policy metadata changed between reads; retry", [](const Json& sample) {
                                       const Policies shape = policy_shape(sample);
                                       return Json{{"state", shape.state}, {"values", shape.values}};
                                   });
    observation["cooler"] = observation["cooler_error"] = nullptr;
    try {
        observation["cooler"] = read_coolers(gpu);
    } catch (const Error& error) {
        observation["cooler_error"] = error.what();
    }
    const Json& identity = observation["identity"];
    require(same(binding(gpu), identity) &&
                (observation["cooler"].is_null() || same(observation["cooler"]["identity"], identity)),
            "Fan-policy and cooler getters identify different adapters", Fault::identity);
    return observation;
}

// ---- the contract ---------------------------------------------------------------------------------------------

struct Selected {
    std::string key;
    int index, point;  // point -1: a stop temperature
    std::string role;
    bool coordinate() const { return is_coordinate(role); }
};
std::optional<Selected> parse(const std::string& key) {
    if (const auto stop = split_key(key, "fan_stop"); stop && (stop->role == "low" || stop->role == "high"))
        return Selected{key, stop->index, -1, stop->role};
    const auto curve = split_key(key, "fan_curve");
    if (!curve || curve->role.size() < 3 || curve->role[0] < '0' || curve->role[0] > '2' || curve->role[1] != '.')
        return std::nullopt;
    const std::string role = curve->role.substr(2);
    if (role != "temperature" && !is_coordinate(role)) return std::nullopt;
    return Selected{key, curve->index, curve->role[0] - '0', role};
}
std::vector<Selected> selection(const Json& changes) {
    require(changes.is_object(), "Fan-policy changes must be a mapping");
    std::vector<Selected> selected;
    bool other_fan_field = false;
    for (const auto& [key, value] : changes.items()) {
        if (const auto field = parse(key)) selected.push_back(*field);
        else
            for (const char* group : {"fan.", "fan_stop.", "fan_curve."}) other_fan_field |= key.rfind(group, 0) == 0;
    }
    require(selected.empty() || !other_fan_field, "Fan-policy transactions cannot also change zero-RPM flags or cooler "
                                                  "metadata; apply those separately");
    return selected;
}
std::vector<std::string> keys_of(const std::vector<Selected>& selected) {
    std::vector<std::string> keys;
    for (const Selected& field : selected) keys.push_back(field.key);
    return keys;
}
// The part of a receipt that follows from its key.
Json receipt_of(const Selected& field, const std::vector<std::string>& keys) {
    return {{"schema", field.coordinate() ? 2 : 1},
            {"kind", field.coordinate() ? "fan_policy_curve_value" : "fan_policy_temperature"},
            {"index", field.index},
            {"point", field.point < 0 ? Json() : Json(field.point)},
            {"role", field.role},
            {"unit", field.role == "level" ? "q16_fraction" : field.role == "rpm" ? "RPM" : "q8_c"},
            {"selected_fields", keys}};
}

// A policy drives its coolers by duty or by RPM; the other coordinate is stored but idle.
Json output_mode(const Json& row, const std::string& role) {
    const Json& selector = member(row, "curve_unit_selector_raw");
    require(integer_in(selector, 0, 1), "Fan-policy output coordinate is unavailable");
    const char* coordinate = selector == 1 ? "level" : "rpm";
    return {{"selector_raw", selector}, {"coordinate", coordinate}, {"selected_active", role == coordinate}};
}

// An edited level or RPM must stay inside the bounds of every cooler the policy
// drives. Only mask A of a route establishes that relationship: the driver
// takes the output mode from it and requires all its policies to agree.
void require_inside_coolers(const Json& values, const Selected& field, const Json& state, const Json& coolers) {
    const auto rows = indexed(state.at("policy_rows"), "Receipt policy");
    const Json& selector = member(*rows.at(field.index), "curve_unit_selector_raw");
    const bool by_level = selector == 1;
    const Json &cooler_rows = member(coolers.at("state"), "row_types"), &bounds = coolers.at("bounds");
    require(cooler_rows.is_array() && bounds.is_object(), "Selected fan-curve coordinate has no cooler bounds");
    bool routed = false;
    for (const Json& route : state.at("routing_rows")) {
        if (route.at("type") != 1 || route.at("route_kind_raw") != 1) continue;
        const std::vector<int> peers = rows_in(route.at("policy_mask_a"));
        if (std::find(peers.begin(), peers.end(), field.index) == peers.end()) continue;
        routed = true;
        for (const int peer : peers) {
            const auto found = rows.find(peer);
            const Json row = found == rows.end() ? Json() : *found->second;
            require(member(row, "type") == 2 && member(row, "control_type") == 2 &&
                        same(member(row, "curve_unit_selector_raw"), selector),
                    "Fan-policy output route has an unknown or inconsistent peer mode");
        }
        const int target = route.at("cooler_index");
        int matches = 0;
        for (const Json& cooler : cooler_rows) {
            if (!cooler.is_array() || cooler.size() != 4 || !same(cooler[0], target)) continue;
            // Cooler class 2 runs by duty only, class 3 by either; the last element is its own mode.
            require(++matches == 1 && (cooler[1] == 3 || (by_level && cooler[1] == 2)) && same(cooler[1], cooler[2]) &&
                        same(cooler[3], by_level ? 1 : 2),
                    "Fan-policy output mode and routed cooler mode disagree");
        }
        require(matches == 1, "Fan-policy output mode and routed cooler mode disagree");
        const std::string prefix = "fan." + std::to_string(target) + "." + field.role;
        const Json &low = member(bounds, prefix + "_minimum"), &high = member(bounds, prefix + "_maximum");
        require(integer_in(low, 0, INT64_MAX) && integer_in(high, 0, INT64_MAX) && low <= high,
                "Selected fan-curve coordinate has unavailable cooler bounds");
        for (int point = 0; point < 3; ++point) {
            const Json& value = values.at(point_key(field.index, point, field.role));
            require(low <= value && value <= high,
                    "Fan curve coordinate must remain inside every routed cooler's bounds");
        }
    }
    require(routed, "Selected fan-curve coordinate has no understood output route");
}

void require_order(const Json& values, const Selected& field) {
    if (field.point < 0) {
        const Json &low = values.at(stop_key(field.index, "low")), &high = values.at(stop_key(field.index, "high"));
        require(low > 0 && low < high && high <= kMaximumQ8, "Fan-stop temperatures must remain strictly ordered");
    }
    for (int point = 0; point < 2; ++point) {
        const auto rises = [&](const char* role, bool strictly) {
            const Json &here = values.at(point_key(field.index, point, role)),
                       &next = values.at(point_key(field.index, point + 1, role));
            return strictly ? here < next : here <= next;
        };
        require(rises("temperature", true) && rises("level", false) && rises("rpm", false),
                "Fan curve temperatures must rise strictly and level/RPM cannot decrease");
    }
}

// The saved inventory: exactly the shape policy_shape() gives, with every encoding in range.
void require_state(const Json& state, const std::vector<Selected>& selected) {
    require(has_exactly(state, {"layout", "identity", "group_id", "mask", "policy_layout", "auxiliary_mask_raw",
                                "readable_indices", "policy_rows", "routing_available", "routing_group_id",
                                "routing_mask", "routing_rows"}) &&
                same(state["layout"], layout()),
            "Fan-policy receipt has invalid state identity");
    require_identity(state["identity"], "Fan policy");
    require(integer_in(state["mask"], 1, 0xFFFF) && same(state["policy_layout"], 2) &&
                state["routing_available"] == true,
            "Fan-policy receipt has an unsupported policy inventory");
    require(integer_in(state["routing_mask"], 1, 0xFFFF), "Fan-policy receipt route inventory is invalid");
    require(integer_in(state["group_id"], 0, 255) && integer_in(state["routing_group_id"], 0, 255),
            "Fan-policy receipt group identity is invalid");
    require(integer_in(state["auxiliary_mask_raw"], 0, UINT32_MAX), "Fan-policy receipt auxiliary mask is invalid");

    const auto rows = indexed(state["policy_rows"], "Receipt policy");
    std::vector<int> present, readable;
    for (const auto& [index, row] : rows) {
        present.push_back(index);
        require(integer_in(member(*row, "type"), 0, 255) && integer_in(member(*row, "control_type"), 0, 255),
                "Fan-policy receipt row class is invalid");
        if (has_exactly(*row, {"index", "type", "control_type"})) continue;
        require(row->size() == 3 + std::size(kMeta), "Fan-policy receipt unknown row contains unproved metadata");
        for (const Meta& meta : kMeta)
            require(integer_in(member(*row, meta.name), meta.low, meta.high),
                    "Fan-policy receipt metadata encoding is invalid");
        readable.push_back(index);
    }
    require(present == rows_in(state["mask"]), "Fan-policy receipt rows do not match its mask");
    require(same(state["readable_indices"], readable), "Fan-policy receipt readable rows are invalid");

    present.clear();
    std::uint32_t routed = 0;
    for (const auto& [index, route] : indexed(state["routing_rows"], "Receipt route")) {
        present.push_back(index);
        require(integer_in(member(*route, "type"), 0, 255), "Fan-policy receipt route class is invalid");
        if (member(*route, "type") != 1) {
            require(has_exactly(*route, {"index", "type"}),
                    "Fan-policy receipt unknown route contains unproved metadata");
            continue;
        }
        require(route->size() == 2 + std::size(kRouteMembers), "Fan-policy receipt route metadata is incomplete");
        for (const RouteMember& part : kRouteMembers)
            require(integer_in(member(*route, part.name), 0, part.high),
                    "Fan-policy receipt route encoding is invalid");
        const std::uint32_t policies =
            route->at("policy_mask_a").get<std::uint32_t>() | route->at("policy_mask_b").get<std::uint32_t>();
        require(!(policies & ~state["mask"].get<std::uint32_t>()),
                "Fan-policy receipt route references absent policies");
        if (route->at("route_kind_raw") == 1) routed |= policies;
    }
    require(present == rows_in(state["routing_mask"]), "Fan-policy receipt route inventory is invalid");

    for (const Selected& field : selected) {
        require(std::count(readable.begin(), readable.end(), field.index) == 1 &&
                    rows.at(field.index)->at("type") == 2 && rows.at(field.index)->at("control_type") == 2,
                "Fan-policy receipt selects an unknown policy class");
        const Json& row = *rows.at(field.index);
        require(field.point >= 0 || (row["stop_support_flag_raw"] == 1 && row["stop_default_enabled_raw"] == 1 &&
                                     row["stop_current_enabled_raw"] == 1),
                "Fan-policy receipt selects an inactive stop policy");
        require(field.point != 2 || field.role != "temperature" || row["point2_thermal_relative_flag"] == 0,
                "Fan-policy receipt selects a replaced point-2 temperature");
        require(routed >> field.index & 1, "Fan-policy receipt selects an unrouted policy");
    }
}

void validate_curves(const Json& changes, const Json& saved) {
    const std::vector<Selected> selected = selection(changes);
    const std::vector<std::string> keys = keys_of(selected);
    require(saved.is_object() && saved.size() == selected.size() &&
                std::all_of(keys.begin(), keys.end(), [&](const std::string& key) { return saved.contains(key); }),
            "Fan-policy receipt does not match the selected fields");
    if (selected.empty()) return;
    const Json& unchanged = member(saved.at(keys[0]), "unchanged");
    for (const Selected& field : selected) {
        const Json& receipt = saved.at(field.key);
        require(field.coordinate() ? has_exactly(receipt, {"schema", "kind", "index", "point", "role", "unit", "before",
                                                           "after", "selected_fields", "unchanged", "output_mode"})
                                   : has_exactly(receipt, {"schema", "kind", "index", "point", "role", "unit", "before",
                                                           "after", "selected_fields", "unchanged"}),
                "Malformed fan-policy receipt");
        const Json expected = receipt_of(field, keys);
        for (const auto& [name, value] : expected.items())
            require(same(receipt.at(name), value), "Fan-policy receipt identity or requested value differs");
        require(same(receipt.at("after"), requested_value(field.role, changes.at(field.key))),
                "Fan-policy receipt identity or requested value differs");
        request_of(field.role, receipt.at("before"));
        require(same(receipt.at("unchanged"), unchanged), "Fan-policy receipts disagree about their peers");
    }
    require(has_exactly(unchanged, {"state", "values", "cooler"}) && unchanged["values"].is_object(),
            "Fan-policy receipt omits its unchanged peers");
    const Json &state = unchanged["state"], &coolers = unchanged["cooler"];
    require_state(state, selected);

    std::set<std::string> peers;
    for (const int index : state["readable_indices"]) {
        for (const char* role : {"low", "high"}) peers.insert(stop_key(index, role));
        for (int point = 0; point < 3; ++point)
            for (const char* role : {"temperature", "level", "rpm"}) peers.insert(point_key(index, point, role));
    }
    for (const std::string& key : keys) peers.erase(key);
    require(peers.size() == unchanged["values"].size(), "Fan-policy receipt omits understood peer values");
    for (const auto& [key, value] : unchanged["values"].items()) {
        require(peers.count(key) == 1, "Fan-policy receipt omits understood peer values");
        require(integer_in(value, INT32_MIN, UINT32_MAX), "Fan-policy receipt peer encodings are invalid");
    }
    require(has_exactly(coolers, {"state", "bounds", "pwm"}), "Fan-policy receipt omits cooler metadata");
    require(same(member(coolers["state"], "identity"), state["identity"]),
            "Fan-policy receipt cooler identity differs");

    const auto rows = indexed(state["policy_rows"], "Receipt policy");
    for (const char* when : {"before", "after"}) {
        Json values = unchanged["values"];
        for (const std::string& key : keys) values[key] = saved.at(key).at(when);
        for (const Selected& field : selected) {
            require_order(values, field);
            if (!field.coordinate()) continue;
            require_inside_coolers(values, field, state, coolers);
            require(same(saved.at(field.key).at("output_mode"), output_mode(*rows.at(field.index), field.role)),
                    "Fan-policy receipt output-coordinate binding differs");
        }
    }
}

Json plan_curves(dc_gpu* gpu, const Image& image, const Json& changes) {
    if (selection(changes).empty()) return Json::object();
    Json observation;
    try {
        observation = read_policies(gpu);
    } catch (const Error& error) {
        fail(std::string("Fan-policy metadata is unavailable: ") + error.what(), error.fault);
    }
    return fan_curve_contract(observation, image.inspection, changes);
}

std::vector<std::string> verify_curves(const Json& observation, const Json& saved, bool restore) {
    require(saved.is_object(), "Fan-policy contracts must be a mapping");
    if (saved.empty()) return {};
    Json changes = Json::object();
    for (const auto& [key, receipt] : saved.items()) {
        const auto field = parse(key);
        require(field.has_value(), "Malformed fan-policy receipt");
        changes[key] = request_of(field->role, member(receipt, "after"));
    }
    validate_curves(changes, saved);
    const std::vector<std::string> keys = keys_of(selection(changes));
    const Json& unchanged = saved.at(keys[0]).at("unchanged");
    const Policies active = policy_shape(observation);
    require(same(active.state, unchanged["state"]), "Fan-policy identity, flags, inventory or routing changed");
    require(same(policy_coolers(observation), unchanged["cooler"]), "Fan-policy referenced cooler metadata changed");
    require(same(without(active.values, keys), unchanged["values"]), "Fan-policy untouched peer metadata changed");
    for (const Selected& field : selection(changes))
        if (!same(member(active.values, field.key), saved.at(field.key).at(restore ? "before" : "after")))
            fail(field.key + ": runtime " + (field.coordinate() ? "curve coordinate" : "temperature") +
                 " does not match " + (restore ? "restored" : "requested") + " value");
    return keys;
}

}  // namespace

namespace fans {

Json decode_policies(const Bytes& info, const Bytes& control, const Bytes* routes) {
    require(info.size() == kPolicyInfo.bytes && control.size() == kPolicyControl.bytes &&
                (!routes || routes->size() == kRoutes.bytes),
            "Unexpected fan-policy parameter geometry", Fault::malformed);
    const std::uint32_t mask = u32(info, 4);
    require(mask >> kCapacity == 0 && mask == u32(control, 4),
            "Fan-policy inventory masks disagree or exceed capacity", Fault::malformed);
    require(info[0] == control[0], "Fan-policy group identities disagree", Fault::malformed);
    require(control[16] == 0, "CONTROL GET did not retain the current-state selector", Fault::malformed);

    Json route_entries = Json::array();
    if (routes) {
        require(u32(*routes, 4) >> kCapacity == 0, "Fan-routing inventory exceeds capacity", Fault::malformed);
        for (const int index : rows_in(u32(*routes, 4))) {
            const Bytes raw = row_of(*routes, kRoutes, index);
            Json route = {{"index", index}, {"type", raw[0]}, {"raw_hex", hex(raw)}};
            if (raw[0] == 1) {
                const std::uint32_t a = u32(raw, 8), b = u32(raw, 12);
                route["route_kind_raw"] = raw[1];
                route["cooler_index"] = raw[2];
                route["word_04_raw"] = u16(raw, 4);
                route["policy_mask_a"] = a;
                route["policy_mask_b"] = b;
                route["policy_indices_a"] = rows_in(a);
                route["policy_indices_b"] = rows_in(b);
                route["routing_valid"] = raw[1] == 1 && raw[2] < kCapacity && !((a | b) & ~mask);
            }
            route_entries.push_back(std::move(route));
        }
    }

    Json entries = Json::array();
    for (const int index : rows_in(mask)) {
        const Bytes raw = row_of(info, kPolicyInfo, index), ctl = row_of(control, kPolicyControl, index);
        Json issues = Json::array(), stop_issues = Json::array(), used = Json::array();
        for (const Json& route : route_entries) {
            if (member(route, "routing_valid") != true) continue;
            const bool a = route["policy_mask_a"].get<std::uint32_t>() >> index & 1,
                       b = route["policy_mask_b"].get<std::uint32_t>() >> index & 1;
            if (a || b)
                used.push_back({{"route_index", route["index"]},
                                {"cooler_index", route["cooler_index"]},
                                {"mask_a", a},
                                {"mask_b", b}});
        }
        Json row = {{"index", index},         {"type", raw[0]},          {"control_type", ctl[0]},
                    {"info_hex", hex(raw)},   {"control_hex", hex(ctl)}, {"routes", std::move(used)}};
        if (raw[0] != ctl[0]) {
            issues.push_back("INFO/CONTROL row class mismatch");
        } else if (info[12] != 2 || raw[0] != 2) {
            issues.push_back("Only loaded policy-table v20/runtime class2 is decoded");
        } else {
            Json curve = Json::array();
            bool encoded = true, ordered = true;
            for (int point = 0; point < 3; ++point) {
                const std::size_t at = kPoints + point * kPointStride;
                const std::int32_t temperature = i32(ctl, at);
                const std::uint32_t duty = u32(ctl, at + 4), rpm = u32(ctl, at + 8);
                encoded &= duty <= 65536 && rpm <= 65535;
                if (point)
                    ordered &= i32(ctl, at - kPointStride) < temperature && u32(ctl, at - kPointStride + 4) <= duty &&
                               u32(ctl, at - kPointStride + 8) <= rpm;
                curve.push_back({{"point", point},
                                 {"temperature_q8", temperature},
                                 {"temperature_c", temperature / 256.0},
                                 {"duty_q16", duty},
                                 {"duty_percent", duty * 100.0 / 65536},
                                 {"rpm", rpm}});
            }
            const std::int32_t low = i32(ctl, kStopLow), high = i32(ctl, kStopHigh);
            row.update({{"policy_selector_raw", raw[1]},
                        {"point2_thermal_relative_flag", raw[5]},
                        {"flag4_raw", raw[6]},
                        {"point2_thermal_offset_q8", i32(raw, 8)},
                        {"curve_unit_selector_raw", raw[13]},
                        {"stop_support_flag_raw", raw[kStopSupport]},
                        {"stop_default_enabled_raw", raw[kStopDefault]},
                        {"stop_current_enabled_raw", ctl[kStopCurrent]},
                        {"stop_word_44_raw", u16(raw, 16)},
                        {"stop_selector_46_raw", raw[18]},
                        {"stop_low_q8", low},
                        {"stop_high_q8", high},
                        {"stop_low_c", low / 256.0},
                        {"stop_high_c", high / 256.0},
                        {"curve", std::move(curve)}});
            if (raw[5] > 1 || raw[6] > 1 || raw[13] > 1 || raw[kStopSupport] > 1 || raw[kStopDefault] > 1 ||
                ctl[kStopCurrent] > 1)
                issues.push_back("Boolean metadata is outside the traced encoding");
            if (!(0 < low && low < high && high <= kMaximumQ8))
                stop_issues.push_back("Stop threshold ordering/range is outside the planner contract");
            if (!encoded) issues.push_back("Curve value is outside the BIOS encoding");
            if (!ordered) issues.push_back("Curve ordering is invalid");
        }
        row["issues"] = std::move(issues);
        row["stop_issues"] = std::move(stop_issues);
        entries.push_back(std::move(row));
    }
    const auto header = [](const Bytes& packet, const Packet& layout) {
        return hex({packet.begin(), packet.begin() + static_cast<std::ptrdiff_t>(layout.first)});
    };
    return {{"group_id", info[0]},
            {"mask", mask},
            {"policy_layout", info[12]},
            {"auxiliary_mask_raw", u32(info, 8)},
            {"info_header_hex", header(info, kPolicyInfo)},
            {"control_header_hex", header(control, kPolicyControl)},
            {"entries", std::move(entries)},
            {"routing_available", routes != nullptr},
            {"routing_header_hex", routes ? Json(header(*routes, kRoutes)) : Json()},
            {"routing_entries", std::move(route_entries)},
            {"scope", "Loaded INFO metadata and current CONTROL configuration; sequential reads, not atomic; no "
                      "physical fan validation."}};
}

std::map<int, const Json*> bios_policies(const Json& inspection, const Json& decoded, const Json& roles) {
    const Json& tables = member(inspection, "fan_policy_binding");
    require(same(member(tables, "version"), 32), "BIOS fan-policy identity metadata is unavailable");
    require(decoded["policy_layout"] == 2 && decoded["routing_available"] == true,
            "Fan-policy layout or routing is unavailable");
    require(same(member(tables, "client_id_to_index"), roles), "BIOS and runtime cooler role maps disagree");
    require_unique_fields(inspection);
    auto routes = indexed(member(tables, "routes"), "BIOS fan-routing");
    for (const Json& route : decoded["routing_entries"]) {
        if (route["type"] != 1) continue;
        const auto bios = routes.find(route["index"].get<int>());
        require(bios != routes.end(), "BIOS and runtime fan-routing inventories disagree");
        for (const RouteMember& part : kRouteMembers)
            require(same(route[part.name], member(*bios->second, part.bios)),
                    "BIOS and runtime fan-policy routing disagree");
        routes.erase(bios);
    }
    require(routes.empty(), "BIOS and runtime fan-routing inventories disagree");
    return indexed(member(tables, "policies"), "BIOS fan-policy");
}

void require_bios_policy(const Json& bios, const Json& row, const Json& inspection, const std::string& what) {
    require(integer_in(member(bios, "flags"), 0, 255), "BIOS fan-policy flags are invalid");
    const int flags = bios["flags"];
    const Json expected = {{"policy_selector_raw", member(bios, "selector_raw")},
                           {"point2_thermal_relative_flag", flags >> 3 & 1},
                           {"flag4_raw", flags >> 4 & 1},
                           {"point2_thermal_offset_q8", member(bios, "thermal_offset_q8")},
                           {"curve_unit_selector_raw", ~flags & 1},
                           {"stop_support_flag_raw", flags >> 1 & 1},
                           {"stop_default_enabled_raw", flags >> 2 & 1},
                           {"stop_current_enabled_raw", flags >> 2 & 1},
                           {"stop_word_44_raw", member(bios, "stop_word_44")},
                           {"stop_selector_46_raw", member(bios, "stop_selector_46")}};
    for (const Meta& meta : kMeta)
        if (!same(row[meta.name], expected[meta.name]))
            fail(what + ": BIOS and runtime policy identity or mode differ");
    // The driver replaces a thermal-relative point 2, so the BIOS value is not its active temperature.
    const std::string replaced =
        row["point2_thermal_relative_flag"] == 1 ? point_key(row["index"], 2, "temperature") : std::string();
    const Json values = values_of(row);
    for (const auto& [key, value] : values.items()) {
        const Json& field = field_of(inspection, key);
        const std::string role = key.substr(key.rfind('.') + 1);
        const std::string units = role == "level" ? "%" : role == "rpm" ? "RPM" : "C";
        if (member(field, "units") != units) fail(what + ": BIOS policy values or units are unavailable");
        if (stored_value(units, member(field, "current")) != value && key != replaced)
            fail(what + ": driver policy metadata differs from the decoded BIOS value");
    }
}

}  // namespace fans

Json fan_curve_contract(const Json& observation, const Json& inspection, const Json& changes) {
    const std::vector<Selected> selected = selection(changes);
    if (selected.empty()) return Json::object();
    const std::vector<std::string> keys = keys_of(selected);
    const Policies loaded = policy_shape(observation);
    const Json coolers = policy_coolers(observation);
    const Json &cooler_state = coolers["state"], &roles = cooler_state["client_id_to_index"];
    require(same(cooler_state["identity"], loaded.state["identity"]), "Fan-policy and cooler identities disagree");
    const auto bios = bios_policies(inspection, loaded.decoded, roles);
    const auto rows = indexed(loaded.decoded["entries"], "Fan-policy");
    const Json unchanged = {{"state", loaded.state}, {"values", without(loaded.values, keys)}, {"cooler", coolers}};
    Json contract;
    for (const Selected& field : selected) {
        const auto found = rows.find(field.index), source = bios.find(field.index);
        if (found == rows.end() || source == bios.end() || !(*found->second)["issues"].empty())
            fail(field.key + ": selected policy has no understood runtime values");
        const Json& row = *found->second;
        const bool stop = field.point < 0;
        if (stop && !row["stop_issues"].empty())
            fail(field.key + ": selected stop thresholds are outside the understood edit contract");
        require_bios_policy(*source->second, row, inspection, field.key);
        if (stop && (row["stop_support_flag_raw"] != 1 || row["stop_current_enabled_raw"] != 1))
            fail(field.key + ": stop temperatures need an already supported and enabled policy");
        if (field.point == 2 && field.role == "temperature" && row["point2_thermal_relative_flag"] != 0)
            fail(field.key + ": point 2 follows a thermal-table value and offset; its stored temperature is ignored");
        if (row["routes"].empty()) fail(field.key + ": policy has no understood cooler route");
        for (const Json& route : row["routes"]) {
            const int target = route["cooler_index"];
            if (client_ids(roles, target).empty()) fail(field.key + ": policy routes to an unmapped cooler");
            const Json& types = cooler_state["row_types"];
            if (std::none_of(types.begin(), types.end(), [&](const Json& cooler) {
                    return cooler[0] == target && (cooler[1] == 2 || cooler[1] == 3);
                }))
                fail(field.key + ": policy routes to an unknown cooler class");
        }
        Json receipt = receipt_of(field, keys);
        receipt["before"] = loaded.values[field.key];
        receipt["after"] = requested_value(field.role, changes.at(field.key));
        receipt["unchanged"] = unchanged;
        if (field.coordinate()) receipt["output_mode"] = output_mode(row, field.role);
        contract[field.key] = std::move(receipt);
    }
    // Also requires ordered curves inside the coolers' bounds, before and after.
    validate_curves(changes, contract);
    return contract;
}

const Family fan_curve_family{"fan_policy_contracts", "fan_policies", read_policies, plan_curves,
                              validate_curves,        nullptr,        verify_curves, false};

}  // namespace druta::ui::overrides
