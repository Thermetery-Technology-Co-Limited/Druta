// Copyright (C) 2026 Thermetery Technology Co Limited
// Table layouts adapted from the NVIDIA VBIOS Vix Editor, Copyright (C) 2026 panchovix.
// SPDX-License-Identifier: GPL-3.0-or-later
#include "bios_fields_internal.h"

#include <algorithm>
#include <cctype>

namespace druta::ui::overrides {
namespace {

// The driver class of each policy class 1 to 16 of a version 0x40 power table,
// from the driver's own row-class switch.
constexpr int kV40Runtime[] = {0, 3, 4, 27, 28, 17, 18, 19, 20, 31, 30, 33, 32, 34, 36, 35};

// Members of the saved record format.
constexpr const char* kV40ClassEvidence = "experiments/registry-overrides/vbios-fields/power-class-mapping.json";
constexpr const char* kV30ClassEvidence = "experiments/power-v30-class1-20261028.json";

constexpr TableShape kPascalPowerTable{0x30, 0x26, 0x36};
constexpr const char* kPowerGroup = "Power / current";
constexpr const char* kFactoryGroup = "Factory clocks";
constexpr int kLargestLimit = 2147483647;

bool matches(const Bytes& bytes, std::initializer_list<std::uint8_t> expected) {
    return std::equal(bytes.begin(), bytes.end(), expected.begin(), expected.end());
}

}  // namespace

Json power_runtime_type(std::int64_t table_version, std::int64_t bios_type) {
    if (table_version == 0x40 && bios_type >= 1 && bios_type <= std::int64_t{std::size(kV40Runtime)})
        return kV40Runtime[bios_type - 1];
    if (table_version == 0x30 && bios_type == 1) return 0;
    return nullptr;
}
Json short_power_runtime_type(std::int64_t bios_type) {
    switch (bios_type) {
        case 1: return 0;
        case 4: return 3;
        case 5: return 4;
        case 8: return 9;
        case 10: return 11;
        default: return nullptr;
    }
}
bool is_v40_runtime_type(std::int64_t runtime_type) {
    return std::find(std::begin(kV40Runtime), std::end(kV40Runtime), runtime_type) != std::end(kV40Runtime);
}

// ---- power policies ---------------------------------------------------------------------------------------

void BiosDecoder::power() {
    const std::vector<TableShape> shapes =
        image_.has_objects() ? std::vector<TableShape>{{0x40, 0x38, 0x66}, {0x40, 0x3D, 0x66}}
                             : std::vector<TableShape>{{0x30, 0x32, 0x53}, {0x30, 0x34, 0x5B}, {0x30, 0x2C, 0x4B},
                                                       {0x30, 0x2C, 0x47}, kShortPowerTable,   kPascalPowerTable};
    const BiosTable policies = table("power", 0x2C, shapes, 0x13);
    const bool modern = policies.shape.version == 0x40;
    const bool short_v30 = policies.shape == kShortPowerTable, pascal = policies.shape == kPascalPowerTable;
    std::vector<bool> short_targets(policies.count);  // policies whose class and limits are understood
    for (std::uint32_t i = 0; i < policies.count; ++i) {
        const std::size_t row = policies.row(i);
        int kind = modern ? image_.byte(row) : image_.byte(row) & 15;
        if (!modern && !short_v30 && !pascal) kind |= (image_.byte(row + 0x42) & 15) << 4;
        if (!kind || (pascal && kind != 1 && kind != 5)) continue;
        // One bit selects the unit; the bits beside it are unrelated policy flags.
        const bool milliamps = modern ? image_.dword(row + 1) & 1 : (image_.byte(row) >> 4) & 1;
        const std::size_t limits = row + (modern ? 13 : 2);
        const std::uint32_t low = image_.dword(limits), normal = image_.dword(limits + 4),
                            high = image_.dword(limits + 8);
        const bool ordered = low <= normal && normal <= high;
        static constexpr int known_kinds[] = {1, 2, 3, 6, 7, 9, 11, 12, 13};
        const bool valid = ordered && std::find(std::begin(known_kinds), std::end(known_kinds), kind) !=
                                          std::end(known_kinds);
        const bool inspection_only = pascal || short_v30 || (policies.shape.stride == 0x47 && kind != 1);
        const Json runtime = short_v30              ? short_power_runtime_type(kind)
                             : pascal && kind == 5 ? Json(4)
                                                   : power_runtime_type(policies.shape.version, kind);
        short_targets[i] = short_v30 && ordered && !runtime.is_null();
        const int channel = image_.byte(row + (modern ? 5 : 1));
        const char* unit = milliamps ? "mA" : "mW";
        const std::string id = std::to_string(i);
        const Json details = {
            {"policy", i},
            {"policy_type", kind},
            {"channel", channel},
            {"range_group", "power." + id},
            {"runtime_binding",
             {{"policy_index", i},
              {"vbios_type", kind},
              {"channel", channel},
              {"units", unit},
              {"table_version", policies.shape.version},
              {"runtime_type", runtime},
              {"class_evidence", modern                    ? Json(kV40ClassEvidence)
                                 : !short_v30 && kind == 1 ? Json(kV30ClassEvidence)
                                                           : Json()},
              {"required",
               "compare PCI-paired runtime policy index, class translation, channel, units and all three limits"}}}};
        std::size_t at = limits;
        for (const char* role : {"minimum", "default", "maximum"}) {
            add(Field("power." + id + "." + role, "Policy " + id + " " + role, kPowerGroup, at, 'I', unit)
                    .range(0, kLargestLimit)
                    .allow(valid && !inspection_only,
                           inspection_only ? "v30 power class is qualified for read-only inspection only"
                                           : "unknown units, class, or inconsistent limits")
                    .with(details));
            at += 4;
        }
        if (modern && kind == 13) linked_current(policies, i, !milliamps);
    }
    if (modern || short_v30) power_relationships(policies, short_targets);
}

// A class 13 policy names, by relationship index, the current policy it scales
// and stores a separate current limit for it.
void BiosDecoder::linked_current(const BiosTable& policies, std::uint32_t policy, bool milliwatts) {
    constexpr std::size_t stride = 18;
    const std::size_t row = policies.row(policy);
    const std::uint16_t relationship = image_.word(row + 33);
    Json target, relation, relation_at;
    bool known = false;
    const std::size_t count = image_.byte(policies.offset + 5);
    bool owned = image_.byte(policies.offset + 4) == stride && relationship < count;
    if (owned) {
        try {
            image_.own(policies.offset, policies.size + stride * count, 0x13);
        } catch (const Error&) {
            owned = false;  // this optional link must not remove other power fields
        }
    }
    if (owned) {
        const std::size_t at = policies.offset + policies.size + stride * relationship;
        const int kind = image_.byte(at) & 15, linked = image_.byte(at + 1);
        relation_at = at;
        target = linked;
        relation = {{"kind", kind},     {"stride", stride},        {"count", count},
                    {"offset", at},     {"target_policy", linked}, {"parameter_u16", image_.word(at + 2)}};
        if (milliwatts && kind == 1 && linked < policies.count) {
            const std::size_t other = policies.row(static_cast<std::size_t>(linked));
            const std::uint32_t low = image_.dword(other + 13), normal = image_.dword(other + 17),
                                high = image_.dword(other + 21), limit = image_.dword(row + 61);
            known = image_.byte(other) == 11 && (image_.dword(other + 1) & 1) && low <= normal && normal <= high &&
                    low <= limit && limit <= high;
        }
    }
    const std::string id = std::to_string(policy);
    add(Field("power." + id + ".linked_current",
              "Policy " + id + " linked " + (known ? "policy " + target.dump() + " " : "") + "base current",
              kPowerGroup, row + 61, 'I', "mA")
            .range(1, kLargestLimit)
            .allow(known, "linked-current relationship or target has not been identified")
            .with({{"policy", policy},
                   {"linked_relationship", relationship},
                   {"linked_relationship_offset", relation_at},
                   {"relationship_binding", relation},
                   {"linked_policy", target}}));
}

void BiosDecoder::power_relationships(const BiosTable& policies, const std::vector<bool>& short_targets) {
    const bool modern = policies.shape.version == 0x40;
    const std::size_t geometry = policies.offset + (modern ? 4 : 8), stride = modern ? 18 : 14;
    const std::size_t count = image_.byte(geometry + 1);
    if (image_.byte(geometry) != stride) return;
    try {
        image_.own(policies.offset, policies.size + stride * count, 0x13);
    } catch (const Error&) {
        return;  // the relationships are optional; the policies stand on their own
    }
    for (std::size_t i = 0; i < std::min<std::size_t>(count, 32); ++i) {
        const std::size_t at = policies.offset + policies.size + stride * i;
        const int kind = image_.byte(at) & 15, target = image_.byte(at + 1);
        if (kind != 1 || target >= policies.count || (!modern && !short_targets[static_cast<std::size_t>(target)]))
            continue;
        const std::string id = std::to_string(i);
        add(Field("power_relationship." + id + ".weight",
                  "Relationship " + id + " to policy " + std::to_string(target) + " weight", kPowerGroup, at + 2, 'H',
                  "multiplier")
                .scaled(4096)
                .with({{"relationship_index", i},
                       {"relationship_kind", kind},
                       {"relationship_stride", stride},
                       {"relationship_count", count},
                       {"relationship_offset", at},
                       {"target_policy", target}}));
    }
}

// ---- clocks -------------------------------------------------------------------------------------------------

void BiosDecoder::clocks() {
    const std::size_t at = image_.pointer('C', 8);
    const Bytes header = image_.span(at, 6);
    const std::size_t header_size = header[1], entry_size = header[2], count = header[3], subentries = header[4],
                      subentry_size = header[5];
    const bool ada = matches(image_.span(at, 9), {0x40, 0x0D, 0x0F, 0x0A, 0x03, 0x01, 0x03, 0xE8, 0x03});
    const bool modern = header[0] == 0x50 && header_size == 13 && entry_size == 15 && count == 9 && subentries == 3 &&
                        (subentry_size == 1 || subentry_size == 2);
    if (!modern && !ada) bad_layout("unrecognized clock-range layout");
    const std::size_t stride = entry_size + subentry_size * subentries;
    image_.own(at, header_size + stride * count, 3);
    static constexpr const char* modern_names[] = {"GPC", "XBAR",    "DRAM",    "SYS",    "VID",
                                                   "domain5", "domain6", "domain7", "domain8"};
    static constexpr const char* ada_names[] = {"GPC", "XBAR", "DRAM", "SYS",     "HUB",
                                                "VID", "PWR",  "DISP", "PCIEGEN", "HOST"};
    static constexpr std::uint16_t descriptors[] = {0x43, 0x84, 0x182, 0xC5, 0x106, 0x147, 0x8, 0x200, 0x1C1};
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t row = at + header_size + stride * i;
        const std::uint8_t type = image_.byte(row);
        bool known = type == (modern ? 2 : 1);
        if (known && modern) {
            const std::uint16_t descriptor = image_.word(row + 9);
            known = descriptor == descriptors[i] || (i == 2 && descriptor == 0x1182);
        }
        known = known && image_.signed_word(row + 3) <= image_.signed_word(row + 5);
        const std::string name = modern ? modern_names[i] : ada_names[i], key = "clock." + std::to_string(i);
        Json details = {{"range_group", key}, {"domain", name}, {"clock_table_version", header[0]}};
        if (modern)
            details["clock_binding"] = {{"schema", 1},
                                        {"table_version", header[0]},
                                        {"bios_row_type", type},
                                        {"bios_index", i},
                                        {"bios_hal_selector", image_.byte(at + 6)},
                                        {"table_offset", at},
                                        {"header_size", header_size},
                                        {"entry_size", entry_size},
                                        {"entry_count", count},
                                        {"subentry_count", subentries},
                                        {"subentry_size", subentry_size}};
        for (const auto& [role, delta] : {std::pair{"minimum", 3}, std::pair{"maximum", 5}})
            add(Field(key + "." + role, name + " offset " + role, "Clock offsets", row + delta, 'h', "MHz")
                    .allow(known, "unrecognized domain or offset bounds")
                    .with(details));
    }
}

