// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "safety_fixture.h"
#include "session.h"
#include "session_journal.h"
using namespace safety;
namespace {
constexpr std::uint32_t critical = ENDSESSION_CRITICAL;
struct Bench {
    Folder folder;
    Processes processes;
    std::string boot = "boot-1";
    std::filesystem::path file = folder.path / "Druta" / "native-session.json";
    // A window: its process starts, and the journal it would use.
    SessionJournal window(std::uint32_t pid) {
        processes.run(pid, 5000 + pid);
        return {file, processes.as(pid), [this] { if (boot.empty()) throw std::runtime_error("no boot evidence"); return boot; }};
    }
    std::size_t entries() const { return ProfileJson::parse(text(file))["sessions"].size(); }
    // One session from start to a normal end.
    void normal(std::uint32_t pid) { auto w = window(pid); w.begin(false); w.close(true); processes.end(pid); }
};
bool blocked(const std::string& reason, const char* text) { return reason.find(text) != std::string::npos; }
constexpr const char* unclean = "did not exit normally";

void normal_and_missing() {
    Bench b;
    // Nothing recorded yet: the unattended start is held back once, and leaves a record.
    auto first = b.window(1);
    CHECK(blocked(first.begin(true), unclean) && b.entries() == 1);
    first.close(true); b.processes.end(1);
    CHECK(b.entries() == 0);
    auto same_boot = b.window(2);
    CHECK(blocked(same_boot.begin(true), unclean));
    same_boot.close(true); b.processes.end(2);
    b.boot = "boot-2";
    auto next = b.window(3);
    CHECK(next.begin(true).empty());
    next.close(true); b.processes.end(3);
    CHECK((b.normal(4), b.window(5).begin(true).empty()));
}
void crash() {
    Bench b;
    b.normal(1); b.boot = "boot-2";
    b.window(2).begin(false); b.processes.end(2);  // ends without a word
    // Reopening and closing Druta does not lift the block within that boot.
    auto reopened = b.window(3);
    CHECK(blocked(reopened.begin(false), unclean));
    reopened.close(true); b.processes.end(3);
    CHECK(blocked(b.window(4).begin(true), unclean));
    Bench c;
    c.normal(1);
    c.window(2).begin(false); c.processes.end(2);
    c.boot = "boot-2";
    auto sign_in = c.window(3);
    CHECK(blocked(sign_in.begin(true), unclean));  // the crash was before this boot
    sign_in.close(true); c.processes.end(3);
    c.boot = "boot-3";
    CHECK(c.window(4).begin(true).empty());
    // The PID of a crashed session now belongs to another process.
    Bench d;
    d.normal(1); d.window(2).begin(false);
    d.processes.run(2, 99999);
    CHECK(blocked(d.window(3).begin(true), unclean));
    // Without a boot to block, the evidence is kept for the next start.
    Bench e;
    e.normal(1); e.window(2).begin(false); e.processes.end(2);
    e.boot.clear();
    auto unknown = e.window(3);
    CHECK(blocked(unknown.begin(false), unclean));
    unknown.close(true); e.processes.end(3);
    CHECK(e.entries() == 1);
    e.boot = "boot-2";
    CHECK(blocked(e.window(4).begin(true), unclean) && e.entries() == 1);
}
void several_windows() {
    Bench b;
    b.normal(1); b.boot = "boot-2";
    auto a = b.window(2), c = b.window(3);
    CHECK(a.begin(false).empty() && c.begin(false).empty() && b.entries() == 2);
    CHECK(!a.other_window() && c.other_window() && blocked(b.window(4).begin(true), "another Druta window"));
    b.processes.end(4);
    b.processes.end(3);          // one crashes
    a.close(true); b.processes.end(2);  // the other's normal end does not hide it
    CHECK(b.entries() >= 1);
    b.boot = "boot-3";
    CHECK(blocked(b.window(5).begin(true), unclean));
}
void windows_shutdown() {
    const auto after = [](bool confirmed, std::uint32_t flags, bool idle, bool closed) {
        Bench b;
        b.normal(1);
        auto w = b.window(2);
        w.begin(false);
        w.end_session(confirmed, flags, idle);
        if (closed) w.close(true);
        b.processes.end(2);
        b.boot = "boot-2";
        return b.window(3).begin(true).empty();
    };
    CHECK(after(true, 0, true, false) && after(true, ENDSESSION_LOGOFF, true, true));
    CHECK(!after(false, 0, true, false) && after(false, 0, true, true));  // cancelled, then closed by the user
    CHECK(!after(true, critical, true, true) && !after(true, 0, false, true));
}
void files() {
    Bench b;
    b.normal(1);
    put(b.file, "{\"version\":1,\"sessions\":7}");
    auto damaged = b.window(2);
    CHECK(blocked(damaged.begin(true), unclean) && b.entries() == 1);
    damaged.close(false);
    CHECK(b.entries() == 1);
    b.processes.end(2);
    // A journal that cannot be opened: nothing loads unattended, and it is left alone.
    const auto kept = text(b.file);
    {
        const Held held(b.file);
        auto w = b.window(3);
        CHECK(blocked(w.begin(true), "startup loading disabled"));
        w.close(true);
    }
    CHECK(text(b.file) == kept);
}
void idle_sessions() {
    SessionSnapshot s;
    CHECK(session_idle(s));
    const auto busy = [&](auto change) { auto other = s; change(other); return !session_idle(other); };
    CHECK(busy([](auto& x) { x.busy = true; }) && busy([](auto& x) { x.data.tuning.owned = true; }));
    CHECK(busy([](auto& x) { x.data.tuning.recovery = true; }) && busy([](auto& x) { x.data.i2c.status.owned = true; }));
    CHECK(busy([](auto& x) { x.data.i2c.clock_owned = true; }) && busy([](auto& x) { x.data.frequency.ownership.recovery = true; }));
}
}
int main() {
    normal_and_missing(); crash(); several_windows(); windows_shutdown(); files(); idle_sessions();
    std::puts("session journal: ok");
}
