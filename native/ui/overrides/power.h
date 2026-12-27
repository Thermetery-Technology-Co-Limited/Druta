// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// BIOS power-policy fields against the driver's own policy table:
//   power.N.minimum / default / maximum   limits of one policy
//   power.N.linked_current                the cached base current of a linked policy
//   power_relationship.N.weight           the Q4.12 multiplier of a policy relationship
#pragma once

#include "common.h"

namespace druta::ui::overrides {

extern const Family power_policy_family, linked_current_family, power_weight_family;

// The driver's policy type for a power class of the V4 BIOS table, or -1.
int power_runtime_type(const Json& bios_class);
// The number in prefix + digits + suffix, or -1 for another key. Capped, so a caller's range check decides.
int field_index(const std::string& key, const std::string& prefix, const std::string& suffix);
// The image's one power table; fails with message without one or with several.
const Json& bios_power_table(const Json& inspection, const char* message);
// Throws a failed policy read with the core's own reason.
void require_policy_read(dc_status status, const dc_error& error);

// ---- limits -------------------------------------------------------------------------------------------

// rows: the driver's policy list. architecture: {"generation"} and, for Blackwell, NVAPI's "architecture"
// and "implementation"; needed only for policies of runtime type 17 or 18.
Json power_policy_contract(const Json& rows, const Json& architecture, const Json& inspection, const Json& changes);
// The complete check. A contract saved before schema 2 holds only the selected limit's old value, and a
// receipt may hold none at all; what was requested is then known only from its changes. Restoring, changes
// is {key: the contract's "before"}. power_policy_family.verify covers schema 2, and restoring older contracts.
std::vector<std::string> verify_power_policies(const Json& rows, const Json& changes, const Json& contracts,
                                               bool restore);

// ---- linked current -------------------------------------------------------------------------------------

void validate_linked_observation(const Json& observation);
Json linked_current_contract(const Json& observation, const Json& inspection, const Json& changes);

// ---- relationship weights ---------------------------------------------------------------------------------

// The configured relationships in a policy INFO packet of a known size. Throws malformed.
Json relationship_info(const Bytes& packet);
// The policy layout chosen for this driver is one relationship_info understands.
void require_relationship_layout(const dc_power_layout& layout);
Json power_weight_contract(const Json& observation, const Json& inspection, const Json& changes);
// Marks every weight field the loaded driver state does not confirm read-only, with the reason.
// The second form reads the GPU when there is such a field and returns that read's error, or "".
void annotate_power_weights(const Json& observation, const std::string& read_error, Json& inspection);
std::string annotate_power_weights(dc_gpu* gpu, Json& inspection);

}  // namespace druta::ui::overrides
