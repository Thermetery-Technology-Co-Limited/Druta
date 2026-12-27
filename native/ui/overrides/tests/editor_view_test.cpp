// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The editor window in headless ImGui frames: what it shows, and that no
// button reaches the backend at the wrong moment.
#include "overrides/editor_view.h"

#include <algorithm>

#include <imgui.h>
#include <imgui_internal.h>

#include "classic_layout.h"
#include "test.h"

using namespace druta::ui;
using namespace druta::ui::overrides;

namespace {

constexpr const char *kRead = "Read current fields", *kPreview = "Preview changes", *kApply = "Apply and restart GPU",
                     *kRestore = "Restore previous registry settings", *kRestoreNow = "Restore and restart GPU",
                     *kApplyTitle = "Apply and restart the GPU?", *kRestoreTitle = "Restore and restart the GPU?";

Json policy(int index) {
    const std::string number = std::to_string(index);
    return {{"key", "power." + number + ".maximum"}, {"label", "Policy " + number + " maximum"},
            {"group", "Power / current"}, {"units", "mW"}, {"current", 450000}, {"raw", 450000}, {"minimum", 0},
            {"maximum", 4294967295u}, {"encoding", "I"}, {"scale", 1}, {"mask", nullptr}, {"capability", "editable"},
            {"reason", ""}};
}
// One read of a GPU with this many power policies.
EditorData read_result(int policies) {
    EditorData data;
    data.slot = "0000:01:00.0";
    data.fields_read = true;
    data.inspection = {{"sha256", "image"}, {"fields", Json::array()}, {"diagnostics", Json::array()}};
    Json& fields = data.inspection["fields"];
    for (int i = 0; i < policies; ++i) fields.push_back(policy(i));
    fields.push_back({{"key", "lpwr.difr.0.entry"}, {"label", "DIFR entry 0"}, {"group", "Idle power management"},
                      {"units", "bool"}, {"current", true}, {"mask", 1}, {"capability", "editable"}, {"reason", ""}});
    Json locked = policy(policies);
    locked["key"] = "voltage.0.MAX.maximum";
    locked["label"] = "NVVDD unclassified rail equation ceiling";
    locked["group"] = "Voltage";
    locked["capability"] = "read-only";
    locked["reason"] = "runtime role of rail selector 33 is unverified";
    fields.push_back(locked);
    return data;
}

class Window {
public:
    Window() : context_(ImGui::CreateContext()), language_(ui_language()), classic_(classic_fonts.classic) {
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DeltaTime = 1.0f / 60;
        io.DisplaySize = ImVec2(1280, 900);
        unsigned char* pixels;
        int width, height;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
        actions.refresh = [this] { calls.push_back("refresh"); };
        actions.prepare = [this](Json edit) { calls.push_back("prepare " + edit.dump()); };
        actions.apply = [this](Json receipt) { calls.push_back("apply " + receipt.at("id").get<std::string>()); };
        actions.restore = [this](Json receipt) { calls.push_back("restore " + receipt.at("id").get<std::string>()); };
        actions.administrator = actions.unlocked = true;
    }
    ~Window() {
        ImGui::DestroyContext(context_);
        set_ui_language(language_);
        classic_fonts.classic = classic_;
    }
    // One frame, with a button of the window or of one of its dialogs pressed.
    void frame(const char* press = nullptr, const char* dialog = nullptr) {
        ImGui::NewFrame();
        ImGui::SetNextWindowSize(ImVec2(1200, 850));
        ImGui::Begin("editor-test");
        ImGui::PushID("registry-overrides");
        ImGuiWindow* window = dialog ? ImGui::FindWindowByName(tr_label(dialog)) : ImGui::GetCurrentWindow();
        if (press && CHECK(window)) {
            ImGuiContext& g = *context_;
            g.NavActivateId = g.NavActivateDownId = g.NavActivatePressedId = window->GetID(tr_label(press));
        }
        ImGui::PopID();
        ImGui::LogToBuffer();
        draw_editor(editor, actions);
        text = context_->LogBuffer.c_str();
        ImGui::LogFinish();
        ImGui::End();
        ImGui::Render();
    }
    bool shows(const std::string& part) const { return text.find(part) != std::string::npos; }
    bool open(const char* dialog) const {
        const ImGuiWindow* window = ImGui::FindWindowByName(tr_label(dialog));
        return window && window->Active;
    }
    void draft() {
        EditorField* field = editor.find("power.0.maximum");
        if (CHECK(field)) editor.set_text(*field, "500");
    }
    void preview() {
        draft();
        editor.begin(Editor::State::preparing);
        editor.set_prepared({{"id", "new"}, {"path", "undo.json"}, {"target", {{"slot", "0000:01:00.0"}}},
                             {"before_image_sha256", "image"}, {"changes", {{"power.0.maximum", 500000}}}});
        CHECK(editor.can_apply());
    }

