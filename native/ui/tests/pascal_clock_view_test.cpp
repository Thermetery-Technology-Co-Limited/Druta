// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "pascal_clock_view.h"
#include <imgui_internal.h>
#include <cstdio>
#include <cstdlib>
#include <string>

using namespace druta::ui;

namespace {
void check(bool value, const char* message) {
    if (!value) {
        std::fprintf(stderr, "%s\n", message);
        std::abort();
    }
}

struct Frame {
    std::string text;
    PascalClockApply apply;
};

Frame frame(PascalClockViewState& state, const PascalClockTable* table, uint64_t generation,
            const char* click = nullptr, bool edit = true, bool apply = true,
            const std::optional<PascalClockReference>& reference = std::nullopt) {
    constexpr const char* window = "Pascal clocks test";
    if (click) {
        const auto* w = ImGui::FindWindowByName(window);
        check(w != nullptr, "Missing test window");
        const auto pane = ImHashStr("PascalClockSliders", 0, w->ID);
        ImGui::ActivateItemByID(ImHashStr(click, 0, pane));
    }
    Frame f;
    ImGui::NewFrame();
    ImGui::SetNextWindowSize({1100, 740});
    ImGui::Begin(window);
    ImGui::LogToBuffer();
    f.apply = draw_pascal_clock_sliders(state, table, generation, edit, apply, reference);
    f.text = ImGui::GetCurrentContext()->LogBuffer.c_str();
    ImGui::LogFinish();
    ImGui::End();
    ImGui::Render();
    return f;
}

void check_clock_column_widths(const PascalClockTable& clocks, float width, const ImGuiStyle& style) {
    const auto old_style = ImGui::GetStyle();
    ImGui::GetStyle() = style;
    ImGui::NewFrame();
    ImGui::SetNextWindowSize({width, 690});
    ImGui::Begin("Clock column sizing test");
    ImGui::LogToBuffer();
    const auto panel = ImGui::GetID("PascalClockSliders");
    PascalClockViewState state;
    draw_pascal_clock_sliders(state, &clocks, 1, true, true,
                             PascalClockReference{1800.0, 1037.5, 1056.25});
    const std::string text = ImGui::GetCurrentContext()->LogBuffer.c_str();
    ImGui::LogFinish();
    check(text.find("1764.0 MHz") != std::string::npos, "The narrow layout still shows the estimated ratio frequency");
    const float chrome = 2 * (ImGui::GetFrameHeight() + style.FramePadding.x + style.ItemInnerSpacing.x);
    const auto check_table = [&](const char* id, const char* digits) {
        const auto* table = ImGui::TableFindByID(ImHashStr(id, 0, panel));
        check(table != nullptr, "Clock table is rendered for the selected style");
        const auto& input = table->Columns[2];
        check(input.WorkMaxX - input.WorkMinX - chrome >= ImGui::CalcTextSize(digits).x,
              "The complete numeric value fits beside its two step buttons");
        if (table->Columns[1].WidthGiven < 3 * ImGui::GetFrameHeight())
            std::fprintf(stderr, "%s slider %.0f px in %.0f px (%g DPI, %g px frame)\n", id,
                         table->Columns[1].WidthGiven, table->WorkRect.GetWidth(), style.FontScaleDpi, ImGui::GetFrameHeight());
        check(table->Columns[1].WidthGiven >= 3 * ImGui::GetFrameHeight(),
              "The clock slider keeps usable space when the numeric input is widened");
    };
    check_table("state_ceilings", "1911.5");
    check_table("shared_ratios", "200");
    ImGui::End();
    ImGui::Render();
    ImGui::GetStyle() = old_style;
}
}

