// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "custom_skin.h"
#include "translations.h"

namespace druta::ui {
struct ViewState;
struct Appearance {
    Language language = Language::english;
    bool chinese_font = true;
    CustomSkin skin;
    std::filesystem::path skin_path;
    bool choose_skin = false;
    enum class Guide { none, themes, translations } guide = Guide::none;
    bool changed = false;
    std::string error;
    bool load(const std::filesystem::path& path);
    void restore(const std::filesystem::path& preferences);
    void save(const std::filesystem::path& preferences) const;
};
void draw_appearance(ViewState& state);
}