void BiosDecoder::factory() {
    const std::size_t at = image_.pointer('P', 0x98);
    if (!matches(image_.span(at, 6), {0x10, 0x07, 0x05, 0x02, 0x05, 0x02}) || image_.byte(at + 6) > 1)
        bad_layout("unrecognized factory clock layout");
    image_.own(at, 27, 0x26);
    std::map<std::string, Json> bindings;  // of the domains whose offset range is understood
    for (const Json& field : fields_)
        if (starts_with(field.at("key"), "clock.") && field.at("capability") == "editable")
            bindings[field.at("domain")] = member(field, "clock_binding");
    static constexpr const char* labels[] = {"Core factory offset", "Memory factory offset", "Stored base clock",
                                             "Stored boost clock"};
    for (std::size_t i = 0; i < 4; ++i) {
        const std::size_t row = at + 7 + 5 * i;
        const bool offset = i < 2;
        const std::string key = "factory." + std::to_string(i) + ".", domain = i == 1 ? "DRAM" : "GPC";
        const std::uint8_t flag = image_.byte(row);
        const bool bound = flag <= 1 && bindings.count(domain);
        add(Field(key + "enabled", "Factory clock record " + std::to_string(i) + " enabled", kFactoryGroup, row, 'B',
                  "bool")
                .flag(1)
                .allow(false, "flag is managed with the corresponding effective offset or rated-clock override"));
        add(Field(key + "value", labels[i], kFactoryGroup, row + 1, offset ? 'i' : 'I', "kHz")
                .allow(false, "use the corresponding whole-MHz offset or rated-clock override"));

        // A record whose flag is clear is not in effect, whatever value it holds.
        const bool enabled = flag == 1;
        Json details = {{"factory_flag_offset", row},
                        {"factory_binding",
                         {{"schema", 1},
                          {"table_offset", at},
                          {"header_hex", hex(image_.span(at, 7))},
                          {"record_index", i},
                          {"record_offset", row},
                          {"domain", domain},
                          {"clock_binding", bindings.count(domain) ? bindings.at(domain) : Json()}}}};
        const double mhz = !enabled ? 0 : (offset ? read('i', row + 1) : read('I', row + 1)) / 1000;
        const Json current = number(mhz);
        const bool whole = current.is_number_integer();
        if (offset) {
            const int span = i == 0 ? 500 : 5000;
            details["factory_effective"] = true;
            add(Field(key + "offset", labels[i], kFactoryGroup, row + 1, 'i', "MHz")
                    .scaled(1000)
                    .range(-span < mhz ? Json(-span) : Json(mhz), span > mhz ? Json(span) : Json(mhz))
                    .allow(bound && whole, "unrecognized domain or fractional-MHz stored offset")
                    .with(std::move(details)))["current"] = current;
        } else {
            details["factory_rated"] = true;
            details["factory_enabled"] = enabled;
            details["detail"] =
                "0 means this stored override is inactive. Enter a positive whole-MHz frequency to enable it. "
                "Restore removes your saved changes. This changes rated clock metadata; achieved clocks depend on the "
                "GPU's running policies.";
            add(Field(key + "rated", i == 2 ? "Base clock override" : "Boost clock override", kFactoryGroup, row + 1,
                      'I', "MHz")
                    .scaled(1000)
                    .range(1, 65535)
                    .allow(bound && whole && (!enabled || (1 <= mhz && mhz <= 65535)),
                           "unrecognized GPC binding, flag or unsigned whole-MHz frequency")
                    .with(std::move(details)))["current"] = current;
        }
    }
}

