// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "session_mode_restore.h"
#include "power_weight_host.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
using namespace druta::ui;
#define CHECK(x) do{if(!(x)){std::fprintf(stderr,"%d: %s\n",__LINE__,#x);std::abort();}}while(false)
namespace {
const char* slot = "0000:02:00.0";
const char* uuid = "GPU-mode-restore-test";
SessionSnapshot ready() {
    SessionSnapshot s; s.generation = 3; s.selected_slot = slot; s.data.connected = true;
    std::snprintf(s.data.identity.uuid, sizeof(s.data.identity.uuid), "%s", uuid);
    s.data.xoc_known = s.data.rail_mode_known = true; s.data.i2c.available = true;
    return s;
}
// The session finishes the submitted command: the result entry and the state it publishes.
void finish(SessionSnapshot& s, Command::Operation op, bool ok, const char* message) {
    s.busy = false; ++s.completed_actions; s.last_action_operation = op; s.last_action_ok = ok;
    LogEntry entry; entry.id = ++s.last_action_log_id; entry.message = message; entry.ok = ok; entry.operation = op;
    s.log.push_back(entry);
    if (ok && op == Command::Operation::set_xoc) s.data.xoc_enabled = true;
    if (ok && op == Command::Operation::set_rail_mode) s.data.rail_mode_enabled = true;
    if (ok && op == Command::Operation::i2c_gate) s.data.i2c.gate = true;
}
Command submit(ModeRestore& restore, SessionSnapshot& s) {
    const auto command = restore.next(s); CHECK(command && command->enabled);
    restore.submitted(s); s.busy = true; return *command;
}
bool mentions(const std::vector<std::pair<bool, std::string>>& notes, bool ok, const char* text) {
    for (const auto& [good, message] : notes) if (good == ok && message.find(text) != std::string::npos) return true;
    return false;
}
void nothing_recorded() {
    ModeRestore restore({}, slot, uuid);
    auto s = ready();
    CHECK(restore.finished() && !restore.next(s) && restore.take_notes().empty());
}
void waits_for_the_same_idle_adapter() {
    ModeRestore restore({true, true, false}, slot, uuid);
    auto s = ready(); s.opening = true; CHECK(!restore.next(s));
    s = ready(); s.busy = true; CHECK(!restore.next(s));
    s = ready(); s.data.connected = false; CHECK(!restore.next(s));
    s = ready(); s.identity_mismatch = true; CHECK(!restore.next(s));
    s = ready(); s.opening = true; s.selected_slot = "0000:01:00.0"; CHECK(!restore.next(s)); // still opening
    s = ready(); std::snprintf(s.data.identity.uuid, sizeof(s.data.identity.uuid), "GPU-other"); CHECK(!restore.next(s));
    CHECK(!restore.finished() && restore.take_notes().empty());
}
// The open after the restart fails, the user picks the other card, and later
// returns to this one: the gates stay off in the session the user opened.
void another_gpu_before_connecting_ends_it() {
    ModeRestore restore({true, true, false}, slot, uuid);
    auto s = ready(); s.data.connected = false; CHECK(!restore.next(s));
    s.generation = 4; s.selected_slot = "0000:01:00.0"; s.data.connected = true;
    CHECK(!restore.next(s) && restore.finished());
    CHECK(mentions(restore.take_notes(), false, "another GPU was selected"));
    s = ready(); s.generation = 5; CHECK(!restore.next(s));
    CHECK(restore.pending() == SessionModes{});
}
// Reconnect keeps the slot and the UUID constraint, so the restore still runs.
void reconnect_before_connecting_keeps_it() {
    ModeRestore restore({true, false, false}, slot, uuid);
    auto s = ready(); s.data.connected = false; CHECK(!restore.next(s));
    s.generation = 4; CHECK(!restore.next(s));
    s = ready(); s.generation = 5;
    CHECK(submit(restore, s).operation == Command::Operation::set_xoc);
}
void a_refused_submit_offers_the_same_gate_again() {
    ModeRestore restore({true, true, false}, slot, uuid);
    auto s = ready();
    CHECK(restore.next(s)->operation == Command::Operation::set_xoc); // Session::submit refused: no submitted()
    CHECK(restore.take_notes().size() == 1);
    CHECK(restore.next(s)->operation == Command::Operation::set_xoc);
    CHECK(restore.take_notes().empty());
    restore.submitted(s); s.busy = true;
    finish(s, Command::Operation::set_xoc, false, "first real attempt fails");
    CHECK(restore.next(s)->operation == Command::Operation::set_xoc); // the refusal used no attempt
}
void pending_gates_carry_to_the_next_override() {
    ModeRestore restore({true, true, false}, slot, uuid);
    CHECK(restore.targets(slot, uuid) && !restore.targets(slot, "GPU-other") && !restore.targets("0000:01:00.0", uuid));
    auto s = ready(); s.data.connected = false; CHECK(!restore.next(s));
    CHECK(restore.pending() == SessionModes({true, true, false}));
    s = ready();
    CHECK(submit(restore, s).operation == Command::Operation::set_xoc);
    CHECK(restore.pending() == SessionModes({true, true, false})); // in flight, not yet seen on
    finish(s, Command::Operation::set_xoc, true, "XOC session mode enabled");
    CHECK(submit(restore, s).operation == Command::Operation::set_rail_mode);
    CHECK(restore.pending() == SessionModes({false, true, false}));
    CHECK((SessionModes{false, false, true} | restore.pending()) == SessionModes({false, true, true}));
}
void restores_each_gate_in_turn() {
    ModeRestore restore({true, true, true}, slot, uuid);
    auto s = ready();
    CHECK(submit(restore, s).operation == Command::Operation::set_xoc);
    CHECK(mentions(restore.take_notes(), true, "XOC, Rail limits, I2C rail"));
    CHECK(!restore.next(s)); // one command at a time
    finish(s, Command::Operation::set_xoc, true, "XOC session mode enabled");
    CHECK(submit(restore, s).operation == Command::Operation::set_rail_mode);
    finish(s, Command::Operation::set_rail_mode, true, "Rail limits session mode enabled");
    CHECK(submit(restore, s).operation == Command::Operation::i2c_gate);
    finish(s, Command::Operation::i2c_gate, true, "I2C gate enabled");
    CHECK(!restore.next(s) && restore.finished() && restore.take_notes().empty());
}
void skips_gates_already_on() {
    ModeRestore restore({true, true, false}, slot, uuid);
    auto s = ready(); s.data.xoc_enabled = true;
    CHECK(submit(restore, s).operation == Command::Operation::set_rail_mode);
    finish(s, Command::Operation::set_rail_mode, true, "Rail limits session mode enabled");
    CHECK(!restore.next(s) && restore.finished());
}
void unknown_xoc_state_is_still_requested() {
    ModeRestore restore({true, false, false}, slot, uuid);
    auto s = ready(); s.data.xoc_known = false; s.data.xoc_enabled = true; // unverified, not on
    CHECK(submit(restore, s).operation == Command::Operation::set_xoc);
}
void a_failed_gate_is_retried_once_then_reported() {
    ModeRestore restore({true, true, false}, slot, uuid);
    auto s = ready();
    CHECK(submit(restore, s).operation == Command::Operation::set_xoc);
    finish(s, Command::Operation::set_xoc, false, "XOC session gate readback unavailable or mismatched");
    CHECK(submit(restore, s).operation == Command::Operation::set_xoc);
    restore.take_notes();
    finish(s, Command::Operation::set_xoc, false, "XOC session gate update failed");
    CHECK(submit(restore, s).operation == Command::Operation::set_rail_mode);
    const auto notes = restore.take_notes();
    CHECK(mentions(notes, false, "XOC was not turned back on") && mentions(notes, false, "XOC session gate update failed"));
    finish(s, Command::Operation::set_rail_mode, true, "Rail limits session mode enabled");
    CHECK(!restore.next(s) && restore.finished() && !s.data.xoc_enabled);
}
void a_reported_success_that_reads_off_is_bounded() {
    ModeRestore restore({false, false, true}, slot, uuid);
    auto s = ready();
    for (int i = 0; i < ModeRestore::attempts; ++i) {
        CHECK(submit(restore, s).operation == Command::Operation::i2c_gate);
        s.busy = false; ++s.completed_actions; s.last_action_operation = Command::Operation::i2c_gate; s.last_action_ok = true;
    }
    CHECK(!restore.next(s) && restore.finished());
    CHECK(mentions(restore.take_notes(), false, "I2C rail was not turned back on"));
}
void another_gpu_session_ends_it() {
    ModeRestore restore({true, true, false}, slot, uuid);
    auto s = ready();
    CHECK(submit(restore, s).operation == Command::Operation::set_xoc);
    restore.take_notes();
    s.generation = 4; s.busy = false;
    CHECK(!restore.next(s) && restore.finished());
    CHECK(mentions(restore.take_notes(), false, "the selected GPU session changed"));
    s.generation = 3; CHECK(!restore.next(s));
}
void arguments_round_trip() {
    CHECK(session_mode_arguments({}).empty());
    CHECK(session_mode_arguments({true, false, true}) == L" --restore-xoc --restore-i2c-rail");
    SessionModes parsed;
    CHECK(parse_session_mode_argument(L"--restore-xoc", parsed) && parse_session_mode_argument(L"--restore-i2c-rail", parsed));
    CHECK(parsed == SessionModes({true, false, true}));
    CHECK(!parse_session_mode_argument(L"--restore-xoc", parsed)); // a repeat is refused
    CHECK(!parse_session_mode_argument(L"--restore-power", parsed));
}
void override_commands_carry_the_modes() {
    PowerWeightHostRequest request; request.receipt_id = "0123456789abcdef0123456789abcdef";
    request.operation = PowerWeightOperation::apply; request.parent_pid = 42; request.daily = true;
    request.modes = {true, true, false};
    const auto helper = power_weight_helper_command(L"C:\\Druta\\druta-ui.exe", L"C:\\Druta\\drutacore.dll", request);
    CHECK(helper.find(L" --daily --restore-xoc --restore-rail-limits") != std::wstring::npos);
    CHECK(helper.find(L"--restore-i2c-rail") == std::wstring::npos);
    wchar_t* flags[] = {const_cast<wchar_t*>(L"--daily"), const_cast<wchar_t*>(L"--restore-xoc"), const_cast<wchar_t*>(L"--restore-rail-limits")};
    PowerWeightHostRequest parsed;
    CHECK(parse_power_weight_helper_flags(3, flags, 0, true, parsed) && parsed.daily && !parsed.classic && parsed.modes == request.modes);
    wchar_t* repeated[] = {const_cast<wchar_t*>(L"--restore-xoc"), const_cast<wchar_t*>(L"--restore-xoc")};
    PowerWeightHostRequest twice;
    CHECK(!parse_power_weight_helper_flags(2, repeated, 0, true, twice));
    wchar_t* unknown[] = {const_cast<wchar_t*>(L"--restore-power")};
    PowerWeightHostRequest bad;
    CHECK(!parse_power_weight_helper_flags(1, unknown, 0, true, bad));
    PowerWeightReceipt receipt; receipt.id = request.receipt_id; receipt.uuid = uuid; receipt.identity.slot = slot;
    const auto reopen = power_weight_reopen_command(L"C:\\Druta\\druta-ui.exe", L"C:\\Druta\\drutacore.dll", receipt, request);
    CHECK(reopen.find(L"--weight-result 0123456789abcdef0123456789abcdef") != std::wstring::npos);
    CHECK(reopen.find(L"--restore-xoc --restore-rail-limits") != std::wstring::npos);
    request.modes = {};
    CHECK(power_weight_reopen_command(L"C:\\Druta\\druta-ui.exe", L"C:\\Druta\\drutacore.dll", receipt, request).find(L"--restore") == std::wstring::npos);
}
}
int main() {
    nothing_recorded();
    waits_for_the_same_idle_adapter();
    another_gpu_before_connecting_ends_it();
    reconnect_before_connecting_keeps_it();
    a_refused_submit_offers_the_same_gate_again();
    pending_gates_carry_to_the_next_override();
    restores_each_gate_in_turn();
    skips_gates_already_on();
    unknown_xoc_state_is_still_requested();
    a_failed_gate_is_retried_once_then_reported();
    a_reported_success_that_reads_off_is_bounded();
    another_gpu_session_ends_it();
    arguments_round_trip();
    override_commands_carry_the_modes();
    std::puts("Session mode restore: all checks passed");
    return 0;
}
