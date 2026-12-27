// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "editor.h"

namespace druta::ui::overrides {

// The caller runs these on its backend thread and hands the result back on the rendering
// thread: refresh -> Editor::set_data(read_editor()), prepare -> set_prepared(prepare()),
// apply and restore -> launch_helper(), then close Druta. A failure goes to set_error().
// draw_editor() has already called Editor::begin() when it calls one of them.
struct EditorActions {
    std::function<void()> refresh;
    std::function<void(Json edit)> prepare;
    std::function<void(Json receipt)> apply, restore;
    bool administrator = false;  // of this process; Apply and Restore need it
    bool unlocked = false;       // "Unlock controls"
    bool busy = false;           // another operation of the application is running
    std::string last_recovery;   // the message of the last recovery result of this GPU, or empty
};

void draw_editor(Editor& editor, EditorActions& actions);

}  // namespace druta::ui::overrides
