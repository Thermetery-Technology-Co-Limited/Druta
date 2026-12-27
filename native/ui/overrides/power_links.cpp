// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Linked base currents and relationship weights: single words of the BIOS power table, each checked
// against the whole policy packet the driver built from it.
#include "power.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <map>
#include <memory>

namespace druta::ui::overrides {
namespace {

constexpr std::uint32_t kInfoCommand = 0x2080A618;
constexpr std::uint8_t kLinkedType = 32, kCurrentType = 30, kRangeType = 33;
constexpr int kPolicies = 32;
constexpr const char* kLimits[] = {"minimum", "default", "maximum"};

// The V4 power table: header sizes 0x38 or 0x3D and 0x66-byte rows, then 18-byte relationship rows.
constexpr std::int64_t kTableStride = 0x66, kRelationStride = 18, kLimitsAt = 13, kLinkedAt = 61;
// The short V30 table (0x42-byte rows, 14-byte relationship rows) and its BIOS class -> driver type.
constexpr std::int64_t kShortHeader = 0x2C, kShortStride = 0x42, kShortRelationStride = 14, kShortLimitsAt = 2;
constexpr std::pair<int, int> kShortRuntimeTypes[] = {{1, 0}, {4, 3}, {5, 4}, {8, 9}, {10, 11}};

// The policy INFO packet, whose length identifies its layout. Rows start at 0xCC:
//   +0 table format, +4 type, +5 channel, +6 unit (0 mW, 1 mA), +8 minimum, default, maximum,
//   +0x34 first relationship of a linked (32) or range (33) policy
struct InfoLayout {
    std::size_t size, stride, relations;
};
constexpr std::size_t kInfoBase = 0xCC, kRelationSize = 0x24;
constexpr InfoLayout kInfoLayouts[] = {{20000, 0xFC, 0x3FD0}, {20512, 0x104, 0x41D0}};
constexpr const InfoLayout& kModernInfo = kInfoLayouts[1];
constexpr std::size_t kControlSize = 13876, kControlBase = 0x14, kControlStride = 0xC4, kCachedAt = 0x28;
constexpr std::size_t kStatusBase = 0x9C, kStatusStride = 0x1730, kStatusLinkedAt = 0x148;

const InfoLayout* info_layout(std::size_t size) {
    for (const InfoLayout& layout : kInfoLayouts)
        if (layout.size == size) return &layout;
    return nullptr;
}
std::size_t info_row(int index) { return kInfoBase + index * kModernInfo.stride; }
std::size_t control_row(int index) { return kControlBase + index * kControlStride; }
bool understood_row(std::uint8_t format) { return format == 0x30 || format == 0x40; }

Bytes packed(const std::vector<std::uint32_t>& words) {
    Bytes bytes(words.size() * 4);
    for (std::size_t i = 0; i < words.size(); ++i) put32(bytes, i * 4, words[i]);
    return bytes;
}

void require_identity(const Json& identity) {
    require(has_exactly(identity, {"slot", "architecture", "device_id", "subsystem_id"}),
            "A policy observation needs an exact paired adapter identity", Fault::malformed);
    const Json& slot = member(identity, "slot");
    std::uint32_t domain = 0, bus = 0, device = 0, function = 0;
    const bool address = slot.is_string() && slot.get_ref<const std::string&>().find('\0') == std::string::npos &&
                         dc_parse_slot(slot.get_ref<const std::string&>().c_str(), &domain, &bus, &device,
                                       &function) == DC_OK;
    require(address && domain == 0 && device <= 31 && function <= 7,
            "A policy observation has an invalid PCI address", Fault::malformed);
    require(integer_in(member(identity, "architecture"), 4, 10) &&  // Pascal to Blackwell
                integer_in(member(identity, "device_id"), 0, 0xFFFF) &&
                integer_in(member(identity, "subsystem_id"), 0, 0xFFFFFFFF),
            "A policy observation has an invalid adapter identity", Fault::malformed);
}

// The keys of one kind of field. Any key that starts (by_prefix) or ends like one but is not one is refused.
struct Keys {
    const char *prefix, *suffix;
    bool by_prefix;
    const char *malformed, *separate;
};
constexpr Keys kLinkedKeys{"power.", ".linked_current", false, "Malformed linked-current field key",
                           "Apply linked-current edits separately from other BIOS fields"};
constexpr Keys kWeightKeys{"power_relationship.", ".weight", true, "Malformed relationship weight key",
                           "Apply relationship weights separately from other BIOS fields"};

int index_of(const std::string& key, const Keys& keys) {
    const int index = field_index(key, keys.prefix, keys.suffix);
    return index >= 0 && key == keys.prefix + std::to_string(index) + keys.suffix ? index : -1;
}
// The selected changes of this kind. They are verified against a whole packet, so nothing else may be applied
// with them.
std::map<std::string, int> selected(const Json& changes, const Keys& keys) {
    require(changes.is_object(), "BIOS changes need a field mapping");
    const std::string mark = keys.by_prefix ? keys.prefix : keys.suffix;
    std::map<std::string, int> found;
    for (const auto& item : changes.items()) {
        const std::string& key = item.key();
        const int index = index_of(key, keys);
        if (index >= 0) found.emplace(key, index);
        else require(key.size() < mark.size() ||
                         key.compare(keys.by_prefix ? 0 : key.size() - mark.size(), mark.size(), mark) != 0,
                     keys.malformed);
    }
    require(found.empty() || found.size() == changes.size(), keys.separate);
    for (const auto& one : found)
        require(one.second < kPolicies, "The policy or relationship index exceeds the understood inventory");
    return found;
}

// ---- the decoded image ----------------------------------------------------------------------------------

const Json& only_field(const Json& inspection, const std::string& key) {
    const Json* found = nullptr;
    const Json& fields = member(inspection, "fields");
    if (fields.is_array())
        for (const Json& field : fields)
            if (member(field, "key") == key) {
                if (found) fail("Missing or ambiguous BIOS field: " + key);
                found = &field;
            }
    if (!found) fail("Missing or ambiguous BIOS field: " + key);
    return *found;
}
// The field is one little-endian word of this format and scale at exactly this offset.
bool encoded(const Json& field, const char* capability, const Json& units, const char* format, int width, int scale,
             std::int64_t offset) {
    return member(field, "capability") == capability && member(field, "units") == units &&
           member(field, "encoding") == format && same(member(field, "width"), width) &&
           same(member(field, "scale"), scale) && member(field, "mask").is_null() &&
           same(member(field, "offsets"), Json::array({offset}));
}

// ---- linked current: observation --------------------------------------------------------------------------

// Whole milliamps the driver can also hold exactly as the float it hands to the PMU.
std::uint32_t milliamps(const Json& value) {
    require(is_number(value), "Linked current requires whole milliamps");
    const double amount = value.get<double>();
    require(amount == std::trunc(amount), "Linked current requires whole milliamps");
    require(amount > 0 && amount <= INT32_MAX && static_cast<double>(static_cast<float>(amount)) == amount,
            "Linked current needs positive, exactly float32-representable milliamps");
    return static_cast<std::uint32_t>(amount);
}

struct Loaded {
    Bytes info, control;
    std::uint32_t mask;
    const Json& rows;
};
Loaded load(const Json& observation) {
    require(has_exactly(observation, {"schema", "stable_reads", "identity", "info_hex", "control_hex", "status_mask",
                                      "status_rows"}) &&
                same(observation["schema"], 1) && same(observation["stable_reads"], 2),
            "Malformed linked-current observation", Fault::malformed);
    require_identity(observation["identity"]);
    Loaded loaded{unhex(observation["info_hex"], kModernInfo.size), unhex(observation["control_hex"], kControlSize), 0,
                  observation["status_rows"]};
    loaded.mask = u32(loaded.info, 4);
    require(same(observation["status_mask"], loaded.mask) && u32(loaded.control, 0) == 0 &&
                u32(loaded.control, 4) == 0 && u32(loaded.control, 8) == 0 && u32(loaded.control, 12) == 255 &&
                u32(loaded.control, 16) == loaded.mask,
            "Linked-current policy masks or CONTROL header disagree", Fault::malformed);
    std::size_t present = 0;
    for (int index = 0; index < kPolicies; ++index) {
        if (!(loaded.mask >> index & 1)) continue;
        ++present;
        const Json& row = member(loaded.rows, std::to_string(index));
        const bool linked = loaded.info[info_row(index) + 4] == kLinkedType;
        require((linked ? has_exactly(row, {"type", "linked_current_hex"}) : has_exactly(row, {"type"})) &&
                    integer_in(row["type"], 0, 255),
                "Malformed linked-current STATUS row", Fault::malformed);
        if (linked) unhex(row["linked_current_hex"], 4);
    }
    require(loaded.rows.is_object() && loaded.rows.size() == present,
            "Linked-current STATUS inventory differs from INFO", Fault::malformed);
    return loaded;
}

// The three packets agree that this policy is loaded with this type and unit.
void require_loaded_row(const Loaded& loaded, int index, std::uint8_t type, std::uint8_t unit) {
    require(loaded.mask >> index & 1, "Selected linked policy is missing from the runtime inventory");
    const std::size_t info = info_row(index);
    require(loaded.info[info] == 0x40 && loaded.info[info + 4] == type && loaded.info[info + 6] == unit &&
                u32(loaded.control, control_row(index)) == type &&
                member(member(loaded.rows, std::to_string(index)), "type") == type,
            "Selected policy type, table format or units disagree");
}
// The cached base current, which the PMU must have received unrounded.
std::uint32_t loaded_current(const Loaded& loaded, int index) {
    require_loaded_row(loaded, index, kLinkedType, 0);
    const std::uint32_t cached = u32(loaded.control, control_row(index) + kCachedAt);
    milliamps(cached);
    Bytes sent(4);
    put_f32(sent, 0, static_cast<float>(cached));
    require(member(member(loaded.rows, std::to_string(index)), "linked_current_hex") == hex(sent),
            "Linked cached request and PMU current disagree or were rounded");
    return cached;
}

Json linked_once(dc_gpu* gpu) {
    const Json identity = binding(gpu);
    dc_power_layout layout{};
    layout.size = sizeof(layout);
    dc_error error{};
    error.size = sizeof(error);
    require_policy_read(dc_cl_policy_table(gpu, &layout, &error), error);
    std::vector<std::uint32_t> words[3];  // DC_CL_TABLE_INFO, _CONTROL, _STATUS
    dc_arbitration_words blocks[3]{};
    for (int i = 0; i < 3; ++i) {
        words[i].resize(dc_cl_max_words());
        dc_arbitration_words& block = blocks[i];
        require(dc_cl_table_get(gpu, i, words[i].data(), static_cast<std::uint32_t>(words[i].size()), &block.count,
                                &block.present) == DC_OK &&
                    block.count <= words[i].size(),
                "The policy table read is no longer available", Fault::transient);
        words[i].resize(block.count);
        block.words = words[i].data();
        block.valid = 1;
    }
    const auto report = std::make_unique<dc_arbitration_report>();
    report->size = sizeof(*report);
    require(dc_power_arbitration_decode(&layout, &blocks[0], &blocks[1], &blocks[2], report.get()) == DC_OK,
            "The policy packets could not be decoded", Fault::malformed);
    require(report->available, report->reason, Fault::unsupported);
    require(blocks[1].present && blocks[2].present, "No loaded linked-current policy inventory", Fault::unsupported);
    require(same(binding(gpu), identity), "Linked-current target changed during GET", Fault::identity);

    const Bytes info = packed(words[0]), status = packed(words[2]);
    Json rows = Json::object();
    for (int index = 0; index < kPolicies; ++index) {
        if (!(report->mask >> index & 1)) continue;
        const std::size_t at = kStatusBase + index * kStatusStride;
        Json& row = rows[std::to_string(index)] = {{"type", status.at(at)}};
        if (info.at(info_row(index) + 4) == kLinkedType) {
            const auto value = status.begin() + static_cast<std::ptrdiff_t>(at + kStatusLinkedAt);
            row["linked_current_hex"] = hex(Bytes(value, value + 4));
        }
    }
    Json observation{{"schema", 1},
                     {"stable_reads", 2},
                     {"identity", identity},
                     {"info_hex", hex(info)},
                     {"control_hex", hex(packed(words[1]))},
                     {"status_mask", report->mask},
                     {"status_rows", std::move(rows)}};
    load(observation);
    return observation;
}

// stable_read recovers a failed GET. A pair that disagrees, or packets that contradict each other, get one more
// pair: the driver may have been rebuilding its table.
Json settled_read(dc_gpu* gpu, Json (*once)(dc_gpu*), const char* changed) {
    const auto read = [&] { return stable_read(gpu, [&] { return once(gpu); }, changed); };
    try {
        return read();
    } catch (const Error& error) {
        if (error.fault == Fault::transient) throw;
        return read();
    }
}
Json read_linked(dc_gpu* gpu) {
    return settled_read(gpu, linked_once, "Linked-current configuration changed between fresh reads");
}

// ---- linked current: BIOS binding ---------------------------------------------------------------------------
//
// {"table", "source", "target", "relationship", "linked_offset"}: the linked policy (source, mW), the mA policy
// its relationship names (target) and where the current is stored. Saved in the contract, so checked in full.

std::map<std::string, int> selected_linked(const Json& changes) {
    auto found = selected(changes, kLinkedKeys);
    for (const auto& one : found) milliamps(changes.at(one.first));
    return found;
}

void require_table(const Json& table) {
    require(has_exactly(table, {"offset", "size", "version", "header_size", "stride", "count"}),
            "Linked current lacks its power table geometry");
    require(same(table["version"], 0x40) && (same(table["header_size"], 0x38) || same(table["header_size"], 0x3D)) &&
                same(table["stride"], kTableStride),
            "Linked current needs the understood V4 power table");
    require(integer_in(table["count"], 1, 255) && integer_in(table["offset"], 0, 16 * 1024 * 1024) &&
                same(table["size"], table["header_size"].get<std::int64_t>() +
                                        table["count"].get<std::int64_t>() * kTableStride),
            "Power table size and row geometry disagree");
}
// Offset of a policy row, for a table require_table accepted.
std::int64_t table_row(const Json& table, std::int64_t index) {
    return table["offset"].get<std::int64_t>() + table["header_size"].get<std::int64_t>() + index * kTableStride;
}
void require_policy_index(const Json& index, const Json& table) {
    require(integer_in(index, 0, std::min<std::int64_t>(kPolicies, table["count"].get<std::int64_t>()) - 1),
            "Linked policy index is unavailable");
}
void require_policy(const Json& policy, const Json& table, bool source) {
    require(has_exactly(policy, {"index", "vbios_type", "runtime_type", "channel", "units", "limits"}),
            "Malformed linked policy binding");
    require_policy_index(policy["index"], table);
    require(integer_in(policy["channel"], 0, 255), "Linked policy channel is invalid");
    require(same(policy["vbios_type"], source ? 13 : 11) &&
                same(policy["runtime_type"], source ? kLinkedType : kCurrentType) &&
                policy["units"] == (source ? "mW" : "mA"),
            "Linked policy class translation or units differ");
    const Json& limits = policy["limits"];
    require(limits.is_array() && limits.size() == 3 &&
                std::all_of(limits.begin(), limits.end(), [](const Json& one) { return integer_in(one, 0, UINT32_MAX); }) &&
                limits[0] <= limits[1] && limits[1] <= limits[2],
            "Linked policy limits are missing or inconsistent");
}
void require_binding(const Json& binding, int index) {
    require(has_exactly(binding, {"table", "source", "target", "relationship", "linked_offset"}),
            "Malformed linked-current BIOS binding");
    const Json &table = binding["table"], &source = binding["source"], &target = binding["target"];
    require_table(table);
    require_policy(source, table, true);
    require_policy(target, table, false);
    require(source["index"] == index && target["index"] != index,
            "Linked-current source and target binding disagree");
    require(same(binding["linked_offset"], table_row(table, index) + kLinkedAt),
            "Linked-current BIOS word offset differs");
    const Json& relation = binding["relationship"];
    require(has_exactly(relation, {"index", "kind", "stride", "count", "offset", "target_policy", "parameter_u16"}) &&
                std::all_of(relation.begin(), relation.end(),
                            [](const Json& one) { return integer_in(one, 0, UINT32_MAX); }),
            "Malformed linked-current relationship binding");
    require(relation["kind"] == 1 && relation["stride"] == kRelationStride && integer_in(relation["count"], 1, 255),
            "Linked current requires an understood kind1 relationship");
    require(relation["index"] < relation["count"] && relation["target_policy"] == target["index"] &&
                relation["parameter_u16"] <= 0xFFFF &&
                relation["offset"] == table["offset"].get<std::int64_t>() + table["size"].get<std::int64_t>() +
                                          relation["index"].get<std::int64_t>() * kRelationStride,
            "Relationship index, target or row offset disagrees");
}

struct LinkedField {
    Json binding;
    std::uint32_t current;
};
Json bios_policy(const Json& inspection, const Json& table, const Json& index, bool source) {
    require_policy_index(index, table);
    const std::string prefix = "power." + std::to_string(index.get<int>()) + ".";
    const Json& runtime = member(only_field(inspection, prefix + "default"), "runtime_binding");
    Json policy{{"index", member(runtime, "policy_index")},     {"vbios_type", member(runtime, "vbios_type")},
                {"runtime_type", member(runtime, "runtime_type")}, {"channel", member(runtime, "channel")},
                {"units", member(runtime, "units")},               {"limits", Json::array()}};
    std::int64_t at = table_row(table, index.get<int>()) + kLimitsAt;
    for (const char* role : kLimits) {
        const Json& field = only_field(inspection, prefix + role);
        require(encoded(field, "editable", policy["units"], "I", 4, 1, at),
                "Linked-current BIOS field encoding differs");
        require(same(member(field, "policy"), index), "BIOS policy ordinal differs");
        policy["limits"].push_back(member(field, "current"));
        at += 4;
    }
    require(policy["index"] == index, "Runtime policy binding differs from its BIOS ordinal");
    require_policy(policy, table, source);
    return policy;
}
std::map<std::string, LinkedField> linked_fields(const Json& inspection, const std::map<std::string, int>& edits) {
    std::map<std::string, LinkedField> found;
    if (edits.empty()) return found;
    const Json& listed = bios_power_table(inspection, "The BIOS inspection needs one power table");
    Json table = Json::object();
    for (const char* name : {"offset", "size", "version", "header_size", "stride", "count"})
        table[name] = member(listed, name);
    require_table(table);
    for (const auto& [key, index] : edits) {
        const Json& field = only_field(inspection, key);
        const std::int64_t at = table_row(table, index) + kLinkedAt;
        require(encoded(field, "editable", "mA", "I", 4, 1, at), "Linked-current BIOS field encoding differs");
        require(same(member(field, "policy"), index), "Linked-current source policy differs");
        Json relation = member(field, "relationship_binding");
        require(relation.is_object(), "Linked current lacks its resolved relationship");
        relation["index"] = member(field, "linked_relationship");
        Json binding{{"table", table},
                     {"source", bios_policy(inspection, table, index, true)},
                     {"target", bios_policy(inspection, table, member(field, "linked_policy"), false)},
                     {"relationship", std::move(relation)},
                     {"linked_offset", at}};
        require_binding(binding, index);
        require(same(member(field, "linked_relationship_offset"), binding["relationship"]["offset"]),
                "Linked relationship offset disagrees with its metadata");
        found.emplace(key, LinkedField{std::move(binding), milliamps(member(field, "current"))});
    }
    return found;
}

// ---- linked current: contract ---------------------------------------------------------------------------------

// The CONTROL packet after the edit: only the selected cached currents differ.
std::string projected_control(const Json& before, const Json& entries) {
    const Loaded loaded = load(before);
    Bytes control = loaded.control;
    for (const auto& [key, entry] : entries.items()) {
        const int index = index_of(key, kLinkedKeys);
        const Json& binding = entry["binding"];
        require_binding(binding, index);
        for (const bool source : {true, false}) {
            const Json& policy = binding[source ? "source" : "target"];
            const int row = policy["index"].get<int>();
            require_loaded_row(loaded, row, source ? kLinkedType : kCurrentType, source ? 0 : 1);
            const std::size_t at = info_row(row);
            require(policy["channel"] == loaded.info[at + 5] &&
                        policy["limits"] == Json::array({u32(loaded.info, at + 8), u32(loaded.info, at + 12),
                                                              u32(loaded.info, at + 16)}),
                    "Loaded policy channel or limits differ from the BIOS binding");
        }
        require(binding["relationship"]["index"] == u16(loaded.info, info_row(index) + 0x34),
                "Loaded linked relationship selector differs from the BIOS");
        require(is_integer(entry["before_ma"]) && is_integer(entry["after_ma"]),
                "Linked current requires whole milliamps");
        const std::uint32_t old = milliamps(entry["before_ma"]), wanted = milliamps(entry["after_ma"]);
        require(loaded_current(loaded, index) == old, "Loaded linked current differs from its captured BIOS value");
        const Json &low = binding["target"]["limits"][0], &high = binding["target"]["limits"][2];
        require(low <= old && high >= old && low <= wanted && high >= wanted,
                "Linked current lies outside the resolved target policy bounds");
        put32(control, control_row(index) + kCachedAt, wanted);
    }
    return hex(control);
}

void validate_linked(const Json& changes, const Json& saved) {
    const auto edits = selected_linked(changes);
    if (edits.empty() && saved == Json::object()) return;
    require(!edits.empty() && has_exactly(saved, {"schema", "selected", "before", "after_control_hex"}) &&
                same(saved["schema"], 1) && saved["selected"].is_object() && saved["selected"].size() == edits.size(),
            "Linked-current changes and receipt disagree");
    for (const auto& one : edits) {
        const Json& entry = member(saved["selected"], one.first);
        require(has_exactly(entry, {"binding", "before_ma", "after_ma"}),
                "Malformed selected linked-current receipt");
        require(same(entry["after_ma"], milliamps(changes.at(one.first))),
                "Saved linked-current value differs from its change");
    }
    require(saved["after_control_hex"] == projected_control(saved["before"], saved["selected"]),
            "Linked-current projection changes an unselected CONTROL byte");
}
void validate_linked_image(const Image& image, const Json& changes, const Json& saved) {
    validate_linked(changes, saved);
    for (const auto& [key, field] : linked_fields(image.inspection, selected_linked(changes))) {
        const Json& entry = saved["selected"][key];
        require(same(field.binding, entry["binding"]) && entry["before_ma"] == field.current,
                "Linked-current BIOS relationship or value changed after preview");
    }
}
std::vector<std::string> verify_linked(const Json& observation, const Json& saved, bool restore) {
    if (saved == Json::object()) return {};
    require(member(saved, "selected").is_object(), "Malformed linked-current receipt");
    Json changes = Json::object();
    for (const auto& [key, entry] : saved["selected"].items()) changes[key] = member(entry, "after_ma");
    validate_linked(changes, saved);
    const Loaded current = load(observation);
    const Json& before = saved["before"];
    require(observation["identity"] == before["identity"] && observation["info_hex"] == before["info_hex"] &&
                observation["control_hex"] == (restore ? before["control_hex"] : saved["after_control_hex"]),
            "Linked-current identity or preserved INFO/CONTROL differs");
    std::vector<std::string> verified;
    for (const auto& [key, entry] : saved["selected"].items()) {
        require(entry[restore ? "before_ma" : "after_ma"] ==
                    loaded_current(current, index_of(key, kLinkedKeys)),
                "Selected linked-current cache or PMU readback differs");
        verified.push_back(key);
    }
    return verified;
}
Json plan_linked(dc_gpu* gpu, const Image& image, const Json& changes) {
    if (selected_linked(changes).empty()) return Json::object();
    return linked_current_contract(read_linked(gpu), image.inspection, changes);
}

// ---- weights: observation -----------------------------------------------------------------------------------------

Bytes info_packet(const Json& observation) {
    const Json& text = member(observation, "info_hex");
    const InfoLayout* layout =
        text.is_string() ? info_layout(text.get_ref<const std::string&>().size() / 2) : nullptr;
    require(layout, "Malformed relationship INFO packet", Fault::malformed);
    return unhex(text, layout->size);
}
std::size_t weight_offset(const Bytes& packet, int index) {
    return info_layout(packet.size())->relations + index * kRelationSize + 6;
}

Json weights_once(dc_gpu* gpu) {
    const Json identity = binding(gpu);
    dc_power_layout layout{};
    layout.size = sizeof(layout);
    dc_error error{};
    error.size = sizeof(error);
    std::uint32_t chosen = 0, count = 0;
    require_policy_read(dc_cl_abi(gpu, &layout, &chosen, &error), error);
    std::vector<std::uint32_t> words(dc_cl_max_words());
    require_policy_read(dc_cl_rm(gpu, kInfoCommand, nullptr, 0, 0, 0, 0, words.data(),
                                 static_cast<std::uint32_t>(words.size()), &count, &error),
                        error);
    require(same(binding(gpu), identity), "Adapter changed during INFO read", Fault::identity);
    require_relationship_layout(layout);
    require(count * std::size_t{4} == layout.sizes[0], "The policy INFO packet is invalid or incomplete.",
            Fault::malformed);
    words.resize(count);
    const Bytes packet = packed(words);
    Json observation = relationship_info(packet);
    observation["identity"] = identity;
    observation["info_hex"] = hex(packet);
    require_identity(identity);
    return observation;
}
Json read_weights(dc_gpu* gpu) {
    return settled_read(gpu, weights_once, "Relationship INFO changed between reads");
}

// The loaded relationship has this target, these target limits and this weight.
void require_weight(const Json& observation, const Json& binding, std::int64_t weight) {
    require(member(observation, "available") == true, "Missing relationship INFO observation");
    require_identity(member(observation, "identity"));
    const Json& records = member(observation, "relationships");
    require(relationship_info(info_packet(observation))["relationships"] == records,
            "Relationship records do not match their INFO packet", Fault::malformed);
    require(binding.contains("target") && binding.contains("target_metadata"), "Malformed weight receipt");
    const auto record = std::find_if(records.begin(), records.end(), [&](const Json& one) {
        return member(one, "index") == member(binding, "index");
    });
    require(record != records.end(), "Selected relationship is absent or ambiguous");
    require(member(*record, "type") == 0 && member(*record, "target") == binding["target"] &&
                member(*record, "weight_raw") == weight &&
                member(*record, "target_metadata") == binding["target_metadata"],
            "Loaded relationship or target metadata differs from BIOS");
}

// ---- weights: BIOS binding ----------------------------------------------------------------------------------------

int raw_weight(const Json& value) {
    require(is_number(value), "Relationship weight must be a finite multiplier");
    const double raw = value.get<double>() * 4096;
    require(raw >= 0 && raw <= 65535 && raw == std::trunc(raw),
            "Relationship weight must be exactly representable as unsigned Q4.12");
    return static_cast<int>(raw);
}
std::map<std::string, int> selected_weights(const Json& changes) {
    auto found = selected(changes, kWeightKeys);
    for (const auto& one : found) raw_weight(changes.at(one.first));
    return found;
}

struct WeightField {
    Json binding;
    int raw;
};
std::map<std::string, WeightField> weight_fields(const Json& inspection, const std::map<std::string, int>& edits) {
    std::map<std::string, WeightField> found;
    if (edits.empty()) return found;
    const Json& table = bios_power_table(inspection, "The BIOS inspection needs one power table");
    const Json &version = member(table, "version"), &header = member(table, "header_size"),
               &stride = member(table, "stride"), &rows = member(table, "count"), &start = member(table, "offset");
    const bool short_v30 = version == 0x30 && header == kShortHeader && stride == kShortStride;
    require(short_v30 || (version == 0x40 && (header == 0x38 || header == 0x3D) && stride == kTableStride),
            "Unsupported power table geometry");
    require(integer_in(start, 0, INT32_MAX) && integer_in(rows, 0, INT32_MAX), "Unsupported power table geometry");
    const auto first_row = start.get<std::int64_t>() + header.get<std::int64_t>(),
               end = first_row + rows.get<std::int64_t>() * stride.get<std::int64_t>();
    require(member(table, "size") == end - start.get<std::int64_t>(), "Unsupported power table geometry");
    const std::int64_t relation_stride = short_v30 ? kShortRelationStride : kRelationStride;

    for (const auto& [key, index] : edits) {
        const Json& item = only_field(inspection, key);
        const Json &count = member(item, "relationship_count"), &target = member(item, "target_policy");
        const std::int64_t offset = end + relation_stride * index;
        require(integer_in(count, std::int64_t{index} + 1, 255) &&
                    integer_in(target, 0, std::min<std::int64_t>(rows.get<std::int64_t>(), kPolicies) - 1) &&
                    member(item, "relationship_index") == index && member(item, "relationship_kind") == 1 &&
                    member(item, "relationship_stride") == relation_stride &&
                    member(item, "relationship_offset") == offset &&
                    encoded(item, "editable", "multiplier", "H", 2, 4096, offset + 2),
                "Relationship BIOS geometry or encoding differs");
        const int policy = target.get<int>();
        const std::string prefix = "power." + std::to_string(policy) + ".";
        const Json& runtime = member(only_field(inspection, prefix + "default"), "runtime_binding");
        const Json &kind = member(runtime, "vbios_type"), &units = member(runtime, "units");
        int type = short_v30 ? -1 : power_runtime_type(kind);
        if (short_v30)
            for (const auto& [bios, translated] : kShortRuntimeTypes)
                if (kind == bios) type = translated;
        require(type >= 0 && member(runtime, "policy_index") == policy && member(runtime, "runtime_type") == type &&
                    (units == "mW" || units == "mA") && is_integer(member(runtime, "channel")),
                "Target BIOS policy has no understood runtime translation");
        Json metadata{{"policy", policy}, {"type", type}, {"channel", runtime["channel"]}, {"unit", units}};
        std::int64_t at = first_row + policy * stride.get<std::int64_t>() + (short_v30 ? kShortLimitsAt : kLimitsAt);
        for (const char* role : kLimits) {
            const Json& limit = only_field(inspection, prefix + role);
            require(member(limit, "offsets") == Json::array({at}) && member(limit, "encoding") == "I" &&
                        member(limit, "capability") == (short_v30 ? "read-only" : "editable") &&
                        member(limit, "runtime_binding") == runtime && is_integer(member(limit, "current")),
                    "Target policy limit binding differs");
            metadata[role] = limit["current"];
            at += 4;
        }
        require(metadata["minimum"] <= metadata["default"] && metadata["default"] <= metadata["maximum"],
                "Target policy limits are inconsistent");
        const int raw = raw_weight(member(item, "current"));
        require(member(item, "raw") == raw, "Relationship raw value differs from decoded weight");
        found.emplace(key, WeightField{{{"index", index},
                                        {"offset", offset},
                                        {"count", count},
                                        {"target", target},
                                        {"target_metadata", std::move(metadata)}},
                                       raw});
    }
    return found;
}

// ---- weights: contract --------------------------------------------------------------------------------------------

void validate_weights(const Json& changes, const Json& saved) {
    const auto edits = selected_weights(changes);
    if (edits.empty() && saved == Json::object()) return;
    require(!edits.empty() && has_exactly(saved, {"schema", "selected", "before"}) && saved["schema"] == 1 &&
                saved["selected"].is_object() && saved["selected"].size() == edits.size(),
            "Weight receipt does not match selected changes");
    for (const auto& [key, index] : edits) {
        const Json& entry = member(saved["selected"], key);
        require(has_exactly(entry, {"binding", "before_raw", "after_raw"}) &&
                    integer_in(entry["before_raw"], 0, 65535) &&
                    same(entry["after_raw"], raw_weight(changes.at(key))) &&
                    same(member(entry["binding"], "index"), index),
                "Malformed weight receipt");
        require_weight(saved["before"], entry["binding"], entry["before_raw"].get<int>());
    }
}
void validate_weights_image(const Image& image, const Json& changes, const Json& saved) {
    validate_weights(changes, saved);
    for (const auto& [key, field] : weight_fields(image.inspection, selected_weights(changes))) {
        const Json& entry = saved["selected"][key];
        require(entry["binding"] == field.binding && entry["before_raw"] == field.raw,
                "Relationship BIOS binding changed after preview");
    }
}
std::vector<std::string> verify_weights(const Json& observation, const Json& saved, bool restore) {
    if (saved == Json::object()) return {};
    require(member(saved, "selected").is_object(), "Malformed weight receipt");
    Json changes = Json::object();
    for (const auto& [key, entry] : saved["selected"].items()) {
        const Json& raw = member(entry, "after_raw");
        require(is_number(raw), "Malformed weight receipt");
        changes[key] = raw.get<double>() / 4096;
    }
    validate_weights(changes, saved);
    require(observation.is_object() && member(observation, "identity") == saved["before"]["identity"],
            "Relationship adapter identity changed");
    Bytes expected = info_packet(saved["before"]);
    if (!restore)
        for (const Json& entry : saved["selected"]) {
            const std::size_t at = weight_offset(expected, entry["binding"]["index"].get<int>());
            const int raw = entry["after_raw"].get<int>();
            expected[at] = static_cast<std::uint8_t>(raw);
            expected[at + 1] = static_cast<std::uint8_t>(raw >> 8);
        }
    require(info_packet(observation) == expected, "Unselected INFO bytes or selected weight differ");
    std::vector<std::string> verified;
    for (const auto& [key, entry] : saved["selected"].items()) {
        require_weight(observation, entry["binding"], entry[restore ? "before_raw" : "after_raw"].get<int>());
        verified.push_back(key);
    }
    return verified;
}
Json plan_weights(dc_gpu* gpu, const Image& image, const Json& changes) {
    if (selected_weights(changes).empty()) return Json::object();
    return power_weight_contract(read_weights(gpu), image.inspection, changes);
}
bool is_weight_field(const Json& field) {
    const Json& key = member(field, "key");
    return key.is_string() && index_of(key.get<std::string>(), kWeightKeys) >= 0;
}

}  // namespace

void validate_linked_observation(const Json& observation) { load(observation); }

Json linked_current_contract(const Json& observation, const Json& inspection, const Json& changes) {
    const auto edits = selected_linked(changes);
    if (edits.empty()) return Json::object();
    Json entries = Json::object();
    for (auto& [key, field] : linked_fields(inspection, edits))
        entries[key] = {{"binding", field.binding},
                        {"before_ma", field.current},
                        {"after_ma", milliamps(changes.at(key))}};
    const std::string after = projected_control(observation, entries);
    Json saved{{"schema", 1}, {"selected", std::move(entries)}, {"before", observation}, {"after_control_hex", after}};
    validate_linked(changes, saved);
    return saved;
}

Json relationship_info(const Bytes& packet) {
    const InfoLayout* layout = info_layout(packet.size());
    require(layout, "The policy INFO packet is invalid or incomplete.", Fault::malformed);
    const bool compact = layout == &kInfoLayouts[0];
    const std::uint32_t policies = u32(packet, 4), relations = u32(packet, layout->relations - 4);
    const auto row_of = [&](int policy) { return kInfoBase + policy * layout->stride; };

    Json records = Json::array();
    std::uint32_t usable = 0;  // type 0 relationships with an understood target
    for (int index = 0; index < kPolicies; ++index) {
        if (!(relations >> index & 1)) continue;
        const std::size_t at = layout->relations + index * kRelationSize;
        const int type = packet[at], target = packet[at + 1];
        Json metadata, reason;
        if (target >= kPolicies || !(policies >> target & 1)) {
            reason = "The target policy is absent from the INFO mask.";
        } else {
            const std::size_t row = row_of(target);
            const int unit = packet[row + 6];
            if (!understood_row(packet[row])) reason = "The target policy row format is not understood.";
            else if (unit > 1) reason = "The target policy unit is not understood.";
            else metadata = {{"policy", target},
                             {"type", packet[row + 4]},
                             {"channel", packet[row + 5]},
                             {"unit", unit ? "mA" : "mW"},
                             {"minimum", u32(packet, row + 8)},
                             {"default", u32(packet, row + 12)},
                             {"maximum", u32(packet, row + 16)}};
        }
        if (type == 0 && !metadata.is_null()) usable |= 1u << index;
        records.push_back({{"index", index},
                           {"type", type},
                           {"target", target},
                           {"weight_raw", type == 0 ? Json(u16(packet, at + 6)) : Json()},
                           {"target_metadata", std::move(metadata)},
                           {"target_reason", std::move(reason)}});
    }

    // The relationships a policy of this packet refers to, and whether they can all be followed.
    const auto range = [&](Json& source, int first, int last, const char* invalid) {
        if (first > last || last >= kPolicies) {
            source["reason"] = invalid;
            return;
        }
        Json listed = Json::array();
        for (int i = first; i <= last; ++i) {
            if (!(usable >> i & 1)) {
                source["reason"] = "A referenced relationship or target is unavailable.";
                return;
            }
            listed.push_back(i);
        }
        source["relationships"] = std::move(listed);
        source["available"] = true;
    };
    Json sources = Json::array(), links = Json::array(), ranges = Json::array(), other = Json::array();
    for (int policy = 0; policy < kPolicies; ++policy) {
        if (!(policies >> policy & 1)) continue;
        const std::size_t row = row_of(policy);
        const int type = packet[row + 4];
        const bool understood = understood_row(packet[row]);
        const Json unknown_row = understood ? Json() : Json("The source policy row format is not understood.");
        if (type == kRangeType && !compact) {
            const int first = u16(packet, row + 0x34), last = u16(packet, row + 0x36);
            Json source{{"policy", policy}, {"first", first},     {"last", last}, {"relationships", Json::array()},
                        {"available", false}, {"reason", unknown_row}};
            // The driver skips a reversed range without looking up either end.
            if (understood && first > last) source["available"] = true;
            else if (understood) range(source, first, last, "The source relationship range exceeds INFO capacity.");
            ranges.push_back(std::move(source));
        } else if (type == kLinkedType && !compact) {
            const int relation = u16(packet, row + 0x34);
            const bool listed = relation < kPolicies && (relations >> relation & 1);
            const bool available = understood && listed && (usable >> relation & 1);
            links.push_back(
                {{"policy", policy},
                 {"relationship", relation},
                 {"target", listed ? Json(packet[layout->relations + relation * kRelationSize + 1]) : Json()},
                 {"available", available},
                 {"reason", !understood ? unknown_row
                            : !listed   ? Json("The linked relationship is absent from the INFO mask.")
                            : available ? Json()
                                        : Json("The linked relationship or target is unavailable.")}});
        } else if (type != 0) {
            other.push_back(policy);
        } else {
            const std::size_t ends = row + (compact ? 0xB4 : 0xBC);
            const int first = u16(packet, ends), last = u16(packet, ends + 2);
            const int flag = packet[ends - 3], second = compact ? 0 : packet[ends + 4];
            Json source{{"policy", policy}, {"available", false}, {"reason", unknown_row}, {"enabled", nullptr},
                        {"first", first},   {"last", last},       {"relationships", Json::array()}};
            if (understood && (flag > 1 || second > 1)) {
                source["reason"] = "The source relationship flags are not understood.";
            } else if (understood) {
                source["enabled"] = flag || second;
                if (flag || second) range(source, first, last, "The source relationship range is invalid.");
                else source["available"] = true;
            }
            sources.push_back(std::move(source));
        }
    }
    return {{"available", true},
            {"reason", nullptr},
            {"relationships", std::move(records)},
            {"source_references", std::move(sources)},
            {"linked_references", std::move(links)},
            {"range_references", std::move(ranges)},
            {"source_uninterpreted_policies", std::move(other)},
            {"policy_mask", policies},
            {"relationship_mask", relations}};
}

void require_relationship_layout(const dc_power_layout& layout) {
    const InfoLayout* known = info_layout(layout.sizes[0]);  // sizes and commands start with INFO
    require(known && (!layout.has_commands || layout.commands[0] == kInfoCommand) && layout.info_base == kInfoBase &&
                layout.info_stride == known->stride,
            "The policy INFO geometry or command is not understood.", Fault::unsupported);
}

Json power_weight_contract(const Json& observation, const Json& inspection, const Json& changes) {
    const auto edits = selected_weights(changes);
    if (edits.empty()) return Json::object();
    Json entries = Json::object();
    for (auto& [key, field] : weight_fields(inspection, edits))
        entries[key] = {{"binding", field.binding},
                        {"before_raw", field.raw},
                        {"after_raw", raw_weight(changes.at(key))}};
    Json saved{{"schema", 1}, {"selected", std::move(entries)}, {"before", observation}};
    validate_weights(changes, saved);
    return saved;
}

void annotate_power_weights(const Json& observation, const std::string& read_error, Json& inspection) {
    if (!member(inspection, "fields").is_array()) return;
    const Json original = inspection;
    for (Json& field : inspection["fields"]) {
        if (!is_weight_field(field)) continue;
        try {
            if (!read_error.empty()) fail(read_error);
            const std::string key = field["key"];
            const auto known = weight_fields(original, selected_weights({{key, member(field, "current")}}));
            require_weight(observation, known.at(key).binding, known.at(key).raw);
        } catch (const Error& error) {
            field["capability"] = "read-only";
            field["reason"] = error.what();
        }
    }
}
std::string annotate_power_weights(dc_gpu* gpu, Json& inspection) {
    const Json& fields = member(inspection, "fields");
    if (!fields.is_array() || std::none_of(fields.begin(), fields.end(), is_weight_field)) return {};
    Json observation;
    std::string error;
    try {
        observation = read_weights(gpu);
    } catch (const Error& failure) {
        error = failure.what();
    }
    annotate_power_weights(observation, error, inspection);
    return error;
}

const Family linked_current_family{"linked_current_contracts", "linked_current", read_linked, plan_linked,
                                   validate_linked, validate_linked_image, verify_linked, true};
const Family power_weight_family{"power_weight_contracts", "power_weight", read_weights, plan_weights,
                                 validate_weights, validate_weights_image, verify_weights, true};

}  // namespace druta::ui::overrides
