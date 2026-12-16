// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "expert_profile.h"
#include "profile_io.h"
#include <algorithm>
#include <charconv>
#include <set>
#include <stdexcept>
#include <string_view>

namespace druta::ui {
namespace {
[[noreturn]] void invalid(const std::string& problem) {
    throw std::runtime_error("Expert profiles: " + problem);
}

std::string text(const ProfileJson& entry, const char* field, std::size_t limit, bool optional = false) {
    if (optional && !entry.contains(field)) return {};
    const auto& value = entry.at(field).get_ref<const std::string&>();
    if (value.empty() || value.size() > limit || value.front() == ' ' || value.back() == ' ' ||
        value.find("##") != std::string::npos ||
        std::any_of(value.begin(), value.end(), [](unsigned char c) { return c < 32 || c == 127; }))
        invalid(std::string("invalid text for ") + field);
    return value;
}

// Bound exact unit conversions here. The selected adapter supplies the actual
// limits and clock steps during preflight.
int positive(const ProfileJson& entry, const char* field, int maximum) {
    const auto& value = entry.at(field);
    if (!value.is_number_unsigned() || value.get<std::uint64_t>() == 0 ||
        value.get<std::uint64_t>() > static_cast<std::uint64_t>(maximum))
        invalid(std::string("invalid positive integer for ") + field);
    return value.get<int>();
}

ExpertProfile parse_entry(const ProfileJson& entry) {
    if (entry.at("format") != "druta-expert-v1") invalid("unsupported format");

    ExpertProfile profile;
    profile.author = text(entry, "author", 96);
    profile.written_for = text(entry, "written_for", 128);
    profile.title = text(entry, "title", 128);
    profile.about = text(entry, "about", 1024, true);
    profile.description = text(entry, "description", 2048, true);
    profile.vram = text(entry, "vram", 128, true);
    profile.cooling = text(entry, "cooling", 8);
    static const std::set<std::string_view> cooling{"DAILY", "AIR", "WATER", "CHILLER", "DICE", "LN2"};
    if (!cooling.count(profile.cooling)) invalid("unknown cooling tag");

    const auto id = text(entry, "device_id", 4);
    const auto end = id.data() + id.size();
    const auto parsed = std::from_chars(id.data(), end, profile.device_id, 16);
    if (id.size() != 4 || parsed.ec != std::errc{} || parsed.ptr != end ||
        !profile.device_id || profile.device_id == 0xffff)
        invalid("expected a four-digit PCI Device ID");

    profile.xoc = entry.at("xoc").get<bool>();
    if (entry.contains("vrel_uv")) profile.vrel_uv = positive(entry, "vrel_uv", INT32_MAX);
    if (entry.contains("alt_rel_uv")) profile.alt_rel_uv = positive(entry, "alt_rel_uv", INT32_MAX);
    if (entry.at("rails") != (profile.changes_rails() ? "nvvdd" : "stock"))
        invalid("NVVDD limits require an explicit rail selection and at least one target");

    // Do not silently drop part of a clock tune. Accept either the full set
    // of tuning fields, or none for a limits-only profile.
    if (profile.changes_rails() && !entry.contains("power_w") && !entry.contains("core_mhz") &&
        !entry.contains("memory_mhz") && !entry.contains("deflatten_uv") && !entry.contains("fan")) {
        profile.rail_only = true;
        profile.fan = ExpertProfile::Fan::unchanged;
        return profile;
    }
    const auto& fan = entry.at("fan");
    if (fan == "auto") profile.fan = ExpertProfile::Fan::automatic;
    else if (fan == "unchanged") profile.fan = ExpertProfile::Fan::unchanged;
    else if (fan != "maximum") {
        profile.fan = ExpertProfile::Fan::manual;
        profile.fan_percent = positive(entry, "fan", 100);
    }
    profile.power_w = positive(entry, "power_w", INT32_MAX / 1000);
    profile.core_mhz = positive(entry, "core_mhz", INT32_MAX / 1000);
    profile.memory_mhz = positive(entry, "memory_mhz", INT32_MAX / 1000);
    profile.deflatten_uv = positive(entry, "deflatten_uv", INT32_MAX);
    return profile;
}
}

std::string ExpertProfile::name() const {
    return "[" + cooling + "] " + author + "'s " + written_for + " " + title;
}
std::string ExpertProfile::fan_text() const {
    switch (fan) {
        case Fan::maximum: return "Maximum fan";
        case Fan::automatic: return "Automatic fan";
        case Fan::manual: return "Fan " + std::to_string(fan_percent) + "%";
        default: return "Fan unchanged";
    }
}

std::vector<ExpertProfile> parse_expert_catalog(const std::string& json) {
    if (json.size() > profile_max_bytes || json.find('\0') != std::string::npos)
        invalid("oversized catalog or embedded NUL");

    // Bound work during parsing, before an unexpected nested value can enter
    // the JSON tree. Unknown fields must not silently change a tune's meaning.
    static const std::set<std::string_view> allowed{
        "format", "author", "about", "description", "written_for", "device_id", "vram", "cooling",
        "title", "power_w", "core_mhz", "memory_mhz", "deflatten_uv", "xoc", "fan", "rails",
        "vrel_uv", "alt_rel_uv"};
    std::set<std::string> keys;
    unsigned count = 0;
    using Event = ProfileJson::parse_event_t;
    const auto check = [&](int depth, Event event, ProfileJson& value) {
        if (event == Event::array_start && depth != 0) invalid("nested array");
        if (event == Event::object_start) {
            if (depth != 1 || ++count > 512) invalid("expected a list of up to 512 flat profiles");
            keys.clear();
        }
        if (event == Event::value && depth != 2) invalid("expected a profile object");
        if (event == Event::key) {
            const auto& key = value.get_ref<const std::string&>();
            if (!allowed.count(key) || !keys.insert(key).second) invalid("unexpected or duplicate field");
        }
        return true;
    };
    try {
        const auto entries = ProfileJson::parse(json, check);
        if (!entries.is_array() || entries.empty()) invalid("empty or missing catalog");
        std::vector<ExpertProfile> profiles;
        std::set<std::string> names;
        for (const auto& entry : entries) {
            profiles.push_back(parse_entry(entry));
            if (!names.insert(profiles.back().name()).second) invalid("duplicate profile name");
        }
        return profiles;
    } catch (const ProfileJson::exception&) {
        invalid("malformed JSON, missing field or wrong field type");
    }
}

const std::vector<ExpertProfile>& expert_profiles() {
    static constexpr unsigned char bundled[] = {
#include "expert_catalog.inc"
    };
    static const auto profiles = parse_expert_catalog(
        std::string(reinterpret_cast<const char*>(bundled), sizeof(bundled)));
    return profiles;
}
}
