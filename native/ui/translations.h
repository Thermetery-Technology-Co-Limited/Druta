// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <string_view>

namespace druta::ui {
enum class Language { english, portuguese, simplified, traditional };
struct LanguageOption {
    Language id;
    const char* code;
    const char* name;
};
inline constexpr LanguageOption languages[] = {
    {Language::english, "en", "English"},
    {Language::portuguese, "pt-BR", "Português"},
    {Language::simplified, "zh-CN", "简体中文"},
    {Language::traditional, "zh-TW", "繁體中文"}
};
Language language_from_code(std::string_view code);
// Only the rendering thread changes UI language. Backend messages, profile
// data and controller identities keep their original representation.
void set_ui_language(Language language);
Language ui_language();
const char* tr(const char* english);
// Translate just the caption. Keep an explicit ### ID or disambiguate
// identical translations using the original widget label.
const char* tr_label(const char* english);
}
