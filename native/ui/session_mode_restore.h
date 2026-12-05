// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "session.h"
#include "session_modes.h"
#include <cstdint>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>
namespace druta::ui {
// Turns the gates recorded before a firmware override back on in the relaunched
// window. Only on the adapter the override was for (slot and UUID), one command
// at a time while the session is idle, through the same commands as the
// checkboxes (XOC is read back by the backend). A gate still off after two
// attempts is reported and left off. Selecting another GPU ends it: before the
// first match by a different selected slot (Reconnect keeps the slot), after it
// by any change of the session generation.
class ModeRestore {
public:
    static constexpr int attempts = 2;
    ModeRestore(SessionModes wanted, std::string slot, std::string uuid)
        : slot_(std::move(slot)), uuid_(std::move(uuid)) {
        gates_[0] = {wanted.xoc, Command::Operation::set_xoc, "XOC"};
        gates_[1] = {wanted.rail_limits, Command::Operation::set_rail_mode, "Rail limits"};
        gates_[2] = {wanted.i2c_rail, Command::Operation::i2c_gate, "I2C rail"};
        finished_ = !wanted.any();
    }
    bool finished() const { return finished_; }
    // The command to submit now, if any.
    std::optional<Command> next(const SessionSnapshot& s) {
        if (finished_) return std::nullopt;
        if (generation_ && s.generation != *generation_) { abandon("the selected GPU session changed"); return std::nullopt; }
        if (!generation_ && !s.opening && !s.selected_slot.empty() && s.selected_slot != slot_) {
            abandon("another GPU was selected"); return std::nullopt;
        }
        if (inflight_) {
            if (s.busy || s.completed_actions <= baseline_) return std::nullopt;
            auto& gate = gates_[*inflight_];
            inflight_.reset();
            if (!on(gate, s) && gate.tries >= attempts) {
                gate.want = false;
                std::string why = "still off after " + std::to_string(attempts) + " attempts";
                if (s.last_action_operation == gate.operation && !s.last_action_ok)
                    for (const auto& entry : s.log)
                        if (entry.id == s.last_action_log_id) why = entry.message;
                notes_.push_back({false, std::string(gate.name) + " was not turned back on after the GPU restart: " + why});
            }
        }
        if (!s.data.connected || s.busy || s.opening || s.identity_mismatch ||
            s.selected_slot != slot_ || uuid_ != s.data.identity.uuid) return std::nullopt;
        if (!generation_) generation_ = s.generation;
        for (size_t i = 0; i < std::size(gates_); ++i) {
            auto& gate = gates_[i];
            if (!gate.want) continue;
            if (on(gate, s)) { gate.want = false; continue; }
            if (!announced_) { announced_ = true; notes_.push_back({true, "Turning back on after the GPU restart: " + names()}); }
            Command command; command.operation = gate.operation; command.enabled = true;
            pending_ = i;
            return command;
        }
        finished_ = true;
        return std::nullopt;
    }
    // Call after Session::submit accepted the command next() returned, with the
    // snapshot next() was given.
    void submitted(const SessionSnapshot& before) {
        if (!pending_) return;
        inflight_ = pending_; pending_.reset();
        ++gates_[*inflight_].tries; baseline_ = before.completed_actions;
    }
    // Lines for the operation log, oldest first.
    std::vector<std::pair<bool, std::string>> take_notes() { return std::exchange(notes_, {}); }
    // Gates not yet seen on and not given up. Another override started before
    // they are on carries them forward for the same adapter.
    SessionModes pending() const { return {gates_[0].want, gates_[1].want, gates_[2].want}; }
    bool targets(const std::string& slot, const std::string& uuid) const { return slot == slot_ && uuid == uuid_; }
private:
    struct Gate { bool want = false; Command::Operation operation{}; const char* name = ""; int tries = 0; };
    static bool on(const Gate& gate, const SessionSnapshot& s) {
        switch (gate.operation) {
        case Command::Operation::set_xoc: return s.data.xoc_known && s.data.xoc_enabled;
        case Command::Operation::set_rail_mode: return s.data.rail_mode_known && s.data.rail_mode_enabled;
        default: return s.data.i2c.gate;
        }
    }
    std::string names() const {
        std::string out;
        for (const auto& gate : gates_) if (gate.want) out += (out.empty() ? "" : ", ") + std::string(gate.name);
        return out;
    }
    void abandon(const std::string& why) {
        const auto left = names();
        if (!left.empty()) notes_.push_back({false, left + " not turned back on: " + why});
        for (auto& gate : gates_) gate.want = false;
        inflight_.reset(); pending_.reset(); finished_ = true;
    }
    Gate gates_[3];
    std::string slot_, uuid_;
    std::optional<std::uint64_t> generation_;
    std::optional<size_t> pending_, inflight_;
    std::uint64_t baseline_ = 0;
    bool announced_ = false, finished_ = false;
    std::vector<std::pair<bool, std::string>> notes_;
};
}
