// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "expert_profile.h"
#include "profile_io.h"

namespace druta::ui {
struct LiveData;
struct PlannerApi;

// Plan clocks, power and fan. The worker handles rail limits separately.
// Caller handles consent, device matching, XOC and the catalog preflight.
ProfileJson plan_expert_tuning(const ExpertProfile&, const LiveData&, const PlannerApi&, std::string& summary);
}
