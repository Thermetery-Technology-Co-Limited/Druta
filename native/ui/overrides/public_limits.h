// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Limits the driver publishes through documented getters: the P0 clock offset
// ranges (NVAPI P-state table, kHz) and the temperature thresholds (NVML, C).
#pragma once

#include "common.h"

namespace druta::ui::overrides {

extern const Family clock_range_family, thermal_family;

// The contracts from a driver observation, or {} when the changes select nothing here.
Json clock_range_contract(const Json& ranges, const Json& inspection, const Json& changes);
Json thermal_contract(const Json& thresholds, const Json& inspection, const Json& changes);

}  // namespace druta::ui::overrides
