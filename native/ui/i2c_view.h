/* Druta - Copyright (C) 2026 Thermetery Technology Co Limited
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <filesystem>
namespace druta::ui {
struct ViewState;
// Where the NCT3933U display choice is remembered. Unset: for this connection only.
void set_nct3933_display_file(std::filesystem::path);
void draw_i2c_gate(ViewState& state);
void draw_i2c_panel(ViewState& state);
}