int main() {
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {1280, 800};
    io.DeltaTime = 1.0f / 60;
    unsigned char* pixels;
    int width, height;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

    PascalClockViewState state;
    PascalClockTable table;
    table.ok = true;
    table.fields = {{PascalClockDomain::gpc, 8, 280, 270, 400},
                    {PascalClockDomain::gpc, 0, 3823, 1900, 4200},
                    {PascalClockDomain::sys, 0, 3417, 1300, 3600},
                    {PascalClockDomain::xbar, -1, 98, 1, 200},
                    {PascalClockDomain::sys, -1, 92, 1, 200}};
    auto first = frame(state, &table, 10);
    check(state.selected_pstate == 0 && first.text.find("SYS / Video") != std::string::npos,
          "Select P0 by default and display shared SYS / Video");
    check(first.text.find("all states") != std::string::npos && first.apply.edits.empty(), "Show global scope");
    check(first.text.find("P0 estimate needs a current V/F curve and NVVDD limit.") != std::string::npos &&
          first.text.find("1798.3 MHz") == std::string::npos,
          "Ratios remain available when the P0 peak is missing");

    const PascalClockReference p0_reference{1835.0, 1050.0, 1056.25};
    const auto estimates = frame(state, &table, 10, nullptr, true, true, p0_reference);
    check(estimates.text.find("1798.3 MHz") != std::string::npos &&
          estimates.text.find("1688.2 MHz") != std::string::npos &&
          estimates.text.find("P0 V/F peak is") != std::string::npos &&
          estimates.text.find("1050.00 mV") != std::string::npos &&
          estimates.text.find("1056.25 mV") != std::string::npos,
          "XBAR and SYS estimates use the given P0 peak and display its NVVDD evidence");

    check(pascal_clock_display_value(0, 3823) == 1911.5 &&
          pascal_clock_raw_value(table.fields[1], 1800.5) == 3601 &&
          pascal_clock_raw_value(table.fields[1], 1800.20) == 3600, "Half-MHz precision");
    check(pascal_clock_display_value(-1, 98) == 98 &&
          pascal_clock_raw_value(table.fields[3], 97.2) == 97 &&
          pascal_clock_raw_value(table.fields[3], 201) == 200 &&
          pascal_clock_raw_value(table.fields[4], 201) == 200, "Whole-percent precision and ratio bounds");

    state.stage(table.fields[3], 201);
    state.stage(table.fields[4], 201);
    check(state.drafts.empty(), "Refuse either ratio above the table's upper bound");

    state.stage(table.fields[1], 3601);
    constexpr const char* recovery = "Use recovery boot for this Apply";
    check(frame(state, &table, 10).text.find(recovery) == std::string::npos,
          "Per-state ceilings do not offer a recovery boot");
    state.selected_pstate = 8;
    state.stage(table.fields[0], 279);
    state.stage(table.fields[3], 200);
    state.stage(table.fields[4], 200);
    auto early = frame(state, &table, 10, "Apply and refresh selected GPU");
    check(early.text.find(recovery) != std::string::npos && !state.arm_safe_mode,
          "Recovery boot is optional and off as soon as a ratio edit is staged");
    auto script = frame(state, &table, 10, "View recovery script");
    check(state.view_recovery_script_requested && !state.arm_safe_mode && script.apply.edits.empty(),
          "Inspecting the script only requests the text viewer");
    state.view_recovery_script_requested = false;
    frame(state, &table, 10, recovery);
    check(state.arm_safe_mode, "A ratio draft can select recovery before review");
    check(early.apply.edits.empty() && state.drafts.size() == 4, "Stage changes across states before review");
    auto staged_reference = p0_reference;
    staged_reference.staged = true;
    auto preview = frame(state, &table, 10, "Review clock changes", true, true, staged_reference);
    check(preview.apply.edits.empty() && state.reviewing, "Review does not apply");
    check(preview.text.find(recovery) != std::string::npos && state.arm_safe_mode,
          "The same recovery option remains visible at review");
    frame(state, &table, 10, recovery);
    check(!state.arm_safe_mode && state.reviewing, "Recovery can be deselected at review");
    check(preview.text.find("Estimated P0 target: 3670.0 MHz") != std::string::npos &&
          preview.text.find("--recover-clock-overrides") != std::string::npos,
          "Clock review shows the projected frequency and Safe Mode recovery before Apply");
    check(preview.text.find("P0  GPC maximum   1911.5 to 1800.5 MHz") != std::string::npos &&
          preview.text.find("P8  GPC maximum   140.0 to 139.5 MHz") != std::string::npos &&
          preview.text.find("All states  XBAR ratio   98% to 200%") != std::string::npos &&
          preview.text.find("All states  SYS / Video ratio   92% to 200%") != std::string::npos,
          "Review includes all states, units and both values");
    const std::string double_peak = "3670.0 MHz";
    const auto peak_first = preview.text.find(double_peak);
    check(peak_first != std::string::npos && preview.text.find(double_peak, peak_first + double_peak.size()) != std::string::npos &&
          preview.text.find("Staged P0 V/F peak is") != std::string::npos && state.selected_pstate == 8,
          "Both staged 200 percent ratios still use the P0 peak while viewing P8");
    auto locked = frame(state, &table, 10, "Apply and refresh selected GPU", true, false);
    check(locked.apply.edits.empty() && !state.reviewing && state.drafts.size() == 4, "Locked Apply retains drafts");
    frame(state, &table, 10, "Review clock changes");
    state.stage(table.fields[1], 3603);
    check(!state.reviewing && state.drafts.size() == 4, "Updating a draft requires new review");
    frame(state, &table, 10, "Review clock changes");
    auto applied = frame(state, &table, 10, "Apply and refresh selected GPU");
    check(!applied.apply.arm_safe_mode, "A manual Apply does not request a boot change");
    check(applied.apply.edits.size() == 4 && applied.apply.edits[0].value == 3603 &&
          applied.apply.edits[2].domain == PascalClockDomain::xbar && applied.apply.edits[2].pstate == -1 &&
          applied.apply.edits[2].value == 200 &&
          applied.apply.edits[3].domain == PascalClockDomain::sys && applied.apply.edits[3].pstate == -1 &&
          applied.apply.edits[3].value == 200 && !state.reviewing,
          "Confirm the reviewed batch once");
    check(frame(state, &table, 10, "Apply and refresh selected GPU").apply.edits.empty() && state.drafts.size() == 4,
          "A refused Apply keeps its drafts for another review");
    auto landed = table;
    for (auto& field : landed.fields)
        for (const auto& edit : applied.apply.edits)
            if (field.domain == edit.domain && field.pstate == edit.pstate) field.current = edit.value;
    frame(state, &landed, 10);
    check(state.drafts.empty(), "Drafts end once the clocks read back");

    state.stage(table.fields[1], 3601);
    auto stale = table;
    stale.fields[1].current = 3820;
    frame(state, &table, 10, "Review clock changes");
    auto mismatch = frame(state, &stale, 10, "Apply and refresh selected GPU");
    check(mismatch.apply.edits.empty() && !state.reviewing && state.drafts.size() == 1, "Refuse a stale preimage");
    frame(state, nullptr, 10);
    check(state.drafts.size() == 1, "A transient read keeps local drafts");
    frame(state, &stale, 10, "Discard drafts");
    check(state.drafts.empty(), "Discard stale drafts");

    state.stage(table.fields[1], 3601);
    state.stage(table.fields[1], table.fields[1].current);
    check(state.drafts.empty(), "Returning a slider to the read value removes its draft");
    state.stage(table.fields[3], 100);
    frame(state, &table, 10, recovery);
    frame(state, &table, 10, "Review clock changes");
    auto armed = frame(state, &table, 10, "Apply and refresh selected GPU");
    check(armed.apply.arm_safe_mode && armed.apply.edits.size() == 1 && !state.arm_safe_mode,
          "An explicitly opted-in Apply consumes the choice once");
    state.stage(table.fields[4], 94);
    frame(state, &table, 10, recovery);
    state.stage(table.fields[4], 95);
    check(!state.arm_safe_mode, "Changing the reviewed edit clears the old boot choice");
    frame(state, &table, 10, recovery);
    frame(state, &table, 10, "Discard drafts");
    check(!state.arm_safe_mode && state.drafts.empty(), "Discard clears the boot choice");
    state.stage(table.fields[4], 94);
    frame(state, &table, 10, recovery);
    state.stage(table.fields[4], table.fields[4].current);
    check(!state.arm_safe_mode && state.drafts.empty(), "Reverting the last ratio clears the boot choice");
    state.stage(table.fields[1], 3601);
    state.stage(table.fields[3], 100);
    frame(state, &table, 10, recovery);
    frame(state, &table, 10, "Review clock changes");
    auto switched = frame(state, &table, 11, "Apply and refresh selected GPU");
    check(switched.apply.edits.empty() && state.drafts.empty() && !state.arm_safe_mode && !state.reviewing && state.selected_pstate == 0,
          "A new adapter generation cannot apply previous drafts");
    PascalClockTable partial;
    partial.ok = true;
    partial.fields = {table.fields[0]};
    frame(state, &partial, 11);
    check(state.selected_pstate == 8, "Accept an adapter whose only shown state is P8");
    PascalClockViewState ratio_only_state;
    partial.fields = {table.fields[3]};
    auto ratio_only = frame(ratio_only_state, &partial, 12, nullptr, true, true, p0_reference);
    check(ratio_only.text.find("1798.3 MHz") != std::string::npos &&
          ratio_only.text.find("P0 V/F peak is") != std::string::npos,
          "A ratio-only layout uses the supplied P0 peak without a state selector");
    partial.fields = {{PascalClockDomain::gpc, 0, 3200, 3200, 3200}};
    auto fixed = frame(ratio_only_state, &partial, 12);
    check(!has_writable_pascal_clock(&partial, PascalClockDomain::gpc) && fixed.text.find("##slider") == std::string::npos &&
          fixed.text.find("Maximum") == std::string::npos, "Hide a fixed field instead of presenting a dead slider");
    ImGuiStyle focused;
    focused.FramePadding = {10, 7};
    focused.ItemInnerSpacing = {8, 6};
    check_clock_column_widths(table, 500, focused);
    ImGuiStyle classic;
    classic.ScaleAllSizes(1.5f);
    classic.FontScaleDpi = 1.5f;
    check_clock_column_widths(table, 500, classic);
    ImGui::DestroyContext();
    std::puts("Pascal clock slider view passed");
}
