// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "translations.h"
#include <algorithm>
#include <iterator>
#include <map>
#include <string>

namespace druta::ui {
namespace {
thread_local Language current = Language::english;
struct Entry {
    std::string_view key;
    const char* values[3];
};
constexpr Entry catalog[] = {
#include "translations.inc"
};

const char* lookup(std::string_view key) {
    const auto row = std::lower_bound(std::begin(catalog), std::end(catalog), key,
        [](const Entry& item, std::string_view text) { return item.key < text; });
    if (row == std::end(catalog) || row->key != key) return nullptr;
    return row->values[static_cast<unsigned>(current) - 1];
}
}
Language language_from_code(std::string_view code) {
    for (auto option : languages) if (code == option.code) return option.id;
    return Language::english;
}
void set_ui_language(Language language) { current = language; }
Language ui_language() { return current; }

const char* tr(const char* english) {
    if (!english || current == Language::english) return english;
    const char* value = lookup(english);
    return value ? value : english;
}

const char* tr_label(const char* english) {
    if (!english || current == Language::english) return english;
    const std::string_view label(english);
    const auto hidden = label.find("##");
    if (hidden == 0) return english;
    const auto value = lookup(label.substr(0, hidden));
    if (!value) return english;
    // Only called for static UI labels. Keep returned pointers valid for
    // popup titles, nested widgets and multiple uses in a single expression.
    static thread_local std::map<std::string, std::string, std::less<>> labels[3];
    auto& cache = labels[static_cast<unsigned>(current) - 1];
    if (const auto found = cache.find(label); found != cache.end()) return found->second.c_str();
    const auto id = label.find("###");
    std::string result(value);
    if (id == std::string_view::npos) result.append("###").append(label);
    else result.append(label.substr(id));
    return cache.emplace(english, std::move(result)).first->second.c_str();
}
}
