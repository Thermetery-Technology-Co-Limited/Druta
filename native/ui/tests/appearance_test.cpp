// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../appearance.h"
#include "../profile_io.h"
#include <windows.h>
#include <cstdio>
#include <string>

using namespace druta::ui;
namespace fs = std::filesystem;

int wmain(int argc, wchar_t** argv) {
    int failures = 0;
    const auto expect = [&](bool ok, const char* what) {
        if (!ok) { ++failures; std::fprintf(stderr, "FAIL: %s\n", what); }
    };
    if (argc != 2) return 1;
    const auto base = fs::temp_directory_path() / (L"Druta-prefs-" + std::to_wstring(GetCurrentProcessId()));
    if (!fs::create_directory(base)) return 1;
    const auto file = base / L"appearance.json";
    const auto theme = base / L"绿色 森林.druta-theme";
    fs::copy_file(argv[1], theme);
    Appearance prefs;
    prefs.restore(file);
    expect(prefs.language == Language::english && prefs.skin.name.empty(), "defaults without a settings file");
    expect(prefs.load(theme), "load a skin with a Unicode path");
    expect(!prefs.load(base / L"missing") && prefs.skin_path == theme && prefs.skin.name == "Forest",
        "failed replacement keeps the active path and palette");
    write_profile(file.wstring(), {{"other", 23}});
    for (auto option : languages) {
        prefs.language = option.id;
        prefs.save(file);
        Appearance loaded;
        loaded.restore(file);
        expect(loaded.skin.name == "Forest" && loaded.skin_path == theme && loaded.language == option.id,
               "appearance round trip");
        expect(read_profile(file.wstring()).at("other") == 23, "unrelated preferences survive a save");
        set_ui_language(loaded.language);
        expect(std::string(tr("XBAR")) == "XBAR" && std::string(tr("SYS")) == "SYS", "domain names unchanged");
        expect(std::string(tr("An unmapped message")) == "An unmapped message", "unknown text falls back");
        expect(std::string(tr_label("Monitor###page")) == std::string(tr("Monitor")) + "###page",
               "explicit window identity survives translation");
        expect(std::string(tr_label("Apply##a")) != tr_label("Apply##b"), "different apply actions remain distinct");
    }
    expect(!prefs.focused && !read_profile(file.wstring()).contains("layout"), "the layout stays the default until one is chosen");
    for (const bool focused : {true, false}) {
        prefs.focused = focused;
        prefs.save(file);
        Appearance loaded;
        loaded.restore(file);
        expect(loaded.focused == focused, "layout round trip");
    }
    {
        Appearance first, second;
        first.restore(file); second.restore(file);
        first.language = Language::simplified; first.save(file);
        second.focused = true; second.save(file);
        Appearance next;
        next.restore(file);
        expect(next.language == Language::simplified && next.focused == true, "each window writes only what was changed in it");
        next.language = Language::traditional; next.save(file);
    }
    Appearance no_font;
    no_font.chinese_font = false;
    no_font.restore(file);
    expect(no_font.language == Language::english && !no_font.error.empty(), "missing Chinese font remains readable");
    fs::remove(theme);
    Appearance missing;
    missing.restore(file);
    expect(missing.skin.name.empty() && !missing.error.empty() && missing.language == Language::traditional,
           "missing skin falls back independently of language");
    write_profile(file.wstring(), {{"language", "unsupported"}});
    Appearance unknown;
    unknown.restore(file);
    expect(unknown.language == Language::english, "unsupported language falls back to English");
    fs::remove(file);
    fs::remove(base);
    return failures ? 1 : 0;
}