    Editor editor;
    EditorActions actions;
    std::vector<std::string> calls;
    std::string text;

private:
    ImGuiContext* context_;
    Language language_;
    bool classic_;
};
using Calls = std::vector<std::string>;

}  // namespace

TEST(editor_view_draws_without_data) {
    Window window;
    for (const bool classic : {false, true}) {
        classic_fonts.classic = classic;
        window.frame();
        CHECK(window.shows("Read fields to inspect this adapter."));
        CHECK(!window.shows("Filter fields by name"));
        for (const char* button : {kPreview, kApply, kRestore}) window.frame(button);
        CHECK(window.calls.empty());
    }
    window.frame(kRead);
    CHECK_EQ(window.calls, Calls{"refresh"});
    CHECK(window.editor.state() == Editor::State::reading);
}

TEST(editor_view_draws_only_what_can_be_seen) {
    Window window;
    window.editor.set_data(read_result(600));
    window.frame();
    CHECK(window.shows("Power / current (600)"));
    CHECK(!window.shows("Policy 0 maximum"));  // the sections start closed

    window.editor.set_filter("maximum");  // the sections a filter finds are open
    for (int i = 0; i < 3; ++i) window.frame();
    CHECK(window.shows("Policy 0 maximum"));
    CHECK(!window.shows("Policy 599 maximum"));
    window.editor.set_filter("policy 599");
    window.frame();
    window.frame();
    CHECK(window.shows("Policy 599 maximum") && window.shows("450 W") && !window.shows("Policy 0 maximum"));
    // A mistake is announced even while the filter hides its field.
    window.editor.set_text(*window.editor.find("power.7.maximum"), "words");
    window.editor.set_filter("nothing has this name");
    window.frame();
    CHECK(window.shows("Correct the marked values first: 1."));
    CHECK(window.shows("No field matches the filter."));
}

TEST(editor_view_explains_fields_in_every_language) {
    Window window;
    window.actions.last_recovery = "Rolled back";
    EditorData data = read_result(300);
    data.receipt = {{"id", "old"}, {"state", "active"}};
    window.editor.set_data(data);
    window.editor.set_filter("r");
    window.preview();
    std::string english;
    for (const bool classic : {false, true})
        for (const LanguageOption& language : languages) {
            set_ui_language(language.id);
            classic_fonts.classic = classic;
            for (int i = 0; i < 2; ++i) window.frame();
            if (language.id == Language::english) english = window.text;
            else CHECK(window.text != english);
            for (const char* words :
                 {kRead, kPreview, kApply, kRestore, "GPU restart required. Undo saved before applying.",
                  "Change BIOS defaults, ranges, and driver model inputs used when the GPU starts."}) {
                CHECK(window.shows(tr(words)));
                CHECK(language.id == Language::english || tr(words) != std::string(words));
            }
            // Recovery without Druta's window is explained while there is something to restore.
            CHECK(window.shows("--registry-recover 0000:01:00.0"));
            CHECK(window.shows("Rolled back"));
            CHECK(window.shows("450 -> 500 W"));
        }
    set_ui_language(Language::english);
    window.editor.set_filter("rail equation");
    window.frame();
    window.frame();
    CHECK(window.shows("runtime role of rail selector 33 is unverified"));
    window.editor.set_filter("difr");
    window.frame();
    window.frame();
    CHECK(window.shows("Physical residency and power savings are unmeasured."));
}

