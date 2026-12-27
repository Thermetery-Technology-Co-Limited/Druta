// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Two families over the loaded voltage equations of a rail:
//   ceiling: OV, a terminal constant, and ALT, a constant added to the linked REL
//            equation ("voltage.<rail>.OV.constant", "voltage.<rail>.ALT.addend");
//   REL:     the bounds that clamp the rail's multivariate polynomial
//            ("voltage.<rail>.REL.maximum" its upper bound, ".REL.value" both).
//
// Both share one observation, {"equations", "policy", "boost_percent", "rail_control"},
// and demand exact definitions and exact retained requests. The limits the firmware
// derives from them are observed, not predicted: a polynomial below its clamp can
// leave REL unchanged, and nothing here is a measured rail voltage.
#pragma once

#include "common.h"

namespace druta::ui::overrides {

// The voltage boost request in percent, or null when the driver has no such getter.
Json read_voltage_boost(dc_gpu* gpu);
Json read_voltage_limits(dc_gpu* gpu);
void check_voltage_limits(const Json& observation);
// A GPU restart resets the boost request to zero. Refuses an apply that would lose a
// nonzero one because the requests cannot be replayed.
void require_restartable(const Json& observation);

Json voltage_ceiling_contract(const Json& observation, const Json& inspection, const Json& changes);
Json voltage_rel_contract(const Json& observation, const Json& inspection, const Json& changes);
// The changes that belong to the family, {} when none. Throws when they are mixed with others.
Json voltage_ceiling_selected(const Json& changes);
Json voltage_rel_selected(const Json& changes);

extern const Family voltage_ceiling_family, voltage_rel_family;

}  // namespace druta::ui::overrides
