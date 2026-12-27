// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "appearance.h"
#include "ui_view.h"
#include "file_update_lock.h"
#include "profile_io.h"
#include "imgui.h"
#include <algorithm>

namespace druta::ui {
namespace {
std::map<std::string, std::string> choices(const Appearance& prefs) {
    std::map<std::string, std::string> values{{"language", languages[static_cast<unsigned>(prefs.language)].code},
                                              {"theme", prefs.skin_path.u8string()}};
    if (prefs.focused) values["layout"] = *prefs.focused ? "focused" : "classic";
    return values;
}
}
bool Appearance::load(const std::filesystem::path& path) {
    if (!load_custom_skin(path, skin, error)) return false;
    skin_path = path;
    return true;
}

void Appearance::restore(const std::filesystem::path& preferences) {
    stored = choices(*this);
    if (!std::filesystem::exists(preferences)) return;
    const auto document = read_profile(preferences.wstring());
    language = language_from_code(document.value("language", ""));
    if (const auto layout = document.value("layout", ""); !layout.empty()) focused = layout == "focused";
    const auto path = document.value("theme", "");
    if (!path.empty()) {
        skin_path = std::filesystem::u8path(path);
        load_custom_skin(skin_path, skin, error);
    }
    if (!chinese_font && (language == Language::simplified || language == Language::traditional)) {
        language = Language::english;
        error = "Install a Chinese font in Windows to display Chinese.";
    }
    stored = choices(*this);
}
void Appearance::save(const std::filesystem::path& preferences) {
    const FileUpdateLock lock(preferences.wstring());
    ProfileJson document = std::filesystem::exists(preferences)
        ? read_profile(preferences.wstring()) : ProfileJson::object();
    auto values = choices(*this);
    for (const auto& [key, value] : values) {
        const auto before = stored.find(key);
        if (before == stored.end() || before->second != value) document[key] = value;
    }
    write_profile(preferences.wstring(), document);
    stored = std::move(values);
}

namespace {
void skin_picker(ViewState& state, float width) {
    auto& prefs = state.appearance;
    const bool classic = state.presentation == Presentation::classic;
    ImGui::SetNextItemWidth(width);
    if (!ImGui::BeginCombo("##presentation", classic ? tr("Verbose (Classic)") : tr("Focused"))) return;
    const auto choose = [&](Presentation layout) {
        state.presentation = layout;
        prefs.focused = layout == Presentation::focused;
        prefs.changed = true;
    };
    if (ImGui::Selectable(tr("Verbose (Classic)"), classic)) choose(Presentation::classic);
    if (ImGui::Selectable(tr("Focused"), !classic)) choose(Presentation::focused);
    ImGui::Separator();
    if (!prefs.skin.name.empty()) ImGui::TextDisabled("%s", prefs.skin.name.c_str());
    if (ImGui::Selectable(tr("Default colors"), prefs.skin_path.empty())) {
        prefs.skin = {};
        prefs.skin_path.clear();
        prefs.error.clear();
        prefs.changed = true;
    }
    if (ImGui::Selectable(tr("Load custom skin..."))) prefs.choose_skin = true;
    if (ImGui::Selectable(tr("Skin guide"))) prefs.guide = Appearance::Guide::themes;
    ImGui::EndCombo();
}

void language_picker(Appearance& prefs, float width) {
    ImGui::SetNextItemWidth(width);
    if (!ImGui::BeginCombo("##language", languages[static_cast<unsigned>(prefs.language)].name)) return;
    for (auto option : languages) {
        const bool chinese = option.id == Language::simplified || option.id == Language::traditional;
        const bool missing = chinese && !prefs.chinese_font;
        ImGui::BeginDisabled(missing);
        if (ImGui::Selectable(missing ? option.code : option.name, option.id == prefs.language)) {
            prefs.language = option.id;
            prefs.changed = true;
        }
        ImGui::EndDisabled();
        if (missing && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("%s", tr("Install a Chinese font in Windows to display Chinese."));
    }
    ImGui::Separator();
    if (ImGui::Selectable(tr("Translation guide"))) prefs.guide = Appearance::Guide::translations;
    ImGui::EndCombo();
}
}

void draw_appearance(ViewState& state) {
    // One location in both menu bars. Keep the menus usable in narrow windows.
    const float em = ImGui::GetFontSize();
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const float skin_width = std::max(10.0f * em, ImGui::CalcTextSize(tr("Verbose (Classic)")).x
        + ImGui::GetFrameHeight() + ImGui::GetStyle().FramePadding.x * 2);
    const float language_width = 7.4f * em;
    const float total = skin_width + language_width + ImGui::CalcTextSize(tr("Layout")).x + gap * 3;
    const float right = ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x;
    if (right - ImGui::GetCursorPosX() < total) {
        if (ImGui::BeginMenu(tr("View"))) {
            ImGui::TextUnformatted(tr("Layout"));
            skin_picker(state, skin_width);
            language_picker(state.appearance, skin_width);
            ImGui::EndMenu();
        }
        return;
    }
    ImGui::SetCursorPosX(right - total + gap);
    ImGui::TextUnformatted(tr("Layout"));
    skin_picker(state, skin_width);
    language_picker(state.appearance, language_width);
}
}
