// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "expert_profile.h"
#include "profile_catalog.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>

using namespace druta::ui;
namespace {
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::abort(); } } while (false)

void reject(const std::string& input) {
    try { (void)parse_expert_catalog(input); }
    catch (const std::exception&) { return; }
    CHECK(false);
}

void bundled_profile() {
    const auto& entries = expert_profiles();
    const auto found = std::find_if(entries.begin(), entries.end(), [](const auto& entry) {
        return entry.name() == "[AIR] Jiacheng's Titan Xp Thermetery internal binning";
    });
    CHECK(found != entries.end());
    CHECK(found->author == "Jiacheng" && found->written_for == "Titan Xp" && !found->daily());
    CHECK(found->device_id == 0x1b02 && found->vram == "GDDR5X D9VRN");
    CHECK(found->about.find("2025 OC World Cup") != std::string::npos);
    CHECK(found->description.find("Time Spy") != std::string::npos);
    CHECK(found->xoc && found->power_w == 1999 && found->deflatten_uv == 1093750);
    CHECK(found->core_mhz == 2075 && found->memory_mhz == 1600);
    CHECK(found->fan == ExpertProfile::Fan::maximum);
    CHECK(!found->changes_rails());
    const auto raised = std::find_if(entries.begin(), entries.end(), [](const auto& entry) {
        return entry.name() == "[AIR] Jiacheng's Titan Xp 2062 MHz at 1.100 V";
    });
    CHECK(raised != entries.end() && raised->changes_rails() && !raised->rail_only);
    CHECK(raised->vrel_uv == 1100000 && raised->alt_rel_uv == 1100000 && raised->deflatten_uv == 1100000);
    CHECK(raised->core_mhz == 2062 && raised->memory_mhz == 1600 && raised->power_w == 1999);
    CHECK(raised->device_id == 0x1b02 && raised->fan == ExpertProfile::Fan::maximum && raised->xoc);
}

void alternate_profiles() {
    const ProfileJson first = {
        {"format", "druta-expert-v1"}, {"author", "Test"}, {"written_for", "Example GPU"}, {"title", "Quiet"},
        {"device_id", "2a03"}, {"cooling", "DAILY"}, {"fan", "maximum"}, {"rails", "stock"},
        {"power_w", 225}, {"xoc", false}, {"core_mhz", 1800}, {"memory_mhz", 1000}, {"deflatten_uv", 1031250}
    };
    // A raw expert tune is never a personal profile eligible for normal startup or quick slots.
    CHECK(!inspect_profile(first).valid);
    auto catalog = ProfileJson::array();
    for (const auto* cooling : {"DAILY", "AIR", "WATER", "CHILLER", "DICE", "LN2"}) {
        catalog.push_back(first);
        catalog.back()["cooling"] = cooling;
    }
    const auto parsed = parse_expert_catalog(catalog.dump());
    CHECK(parsed.size() == 6 && parsed.front().daily() && !parsed.front().xoc);
    CHECK(parsed.front().device_id == 0x2a03 && parsed.front().name() == "[DAILY] Test's Example GPU Quiet");
    CHECK(parsed.front().about.empty() && parsed.front().description.empty() && parsed.front().vram.empty());
    for (std::size_t i = 1; i < parsed.size(); ++i) CHECK(!parsed[i].daily());
    catalog[0]["fan"] = "auto";
    catalog[1]["fan"] = 80;
    catalog[2]["fan"] = "unchanged";
    const auto fans = parse_expert_catalog(catalog.dump());
    CHECK(fans[0].fan == ExpertProfile::Fan::automatic);
    CHECK(fans[1].fan == ExpertProfile::Fan::manual && fans[1].fan_percent == 80);
    CHECK(fans[2].fan == ExpertProfile::Fan::unchanged);

    for (auto it = first.begin(); it != first.end(); ++it) {
        auto missing = first;
        missing.erase(it.key());
        reject(ProfileJson::array({missing}).dump());
    }
    const auto invalid = [&](const char* key, const ProfileJson& value) {
        auto changed = first;
        changed[key] = value;
        // Even one invalid entry must reject an otherwise valid update.
        reject(ProfileJson::array({catalog.back(), changed}).dump());
    };
    for (const auto* id : {"0000", "FFFF", "123", "+123", "123G", "0xFF", "12345"}) invalid("device_id", id);
    invalid("device_id", 4660);
    invalid("cooling", "daily");
    invalid("format", "druta-expert-v2");
    invalid("fan", "invalid");
    invalid("fan", 0);
    invalid("fan", 101);
    invalid("rails", "boost");
    invalid("rails", "nvvdd");
    invalid("vrel_uv", 1100000);
    invalid("alt_rel_uv", 1100000);
    invalid("written_for", " ");
    invalid("about", nullptr);
    invalid("description", std::string(2049, 'x'));
    invalid("author", "A##hidden");
    invalid("title", "split\nline");
    invalid("xoc", 1);
    invalid("power_w", 0);
    invalid("core_mhz", 1000.5);
    invalid("memory_mhz", -1);
    invalid("power_w", 2147484);
    invalid("deflatten_uv", UINT64_MAX);
    invalid("override", true);
    invalid("about", ProfileJson::object());
    invalid("vram", ProfileJson::array());

    auto rail = first;
    rail["rails"] = "nvvdd";
    rail["alt_rel_uv"] = 1100000;
    auto parse_one = [&]{ return parse_expert_catalog(ProfileJson::array({rail}).dump()).front(); };
    CHECK(!parse_one().rail_only && !parse_one().vrel_uv && parse_one().alt_rel_uv == 1100000);
    rail.erase("power_w");
    reject(ProfileJson::array({rail}).dump());
    for (const auto field : {"core_mhz", "memory_mhz", "deflatten_uv", "fan"}) rail.erase(field);
    CHECK(parse_one().rail_only && parse_one().fan == ExpertProfile::Fan::unchanged);
    for (const auto& value : ProfileJson::array({0, -1, 1.10, 2147483648ULL, "1100000"})) {
        rail["alt_rel_uv"] = value;
        reject(ProfileJson::array({rail}).dump());
    }

    const auto valid = ProfileJson::array({first}).dump();
    reject("[{\"power_w\":1," + valid.substr(2));
    reject(valid + std::string(1, '\0') + "garbage");
    reject(valid + std::string(profile_max_bytes, ' '));
    reject(first.dump());
    reject("[]");
    reject("[1]");
    reject(ProfileJson::array({first, first}).dump());
    auto many = ProfileJson::array();
    for (unsigned i = 0; i < 513; ++i) {
        many.push_back(first);
        many.back()["title"] = std::to_string(i);
    }
    reject(many.dump());
}
}

int main() {
    bundled_profile();
    alternate_profiles();
    std::puts("Expert profile catalog tests passed");
}
