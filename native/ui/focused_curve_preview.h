// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "session.h"
#include "translations.h"
#include "ui_view.h"
#include "implot.h"
#include <algorithm>
#include <cmath>

namespace druta::ui {

// The editor owns selection, gestures and drafts. This plot only reads the
// current adapter's snapshot and, when it still matches, its local draft.
inline void focused_curve_preview(const ViewState& state, float height) {
    const auto* s = state.live.get();
    const auto& editor = state.curve_draft;
    if (!s || state.preview || s->opening || !s->data.connected || !s->curve_revision ||
        s->curve_stale || s->data.curve.empty() || !s->data.curve_error.empty()) {
        ImGui::TextDisabled("%s", s && s->opening ? tr("Opening adapter...") : tr("Curve read unavailable"));
        return;
    }
    const auto& points = s->data.curve;
    const bool staged = editor.generation() == s->generation && editor.can_apply();
    double left = points.front().volt_mv, right = left;
    double low = points.front().freq_mhz, high = low;
    const auto include = [&](const std::vector<dc_vf_point>& series) {
        for (const auto& p : series) {
            if (!std::isfinite(p.volt_mv) || !std::isfinite(p.freq_mhz)) return false;
            left = std::min(left, p.volt_mv); right = std::max(right, p.volt_mv);
            low = std::min(low, p.freq_mhz); high = std::max(high, p.freq_mhz);
        }
        return true;
    };
    if (!include(points) || (staged && !include(editor.draft()))) {
        ImGui::TextDisabled("%s", tr("Curve read unavailable"));
        return;
    }

    // Explicit bounds prevent one frame of the previous GPU's axis ranges.
    const double dx = std::max(1.0, (right - left) * 0.025);
    const double dy = std::max(1.0, (high - low) * 0.09);
    const float scale = ImGui::GetFontSize() / 18.0f;
    const auto flags = ImPlotFlags_NoInputs | ImPlotFlags_NoFrame | ImPlotFlags_NoMenus |
        ImPlotFlags_NoMouseText | ImPlotFlags_NoBoxSelect | (staged ? 0 : ImPlotFlags_NoLegend);
    ImPlot::PushStyleVar(ImPlotStyleVar_PlotPadding, ImVec2(4 * scale, 6 * scale));
    ImPlot::PushStyleColor(ImPlotCol_PlotBg, ImVec4(0, 0, 0, 0.08f));
    ImPlot::PushStyleColor(ImPlotCol_AxisGrid, ImVec4(0.56f, 0.66f, 0.78f, 0.18f));
    ImPlot::PushStyleColor(ImPlotCol_AxisText, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    if (ImPlot::BeginPlot("##focused_curve_preview", ImVec2(-1, height), flags)) {
        const auto axis = ImPlotAxisFlags_NoTickMarks | ImPlotAxisFlags_NoHighlight;
        ImPlot::SetupAxes("mV", "MHz", axis, axis);
        ImPlot::SetupAxesLimits(left - dx, right + dx, low - dy, high + dy, ImPlotCond_Always);
        if (staged)
            ImPlot::SetupLegend(ImPlotLocation_NorthWest, ImPlotLegendFlags_Horizontal |
                ImPlotLegendFlags_NoButtons | ImPlotLegendFlags_NoHighlightItem | ImPlotLegendFlags_NoMenus);
        const auto line = [&](const char* name, const std::vector<dc_vf_point>& series, ImVec4 color, bool fill) {
            ImPlotSpec spec;
            spec.Stride = sizeof(dc_vf_point);
            spec.LineColor = color;
            spec.LineWeight = 2 * scale;
            if (fill) {
                spec.Flags = ImPlotLineFlags_Shaded;
                spec.FillColor = color;
                spec.FillAlpha = 0.12f;
            }
            if (series.size() == 1) spec.Marker = ImPlotMarker_Circle;
            ImPlot::PlotLine(name, &series.front().volt_mv, &series.front().freq_mhz,
                             static_cast<int>(series.size()), spec);
        };
        line(tr("Current"), points, ImVec4(0.29f, 0.81f, 0.70f, 1), true);
        if (staged) line(tr("Draft"), editor.draft(), ImVec4(0.96f, 0.72f, 0.37f, 1), false);
        ImPlot::EndPlot();
    }
    ImPlot::PopStyleColor(3);
    ImPlot::PopStyleVar();
}
}
