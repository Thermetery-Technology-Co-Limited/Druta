// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace druta::ui {
struct CustomSkin {
    std::string name;
    std::vector<std::pair<int, unsigned>> colors; // ImGuiCol and packed ImU32
};

// A failed load leaves the current skin intact. An empty skin uses layout defaults.
bool load_custom_skin(const std::filesystem::path& path, CustomSkin& out, std::string& error);
// Push after the layout palette and before risk tints. Pop the returned count.
unsigned push_custom_skin(const CustomSkin& skin);
}
