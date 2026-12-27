// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "process_owner.h"
#include <drutacore/drutacore.h>
#include <array>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace druta::ui {
// The V/F hold headroom setting, shared with the Python app: vf-headroom.json.
struct HeadroomSetting {
    bool enabled = true;
    double margin_mv = 25;
    bool operator==(const HeadroomSetting& o) const { return enabled == o.enabled && margin_mv == o.margin_mv; }
};
// A missing, unreadable or malformed file gives the defaults: it must not turn the protection off.
HeadroomSetting load_headroom_setting(const std::filesystem::path&);
void save_headroom_setting(const std::filesystem::path&, const HeadroomSetting&);  // throws

// The limits a hold raised on one rail: what Druta wrote and what was there before.
struct HeadroomRaise {
    std::int64_t rail = 0;
    std::optional<double> hold_mv, margin_mv, ceiling_mv;
    std::array<std::optional<std::int64_t>, DC_RAILS_LIMIT_FIELDS> written_uv, prior_uv;
    // The same limits; the voltages the raise was planned for are only a note.
    bool same_limits(const HeadroomRaise& o) const {
        return rail == o.rail && written_uv == o.written_uv && prior_uv == o.prior_uv;
    }
    std::string fields() const;  // "overvoltage, reliability"
    // The value from before the raise, for a value the raise put there.
    std::int64_t without(std::uint32_t on_rail, std::uint32_t field, std::int64_t value_uv) const;
};
HeadroomRaise headroom_raise(const dc_rails_hold_record&);
// Whether the card still carries what was written. nullopt when the rail or a field is
// missing from this read: a partial read is not evidence that the raise is gone.
std::optional<bool> still_raised(const HeadroomRaise&, const dc_rails_limit_set* limits);

// Rail limits outlive the process. While a raise is in the driver, one file per GPU
// (vf-headroom-active\<uuid>.json, the Python app's format) says so, with the process that owns
// it. A marker of a running window is a live raise, never a crash; a file that cannot be judged
// is evidence of unknown content and is neither replaced nor deleted.
// One instance per process, used from the session worker only.
class HeadroomMarkers {
public:
    explicit HeadroomMarkers(std::filesystem::path directory = local_state_directory() / L"vf-headroom-active",
                             ProcessQueries processes = windows_processes())
        : directory_(std::move(directory)), processes_(std::move(processes)) {}
    enum class State { missing, ok, unreadable };
    struct Found { State state = State::missing; HeadroomRaise raise; ProfileJson owner; };
    std::filesystem::path path(const std::string& uuid) const;
    Found read(const std::string& uuid) const;
    OwnerState owner(const Found& found) const { return owner_state(found.owner, processes_); }
    FileOutcome mark(const std::string& uuid, const HeadroomRaise&);
    // Removes this process's own marker. `judged` names the earlier owner whose marker the caller
    // has compared with the card: it goes too, but only while it is still that owner's.
    FileOutcome clear(const std::string& uuid, const ProfileJson* judged = nullptr);

    // A delete that failed is owed, and tried again also after another card was selected.
    struct Owed { std::optional<ProfileJson> judged; std::string message; };
    void clear_or_owe(const std::string& uuid, const ProfileJson* judged = nullptr);
    void retry();
    const Owed* owed(const std::string& uuid) const {
        const auto it = owed_.find(uuid);
        return it == owed_.end() ? nullptr : &it->second;
    }
private:
    std::filesystem::path directory_;
    ProcessQueries processes_;
    std::map<std::string, Owed> owed_;
};

// What the marker of the selected card means for this window. Published with the session data.
struct HeadroomMarkerStatus {
    enum class State {
        unchecked,   // no rail read yet
        clear,       // nothing to answer (also this window's own raise)
        kept,        // the user kept an earlier session's raise; otherwise as clear
        no_uuid,     // raises on this card cannot be tracked
        unreadable,
        foreign,     // another running window holds with its limits raised
        unjudged,    // an earlier session's, and the limits cannot be read to compare
        raised       // an earlier session's, and its values are still on the card
    } state = State::clear;
    HeadroomRaise raise;                // foreign, unjudged, raised
    std::string adopted;                // fields whose starting value was read while `foreign` had raised them
    std::string problem;                // a marker that could not be written or deleted; tried again
    // The user or a later check still has to decide about an earlier session's raise.
    bool open() const { return state == State::unchecked || state == State::unjudged || state == State::raised; }
    // A raise on the card that is not this window's and not the user's choice.
    const HeadroomRaise* outside() const {
        return state == State::foreign || state == State::unjudged || state == State::raised ? &raise : nullptr;
    }
};

// Follows the marker of one opened card. Never writes to the GPU.
class HeadroomWatch {
public:
    using LimitReader = std::function<bool(dc_rails_limit_set&)>;
    HeadroomWatch(std::shared_ptr<HeadroomMarkers> markers, std::string uuid);
    // Why a new raise must not be planned now; empty when it may.
    std::string blocker();
    // Before the limits move, so a crash in between still leaves evidence. False stops the raise.
    bool before_raise(const HeadroomRaise&);
    // Makes the file say whether this window's raise is in the driver now.
    void mirror(const std::optional<HeadroomRaise>& current);
    // After a rail read, and again until there is nothing left to decide.
    void check(const LimitReader& limits);
    // The user keeps the raised values.
    void keep();
    HeadroomMarkerStatus status;
private:
    std::shared_ptr<HeadroomMarkers> markers_;
    std::string uuid_;
    std::optional<HeadroomRaise> marked_;  // as last written by this window
    std::string mark_problem_;
};

// Log lines for a change of status, oldest first; .first is false for a warning.
using HeadroomNotes = std::vector<std::pair<bool, std::string>>;
HeadroomNotes headroom_marker_notes(const HeadroomMarkerStatus& before, const HeadroomMarkerStatus& now,
                                    bool adjustable_limits);
}
