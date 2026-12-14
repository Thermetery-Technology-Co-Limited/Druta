// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "custom_skin.h"
#include <imgui.h>
#include <windows.h>
#include <algorithm>
#include <charconv>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <set>
#include <string_view>

namespace druta::ui {
namespace {
// These are disjoint groups. A skin cannot replace warning colors or affect
// widget sizes, layout, device settings or the behavior of a control.
struct ColorGroup {
    std::string_view key;
    std::initializer_list<ImGuiCol> ids;
};
const ColorGroup groups[]{
    {"background", {ImGuiCol_WindowBg}},
    {"panel", {ImGuiCol_ChildBg, ImGuiCol_PopupBg}},
    {"text", {ImGuiCol_Text}},
    {"muted", {ImGuiCol_TextDisabled}},
    {"border", {ImGuiCol_Border, ImGuiCol_Separator, ImGuiCol_TableBorderLight, ImGuiCol_TableBorderStrong}},
    {"title", {ImGuiCol_TitleBg, ImGuiCol_TitleBgCollapsed}},
    {"title_active", {ImGuiCol_TitleBgActive}},
    {"menu", {ImGuiCol_MenuBarBg}},
    {"field", {ImGuiCol_FrameBg, ImGuiCol_ScrollbarBg}},
    {"button", {ImGuiCol_Button, ImGuiCol_ScrollbarGrab}},
    {"header", {ImGuiCol_Header, ImGuiCol_TableHeaderBg}},
    {"tab", {ImGuiCol_Tab, ImGuiCol_TabDimmed}},
    {"tab_selected", {ImGuiCol_TabSelected, ImGuiCol_TabDimmedSelected}},
    {"hover", {ImGuiCol_ButtonHovered, ImGuiCol_FrameBgHovered, ImGuiCol_HeaderHovered,
               ImGuiCol_TabHovered, ImGuiCol_ScrollbarGrabHovered}},
    {"pressed", {ImGuiCol_ButtonActive, ImGuiCol_FrameBgActive, ImGuiCol_HeaderActive, ImGuiCol_ScrollbarGrabActive}},
    {"accent", {ImGuiCol_CheckMark, ImGuiCol_SliderGrab, ImGuiCol_SliderGrabActive, ImGuiCol_TextLink,
                ImGuiCol_NavCursor, ImGuiCol_TabSelectedOverline, ImGuiCol_TabDimmedSelectedOverline}},
};

std::string_view trim(std::string_view s) {
    const auto start = s.find_first_not_of(" \t");
    if (start == s.npos) return {};
    return s.substr(start, s.find_last_not_of(" \t") - start + 1);
}
}

bool load_custom_skin(const std::filesystem::path& path, CustomSkin& out, std::string& error) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = "Cannot open the skin file.";
        return false;
    }
    constexpr std::size_t limit = 16 * 1024;
    std::string source(limit + 1, '\0');
    file.read(source.data(), static_cast<std::streamsize>(source.size()));
    if (file.bad() || !file.eof()) {
        error = "Cannot read the skin file. Check that it is 16 KB or smaller.";
        return false;
    }
    source.resize(static_cast<std::size_t>(file.gcount()));
    if (!source.empty() && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, source.data(),
                                               static_cast<int>(source.size()), nullptr, 0)) {
        error = "Save the skin file as UTF-8.";
        return false;
    }
    std::string_view remaining(source);
    if (remaining.substr(0, 3) == "\xEF\xBB\xBF") remaining.remove_prefix(3);
    CustomSkin candidate;
    std::set<std::string_view> seen;
    for (unsigned number = 1; !remaining.empty(); ++number) {
        const auto newline = remaining.find('\n');
        auto line = remaining.substr(0, newline);
        remaining.remove_prefix(line.size() + (newline != remaining.npos ? 1 : 0));
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const auto invalid = [&](const char* message) {
            error = "Skin line " + std::to_string(number) + ": " + message;
            return false;
        };
        line = trim(line);
        if (std::any_of(line.begin(), line.end(), [](unsigned char c) { return (c < 32 && c != '\t') || c == 127; }))
            return invalid("Unexpected control character.");
        if (line.empty() || line.substr(0, 2) == "//") continue;
        const auto equals = line.find('=');
        if (equals == line.npos) return invalid("Expected a key and an equals sign.");
        const auto key = trim(line.substr(0, equals));
        const auto value = trim(line.substr(equals + 1));
        if (!seen.insert(key).second) return invalid("This key appears twice.");
        if (key == "name") {
            if (value.empty() || value.size() > 64 || value.find("##") != value.npos || value.find('\t') != value.npos)
                return invalid("Use a name of 1 to 64 bytes without tabs or ##.");
            candidate.name = value;
            continue;
        }
        const auto group = std::find_if(std::begin(groups), std::end(groups),
                                        [key](const ColorGroup& g) { return g.key == key; });
        if (group == std::end(groups)) return invalid("Unknown color key. See THEMES.md.");
        unsigned rgb = 0;
        if (value.size() != 7 || value.front() != '#' ||
            std::from_chars(value.data() + 1, value.data() + 7, rgb, 16).ptr != value.data() + 7)
            return invalid("Use a color like #77E3C1.");
        const auto color = IM_COL32(rgb >> 16, (rgb >> 8) & 255, rgb & 255, 255);
        for (const auto id : group->ids) candidate.colors.emplace_back(id, color);
    }
    if (candidate.name.empty() || candidate.colors.empty()) {
        error = "Include a name and at least one color. See THEMES.md.";
        return false;
    }
    out = std::move(candidate);
    error.clear();
    return true;
}

unsigned push_custom_skin(const CustomSkin& skin) {
    for (const auto& entry : skin.colors) ImGui::PushStyleColor(entry.first, entry.second);
    return static_cast<unsigned>(skin.colors.size());
}
}
