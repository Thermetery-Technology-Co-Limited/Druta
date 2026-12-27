// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "headroom_state.h"
#include "app_actions.h"
#include <algorithm>
#include <cmath>
#include <iterator>
#include <stdexcept>

namespace druta::ui {
namespace {
// The core's field order.
constexpr const char* field_names[DC_RAILS_LIMIT_FIELDS] = {"reliability", "alt_reliability", "overvoltage", "vmin"};
constexpr int marker_version = 2;  // version 1 had no owner
using State = HeadroomMarkerStatus::State;

bool blank(const std::string& text) { return text.find_first_not_of(" \t\r\n\v\f") == std::string::npos; }
bool read_fields(const ProfileJson& marker, const char* key, std::array<std::optional<std::int64_t>, DC_RAILS_LIMIT_FIELDS>& out) {
    const auto it = marker.find(key);
    if (it == marker.end() || !it->is_object()) return false;
    std::size_t known = 0;
    for (std::size_t i = 0; i < out.size(); ++i) {
        const auto value = it->find(field_names[i]);
        if (value == it->end()) continue;
        if (!value->is_number_integer()) return false;
        out[i] = value->get<std::int64_t>();
        ++known;
    }
    return known && known == it->size();
}
std::optional<double> number(const ProfileJson& marker, const char* key) {
    const auto it = marker.find(key);
    return it != marker.end() && it->is_number() ? std::optional<double>(it->get<double>()) : std::nullopt;
}
bool parse_marker(const ProfileJson& marker, HeadroomMarkers::Found& found) {
    const auto rail = marker.find("rail");
    if (rail == marker.end() || !rail->is_number_integer()) return false;
    auto& raise = found.raise;
    raise.rail = rail->get<std::int64_t>();
    if (!read_fields(marker, "written_uv", raise.written_uv) || !read_fields(marker, "prior_uv", raise.prior_uv)) return false;
    for (std::size_t i = 0; i < raise.written_uv.size(); ++i)
        if (raise.written_uv[i].has_value() != raise.prior_uv[i].has_value()) return false;
    const auto version = marker.value("version", ProfileJson(1));
    if (version != 1 && version != marker_version) return false;
    raise.hold_mv = number(marker, "hold_mv");
    raise.margin_mv = number(marker, "margin_mv");
    raise.ceiling_mv = number(marker, "ceiling_mv");
    found.owner = marker.value("owner", ProfileJson{});
    return true;
}
}

double clamp_headroom_margin_mv(double value) {
    if (!std::isfinite(value)) return classic_headroom_default_margin_mv;
    return std::clamp(value, classic_headroom_min_margin_mv, classic_headroom_max_margin_mv);
}
HeadroomSetting load_headroom_setting(const std::filesystem::path& path) {
    HeadroomSetting setting;
    try {
        const auto document = read_state_file(path).value_or(ProfileJson::object());
        if (const auto it = document.find("enabled"); it != document.end() && it->is_boolean()) setting.enabled = *it;
        if (const auto it = document.find("margin_mv"); it != document.end() && it->is_number())
            setting.margin_mv = clamp_headroom_margin_mv(*it);
    } catch (const std::exception&) {}
    return setting;
}
void save_headroom_setting(const std::filesystem::path& path, const HeadroomSetting& setting) {
    write_state_file(path, ProfileJson{{"version", 1}, {"enabled", setting.enabled},
                                       {"margin_mv", clamp_headroom_margin_mv(setting.margin_mv)}}.dump(2));
}

std::string HeadroomRaise::fields() const {
    std::vector<std::string> names;
    for (std::size_t i = 0; i < written_uv.size(); ++i) if (written_uv[i]) names.emplace_back(field_names[i]);
    std::sort(names.begin(), names.end());
    std::string text;
    for (auto& name : names) {
        std::replace(name.begin(), name.end(), '_', '-');
        text += (text.empty() ? "" : ", ") + name;
    }
    return text;
}
std::int64_t HeadroomRaise::without(std::uint32_t on_rail, std::uint32_t field, std::int64_t value_uv) const {
    const bool raised = on_rail == rail && field < written_uv.size() && written_uv[field] == value_uv && prior_uv[field];
    return raised && *prior_uv[field] >= INT32_MIN && *prior_uv[field] <= INT32_MAX ? *prior_uv[field] : value_uv;
}
HeadroomRaise headroom_raise(const dc_rails_hold_record& record) {
    HeadroomRaise raise;
    raise.rail = record.rail;
    if (record.keys & DC_RAILS_HOLD_KEY_HOLD) raise.hold_mv = record.hold_mv;
    if (record.keys & DC_RAILS_HOLD_KEY_MARGIN) raise.margin_mv = record.margin_mv;
    if (record.keys & DC_RAILS_HOLD_KEY_CEILING) raise.ceiling_mv = record.ceiling_mv;
    for (std::size_t i = 0; i < raise.written_uv.size(); ++i) {
        if (record.has_written[i]) raise.written_uv[i] = record.written_uv[i];
        if (record.has_prior[i]) raise.prior_uv[i] = record.prior_uv[i];
    }
    return raise;
}
std::optional<bool> still_raised(const HeadroomRaise& raise, const dc_rails_limit_set* limits) {
    if (!limits || raise.rail < 0 || raise.rail >= static_cast<std::int64_t>(std::size(limits->rails)) ||
        !(limits->present & (1u << raise.rail))) return {};
    for (std::size_t i = 0; i < raise.written_uv.size(); ++i) {
        if (!raise.written_uv[i]) continue;
        const double now = std::nearbyint(limits->rails[raise.rail].fields[i] * 1000);
        if (!std::isfinite(now)) return {};
        if (now != static_cast<double>(*raise.written_uv[i])) return false;
    }
    return true;
}

std::filesystem::path HeadroomMarkers::path(const std::string& uuid) const {
    auto name = uuid;
    for (auto& c : name)
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '.' || c == '-')) c = '_';
    return directory_ / (name + ".json");
}
HeadroomMarkers::Found HeadroomMarkers::read(const std::string& uuid) const {
    Found found;
    try {
        const auto marker = read_state_file(path(uuid));
        if (marker) found.state = parse_marker(*marker, found) ? State::ok : State::unreadable;
    } catch (const std::exception&) { found.state = State::unreadable; }
    return found;
}
FileOutcome HeadroomMarkers::mark(const std::string& uuid, const HeadroomRaise& raise) {
    ProfileJson written = ProfileJson::object(), prior = written;
    for (std::size_t i = 0; i < raise.written_uv.size(); ++i) {
        if (raise.written_uv[i]) written[field_names[i]] = *raise.written_uv[i];
        if (raise.prior_uv[i]) prior[field_names[i]] = *raise.prior_uv[i];
    }
    ProfileJson marker{{"version", marker_version}, {"rail", raise.rail},
                       {"written_uv", std::move(written)}, {"prior_uv", std::move(prior)}};
    if (Found planned; !parse_marker(marker, planned)) return {false, "headroom record has an unexpected shape; not tracked"};
    const auto existing = read(uuid);
    if (existing.state == State::unreadable)
        return {false, "an unreadable headroom marker exists for this card; it was left in place"};
    if (existing.state == State::ok && owner(existing) != OwnerState::self)
        return {false, "another headroom marker (a running window's, or an earlier session's) exists for this card; "
                       "it was left in place"};
    marker["owner"] = current_owner(processes_);
    if (raise.hold_mv) marker["hold_mv"] = *raise.hold_mv;
    if (raise.margin_mv) marker["margin_mv"] = *raise.margin_mv;
    if (raise.ceiling_mv) marker["ceiling_mv"] = *raise.ceiling_mv;
    // Two windows that both found no marker a moment ago must not both think they own it.
    bool appeared = false;
    try { write_state_file(path(uuid), marker.dump(2), existing.state == State::missing, &appeared); }
    catch (const std::exception& error) {
        if (appeared) return {false, "another headroom marker appeared for this card at the same moment; it was left in place"};
        return {false, std::string("could not record the headroom raise: ") + error.what()};
    }
    owed_.erase(uuid);
    return {true, "tracked"};
}
FileOutcome HeadroomMarkers::clear(const std::string& uuid, const ProfileJson* judged) {
    const auto existing = read(uuid);
    if (existing.state == State::missing) return {true, "nothing to clear"};
    if (existing.state == State::unreadable) return {false, "the headroom marker for this card cannot be read; left in place"};
    const auto state = owner(existing);
    if (state == OwnerState::alive || (state == OwnerState::dead && !(judged && *judged == existing.owner)))
        return {true, "marker belongs to another Druta window; left in place"};
    std::error_code error;
    std::filesystem::remove(path(uuid), error);
    if (error) return {false, "could not clear the headroom marker: Windows error " + std::to_string(error.value())};
    return {true, "cleared"};
}
void HeadroomMarkers::clear_or_owe(const std::string& uuid, const ProfileJson* judged) {
    const auto result = clear(uuid, judged);
    if (result.ok) { owed_.erase(uuid); return; }
    owed_[uuid] = {judged ? std::optional<ProfileJson>(*judged) : std::nullopt,
                   judged ? "headroom: the earlier session's marker could not be removed (" + result.message + "); Druta tries again"
                          : "headroom: " + result.message};
}
void HeadroomMarkers::retry() {
    for (const auto& [uuid, owed] : std::map<std::string, Owed>(owed_)) clear_or_owe(uuid, owed.judged ? &*owed.judged : nullptr);
}