// ---- thermal ------------------------------------------------------------------------------------------------

void BiosDecoder::thermal() {
    const bool modern = image_.has_objects();
    const BiosTable policies = table("thermal", 0x50,
                                     modern ? std::vector<TableShape>{{0x20, 12, 48}, {0x20, 22, 48}}
                                            : std::vector<TableShape>{{0x10, 11, 40}},
                                     0x1B);
    const std::uint32_t operating = modern ? 0 : image_.byte(policies.offset + 9);
    for (std::uint32_t i = 0; i < policies.count; ++i) {
        const std::size_t row = policies.row(i);
        const std::string id = std::to_string(i);
        const std::uint8_t kind = image_.byte(row), channel = image_.byte(row + 1);
        const std::vector<std::size_t> thresholds{row + 2, row + 4, row + 6};
        for (std::size_t j = 0; j < 3; ++j)
            add(Field("thermal." + id + ".temperature" + std::to_string(j),
                      "Thermal policy " + id + " threshold " + std::to_string(j), "Thermal", thresholds[j], 'h', "C")
                    .scaled(32)
                    .range(-1024, 1023.96875)
                    .allow(false, "raw thresholds are inspection only; the identified operating policy changes all "
                                  "three together")
                    .with({{"policy_type", kind}, {"channel", channel}}));
        if (i != operating) continue;
        const std::int16_t first = image_.signed_word(row + 2);
        const bool known = kind == 1 && (!modern || channel == 1) && first > 0 &&
                           image_.signed_word(row + 4) == first && image_.signed_word(row + 6) == first;
        const double current = first / 32.0;
        add(Field("thermal.operating.maximum", "Maximum operating temperature", "Thermal", row + 2, 'h', "C")
                .scaled(32)
                .stored_at(thresholds)
                .range(current < 40 ? Json(current) : Json(40), current)
                .allow(known, "raising the operating limit needs an independently established upper bound",
                       "operating thermal policy shape is unrecognized")
                .with({{"policy", i}, {"raising_supported", false}}));
    }
}

