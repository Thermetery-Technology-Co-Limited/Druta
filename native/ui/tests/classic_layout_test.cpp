// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// Headless production-view geometry checks. No Session/backend/GPU is opened.
#include "ui_view.h"
#include "session.h"
#include "vendor/json/json.hpp"
#include "classic_layout.h"
#include "classic_section.h"
#include "../window_placement.h"
#include "imgui_internal.h"
#include "implot.h"
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {
using namespace druta::ui;
int failures = 0;
void check(bool ok, const char* message) {
    if (!ok) { ++failures; std::printf("FAIL: %s\n", message); }
}
ImGuiWindow* child(const char* id) {
    for (auto* w : ImGui::GetCurrentContext()->Windows)
        if (w->ParentWindow && w->ChildId == w->ParentWindow->GetID(id)) return w;
    return nullptr;
}
void frame(ViewState& state, float width, float dpi, float height = 1400) {
    ImGui::GetIO().DisplaySize = {width, height};
    ImGui::GetStyle().FontScaleDpi = dpi;
    ImGui::NewFrame(); draw(state); ImGui::Render();
}
void layout(float width, float dpi, bool both_fit, float height = 1400) {
    apply_theme(dpi);
    auto s = std::make_shared<SessionSnapshot>();
    s->generation = 1; s->data.connected = true;
    for (auto& c : s->data.controls) {
        c.availability = Availability::available;
        c.current = 12; c.low = -100; c.high = 100;
        c.writable = c.stock_writable = true; c.unit = "MHz";
    }
    s->data.advanced_controls.push_back({{AdvancedKind::clock_domain, 7},
        "Additional memory clock control with an adapter-derived label that must wrap onto several lines",
        s->data.controls[0], "alternate-domain-seven"});
    s->data.rail_controls.push_back({{0, 0}, s->data.controls[0], 950, "alternate-rail-zero"});
    s->log.push_back({1, "Selected request readback retained", true});
    ViewState state; state.preview = false; state.presentation = Presentation::classic; state.live = s;
    for (int n = 0; n < 5; ++n) frame(state, width, dpi, height);
    auto* root = ImGui::FindWindowByName("Druta workspace");
    check(root && std::abs(root->WindowPadding.x - 8 * dpi) <= 0.6f && std::abs(root->WindowPadding.y - 8 * dpi) <= 0.6f,
        "Classic workspace uses stock ImGui window padding");
    if (root) {
        check(std::abs(root->MenuBarHeight - (16 * dpi + 2 * 3 * dpi)) <= 1.1f,
            "Classic menu bar uses stock frame padding");
        auto* header = ImGui::TableFindByID(root->GetID("classic-header"));
        check(header != nullptr && header->ColumnsCount == 2, "Classic header is a two-column identity / recovery table");
        if (header) {
            check(header->RowPosY2 - header->RowPosY1 >= 52 * dpi - 0.5f, "header row holds the 52 px panic button");
            check(header->Columns[1].MaxX >= header->OuterRect.Max.x - 1 && header->Columns[1].WidthGiven < 360 * dpi,
                "panic column sits at the right edge and is sized to its label");
            check(header->Columns[0].WidthGiven > 0 && header->Columns[0].MaxX == header->Columns[1].MinX,
                "identity column takes the space up to the recovery button");
            // Dear PyGui 2.3.1 rebuild of the 1.9.1 header: table at y 36, row 36-124
            // (title line 32, details and empty status lines 22 each, as DPG gives
            // every text a frame-height line), so the profile bar starts at y 128.
            check(std::abs(header->OuterRect.Min.y - 36 * dpi) <= 1.1f, "header starts below the menu bar at the released offset");
            if (width >= 1900) check(std::abs((header->RowPosY2 - header->RowPosY1) - 88 * dpi) <= 1.6f,
                "inline header row matches the released title, details and status line heights");
        }
    }
    auto* knobs = child("classic-knob-columns");
    check(knobs != nullptr, "Classic columns have a content-sized region");
    if (!knobs) return;
    if (height == 800) check(knobs->ParentWindow->ScrollbarY, "test exercises a visible vertical scrollbar");
    const bool scroll = width < classic_column_width * dpi;
    check(knobs->ScrollbarX == scroll && (knobs->ScrollMax.x >= 1) == scroll,
        "only a viewport narrower than one control column scrolls horizontally");
    auto* columns = ImGui::TableFindByID(knobs->GetID("classic-control-columns"));
    check(columns && columns->ColumnsCount == (both_fit ? 2 : 1), "Rails stack only in a constrained viewport");
    if (columns) {
        check(std::abs(columns->Columns[0].WidthGiven - classic_column_width * dpi) <= 1.1f,
            "the left column keeps the released knob column width");
        const auto* rails = ImGui::TableFindByID(ImHashStr("daily-rail-controls", 0, columns->ID));
        const auto* limits = ImGui::TableFindByID(ImHashStr("classic-limits", 0, columns->ID));
        check(rails && limits && (both_fit ? rails->OuterRect.Min.x >= limits->OuterRect.Max.x :
            rails->OuterRect.Min.y >= limits->OuterRect.Max.y), "Rails appear beside or below Limits without overlap");
        check(rails && std::abs(rails->Columns[5].WorkMaxX - rails->OuterRect.Min.x - classic_column_width * dpi) <= 1.1f,
            "the rail table retains its full width");
    }
    check(knobs->ScrollMax.y < 1, "knob region fits its content without a second vertical scrollbar");
    const float settled_height = knobs->Size.y;
    frame(state, width, dpi, height);
    check(std::abs(knobs->Size.y - settled_height) < 1, "auto height settles without growing every frame");
    auto* curve = child("inline-vf-editor");
    check(curve && curve->Pos.y >= knobs->Pos.y + knobs->Size.y,
        "integrated curve stays below the content-sized knob region");
    int tables = 0; bool wrapped = false;
    auto& pool = ImGui::GetCurrentContext()->Tables;
    for (int n = 0; n < pool.GetBufSize(); ++n) {
        auto* t = pool.GetByIndex(n);
        if (t->OuterWindow != knobs || t->ColumnsCount != 6) continue;
        ++tables;
        const float right = knobs->InnerRect.Max.x + knobs->ScrollMax.x;
        check(t->Columns[5].WorkMaxX <= right + 1 && t->OuterRect.Max.x <= right + 1,
            "all knob cells are reachable within the viewport");
        // Released 1.9.1 runs stock CellPadding (4,2) inside a 754 px column, so
        // ImGui keeps the first five widths and narrows only the last column to fit.
        for (int col = 0; col < 5; ++col) {
            check(std::abs(t->Columns[col].WidthGiven - classic_knob_widths[col] * dpi) <= 1.1f,
                "ordinary and advanced tables retain released column widths at this DPI");
        }
        check(t->Columns[5].WidthGiven > 0 && t->Columns[5].WidthGiven <= classic_knob_widths[5] * dpi,
            "last knob column is narrowed, not dropped, by stock cell padding");
        check(t->Columns[5].WorkMaxX <= t->OuterRect.Min.x + classic_column_width * dpi + 1.1f,
            "knob tables stay inside the released column width");
        check(std::abs(t->CellSpacingX1 - 4 * dpi) <= 0.6f, "Classic tables use stock ImGui cell padding");
        if (t->RowPosY2 - t->RowPosY1 > 2 * 16 * dpi) wrapped = true;
    }
    // Clock offsets (core, memory and the per-domain rows in one table), Limits
    // (power, current, boost, fan) and Rails, as Python builds them.
    check(tables >= 3, "ordinary, domain, limits and rail tables share geometry");
    check(wrapped, "long adapter-derived labels increase row height rather than clipping");
    if (scroll && columns) {
        ImGui::SetScrollX(knobs, knobs->ScrollMax.x);
        frame(state, width, dpi, height);
        const auto* rails = ImGui::TableFindByID(ImHashStr("daily-rail-controls", 0, columns->ID));
        check(rails && rails->Columns[5].IsVisibleX && rails->Columns[5].WorkMaxX <= knobs->InnerRect.Max.x + 1,
            "scrolling to the right reveals the final rail action");
    }
    check(state.commands.empty(), "layout changes dispatch no backend commands");
    check(state.advanced_view.drafts.size() >= 2, "partial fixture retains independent domain and rail drafts");
}
// The elevated layout has the profile bar directly below the header.
// A non-elevated session adds an administrator reminder above that bar.
void gate_row(float dpi) {
    auto s = std::make_shared<SessionSnapshot>();
    s->generation = 4; s->data.connected = true; s->data.reset_controls_available = s->data.max_it_available = true;
    ControlState rail; rail.availability = Availability::available; rail.current = 5; rail.stock = 0; rail.detail = "fixture";
    s->data.rail_controls.push_back({{1, 2}, rail, 640.5, "alternate-msvdd-overvoltage"});
    s->data.rail_writable_known = true; s->data.rail_writable = true;
    s->data.rail_writer_evidence[1] = DC_RAILS_WRITER_RECOGNIZED;
    s->data.rail_controls.front().request_available = true;
    // An adapter whose mode states are read: risk score zero, so no banner.
    s->data.xoc_known = s->data.rail_mode_known = true;
    ViewState state; state.preview = false; state.presentation = Presentation::classic; state.live = s; state.controls_unlocked = true;
    state.app_actions.administrator = true;
    for (int n = 0; n < 3; ++n) frame(state, 1900 * dpi, dpi);
    auto* root = ImGui::FindWindowByName("Druta workspace");
    ImGuiTabBar* tabs = nullptr;
    auto& bars = ImGui::GetCurrentContext()->TabBars;
    for (int n = 0; n < bars.GetMapSize(); ++n) if (auto* bar = bars.TryGetMapData(n)) if (root && bar->ID == root->GetID("legacy-tabs")) tabs = bar;
    check(tabs != nullptr, "Classic tab bar is drawn in the workspace");
    // Header 36 + 88, profile row 22, gate row 28, and 4 px after each row.
    const float tabs_y = 186 * dpi;
    if (tabs) check(std::abs(tabs->BarRect.Min.y - tabs_y) <= 1.6f, "tabs sit directly below the profile and gate rows");
    // The risk banner sits above the profile and gate rows while the score is above
    // zero: one text item on a frame-height line, wrapped at s(sum(KNOB_COLS)) =
    // 720 px, pushing the row and tabs down by its wrapped height. XOC alone
    // gives 1.9.1's AMBER and XOC sentences, several lines at that width.
    s->data.xoc_enabled = true;
    for (int n = 0; n < 2; ++n) frame(state, 1900 * dpi, dpi);
    {
        const char* banner = "YELLOW (risk 1) - A software envelope has been removed. Requests still go through the driver, so the GPU's own "
            "reliability ceiling is still underneath you.  XOC: expanded voltage and clock ranges; current limits use the API ceilings. "
            "Supported GPUs also expose live extended power requests; the 1999 W software request cap does not raise firmware limits. "
            "Native policy limits can wrap at high requests.";
        ImGui::NewFrame(); ImGui::PushFont(nullptr, 16.0f);
        const float wrapped = ImGui::CalcTextSize(banner, nullptr, false, 720 * dpi).y;
        ImGui::PopFont(); ImGui::EndFrame();
        const float line = std::max(22 * dpi, wrapped + 3 * dpi) + 4 * dpi;
        check(wrapped >= 3 * 16 * dpi - 0.5f, "the banner text wraps onto several lines at 720 px");
        if (tabs) check(std::abs(tabs->BarRect.Min.y - (tabs_y + line)) <= 1.6f, "a risk banner wrapped at 720 px sits above the profile and gate rows");
    }
    s->data.xoc_enabled = false;
    for (int n = 0; n < 2; ++n) frame(state, 1900 * dpi, dpi);
    if (tabs) check(std::abs(tabs->BarRect.Min.y - tabs_y) <= 1.6f, "the banner goes with the score");
    // Both locked sessions show the read-only line below the controls.
    state.controls_unlocked = false;
    for (int n = 0; n < 2; ++n) frame(state, 1900 * dpi, dpi);
    const float locked_tabs_y = tabs_y + (16 + 4) * dpi;
    if (tabs) check(std::abs(tabs->BarRect.Min.y - locked_tabs_y) <= 1.6f,
        "the read-only line sits between the controls and the tabs");
    // At this width the elevation notice takes one text line and a restart
    // button, each followed by the normal item spacing.
    state.app_actions.administrator = false;
    for (int n = 0; n < 2; ++n) frame(state, 1900 * dpi, dpi);
    const float notice_height = (16 + 4 + 22 + 4) * dpi;
    if (tabs) check(std::abs(tabs->BarRect.Min.y - (locked_tabs_y + notice_height)) <= 1.6f,
        "the elevation notice and restart button shift the Classic rows down");
    // A maximised 1920 px window at 150%: the gate row wraps rather than run past the edge.
    for (int n = 0; n < 2; ++n) frame(state, 1904, dpi);
    check(root && root->ContentSize.x <= 1904, "the gate row stays inside a 1920 px screen");
    auto badge = rail_limit_badge(*s);
    check(badge.state == RailLimitBadge::State::ready && badge.text == "Rail limits: ready"
        && badge.detail == "Writer layout recognized for MSVDD. Apply checks the request readback. NVVDD unavailable.",
        "a second-rail-only adapter reports MSVDD ready and names the missing rail");
    const auto info = rail_limit_diagnostics(*s);
    check(info.find("\"MSVDD\"") != std::string::npos && info.find("640.5") != std::string::npos
        && info.find("NVVDD") != std::string::npos && info.find("\"available\": true") != std::string::npos,
        "Copy info carries the adapter's rail read and verdict");
    auto report = nlohmann::json::parse(info);
    check(report.at("last_headroom_apply").is_null() && report.at("cached_rail_getters").is_null(),
          "empty diagnostics distinguish a ready rail from a headroom attempt");
    auto attempt = std::make_shared<HeadroomApplyEvidence>();
    attempt->outcome = HeadroomApplyOutcome::no_set_issued;
    attempt->target_uv = 1093750;
    attempt->margin_mv = 25;
    attempt->detail = "Refusal with a \"quoted\" detail";
    attempt->last_writer_observations.push_back("rail packet size=972 layout=unknown");
    s->data.tuning.last_headroom_apply = attempt;
    check(rail_limit_badge(*s).detail.find("last NVVDD headroom attempt issued no write") != std::string::npos,
          "a readable rail can report that its most recent headroom attempt issued no write");
    auto& cache = s->data.rail_getter_cache.emplace();
    cache.diagnostics[DC_RAILS_CONTROL][0] = {1, 0x10AC8, 0, 1, 1};
    cache.diagnostics[DC_RAILS_ABS][1] = {1, 0x10AC8, -1, 0, 2};
    std::strcpy(s->data.identity.slot, "0000:04:00.0");
    report = nlohmann::json::parse(rail_limit_diagnostics(*s));
    const auto& apply = report.at("last_headroom_apply");
    const auto& getters = report.at("cached_rail_getters");
    check(report.at("adapter").at("slot") == "0000:04:00.0" && getters.at("VoltRailsCtlGet").at("0").at("version") == 0x10AC8 &&
          getters.at("VoltRailsAbs").at("1").at("status") == -1, "Copy info identifies the adapter and preserves cached getter outcomes");
    check(apply.at("outcome") == "no_set_issued" && apply.at("detail") == attempt->detail && apply.at("target_mv") == 1093.75 &&
          !report.at("headroom_cleanup_tracked").get<bool>() && apply.at("last_writer_observed_packets").at(0) == attempt->last_writer_observations[0],
          "Copy info keeps the last headroom attempt and its observed packet summaries after the hold is released");
    s->data.rail_writable = false;
    s->data.rail_controls.front().request_available = false;
    check(rail_limit_badge(*s).state == RailLimitBadge::State::readable, "a readable rail remains visible if the writer is unavailable");
    s->data.rail_writable_known = false;
    badge = rail_limit_badge(*s);
    check(badge.state == RailLimitBadge::State::readable && badge.detail.find("unverified") != std::string::npos,
        "a good read is independent of unestablished write capabilities");
    s->data.rail_writer_evidence[1] = DC_RAILS_WRITER_NO_MATCH;
    check(rail_limit_badge(*s).detail.find("no matching driver interface") != std::string::npos,
        "a previously unmatched writer leaves the rail read visible");
    s->data.rail_controls.front().state.availability = Availability::transient;
    check(rail_limit_badge(*s).state == RailLimitBadge::State::unavailable, "a stale base is not a fresh detection");
    s->opening = true;
    check(rail_limit_badge(*s).state == RailLimitBadge::State::checking, "an opening adapter is still being checked");
    s->opening = false; s->data.rail_controls.clear(); s->data.rail_writable_known = true; s->data.rail_writable = true;
    check(rail_limit_badge(*s).state == RailLimitBadge::State::unavailable, "no rail controls is never reported ready");
    check(state.commands.empty(), "gate row rendering dispatches nothing");
}
// Released 1.9.1 gate row spacers inside a horizontal group (8 px stock item
// spacing either side): 24 px after Unlock controls, 16 before Reset controls
// and 12 before Max it, with the 150 x 28 and 290 x 28 buttons. Measured by
// hit-testing the row, so the label widths of the test font do not matter.
void gate_row_spacing(float dpi) {
    auto s = std::make_shared<SessionSnapshot>();
    s->generation = 6; s->data.connected = true; s->data.reset_controls_available = s->data.max_it_available = true;
    s->data.xoc_known = s->data.rail_mode_known = s->data.rail_writable_known = true;
    ViewState state; state.preview = false; state.presentation = Presentation::classic; state.live = s; state.controls_unlocked = true;
    state.app_actions.administrator = true;
    for (int n = 0; n < 3; ++n) frame(state, 1900, dpi);
    auto* root = ImGui::FindWindowByName("Druta workspace");
    if (!root) { check(false, "workspace exists for the gate row scan"); return; }
    struct Span { float first = -1, last = -1; };
    const char* labels[]{"Unlock controls", "XOC", "Rail limits", "Reset controls", "Max it  (fan + power + volts + curve)"};
    Span spans[5];
    auto& io = ImGui::GetIO();
    io.AddMousePosEvent(100 * dpi, (128 + 10) * dpi);
    frame(state, 1900, dpi);
    check(ImGui::GetCurrentContext()->HoveredId == root->GetID("##classic-profile"),
        "the profile selector is on its own row above the Reset controls and Max it row");
    const float y = (128 + 26 + 10) * dpi;
    for (float x = 0; x < 1000 * dpi; x += 1) {
        io.AddMousePosEvent(x, y); frame(state, 1900, dpi);
        const ImGuiID hovered = ImGui::GetCurrentContext()->HoveredId;
        for (int i = 0; i < 5; ++i) if (hovered && hovered == root->GetID(labels[i])) {
            if (spans[i].first < 0) spans[i].first = x;
            spans[i].last = x;
        }
    }
    bool found = true;
    for (const auto& span : spans) found = found && span.first >= 0;
    check(found, "every gate row item is hit on the row");
    if (!found) { io.AddMousePosEvent(-FLT_MAX, -FLT_MAX); frame(state, 1900, dpi); return; }
    // 1.9.1's Unlock and Max it tooltips, shown while the item is hovered.
    const auto hover_text = [&](float x) {
        io.AddMousePosEvent(x, y); ImGui::GetIO().DisplaySize = {1900, 1400}; ImGui::GetStyle().FontScaleDpi = dpi;
        ImGui::NewFrame(); ImGui::LogToBuffer(0); draw(state);
        std::string text = ImGui::GetCurrentContext()->LogBuffer.c_str(); ImGui::LogFinish(); ImGui::Render(); return text;
    };
    auto text = hover_text((spans[0].first + spans[0].last) / 2);
    check(text.find("Writes are enabled while this is ticked; untick for read-only.") != std::string::npos
        && text.find("I2C changes can persist through a reboot: use Reset or power off.") != std::string::npos,
        "Unlock controls carries 1.9.1's tooltip");
    text = hover_text((spans[4].first + spans[4].last) / 2);
    check(text.find("The four things done by hand at the start of every") != std::string::npos
        && text.find("Undo last write puts them back.") != std::string::npos
        && text.find("UNDO RELEASES THE HOLD FIRST.") != std::string::npos,
        "Max it carries 1.9.1's tooltip, worded for native Undo and hold release");
    io.AddMousePosEvent(-FLT_MAX, -FLT_MAX); frame(state, 1900, dpi);
    const auto gap = [&](int a, int b) { return spans[b].first - (spans[a].last + 1); };
    const auto width = [&](int i) { return spans[i].last + 1 - spans[i].first; };
    check(std::abs(gap(0, 1) - 40 * dpi) <= 1.6f, "Unlock controls is followed by 1.9.1's 24 px spacer");
    check(std::abs(gap(2, 3) - 32 * dpi) <= 1.6f, "Reset controls follows a 16 px spacer at this DPI");
    check(std::abs(gap(3, 4) - 28 * dpi) <= 1.6f, "Max it follows a 12 px spacer");
    check(std::abs(width(3) - 150 * dpi) <= 1.6f && std::abs(width(4) - 290 * dpi) <= 1.6f, "Reset and Max it keep 1.9.1's widths");
    check(state.commands.empty(), "hovering the gate row dispatches nothing");
}
void default_window_placement() {
    const auto a = classic_default_window_placement(1, 2560, 1440, 16);
    check(a.width == 1562 && a.height == 1300 && a.x == 100 && a.y == 100, "96 DPI fits both columns plus the measured frame");
    const auto b = classic_default_window_placement(1, 1366, 768, 16);
    check(b.width == 1366 && b.height == 698 && b.x == 0 && b.y == 70,
        "a short screen keeps 70 px free below the height, and the width and position on screen");
    const auto c = classic_default_window_placement(1.5f, 3840, 2160, 24);
    check(c.width == 2343 && c.height == 1950 && c.x == 100 && c.y == 100, "the size scales with the display and keeps its initial position");
    const auto d = classic_default_window_placement(1, 1024, 600, 16);
    check(d.width == 1024 && d.height == 600 && d.x == 0 && d.y == 0, "the 600 px floor never exceeds the screen");
    const auto e = classic_default_window_placement(1.25f, 0, 0, 20);
    check(e.width == 1953 && e.height == 1625 && e.x == 100 && e.y == 100, "an unreadable screen size leaves the scaled default");
}

void focused_window_placement() {
    // At 125%, the 1280 x 800 logical default occupies 1600 x 1000 client pixels.
    const RECT current{-1650, 45, -343, 908};
    const SIZE current_client{1280, 800};
    const RECT resized = client_window_rect(current, current_client, initial_client_pixels({}, 1.25f));
    check(resized.left == -1650 && resized.top == 45 && resized.right == -23 && resized.bottom == 1108,
        "a larger client keeps the window origin and both measured frame dimensions");
    const auto explicit_width = initial_client_pixels({1024, 0}, 1.5f);
    const auto explicit_height = initial_client_pixels({0, 768}, 2);
    check(explicit_width.cx == 1024 && explicit_width.cy == 1200 &&
          explicit_height.cx == 2560 && explicit_height.cy == 768,
          "only unspecified client dimensions follow display scaling");

    const RECT work{-1920, -120, 0, 960};
    const RECT positioned = fit_window_to_work_area(resized, work);
    check(positioned.left == -1650 && positioned.top == -103 && positioned.right == -23 && positioned.bottom == 960,
        "a scaled window that fits moves above the bottom work-area edge without shrinking");

    const RECT manual{-1410, -60, -330, 660};
    const RECT unchanged = fit_window_to_work_area(manual, work);
    check(unchanged.left == manual.left && unchanged.top == manual.top &&
        unchanged.right == manual.right && unchanged.bottom == manual.bottom,
        "an in-bounds window keeps its manually selected size and position");

    const RECT oversized{-1700, 210, 250, 1340};
    const RECT fit_width = fit_window_to_work_area(oversized, work, true, false);
    check(fit_width.left == -1920 && fit_width.right == 0 && fit_width.top == -120 && fit_width.bottom == 1010,
        "fitting width keeps the explicit height and pins it to the top of the work area");

    const RECT fit_height = fit_window_to_work_area(oversized, work, false, true);
    check(fit_height.left == -1920 && fit_height.right == 30 && fit_height.top == -120 && fit_height.bottom == 960,
        "fitting height keeps the explicit width and pins it to the left of the work area");

    const RECT fit_both = fit_window_to_work_area(oversized, work);
    check(fit_both.left == work.left && fit_both.top == work.top &&
        fit_both.right == work.right && fit_both.bottom == work.bottom,
        "a default window larger than the work area fits both dimensions on a negative-origin monitor");
}
void shrinking_readonly_text() {
    const auto draw = [](const std::string& text) {
        ImGui::NewFrame(); ImGui::SetNextWindowSize({400, 300}); ImGui::Begin("readonly-host");
        readonly_text_box("##box", text, {-1, 100}); ImGui::End(); ImGui::Render();
    };
    std::string lines; for (int i = 0; i < 80; ++i) lines += "a line of the log\n";
    draw(lines);
    const ImGuiID id = ImGui::FindWindowByName("readonly-host")->GetID("##box");
    ImGui::ActivateItemByID(id); draw(lines); draw(lines);
    auto* text = ImGui::GetInputTextState(id);
    check(text && ImGui::GetActiveID() == id && text->TextLen == static_cast<int>(lines.size()), "the read-only box is active");
    ImGuiWindow* box = nullptr;
    for (auto* w : ImGui::GetCurrentContext()->Windows) if (w->ChildId == id) box = w;
    check(box != nullptr, "the read-only box has its own window");
    if (!text || !box) return;
    text->SetSelection(0, text->TextLen);
    // Its scrollbar is dragged while the text gets shorter.
    const ImVec2 grab = ImGui::GetWindowScrollbarRect(box, ImGuiAxis_Y).Min;
    ImGui::GetIO().AddMousePosEvent(grab.x + 4, grab.y + 4); draw(lines);
    ImGui::GetIO().AddMouseButtonEvent(0, true); draw(lines);
    check(ImGui::GetActiveID() == ImGui::GetWindowScrollbarID(box, ImGuiAxis_Y), "the box's scrollbar is held");
    draw("short");
    check(text->TextLen <= 5 && text->GetSelectionEnd() <= 5, "a shorter text is not read past its end");
    ImGui::GetIO().AddMouseButtonEvent(0, false); ImGui::ClearActiveID(); draw("short");
}
}
int main() {
    ImGui::CreateContext(); ImPlot::CreateContext();
    auto& io = ImGui::GetIO(); io.IniFilename = nullptr; io.DeltaTime = 1.0f / 60;
    ImFontConfig config; config.SizePixels = 18; io.Fonts->AddFontDefault(&config);
    unsigned char* pixels = nullptr; int width = 0, height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    // No host fonts: exercising fallback is intentional.
    layout(1900, 1, true); layout(1024, 1, false); layout(1900, 1.5f, false);
    layout(640, 1, false);
    layout(1545, 1, false, 800);
    for (float dpi : {1.0f, 1.25f, 1.5f})
        layout(float(classic_minimum_client_width(dpi)), dpi, true, 800);
    apply_theme(1);
    gate_row(1); gate_row(1.5f); gate_row_spacing(1); gate_row_spacing(1.5f); default_window_placement();
    focused_window_placement(); shrinking_readonly_text();
    ImPlot::DestroyContext(); ImGui::DestroyContext();
    std::printf("UI geometry: %d failures\n", failures);
    return failures ? 1 : 0;
}
