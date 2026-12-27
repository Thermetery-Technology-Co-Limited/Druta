// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "editor_view.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <imgui.h>

#include "classic_layout.h"
#include "classic_section.h"
#include "translations.h"

namespace druta::ui::overrides {
namespace {

const ImVec4 kWarning(1.0f, 0.74f, 0.26f, 1.0f), kProblem(1.0f, 0.36f, 0.36f, 1.0f);

void paragraph(const char* text, const ImVec4* colour = nullptr) {
    if (!*text) return;
    if (colour) ImGui::PushStyleColor(ImGuiCol_Text, *colour);
    ImGui::PushTextWrapPos(classic_fonts.classic ? ImGui::GetCursorPosX() + classic_px(classic_section_note_wrap) : 0);
    if (classic_fonts.classic) classic_text(text);
    else ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    if (colour) ImGui::PopStyleColor();
}
template <typename... Values>
void paragraph(const ImVec4* colour, const char* format, const Values&... values) {
    std::string text(static_cast<std::size_t>(std::max(0, std::snprintf(nullptr, 0, tr(format), values...))), '\0');
    std::snprintf(text.data(), text.size() + 1, tr(format), values...);
    paragraph(text.c_str(), colour);
}

// The tooltip of the last item, also when it is disabled.
void hint(const char* text) {
    if (text && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("%s", text);
}
bool button(const char* label, bool enabled, const char* why_not = nullptr) {
    ImGui::BeginDisabled(!enabled);
    const bool pressed = ImGui::Button(tr_label(label));
    ImGui::EndDisabled();
    if (!enabled) hint(why_not);
    return pressed && enabled;
}
template <typename Body>
void section(const char* label, bool open_first, const Body& body) {
    const ImGuiTreeNodeFlags flags = open_first ? ImGuiTreeNodeFlags_DefaultOpen : 0;
    if (classic_fonts.classic) {
        if (const ClassicSection header(label, 1, nullptr, flags); header) body();
    } else if (ImGui::CollapsingHeader(label, flags)) {
        body();
    }
}

// ---- actions --------------------------------------------------------------------------------------------------------

constexpr const char *kApplyTitle = "Apply and restart the GPU?", *kRestoreTitle = "Restore and restart the GPU?";

void confirm(Editor& editor, EditorActions& actions, bool restore, bool allowed) {
    ImGui::SetNextWindowSizeConstraints(ImVec2(classic_px(420), 0), ImVec2(classic_px(620), FLT_MAX));
    if (!ImGui::BeginPopupModal(tr_label(restore ? kRestoreTitle : kApplyTitle), nullptr,
                                ImGuiWindowFlags_AlwaysAutoResize))
        return;
    ImGui::PushTextWrapPos(classic_px(580));
    ImGui::TextUnformatted(tr("Druta closes and the selected GPU restarts. The screen may go black for some seconds. "
                              "Windows is not restarted."));
    ImGui::Spacing();
    ImGui::TextUnformatted(restore ? tr("If the original settings cannot be verified afterwards, Druta reports that "
                                        "recovery is still required.")
                                   : tr("A failed change is undone automatically. If that cannot be verified, Druta "
                                        "reports that recovery is required."));
    ImGui::Spacing();
    ImGui::Text(tr("If Druta does not reopen, run it with --registry-recover %s to restore the saved settings."),
                editor.data().slot.c_str());
    ImGui::PopTextWrapPos();
    ImGui::Separator();
    if (ImGui::Button(tr_label("Cancel")) || ImGui::IsKeyPressed(ImGuiKey_Escape) || !allowed) {
        ImGui::CloseCurrentPopup();
    } else {
        ImGui::SameLine();
        if (ImGui::Button(tr_label(restore ? "Restore and restart GPU" : "Apply and restart GPU"))) {
            ImGui::CloseCurrentPopup();
            const Json receipt = restore ? editor.data().receipt : editor.preview();
            editor.begin(Editor::State::launching);
            (restore ? actions.restore : actions.apply)(receipt);
        }
    }
    ImGui::EndPopup();
}

void draw_actions(Editor& editor, EditorActions& actions) {
    const bool idle = !actions.busy && !editor.busy(), writes = idle && actions.unlocked;
    const char* locked = actions.unlocked ? nullptr : tr("Unlock controls first.");
    char correct[256] = "";
    if (editor.problems())
        std::snprintf(correct, sizeof(correct), tr("Correct the marked values first: %zu."), editor.problems());

    if (button("Read current fields", idle && actions.refresh)) {
        editor.begin(Editor::State::reading);
        actions.refresh();
    }
    ImGui::SameLine();
    if (button("Preview changes", writes && editor.can_preview() && actions.prepare,
               locked ? locked : *correct ? correct : editor.edited() ? nullptr : tr("No fields changed."))) {
        Json edit = editor.edit();
        editor.begin(Editor::State::preparing);
        actions.prepare(std::move(edit));
    }
    ImGui::SameLine();
    const char* administrator =
        actions.administrator ? nullptr : tr("Administrator rights are required to change GPU registry settings.");
    const bool apply = writes && actions.administrator && editor.can_apply() && actions.apply;
    const bool restore = writes && actions.administrator && editor.can_restore() && actions.restore;
    if (button("Apply and restart GPU", apply,
               locked                ? locked
               : administrator       ? administrator
               : editor.can_apply()  ? nullptr
                                     : tr("Preview changes before applying.")))
        ImGui::OpenPopup(tr_label(kApplyTitle));
    ImGui::SameLine();
    if (button("Restore previous registry settings", restore,
               locked ? locked : editor.can_restore() ? administrator : tr("No saved transaction to restore.")))
        ImGui::OpenPopup(tr_label(kRestoreTitle));
    confirm(editor, actions, false, apply);
    confirm(editor, actions, true, restore);
    paragraph(correct, &kProblem);
    if (administrator && (editor.can_apply() || editor.can_restore())) paragraph(administrator, &kWarning);
}

// ---- fields ----------------------------------------------------------------------------------------------------------

void field_hint(const EditorField& field) {
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) || !ImGui::BeginTooltip()) return;
    ImGui::PushTextWrapPos(classic_px(420));
    if (field.kind == EditorField::Kind::choice) ImGui::TextUnformatted(tr("Select an explicit startup setting."));
    else ImGui::Text(tr("Stored: %s"), field.stored.c_str());
    if (!field.raw.empty()) ImGui::Text(tr("Raw Q4.12: %s / 4096"), field.raw.c_str());
    if (!field.reason.empty()) ImGui::TextUnformatted(tr(field.reason.c_str()));
    ImGui::TextUnformatted(tr("Driver and hardware behavior may impose additional limits."));
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

void draw_input(Editor& editor, EditorField& field, float width) {
    if (field.explicit_selection) {
        bool selected = field.selected;
        if (ImGui::Checkbox(tr_label("Set"), &selected)) editor.set_selected(field, selected);
        field_hint(field);
        ImGui::SameLine();
    }
    ImGui::BeginDisabled(field.explicit_selection && !field.selected);
    if (field.kind == EditorField::Kind::flag) {
        bool on = field.on;
        if (ImGui::Checkbox("##value", &on)) editor.set_flag(field, on);
    } else if (field.kind == EditorField::Kind::choice) {
        ImGui::SetNextItemWidth(std::min(classic_px(300), width));
        if (ImGui::BeginCombo("##value", tr(field.choices[field.choice].label))) {
            for (std::size_t i = 0; i < field.choices.size(); ++i)
                if (ImGui::Selectable(tr(field.choices[i].label), i == field.choice)) editor.set_choice(field, i);
            ImGui::EndCombo();
        }
    } else {
        char typed[64];
        std::snprintf(typed, sizeof(typed), "%s", field.text.c_str());
        ImGui::SetNextItemWidth(std::min(classic_px(135), width));
        if (ImGui::InputText("##value", typed, sizeof(typed))) editor.set_text(field, typed);
    }
    ImGui::EndDisabled();
    field_hint(field);
    if (field.kind == EditorField::Kind::number) {
        ImGui::SameLine();
        ImGui::TextUnformatted(tr(field.unit.c_str()));
    }
    if (field.value.is_null() && field.problem.empty()) return;
    ImGui::SameLine();
    if (ImGui::SmallButton(tr_label("Reset"))) editor.reset(field);
}

// Name, stored value, the input of an editable field; below them what is wrong with the draft,
// why the field is read-only and what must be known about it.
void draw_field(Editor& editor, EditorField& field, bool with_detail) {
    const float left = ImGui::GetCursorPosX(), width = ImGui::GetContentRegionAvail().x;
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const float stored = left + std::min(classic_px(330), width * 0.4f);
    const float input = stored + std::min(classic_px(160), width * 0.2f);
    const bool pending = !field.value.is_null() || !field.problem.empty();
    const auto cell = [&](const char* text, float end, const ImVec4* colour) {
        if (colour) ImGui::PushStyleColor(ImGuiCol_Text, *colour);
        ImGui::PushTextWrapPos(end - gap);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        if (colour) ImGui::PopStyleColor();
    };
    ImGui::BeginGroup();
    cell(tr(field.label.c_str()), stored, pending ? &classic_accent_text : nullptr);
    ImGui::SameLine(stored);
    cell(field.stored.c_str(), input, nullptr);
    if (field.editable) {
        ImGui::SameLine(input);
        draw_input(editor, field, left + width - input);
    }
    ImGui::EndGroup();
    paragraph(field.problem.c_str(), &kProblem);
    if (!field.editable) paragraph(tr(field.reason.c_str()), &classic_dim_text);
    if (with_detail) paragraph(field.detail.c_str(), &classic_dim_text);
}

void draw_section(Editor& editor, EditorSection& group) {
    const float spacing = ImGui::GetStyle().ItemSpacing.y;
    const std::string* detail = nullptr;
    for (const std::size_t index : group.shown) {
        EditorField& field = group.fields[index];
        // One explanation serves the run of fields it applies to.
        const bool with_detail = !field.detail.empty() && (!detail || *detail != field.detail);
        detail = &field.detail;
        const float top = ImGui::GetCursorPosY();
        if (field.height > spacing && !ImGui::IsRectVisible(ImVec2(1, field.height))) {
            ImGui::Dummy(ImVec2(0, field.height - spacing));
            continue;
        }
        ImGui::PushID(field.key.c_str());
        draw_field(editor, field, with_detail);
        ImGui::PopID();
        field.height = ImGui::GetCursorPosY() - top;
    }
}

void draw_fields(Editor& editor) {
    if (editor.sections().empty()) return;
    paragraph(tr("Experimental fields: BIOS bytes are verified after restart. Understood power/current policies, "
                 "core/memory offset ranges, constant VMIN/OV and ALT addends, fan bounds/PWM/temperatures, operating "
                 "temperature and the performance-limit flags are checked through the driver. Other fields still need "
                 "separate runtime-effect validation."));
    char filter[96];
    std::snprintf(filter, sizeof(filter), "%s", editor.filter().c_str());
    ImGui::SetNextItemWidth(classic_px(300));
    if (ImGui::InputTextWithHint("##filter", tr("Filter fields by name"), filter, sizeof(filter)))
        editor.set_filter(filter);
    const bool filtered = !editor.filter().empty();
    bool any = false;
    ImGui::BeginDisabled(editor.busy());
    for (EditorSection& group : editor.sections()) {
        if (group.shown.empty()) continue;
        any = true;
        // While a filter is set the sections have their own open state, so clearing it brings the old one back.
        char label[192], edited[64] = "";
        if (group.edited) std::snprintf(edited, sizeof(edited), tr(" - %zu edited"), group.edited);
        std::snprintf(label, sizeof(label), "%s (%zu)%s###%s%s", tr(group.name.c_str()), group.shown.size(), edited,
                      filtered ? "found " : "", group.name.c_str());
        section(label, filtered, [&] { draw_section(editor, group); });
    }
    ImGui::EndDisabled();
    if (!any) paragraph(tr("No field matches the filter."));
    for (const std::string& note : editor.notes()) paragraph(note.c_str(), &classic_dim_text);
}

void draw_difr(const Editor& editor) {
    const std::string& error = editor.data().error(Part::difr);
    if (editor.difr_text().empty() && error.empty()) return;
    section(tr_label("DIFR configured state##overrides"), false, [&] {
        paragraph(tr("The loaded P-state to LPWR mapping and configured DFPR/MS DIFR support. These values describe "
                     "configuration, not the current P-state, residency or measured power savings. DIFR entry and "
                     "subfeature disables are fields above and need a preview and a GPU restart."));
        if (!error.empty()) {
            paragraph(&kProblem, "DIFR configuration read unavailable: %s", error.c_str());
            if (!editor.difr_text().empty()) paragraph(tr("Previous read; refresh failed:"));
        }
        ImGui::TextUnformatted(editor.difr_text().c_str());
    });
}

}  // namespace

void draw_editor(Editor& editor, EditorActions& actions) {
    editor.sync_language();
    ImGui::PushID("registry-overrides");
    paragraph(tr("Change BIOS defaults, ranges, and driver model inputs used when the GPU starts."));
    paragraph(tr("Apply restarts the selected GPU and reopens Druta. Windows stays running. Changes persist until "
                 "restored. Runtime tuning profiles are not reapplied."));
    draw_actions(editor, actions);
    paragraph(editor.status().empty() ? tr("Read fields to inspect this adapter.") : editor.status().c_str(),
              editor.status_ok() ? nullptr : &kProblem);
    if (!actions.last_recovery.empty())
        paragraph(nullptr, "Last device recovery (historical): %s", actions.last_recovery.c_str());
    if (editor.can_restore() && !editor.data().slot.empty())
        paragraph(&classic_dim_text,
                  "If Druta or this GPU does not start, run Druta with --registry-recover %s to restore the saved "
                  "settings.",
                  editor.data().slot.c_str());
    if (!editor.summary().empty()) {
        if (ImGui::BeginChild("preview", ImVec2(0, classic_px(220)), ImGuiChildFlags_Borders | ImGuiChildFlags_ResizeY))
            for (const std::string& line : editor.summary()) ImGui::TextWrapped("%s", line.c_str());
        ImGui::EndChild();
    }
    draw_fields(editor);
    draw_difr(editor);
    ImGui::PopID();
}

}  // namespace druta::ui::overrides