// ---- utilization clock controllers ----------------------------------------------------------------------------

void BiosDecoder::perf() {
    constexpr const char* group_name = "Clock controllers";
    const bool modern = image_.has_objects();
    const BiosTable controllers = table("perf_cf_controllers", 0xA8,
                                        modern ? std::vector<TableShape>{{0x10, 6, 57}, {0x10, 14, 57}}
                                               : std::vector<TableShape>{{0x10, 6, 49}},
                                        0x60);
    const BiosTable policies = table("perf_cf_policies", 0xAC, {{0x10, 5, 10}}, 0x61);
    if (image_.byte(policies.offset + 4)) bad_layout("unrecognized PERF_CF policy flags");
    // The first policy must drive controllers 0 to 2 and none that does not exist.
    const std::uint64_t members = image_.dword(policies.row(0) + 6);
    const bool policy_known = (image_.byte(policies.row(0)) & 15) == 1 && (members & 7) == 7 &&
                              (controllers.count >= 32 || !(members >> controllers.count));
    const int domains[] = {0, 2, modern ? 4 : 5};
    for (std::uint32_t i = 0; i < controllers.count; ++i) {
        const std::size_t row = controllers.row(i);
        const int kind = image_.byte(row) & 15, domain = image_.byte(row + 19);
        const std::uint32_t target = image_.dword(row + 3), jump = image_.dword(row + 7);
        const bool known = policy_known && i < 3 && (kind == 1 || kind == 5) && domain == domains[i] && 0 < target &&
                           target < jump && jump <= 4096 && image_.byte(row + 20) && image_.byte(row + 21);
        const std::string id = std::to_string(i);
        const auto control = [&](const char* key, const char* label, std::size_t delta, bool fraction) {
            Field field("perf_cf." + id + "." + key, "Controller " + id + " " + label, group_name, row + delta,
                        fraction ? 'I' : 'B', fraction ? "fraction" : "samples");
            if (fraction) field.scaled(4096).range(1.0 / 4096, 1);
            else field.range(1, 255);
            add(field.allow(known, "controller/policy/domain or utilization relationships unrecognized")
                    .with({{"controller_type", kind},
                           {"domain_code", domain},
                           {"depends_on", "perf_cf_policy.0.enabled"}}));
        };
        control("target", "target", 3, true);
        control("jump", "jump", 7, true);
        control("hysteresis_up", "hysteresis up", 20, false);
        control("hysteresis_down", "hysteresis down", 21, false);
        if (known) constraints_.push_back({{"kind", "perf_cf"}, {"controller", i}});
    }
    for (std::uint32_t i = 0; i < policies.count; ++i) {
        const std::string id = std::to_string(i);
        add(Field("perf_cf_policy." + id + ".enabled", "Controller policy " + id + " enabled", group_name,
                  policies.row(i), 'B', "bool")
                .flag(0x80)
                .allow(i == 0 && policy_known, "only the identified utilization policy is writable"));
    }
}

