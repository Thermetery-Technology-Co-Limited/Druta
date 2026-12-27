// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "profile_io.h"
#include <optional>
#include <vector>
namespace druta::ui {
enum class ProfileScope {daily,curve,scoped,timing,icx,python_tuning,python_rails,python_power,fan,legacy_timing,voltage_policy,power_integral,voltage_tables,voltage_limits,power_saving,clock_gating,python_full_tune,combined,full_tune,unsupported};
struct ProfileDescription {
    ProfileScope scope=ProfileScope::unsupported;bool valid=false;
    std::string summary,error;
    std::optional<std::string> uuid,slot;
    // Canonical semantic write targets, not display labels or raw snapshots.
    std::vector<std::string> targets;
    // What the capture could not read. The rest can be applied; nothing of it runs at sign-in.
    std::vector<std::string> incomplete;
};
struct ProfileComponent {std::string name;ProfileJson document;};
const char* profile_scope_name(ProfileScope scope);
ProfileDescription inspect_profile(const ProfileJson& document);
// Throws for malformed/unsupported components, incompatible identities,
// duplicate targets (even identical values), or nested collections.
std::vector<ProfileComponent> flatten_profile_collection(const ProfileJson& document);
// The UUID decides when both sides have one; a card can move to another PCI slot.
bool same_card(const ProfileDescription&, const std::string& uuid, const std::string& slot);
// The document with its slot replaced when it was saved on this card in another slot, else unchanged.
ProfileJson follow_card(ProfileJson document, const std::string& uuid, const std::string& slot);
ProfileJson compose_profiles(const std::vector<ProfileComponent>& components);
bool profile_targets_overlap(const std::string& a,const std::string& b);
// True for targets that may be written while this window owns a V/F hold:
// board power, power policies, fan and the memory clock offset (plus power
// labels). Every other target can move the held point or its headroom.
bool hold_compatible_target(const std::string& target);
bool hold_compatible_targets(const std::vector<std::string>& targets);
// Explicit subset only. Atomic curve/iCX/power snapshots cannot be partly
// selected; choose their single semantic target. Does not add absent scopes.
ProfileJson select_profile_targets(const ProfileJson& document,const std::vector<std::string>& selection);
}
