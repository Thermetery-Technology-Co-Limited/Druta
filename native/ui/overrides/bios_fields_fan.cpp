// Copyright (C) 2026 Thermetery Technology Co Limited
// Table layouts adapted from the NVIDIA VBIOS Vix Editor, Copyright (C) 2026 panchovix.
// SPDX-License-Identifier: GPL-3.0-or-later
#include "bios_fields_internal.h"

#include <algorithm>

namespace druta::ui::overrides {

// Five tables describe a fan channel together. Nothing is offered for editing
// unless they agree about every active channel.
void BiosDecoder::fans() {
    const bool modern = image_.has_objects();
    const auto fan_table = [&](const char* name, std::size_t offset, std::uint32_t owner, TableShape shape, int count) {
        const BiosTable found = table(name, offset, {shape}, owner);
        if (found.count != count) bad_layout("fan table channel counts disagree");
        return found;
    };
    const std::uint8_t channels = modern ? 4 : 2;
    const BiosTable cooler =
        fan_table("fan_cooler", 0x58, 0x1D, {0x10, static_cast<std::uint8_t>(modern ? 9 : 6), 26}, channels);
    const BiosTable policy = fan_table("fan_policy", 0x5C, 0x1E, {0x20, 4, 51}, modern ? 11 : 8);
    const BiosTable mapping = fan_table("fan_mapping", 0x64, 0x20, {0x10, 4, 5}, channels);
    const BiosTable control = fan_table("fan_control", 0xDC, 0x80, {0x10, 4, 13}, channels);
    const BiosTable speed = fan_table("fan_speed", 0xE0, 0x83, {0x10, 4, 6}, channels);
    const auto byte = [&](std::size_t at) { return image_.byte(at); };
    const auto word = [&](std::size_t at) { return image_.word(at); };

    // The channel each public fan ID stands for; 0xFF means none.
    Json client_ids = Json::object();
    for (std::size_t role = 0; role < 4; ++role) {
        Json& index = client_ids[std::to_string(role + 1)];
        const std::size_t at = cooler.offset + 4 + role;
        if (role < (modern ? 4u : 2u) && byte(at) != 0xFF) index = byte(at);
    }

    std::vector<std::uint32_t> active;
    for (std::uint32_t i = 0; i < channels; ++i) {
        const std::size_t c = cooler.row(i), p = policy.row(i), m = mapping.row(i), l = control.row(i),
                          s = speed.row(i);
        const bool enabled = byte(c) != 0;
        for (const std::size_t at : {p, m, l, s})
            if ((byte(at) != 0) != enabled) bad_layout("fan enable state disagrees across related tables");
        if (!enabled) continue;
        active.push_back(i);
        if (byte(p + 1) != 1 || byte(m + 1) != i || byte(l + 2) != i || byte(l + 5) != (0x30u | 1u << i) ||
            byte(s + 1) != i)
            bad_layout("fan identity differs across related tables");
        const std::string id = std::to_string(i);
        const auto limit = [&](const char* kind, const char* bound, std::size_t delta, char encoding, const char* unit,
                               int maximum) {
            add(Field("fan." + id + "." + kind + "_" + bound, "Fan " + id + " " + kind + " " + bound, "Fans", c + delta,
                      encoding, unit)
                    .range(0, maximum)
                    .with({{"range_group", "fan." + id + "." + kind}, {"client_id_to_index", client_ids}}));
        };
        limit("level", "minimum", 2, 'B', "%", 100);
        limit("level", "maximum", 3, 'B', "%", 100);
        limit("rpm", "minimum", 14, 'H', "RPM", 32767);
        limit("rpm", "maximum", 16, 'H', "RPM", 32767);
        // Stored in 24 bits; only values whose high byte is clear are understood.
        add(Field("fan." + id + ".pwm_hz", "Fan " + id + " PWM frequency", "Fans", c + 11, 'H', "Hz")
                .range(21000, 28000)
                .allow(byte(c + 13) == 0, "PWM frequency exceeds known encoding")
                .with({{"client_id_to_index", client_ids}}));
        constraints_.push_back({{"kind", "fan_speed"}, {"channel", i}, {"speed", word(s + 2)}});
    }
    if (active.empty()) bad_layout("no active GPU-driven fan channel was identified");

    struct Policy {
        std::uint32_t index;
        std::size_t at;
    };
    std::vector<Policy> policies;
    const auto stop_pair = [&](std::size_t p) {
        const std::uint32_t low = word(p + 30), high = word(p + 32);
        return 0 < low && low < high && high <= 110 * 32 && byte(p + 46) != 0xFF;
    };
    for (std::uint32_t i = 0; i < policy.count; ++i) {
        const std::size_t p = policy.row(i);
        if (!byte(p) || (i < channels && std::find(active.begin(), active.end(), i) == active.end())) continue;
        policies.push_back({i, p});
        const std::string id = std::to_string(i);
        // The first policies belong to one channel each, the rest to all of them.
        constraints_.push_back({{"kind", "fan_curve"},
                                {"policy", i},
                                {"channels", i < channels ? std::vector<std::uint32_t>{i} : active}});
        for (std::size_t j = 0; j < 3; ++j) {
            const auto point = [&](const char* key, const char* name, std::size_t delta, char encoding,
                                   const char* unit, int scale, int maximum) {
                const std::string ordinal = std::to_string(j);
                add(Field("fan_curve." + id + "." + ordinal + "." + key,
                          "Fan curve " + id + " point " + ordinal + " " + name, "Fan curves", p + delta, encoding, unit)
                        .scaled(scale)
                        .range(0, maximum));
            };
            point("level", "level", 14 + j, 'B', "%", 1, 100);
            point("temperature", "temperature", 18 + 4 * j, 'H', "C", 32, 110);
            point("rpm", "speed", 20 + 4 * j, 'H', "RPM", 1, 32767);
        }
        const bool stop = stop_pair(p);
        for (const auto& [name, delta] : {std::pair{"low", 30}, std::pair{"high", 32}}) {
            Field field("fan_stop." + id + "." + name, "Fan policy " + id + " zero RPM " + name + " temperature",
                        "Fan curves", p + delta, 'H', "C");
            field.scaled(32).range(1.0 / 32, 110).allow(stop, "no recognized fan-stop parameter pair");
            field.editable = stop && (modern || (byte(p + 50) & 6) == 6);
            add(field);
        }
        constraints_.push_back({{"kind", "fan_stop"}, {"policy", i}});
    }
    if (modern && !policies.empty()) {
        const int flags = byte(policies.front().at + 50) & 6;
        const bool known = (flags == 0 || flags == 6) &&
                           std::all_of(policies.begin(), policies.end(), [&](const Policy& each) {
                               return (byte(each.at + 50) & 6) == flags && stop_pair(each.at);
                           });
        std::vector<std::size_t> offsets;
        std::vector<std::uint32_t> indices;
        for (const Policy& each : policies) {
            offsets.push_back(each.at + 50);
            indices.push_back(each.index);
        }
        add(Field("fan.zero_rpm", "Fan zero RPM", "Fans", offsets.front(), 'B', "bool")
                .flag(6)
                .stored_at(offsets)
                .allow(known, "fan policies disagree or lack recognized stop parameters")
                .with({{"policy_indices", indices}}));
    }

    // Tables that already contradict each other must not become writable.
    const FieldIndex index = index_fields(fields_);
    Values values;
    for (const auto& [key, field] : index)
        if (const Json& current = field->at("current"); current.is_number()) values[key] = current.get<double>();
    check_constraints(constraints_, values, index, Json::object(), true);

    // What a restarted driver must report for the policies and their controllers.
    Json bound = Json::array(), routes = Json::array();
    for (const auto& [i, p] : policies)
        if (byte(p) == 1)
            bound.push_back({{"index", i},
                             {"selector_raw", byte(p + 1)},
                             {"flags", byte(p + 50)},
                             {"thermal_offset_q8", image_.signed_word(p + 47) * 8},
                             {"stop_word_44", word(p + 44)},
                             {"stop_selector_46", byte(p + 46)}});
    for (std::uint32_t i = 0; i < control.count; ++i)
        if (const std::size_t at = control.row(i); byte(at) == 1)
            routes.push_back({{"index", i},
                              {"kind", byte(at + 1) == 0 ? 1 : 0},
                              {"cooler_index", byte(at + 2)},
                              {"word", word(at + 3)},
                              {"policy_mask_a", image_.dword(at + 5)},
                              {"policy_mask_b", image_.dword(at + 9)}});
    fan_binding_ = {{"version", policy.shape.version},
                    {"policies", std::move(bound)},
                    {"routes", std::move(routes)},
                    {"client_id_to_index", client_ids}};
}

}  // namespace druta::ui::overrides
