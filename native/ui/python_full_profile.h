// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "profile_catalog.h"
namespace druta::ui {
bool is_python_full_profile(const ProfileJson&);
ProfileDescription describe_python_full_profile(const ProfileJson&);
const ProfileJson& python_full_source(const ProfileJson&);
ProfileJson select_python_full_profile(const ProfileJson&,const std::vector<std::string>&);
// "<names> not saved: derived by the driver from the board request", or empty.
// Names what the capture could not read. Empty for a complete profile.
std::string missing_settings_note(const std::vector<std::string>& incomplete);
std::string derived_current_note(const std::vector<std::pair<uint32_t,std::string>>& omitted);
}
