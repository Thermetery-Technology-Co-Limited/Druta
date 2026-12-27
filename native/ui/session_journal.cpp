// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "session_journal.h"
#include "session.h"
#include <windows.h>
#include <stdexcept>

namespace druta::ui {
namespace {
constexpr const char* unclean = "the previous Druta session did not exit normally (or its shutdown record is missing)";
// Held for one read and write only; every window shares the file.
class JournalLock {
    HANDLE file_ = INVALID_HANDLE_VALUE;
public:
    explicit JournalLock(const std::filesystem::path& journal) {
        std::error_code ignored;
        std::filesystem::create_directories(journal.parent_path(), ignored);
        auto path = journal;
        path.replace_extension(L".lock");
        for (int attempt = 0; attempt < 100; ++attempt) {
            file_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file_ != INVALID_HANDLE_VALUE) return;
            if (GetLastError() != ERROR_SHARING_VIOLATION) break;
            Sleep(20);
        }
        throw std::runtime_error("the Druta session journal is in use or cannot be opened");
    }
    ~JournalLock() { CloseHandle(file_); }
    JournalLock(const JournalLock&) = delete;
    JournalLock& operator=(const JournalLock&) = delete;
};
bool valid(const ProfileJson& journal) {
    const auto text = [&](const char* key) { return !journal.contains(key) || journal[key].is_string(); };
    return journal.value("version", ProfileJson{}) == 1 && journal.contains("sessions") && journal["sessions"].is_array() &&
        text("blocked_boot") && text("reason");
}
ProfileJson empty_journal() { return {{"version", 1}, {"sessions", ProfileJson::array()}}; }
}

std::string SessionJournal::begin(bool automatic) {
    try {
        const JournalLock lock(file_);
        bool evidence = false;
        ProfileJson journal;
        // One that cannot be read now is left alone: begin fails, and nothing loads unattended.
        // One with other content has lost its record, exactly like a missing one.
        try { journal = read_state_file(file_).value_or(ProfileJson::object()); }
        catch (const InvalidStateFile&) {}
        if (!valid(journal)) { journal = empty_journal(); evidence = true; }
        auto alive = ProfileJson::array(), ended = ProfileJson::array();
        for (const auto& session : journal["sessions"]) {
            const auto state = owner_state(session, processes_);
            if (state == OwnerState::dead) ended.push_back(session);
            else if (state == OwnerState::alive) alive.push_back(session);
        }
        other_window_ = !alive.empty();
        evidence = evidence || !ended.empty();
        std::string reason, boot;
        if (evidence || automatic) try { boot = boot_(); } catch (const std::exception&) {}
        if (evidence) {
            reason = unclean;
            // Without a boot to block, the dead entries stay as the evidence.
            if (boot.empty()) for (const auto& session : ended) alive.push_back(session);
            else { journal["blocked_boot"] = boot; journal["reason"] = reason; }
        } else if (automatic && !boot.empty() && journal.value("blocked_boot", std::string{}) == boot) {
            reason = journal.value("reason", std::string{});
            if (reason.empty()) reason = "startup is blocked for this boot";
        }
        if (automatic && reason.empty() && other_window_) reason = "another Druta window is already open";
        alive.push_back(current_owner(processes_));
        journal["sessions"] = std::move(alive);
        write_state_file(file_, journal.dump(2));
        entered_ = true;
        return reason;
    } catch (const std::exception& error) {
        return std::string("startup loading disabled: ") + error.what();
    }
}
void SessionJournal::leave() {
    if (!entered_) return;
    const JournalLock lock(file_);
    auto journal = read_state_file(file_).value_or(ProfileJson::object());
    if (!valid(journal)) return;
    auto others = ProfileJson::array();
    for (const auto& session : journal["sessions"])
        if (owner_state(session, processes_) != OwnerState::self) others.push_back(session);
    journal["sessions"] = std::move(others);
    write_state_file(file_, journal.dump(2));
    entered_ = false;
}
void SessionJournal::end_session(bool confirmed, std::uint32_t flags, bool idle) {
    if (!confirmed) return;
    // The window's own close follows and must not turn a forced end into a normal one.
    if (!idle || (flags & ENDSESSION_CRITICAL)) failed_ = true;
    close(true);
}
void SessionJournal::close(bool clean) {
    if (!clean || failed_) return;
    // A journal that cannot be written keeps this session's entry, which then counts as a crash.
    try { leave(); } catch (const std::exception&) {}
}
bool session_idle(const SessionSnapshot& s) {
    const auto& data = s.data;
    return !s.busy && !data.tuning.maintenance_needed() && !s.tuning_ownership_uncertain && !data.frequency.ownership.needs_cleanup() &&
        !s.frequency_ownership_uncertain && !s.auxiliary_cleanup_pending && !s.timing_exit_pending && !data.i2c.clock_owned &&
        !data.i2c.status.owned && !data.i2c.status.recovery_pending && !s.i2c_ownership_uncertain;
}
}