TEST(editor_view_applies_only_a_confirmed_preview) {
    Window window;
    window.editor.set_data(read_result(2));
    window.frame(kPreview);
    window.frame(kApply);
    CHECK(!window.open(kApplyTitle));
    window.draft();
    window.frame(kApply);
    CHECK(!window.open(kApplyTitle) && window.calls.empty());
    window.frame(kPreview);
    CHECK_EQ(window.calls, Calls{R"(prepare {"changes":{"power.0.maximum":500000}})"});

    window.preview();
    window.frame(kApply);
    window.frame();
    CHECK(window.open(kApplyTitle));
    for (const char* fact : {"Druta closes and the selected GPU restarts.", "The screen may go black for some seconds.",
                             "Windows is not restarted.", "A failed change is undone automatically.",
                             "--registry-recover 0000:01:00.0"})
        CHECK(window.shows(fact));
    CHECK_EQ(window.calls.size(), 1u);
    window.frame("Cancel", kApplyTitle);
    window.frame();
    CHECK(!window.open(kApplyTitle));
    CHECK_EQ(window.calls.size(), 1u);

    window.frame(kApply);
    window.frame();
    window.frame(kApply, kApplyTitle);
    CHECK_EQ(window.calls.back(), "apply new");
    CHECK(window.editor.state() == Editor::State::launching);
    window.frame();
    window.frame(kApply);
    CHECK_EQ(window.calls.size(), 2u);
}

TEST(editor_view_closes_the_question_when_its_preview_is_gone) {
    Window window;
    window.editor.set_data(read_result(2));
    window.preview();
    window.frame(kApply);
    window.frame();
    CHECK(window.open(kApplyTitle));
    window.editor.set_text(*window.editor.find("power.1.maximum"), "400");
    window.frame(kApply, kApplyTitle);
    window.frame();
    CHECK(!window.open(kApplyTitle) && window.calls.empty());
}

TEST(editor_view_restores_the_saved_transaction) {
    Window window;
    EditorData data;
    data.slot = "0000:01:00.0";
    window.editor.set_data(data);
    window.frame(kRestore);
    CHECK(!window.open(kRestoreTitle));
    data.receipt = {{"id", "old"}, {"state", "recovery-required"}};
    window.editor.set_data(data);
    window.frame(kRestore);
    window.frame();
    CHECK(window.open(kRestoreTitle) && window.calls.empty());
    window.frame(kRestoreNow, kRestoreTitle);
    CHECK_EQ(window.calls, Calls{"restore old"});
}

TEST(editor_view_calls_nothing_while_busy_or_not_allowed) {
    const auto press_all = [](Window& window) {
        for (const char* button : {kRead, kPreview, kApply, kRestore}) {
            window.frame(button);
            window.frame();
            CHECK(!window.open(kApplyTitle) && !window.open(kRestoreTitle));
        }
    };
    const auto ready = [](Window& window) {
        EditorData data = read_result(2);
        data.receipt = {{"id", "old"}, {"state", "active"}};
        window.editor.set_data(data);
        window.preview();
    };
    for (const Editor::State state : {Editor::State::reading, Editor::State::preparing, Editor::State::launching}) {
        Window window;
        ready(window);
        window.editor.begin(state);
        press_all(window);
        CHECK(window.calls.empty());
    }
    {
        Window window;
        ready(window);
        window.actions.busy = true;
        press_all(window);
        CHECK(window.calls.empty());
    }
    {
        Window window;
        ready(window);
        window.actions.unlocked = false;
        press_all(window);
        CHECK_EQ(window.calls, Calls{"refresh"});
    }
    Window window;
    ready(window);
    window.actions.administrator = false;
    for (const char* button : {kApply, kRestore}) {
        window.frame(button);
        window.frame();
    }
    CHECK(window.calls.empty() && !window.open(kApplyTitle) && !window.open(kRestoreTitle));
    CHECK(window.shows("Administrator rights are required to change GPU registry settings."));
}