// ---- idle power ---------------------------------------------------------------------------------------------

void BiosDecoder::lpwr() {
    struct Feature {
        const char* name;
        std::size_t pointer;
        std::uint32_t owner;
        std::uint8_t header_size, stride;
        char encoding;
        std::uint32_t enable = 1;
    };
    static const std::vector<Feature> object_features = {
        {"gr_pg", 0x80, 0x39, 10, 5, 'I'},   {"ms", 0x84, 0x3A, 7, 16, 'I'},
        {"gr_rg", 0xD4, 0x7E, 12, 1, 'B'},   {"difr", 0xE8, 0x8E, 11, 18, 'I'},
        {"nvdec", 0x11C, 0xB4, 10, 2, 'H'},  {"nvenc", 0x120, 0xB5, 10, 2, 'H'},
        {"ofa", 0x124, 0xB6, 10, 2, 'H'},    {"nvjpg", 0x128, 0xB7, 10, 2, 'H', 2},
    };
    static const std::vector<Feature> legacy_features = {
        {"gr_pg", 0x80, 0, 10, 5, 'I'},
        {"ms", 0x84, 0, 7, 15, 'I'},
        {"gr_rg", 0xD4, 0, 9, 1, 'B'},
        {"difr", 0xE8, 0, 11, 17, 'I'},
    };
    const bool modern = image_.has_objects();
    for (const Feature& feature : modern ? object_features : legacy_features) {
        const std::string name = feature.name, table_name = "lpwr_" + name;
        group(table_name, [&] {
            const BiosTable entries =
                table(table_name, feature.pointer, {{0x10, feature.header_size, feature.stride}},
                      modern ? std::optional(feature.owner) : std::nullopt);
            std::string title = name;
            for (char& c : title) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            for (std::size_t i = 0; i < entries.count; ++i) {
                const std::size_t at = entries.row(i);
                const auto word = static_cast<std::uint32_t>(read(feature.encoding, at));
                const std::string id = std::to_string(i);
                const auto flag = [&](const std::string& key, const std::string& label, std::uint32_t mask, bool active,
                                      const char* when, const char* why_not) {
                    add(Field("lpwr." + name + "." + id + "." + key + "enabled",
                              title + " entry " + id + " " + label + "enabled", "Idle power management", at,
                              feature.encoding, "bool")
                            .flag(mask)
                            .allow(active, when, why_not)
                            .with({{"disable_only", true}}));
                };
                const bool enabled = (word & feature.enable) != 0;
                flag("", "", feature.enable, enabled,
                     "may disable this captured enabled entry; restore it from the transaction journal",
                     "disabled entry: captured bytes cannot prove it is supported when enabled");
                if (!modern || name != "difr") continue;
                struct Subfeature {
                    const char *key, *label;
                    std::uint32_t bit;
                };
                static constexpr Subfeature subfeatures[] = {
                    {"dfpr_", "DFPR ", 2}, {"sw_asr_", "SW_ASR ", 4}, {"cg_", "CG ", 8}};
                for (const auto& [key, label, bit] : subfeatures)
                    flag(key, label, bit, enabled && (word & bit), "",
                         "only enabled captured DIFR subfeatures may be disabled");
            }
        });
    }
}

}  // namespace druta::ui::overrides