HeadroomWatch::HeadroomWatch(std::shared_ptr<HeadroomMarkers> markers, std::string uuid)
    : markers_(std::move(markers)), uuid_(blank(uuid) ? std::string{} : std::move(uuid)) {
    if (markers_) status.state = State::unchecked;
}
std::string HeadroomWatch::blocker() {
    if (!markers_ || uuid_.empty()) return {};
    constexpr const char* unanswered = "an earlier Druta session left this card's voltage limits raised; answer that dialog "
                                       "first. Headroom was NOT applied to this hold";
    if (status.state == State::raised) return unanswered;
    markers_->retry();
    const auto found = markers_->read(uuid_);
    if (found.state == HeadroomMarkers::State::unreadable)
        return "the headroom marker file for this card cannot be read; headroom was NOT applied so the file's evidence is "
               "not overwritten";
    if (found.state == HeadroomMarkers::State::missing) return {};
    const auto owner = markers_->owner(found);
    if (owner == OwnerState::alive)
        return "another Druta window has raised this card's voltage limits for its own hold; headroom was NOT applied in "
               "this window";
    const auto* owed = markers_->owed(uuid_);
    if (owner == OwnerState::self || (owed && owed->judged == found.owner)) return {};
    return "a headroom marker left for this card by an earlier Druta session or a closed window has not been judged yet; "
           "headroom was NOT applied to this hold";
}
bool HeadroomWatch::before_raise(const HeadroomRaise& raise) {
    if (!markers_ || uuid_.empty()) return true;
    const auto result = markers_->mark(uuid_, raise);
    mark_problem_ = status.problem = result.ok ? std::string{} : "headroom: " + result.message;
    if (result.ok) marked_ = raise;
    return result.ok;
}
void HeadroomWatch::mirror(const std::optional<HeadroomRaise>& current) {
    if (!markers_ || uuid_.empty()) return;
    if (current) {
        if (!marked_ || !marked_->same_limits(*current)) before_raise(*current);
        return;
    }
    mark_problem_.clear();
    if (marked_) markers_->clear_or_owe(uuid_);
    marked_.reset();
    const auto* owed = markers_->owed(uuid_);
    status.problem = owed ? owed->message : std::string{};
}
void HeadroomWatch::check(const LimitReader& read_limits) {
    if (!markers_) return;
    markers_->retry();
    if (uuid_.empty()) { status.state = State::no_uuid; return; }
    const auto found = markers_->read(uuid_);
    const auto settled = status.state == State::kept ? State::kept : State::clear;
    auto next = settled;
    if (found.state == HeadroomMarkers::State::unreadable) next = State::unreadable;
    else if (found.state == HeadroomMarkers::State::ok) {
        const auto owner = markers_->owner(found);
        const auto* owed = markers_->owed(uuid_);
        if (owner == OwnerState::alive) next = State::foreign;
        else if (owner == OwnerState::dead && !(owed && owed->judged == found.owner)) {
            dc_rails_limit_set limits{};
            limits.size = sizeof(limits);
            const auto raised = still_raised(found.raise, read_limits(limits) ? &limits : nullptr);
            next = !raised ? State::unjudged : *raised ? State::raised : settled;
            if (raised && !*raised) markers_->clear_or_owe(uuid_, &found.owner);
        }
    }
    if (next != State::foreign || !status.raise.same_limits(found.raise)) status.adopted.clear();
    status.state = next;
    status.raise = status.outside() ? found.raise : HeadroomRaise{};
    const auto* owed = markers_->owed(uuid_);
    status.problem = owed ? owed->message : mark_problem_;
}
void HeadroomWatch::keep() {
    if (!markers_ || status.state != State::raised) return;
    const auto found = markers_->read(uuid_);
    if (found.state == HeadroomMarkers::State::ok) markers_->clear_or_owe(uuid_, &found.owner);
    const auto* owed = markers_->owed(uuid_);
    status = {};
    status.state = State::kept;
    status.problem = owed ? owed->message : std::string{};
}

