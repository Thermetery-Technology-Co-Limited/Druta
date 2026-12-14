// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../custom_skin.h"
#include <imgui.h>
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <fstream>

using namespace druta::ui;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "Line %d: %s\n", __LINE__, #x); std::abort(); } } while (false)

int wmain(int argc, wchar_t** argv) {
    CHECK(argc == 2);
    ImGui::CreateContext();
    CustomSkin skin;
    std::string error;
    CHECK(push_custom_skin(skin) == 0);
    CHECK(load_custom_skin(argv[1], skin, error) && error.empty() && skin.name == "Forest");
    const auto original = ImGui::GetStyle();
    const auto count = push_custom_skin(skin);
    const auto color = [](ImGuiCol id) { return ImGui::ColorConvertFloat4ToU32(ImGui::GetStyle().Colors[id]); };
    CHECK(color(ImGuiCol_Button) == IM_COL32(0x28, 0x50, 0x46, 255));
    CHECK(color(ImGuiCol_CheckMark) == IM_COL32(0x77, 0xe3, 0xc1, 255));
    CHECK(color(ImGuiCol_TabSelectedOverline) == color(ImGuiCol_CheckMark));
    CHECK(color(ImGuiCol_TabSelected) != color(ImGuiCol_Tab));
    CHECK(color(ImGuiCol_ButtonHovered) != color(ImGuiCol_Button));
    // A session warning tint pushed after a skin must take precedence.
    const auto warning = IM_COL32(180, 40, 10, 255);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, warning);
    CHECK(color(ImGuiCol_WindowBg) == warning);
    ImGui::PopStyleColor();
    CHECK(color(ImGuiCol_WindowBg) == IM_COL32(0x0e, 0x19, 0x19, 255));
    ImGui::PopStyleColor(static_cast<int>(count));
    for (int i = 0; i < ImGuiCol_COUNT; ++i)
        CHECK(color(i) == ImGui::ColorConvertFloat4ToU32(original.Colors[i]));

    const auto path = std::filesystem::temp_directory_path() /
        (L"Druta-森林-" + std::to_wstring(GetCurrentProcessId()) + L".druta-theme");
    const auto load = [&](const std::string& text) {
        std::ofstream file(path, std::ios::binary);
        file << text;
        file.close();
        CHECK(file.good());
        return load_custom_skin(path, skin, error);
    };
    CHECK(load("\xEF\xBB\xBF// Test\r\n\tname = Floresta 森林 \r\n\r\n  button = #00cAbF"));
    CHECK(skin.name == "Floresta 森林");
    // Loading a partial skin must inherit the active layout, not the last skin.
    const auto layout = IM_COL32(14, 22, 31, 255);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, layout);
    const auto partial = push_custom_skin(skin);
    CHECK(color(ImGuiCol_WindowBg) == layout && color(ImGuiCol_Button) == IM_COL32(0, 202, 191, 255));
    ImGui::PopStyleColor(static_cast<int>(partial) + 1);
    const auto previous = skin;
    const auto reject = [&](const std::string& text) {
        CHECK(!load(text) && !error.empty());
        CHECK(skin.name == previous.name && skin.colors == previous.colors);
    };
    const std::string valid = "name=Ocean\nbutton=#24466D\n";
    reject(valid + "accent=#0000GG");
    CHECK(error.find("3") != std::string::npos);
    reject(valid + "button=#000000");
    reject(valid + "name=Ocean");
    reject(valid + "accent=112233");
    reject(valid + "accent=#00000000");
    reject(valid + "accent=#fff");
    reject(valid + "accent");
    reject(valid + "power_limit=200");
    reject(valid + '\0');
    reject("name=Bad\xff\naccent=#000000");
    reject("name=Text##id\nbutton=#000000");
    reject("name=" + std::string(65, 'a') + "\nbutton=#000000");
    reject("name=Ocean");
    reject("button=#000000");
    reject("");
    std::string boundary = valid + "//";
    boundary.resize(16 * 1024, 'x');
    reject(boundary + "!");
    CHECK(load(boundary) && error.empty());
    CHECK(std::filesystem::remove(path));
    CHECK(!load_custom_skin(path, skin, error) && !error.empty() && skin.name == "Ocean");
    ImGui::DestroyContext();
    return 0;
}
