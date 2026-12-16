// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace druta::ui {
struct ExpertProfile {
    std::string author, about, description, written_for, vram, cooling, title;
    std::uint16_t device_id = 0;
    // Absolute targets. An omitted NVVDD limit is left untouched.
    int power_w = 0, core_mhz = 0, memory_mhz = 0, deflatten_uv = 0;
    int vrel_uv = 0, alt_rel_uv = 0;
    bool rail_only = false;
    bool changes_rails() const { return vrel_uv || alt_rel_uv; }
    bool xoc = false;
    enum class Fan { maximum, automatic, manual, unchanged } fan = Fan::maximum;
    int fan_percent = 0;

    std::string name() const;
    std::string fan_text() const;
    bool daily() const { return cooling == "DAILY"; }
};

// The online and bundled catalogs share a strict parser. A malformed entry
// rejects the entire update, so callers can keep the previous catalog.
std::vector<ExpertProfile> parse_expert_catalog(const std::string& json);
const std::vector<ExpertProfile>& expert_profiles();
}