HeadroomNotes headroom_marker_notes(const HeadroomMarkerStatus& before, const HeadroomMarkerStatus& now, bool adjustable_limits) {
    HeadroomNotes notes;
    const bool entered = before.state != now.state;
    if (entered && now.state == State::no_uuid && adjustable_limits)
        notes.emplace_back(true, "headroom: this GPU reports no UUID, so a raise left by an earlier session cannot be checked for");
    if (entered && now.state == State::unreadable)
        notes.emplace_back(false, "headroom: a headroom marker for this card exists but cannot be read; it was left in place");
    if (entered && now.state == State::unjudged)
        notes.emplace_back(false, "headroom: a previous session may have left voltage limits raised, but they cannot be read to "
                                  "check right now; the marker was kept and the check is retried");
    if (entered && now.state == State::raised)
        notes.emplace_back(false, "headroom: a previous session ended while voltage limits were raised for a V/F hold; they are "
                                  "still raised");
    if (before.state == State::raised && now.state == State::clear)
        notes.emplace_back(true, "headroom: the raised limits are no longer on the card; no restart needed");
    if (now.state == State::foreign && (entered || !before.raise.same_limits(now.raise))) {
        notes.emplace_back(true, "headroom: another Druta window is holding this card with its voltage limits raised; they go "
                                 "back when that hold ends. This window leaves that raise out of its starting values and of "
                                 "the profiles it saves" +
                                 (now.adopted.empty() ? "" : " (" + now.adopted + " were read while raised)"));
    }
    if (!now.problem.empty() && now.problem != before.problem) notes.emplace_back(false, now.problem);
    return notes;
}
}
