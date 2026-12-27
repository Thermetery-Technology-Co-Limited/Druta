// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "process_owner.h"
#include <functional>
#include <string>

namespace druta::ui {
struct SessionSnapshot;

// Remembers whether earlier Druta sessions ended normally, so a tune that may have taken the
// PC down is not loaded again unattended. Every window is an entry of its own: it removes only
// itself, and only after a normal end. An entry whose process is gone is the crash evidence.
class SessionJournal {
public:
    // `boot`: an identity of this Windows boot; throws or returns empty when it cannot be told.
    SessionJournal(std::filesystem::path file, ProcessQueries processes, std::function<std::string()> boot)
        : file_(std::move(file)), processes_(std::move(processes)), boot_(std::move(boot)) {}
    // Enters this window. Returns why the unattended sign-in profile must not be loaded now, or
    // nothing. Evidence blocks the whole boot in which it was found, also after a clean restart.
    std::string begin(bool automatic);
    bool other_window() const { return other_window_; }  // one was open when this one began
    // WM_ENDSESSION. Only a confirmed, unforced end of an idle session is a normal one.
    void end_session(bool confirmed, std::uint32_t flags, bool idle);
    void close(bool clean);
private:
    void leave();
    std::filesystem::path file_;
    ProcessQueries processes_;
    std::function<std::string()> boot_;
    bool entered_ = false, failed_ = false, other_window_ = false;
};
// Nothing is running or held that the user would want to have been restored.
bool session_idle(const SessionSnapshot&);
}
