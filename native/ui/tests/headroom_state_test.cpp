// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "app_actions.h"
#include "headroom_state.h"
#include "safety_fixture.h"
#include "tuning_actions.h"
#include <functional>
#include <stdexcept>
using namespace safety;
using State = HeadroomMarkerStatus::State;
using Found = HeadroomMarkers::State;
namespace {
const std::string uuid = "GPU-1234:5/6";
constexpr const char* file_name = "GPU-1234_5_6.json";

struct Bench {
    Folder folder;
    Processes processes;
    Bench() { processes.run(10, 5000); processes.run(20, 6000); }
    std::shared_ptr<HeadroomMarkers> markers(std::uint32_t self) { return std::make_shared<HeadroomMarkers>(folder.path / "active", processes.as(self)); }
    std::filesystem::path file() const { return folder.path / "active" / file_name; }
};
HeadroomRaise raise(std::int64_t overvoltage = 31000) {
    HeadroomRaise r;
    r.rail = 0; r.hold_mv = 1093.75; r.margin_mv = 25; r.ceiling_mv = 1118.75;
    r.written_uv[2] = overvoltage; r.prior_uv[2] = 6000;
    return r;
}
dc_rails_limit_set limits(double overvoltage_mv, std::uint32_t present = 1) {
    dc_rails_limit_set set{};
    set.size = sizeof(set); set.present = present; set.rails[0].fields[2] = overvoltage_mv;
    return set;
}
HeadroomWatch::LimitReader reads(const dc_rails_limit_set& set) { return [set](auto& out) { out = set; return true; }; }
const HeadroomWatch::LimitReader unreadable = [](auto&) { return false; };

void owners() {
    Bench b;
    const auto me = b.processes.as(10);
    const auto is = [&](const char* json) { return owner_state(ProfileJson::parse(json), me); };
    CHECK(is(R"({"pid":10,"created":5000})") == OwnerState::self);
    CHECK(is(R"({"pid":20,"created":6000})") == OwnerState::alive);
    CHECK(is(R"({"pid":20,"created":6001})") == OwnerState::dead);  // the PID was reused
    CHECK(is(R"({"pid":30,"created":6000})") == OwnerState::dead);
    CHECK(is(R"({"pid":20,"created":null})") == OwnerState::alive);
    for (const auto* malformed : {"null", "7", "{}", R"({"pid":"20"})", R"({"pid":true})", R"({"pid":20.0})", R"({"pid":-1})", R"({"pid":4294967316,"created":6000})"})
        CHECK(is(malformed) == OwnerState::dead);
    b.processes.deny(20);
    CHECK(is(R"({"pid":20,"created":6000})") == OwnerState::alive);
    CHECK(is(R"({"pid":20,"created":999})") == OwnerState::dead);   // from before this boot
    CHECK(is(R"({"pid":20,"created":"unknown"})") == OwnerState::alive);
    // A readable creation time decides, even when the clock now says it was before the boot.
    b.processes.run(20, 6000); b.processes.boot = 9000;
    CHECK(is(R"({"pid":20,"created":6000})") == OwnerState::alive);
    // This process, asked for real.
    const auto real = windows_processes();
    CHECK(owner_state(current_owner(real), real) == OwnerState::self);
    CHECK(real.start(GetCurrentProcessId()).ticks > real.boot_ticks() && real.start(0).state == Start::gone);
}
void marker_files() {
    Bench b;
    const auto mine = b.markers(10), other = b.markers(20);
    CHECK(mine->read(uuid).state == Found::missing && mine->clear(uuid).ok);
    CHECK(mine->mark(uuid, raise()).ok);
    const auto written = ProfileJson::parse(text(b.file()));
    CHECK(written == ProfileJson::parse(R"({"version":2,"owner":{"pid":10,"created":5000},"rail":0,"hold_mv":1093.75,"margin_mv":25.0,
        "ceiling_mv":1118.75,"written_uv":{"overvoltage":31000},"prior_uv":{"overvoltage":6000}})"));
    // Its own marker follows a new plan; nobody else's is touched, alive or not.
    CHECK(mine->mark(uuid, raise(33000)).ok && mine->read(uuid).raise.written_uv[2] == 33000);
    const auto kept = text(b.file());
    CHECK(!other->mark(uuid, raise()).ok && other->clear(uuid).ok && text(b.file()) == kept);
    const auto owner = other->read(uuid).owner;
    CHECK(other->clear(uuid, &owner).ok && text(b.file()) == kept);  // judged, but its owner runs
    b.processes.end(10);
    CHECK(!other->mark(uuid, raise()).ok && other->clear(uuid).ok && text(b.file()) == kept);
    const ProfileJson someone_else{{"pid", 10}, {"created", 1}};
    CHECK(other->clear(uuid, &someone_else).ok && text(b.file()) == kept);
    CHECK(other->clear(uuid, &owner).ok && !std::filesystem::exists(b.file()));

    // Version 1 had no owner. Unknown content is neither replaced nor deleted.
    put(b.file(), R"({"version":1,"rail":1,"written_uv":{"vmin":5},"prior_uv":{"vmin":4}})");
    CHECK(other->read(uuid).state == Found::ok && other->owner(other->read(uuid)) == OwnerState::dead);
    for (const std::string bad : {"", "{", "[]", "\xEF\xBB\xBF{}", "{\"rail\":0}",
            R"({"version":3,"rail":0,"written_uv":{"vmin":5},"prior_uv":{"vmin":4}})",
            R"({"rail":0,"written_uv":{"vmin":5},"prior_uv":{"overvoltage":4}})",
            R"({"rail":0,"written_uv":{"other":5},"prior_uv":{"other":4}})",
            R"({"rail":0,"written_uv":{"vmin":5.5},"prior_uv":{"vmin":4}})",
            R"({"rail":0,"written_uv":{},"prior_uv":{}})"}) {
        put(b.file(), bad);
        const auto found = other->read(uuid);
        CHECK(found.state == Found::unreadable);
        CHECK(!other->mark(uuid, raise()).ok && !other->clear(uuid).ok && !other->clear(uuid, &found.owner).ok && text(b.file()) == bad);
    }
}
void two_windows_race() {
    // The other window's marker appears after this one looked and before it writes.
    Bench b;
    const auto path = b.file();
    bool appeared = false;
    write_state_file(path, "first", true, &appeared);
    CHECK(!appeared && text(path) == "first");
    bool refused = false;
    try { write_state_file(path, "second", true, &appeared); } catch (const std::runtime_error&) { refused = true; }
    CHECK(refused && appeared && text(path) == "first");
    CHECK(std::distance(std::filesystem::directory_iterator(path.parent_path()), {}) == 1);
    std::filesystem::remove(path);
    auto late = b.processes.as(10);
    const auto start = late.start;
    bool raced = false;
    late.start = [&](std::uint32_t pid) {
        if (!raced) { raced = true; put(path, "their marker"); }
        return start(pid);
    };
    HeadroomMarkers racing(b.folder.path / "active", late);
    const auto result = racing.mark(uuid, raise());
    CHECK(raced && !result.ok && result.message.find("at the same moment") != std::string::npos && text(path) == "their marker");
}
void comparisons() {
    CHECK(!still_raised(raise(), nullptr));
    auto now = limits(31);
    CHECK(still_raised(raise(), &now) == true);
    now = limits(31.0004);
    CHECK(still_raised(raise(), &now) == true);
    now = limits(6);
    CHECK(still_raised(raise(), &now) == false);
    now = limits(31, 2);
    CHECK(!still_raised(raise(), &now));  // a partial read is not evidence
    now = limits(std::numeric_limits<double>::quiet_NaN());
    CHECK(!still_raised(raise(), &now));
    auto r = raise(); r.rail = 5;
    now = limits(31, 3);
    CHECK(!still_raised(r, &now));
    CHECK(raise().without(0, 2, 31000) == 6000 && raise().without(0, 2, 31001) == 31001 && raise().without(1, 2, 31000) == 31000);
}
void previous_session() {
    Bench b;
    CHECK(b.markers(20)->mark(uuid, raise()).ok);
    b.processes.end(20);
    auto markers = b.markers(10);
    HeadroomWatch watch(markers, uuid);
    CHECK(watch.status.state == State::unchecked && watch.status.open());
    auto before = watch.status;
    watch.check(unreadable);
    CHECK(watch.status.state == State::unjudged && watch.status.open() && watch.status.outside() && std::filesystem::exists(b.file()));
    CHECK(headroom_marker_notes(before, watch.status, true).size() == 1);
    CHECK(watch.blocker().find("has not been judged yet") != std::string::npos);
    CHECK(!watch.before_raise(raise(40000)) && watch.status.problem.find("left in place") != std::string::npos);
    before = watch.status;
    watch.check(reads(limits(31)));
    CHECK(watch.status.state == State::raised && watch.status.raise.fields() == "overvoltage");
    CHECK(headroom_marker_notes(before, watch.status, true)[0].second.find("still raised") != std::string::npos);
    CHECK(watch.blocker().find("answer that dialog") != std::string::npos);
    // The values went away while the question was open.
    before = watch.status;
    watch.check(reads(limits(6)));
    CHECK(watch.status.state == State::clear && !std::filesystem::exists(b.file()) && watch.blocker().empty());
    CHECK(headroom_marker_notes(before, watch.status, true)[0].first);

    // Kept by the user, with a file that cannot be deleted at first.
    CHECK((b.processes.run(20, 6000), b.markers(20)->mark(uuid, raise()).ok));
    b.processes.end(20);
    watch.check(reads(limits(31)));
    CHECK(watch.status.state == State::raised);
    {
        const Held held(b.file(), FILE_SHARE_READ);
        watch.keep();
        CHECK(watch.status.state == State::kept && !watch.status.open() && !watch.status.outside());
        CHECK(watch.status.problem.find("Druta tries again") != std::string::npos);
        watch.check(reads(limits(31)));
        CHECK(watch.status.state == State::kept && watch.blocker().empty() && std::filesystem::exists(b.file()));
    }
    // It is deleted later, also when another card is selected by then.
    HeadroomWatch second_card(markers, "GPU-other");
    second_card.check(unreadable);
    CHECK(!std::filesystem::exists(b.file()) && second_card.status.state == State::clear);

    HeadroomWatch nameless(markers, "  ");
    nameless.check(unreadable);
    CHECK(nameless.status.state == State::no_uuid && nameless.before_raise(raise()) && nameless.blocker().empty());
    put(b.file(), "?");
    watch.check(reads(limits(31)));
    CHECK(watch.status.state == State::unreadable && !watch.status.open() && !watch.blocker().empty());
}
void running_window() {
    Bench b;
    HeadroomWatch theirs(b.markers(20), uuid), mine(b.markers(10), uuid);
    CHECK(theirs.before_raise(raise()));
    theirs.check(unreadable);
    CHECK(theirs.status.state == State::clear && theirs.blocker().empty());
    mine.check([](auto&) -> bool { CHECK(!"a live raise needs no limits"); return false; });
    CHECK(mine.status.state == State::foreign && !mine.status.open() && mine.status.outside() && !mine.blocker().empty());
    CHECK(headroom_marker_notes({}, mine.status, true).size() == 1 && headroom_marker_notes(mine.status, mine.status, true).empty());
    const auto kept = text(b.file());
    mine.keep();
    mine.mirror({});
    CHECK(mine.status.state == State::foreign && text(b.file()) == kept);
    theirs.mirror({});
    mine.check(unreadable);
    CHECK(mine.status.state == State::clear && !std::filesystem::exists(b.file()));
    // This window's own marker whose delete failed is owed, then replaced by a new raise.
    CHECK(mine.before_raise(raise()));
    { const Held held(b.file(), FILE_SHARE_READ); mine.mirror({}); CHECK(!mine.status.problem.empty() && std::filesystem::exists(b.file())); }
    CHECK(mine.before_raise(raise(35000)) && mine.status.problem.empty());
    mine.check(unreadable);
    CHECK(std::filesystem::exists(b.file()));
    mine.mirror({});
    CHECK(!std::filesystem::exists(b.file()));
}

// The driver state a hold moves, behind the interfaces TuningActions calls.
struct Card {
    bool held = false, raised = false, crash_at_set = false, foreign_start = false;
    std::int32_t overvoltage = 6000, initial = 6000, sets = 0;
    std::filesystem::path marker;
    bool marked_at_set = false;
} card;
struct Crash {};
dc_gpu_identity card_identity{};
TuningApi api(std::shared_ptr<HeadroomMarkers> markers) {
    TuningApi a;
    a.lock = [](dc_gpu*) -> dc_status { return DC_OK; };
    a.unlock = [](dc_gpu*) -> dc_status { return DC_OK; };
    a.identity = [](const dc_gpu*, dc_gpu_identity* out) -> dc_status { *out = card_identity; return DC_OK; };
    a.vf_status = [](dc_gpu*, int32_t, int64_t, dc_vf_lock_status* out) -> dc_status {
        *out = {}; out->locked = card.held; out->lock.domain = 6; out->lock.lock_mode = 3; out->lock.volt_uv = 1093750; return DC_OK; };
    a.clock_status = [](dc_gpu*, dc_clk_lock_status* out) -> dc_status { *out = {}; return DC_OK; };
    a.vf_set = [](dc_gpu*, int64_t, int32_t, int64_t, dc_outcome* out) -> dc_status { card.held = true; out->ok = 1; return DC_OK; };
    a.vf_clear = [](dc_gpu*, int32_t, int64_t, int32_t, int64_t, dc_outcome* out) -> dc_status { card.held = false; out->ok = 1; return DC_OK; };
    a.recovery_pending = [](const dc_gpu*) -> int32_t { return 0; };
    a.recover = [](dc_gpu*, dc_outcome* out) -> dc_status { out->ok = 1; return DC_OK; };
    a.headroom_record = [](dc_gpu*, dc_rails_hold_record* out) -> dc_status {
        *out = {}; out->size = sizeof(*out); out->present = card.raised;
        if (card.raised) { out->has_written[2] = out->has_prior[2] = 1; out->written_uv[2] = 31000; out->prior_uv[2] = 6000; }
        return DC_OK; };
    a.headroom_apply = [](dc_gpu*, double hold, double margin, uint32_t, int32_t, int32_t, dc_rails_before_write_fn hook, void* context,
                          dc_rails_hold_outcome* out, dc_rails_setter_writes*) -> dc_status {
        dc_rails_hold_record planned{};
        planned.size = sizeof(planned); planned.present = 1; planned.keys = DC_RAILS_HOLD_KEY_HOLD | DC_RAILS_HOLD_KEY_MARGIN;
        planned.hold_mv = hold; planned.margin_mv = margin;
        planned.has_written[2] = planned.has_prior[2] = 1; planned.written_uv[2] = 31000; planned.prior_uv[2] = card.overvoltage;
        char error[256]{};
        if (hook(context, &planned, error, sizeof(error)) != DC_RAILS_HOLD_HOOK_PROCEED) {
            out->ok = DC_RAILS_HOLD_FAILED; strcpy_s(out->message, "the crash marker could not be written"); return DC_OK;
        }
        card.marked_at_set = std::filesystem::exists(card.marker);
        ++card.sets; card.overvoltage = 31000; card.raised = true;
        if (card.crash_at_set) throw Crash{};
        out->ok = DC_RAILS_HOLD_OK; return DC_OK; };
    a.headroom_restore = [](dc_gpu*, int32_t, dc_rails_hold_outcome* out, dc_rails_setter_writes*) -> dc_status {
        card.raised = false; card.overvoltage = 6000; out->ok = DC_RAILS_HOLD_OK; return DC_OK; };
    a.headroom_live = [](dc_gpu*, int32_t, const dc_rails_hold_record*, int32_t, double, dc_outcome* out) -> dc_status { out->ok = 1; return DC_OK; };
    a.headroom_overwritten = [](dc_gpu*, int32_t, const dc_rails_limit_set*, int32_t* out) -> dc_status { *out = 0; return DC_OK; };
    a.limits = [](dc_gpu*, dc_rails_limit_set* out) -> dc_status { *out = limits(card.overvoltage / 1000.0); return DC_OK; };
    a.initial_get = [](dc_gpu*, int32_t, int32_t* has, int32_t out[4]) -> dc_status { *has = 1; out[2] = card.initial; return DC_OK; };
    a.initial_set = [](dc_gpu*, int32_t, const int32_t values[4], int32_t*) -> dc_status { card.initial = values[2]; return DC_OK; };
    a.markers = std::move(markers);
    return a;
}
void holds() {
    Bench b;
    card = {}; card.marker = b.file();
    card_identity.size = sizeof(card_identity); card_identity.nvapi_ok = 1;
    strcpy_s(card_identity.slot, "0000:02:00.0"); strcpy_s(card_identity.uuid, uuid.c_str());
    auto* gpu = reinterpret_cast<dc_gpu*>(1);
    const auto hold = [](TuningActions& t) { return t.hold(6, 1093750, true, 25, false); };
    {
        TuningActions t(api(b.markers(10)), gpu, card_identity);
        CHECK(t.state().marker.state == State::unchecked && !t.check_marker() && t.state().marker.state == State::clear);
        CHECK(hold(t).ok && card.marked_at_set && card.sets == 1);
        CHECK(!t.check_marker() && t.state().marker.state == State::clear && std::filesystem::exists(b.file()));
        CHECK(t.maintain().ok && t.release().ok && !std::filesystem::exists(b.file()));
        // A marker that cannot be written stops the raise; the hold itself stays.
        put(b.file(), "?");
        auto held = hold(t);
        CHECK(!held.ok && card.sets == 1 && card.held && t.state().owned && !t.state().headroom);
        CHECK(held.message.find("cannot be read") != std::string::npos && t.release().ok);
        std::filesystem::remove(b.file());
        std::filesystem::remove(b.folder.path / "active");
        put(b.folder.path / "active", "a file where the folder belongs");
        CHECK(t.hold(6, 1093750, true, 25, false, true).ok == false && card.sets == 1 && card.held);
        CHECK(t.state().last_headroom_apply->outcome != HeadroomApplyOutcome::request_verified && t.release().ok);
        std::filesystem::remove(b.folder.path / "active");
        // A crash between the marker and the write, and right after the write.
        card.crash_at_set = true;
        try { hold(t); CHECK(!"the fixture crashes"); } catch (const Crash&) {}
        CHECK(std::filesystem::exists(b.file()));
    }
    b.processes.end(10); b.processes.run(11, 7000);
    card.held = card.raised = card.crash_at_set = false; card.initial = 31000;
    {
        TuningActions next(api(b.markers(11)), gpu, card_identity);
        CHECK(!next.check_marker() && next.state().marker.state == State::raised && card.initial == 31000);
        const auto held = hold(next);
        CHECK(!held.ok && card.sets == 2 && held.message.find("answer that dialog") != std::string::npos && next.release().ok);
        CHECK(next.keep_raised().ok && card.overvoltage == 31000 && next.state().marker.state == State::kept && !std::filesystem::exists(b.file()));
        CHECK(hold(next).ok && card.sets == 3 && next.release().ok);
    }
    // Another running window holds: its raise is not this session's starting value.
    HeadroomWatch theirs(b.markers(20), uuid);
    CHECK(theirs.before_raise(raise()));
    card.initial = card.overvoltage = 31000;
    TuningActions beside(api(b.markers(11)), gpu, card_identity);
    CHECK(beside.check_marker() && card.initial == 6000 && beside.state().marker.adopted == "overvoltage" && !beside.check_marker());
    CHECK(beside.state().marker.adopted == "overvoltage" && card.overvoltage == 31000);
    CHECK(!hold(beside).ok && card.sets == 3 && beside.release().ok && std::filesystem::exists(b.file()));
}
void settings() {
    Folder folder;
    const auto path = folder.path / "new" / "vf-headroom.json";
    CHECK(load_headroom_setting(path) == HeadroomSetting{});
    save_headroom_setting(path, {false, 40});
    CHECK((load_headroom_setting(path) == HeadroomSetting{false, 40}));
    CHECK(ProfileJson::parse(text(path)) == ProfileJson::parse(R"({"version":1,"enabled":false,"margin_mv":40.0})"));
    save_headroom_setting(path, {true, 1e9});
    CHECK(load_headroom_setting(path).margin_mv == classic_headroom_max_margin_mv);
    for (const auto* broken : {"", "[1]", "{\"enabled\":0,\"margin_mv\":null}", "{\"enabled\":\"no\"}"}) {
        put(path, broken);
        CHECK(load_headroom_setting(path) == HeadroomSetting{});
    }
    put(path, R"({"enabled":false,"margin_mv":1})");
    CHECK((load_headroom_setting(path) == HeadroomSetting{false, classic_headroom_min_margin_mv}));
}
}
// A helper of this program without a window must not count as another open window.
void other_windows() {
    const auto before = other_druta_windows();
    CHECK(before);
    for (const wchar_t* kind : {L"helper", L"window"}) {
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        std::wstring line = L"\"" + std::wstring(path) + L"\" " + kind;
        const HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, L"druta-window-count-test");
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION child{};
        CHECK(ready && CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &child));
        CHECK(WaitForSingleObject(ready, 10000) == WAIT_OBJECT_0);
        const auto now = other_druta_windows();
        TerminateProcess(child.hProcess, 0);
        WaitForSingleObject(child.hProcess, 10000);
        CloseHandle(child.hThread); CloseHandle(child.hProcess); CloseHandle(ready);
        CHECK(now && *now == *before + (kind[0] == L'w'));
    }
}
int child(bool window) {
    if (window) {
        WNDCLASSW type{};
        type.lpfnWndProc = DefWindowProcW;
        type.lpszClassName = druta_window_class;
        RegisterClassW(&type);
        if (!CreateWindowExW(0, druta_window_class, L"", WS_OVERLAPPEDWINDOW, 0, 0, 10, 10, nullptr, nullptr, nullptr, nullptr)) return 1;
    }
    const HANDLE ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"druta-window-count-test");
    SetEvent(ready);
    Sleep(10000);
    return 0;
}
int main(int count, char** arguments) {
    if (count > 1) return child(arguments[1][0] == 'w');
    other_windows();
    owners(); marker_files(); two_windows_race(); comparisons(); previous_session(); running_window(); holds(); settings();
    std::puts("headroom state: ok");
}
