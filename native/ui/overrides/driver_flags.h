// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Driver settings the user switches through one named registry DWORD each:
//   perf_limits.cache, perf_limits.skip_updates   RmPerfLimitsOverride
//   pstates.all_editable                          RMEnableOverclockingAllPstates
//   clock_vf.monotonicity, clock_vf.smoothening   RMClkVfOverride
// A change is a Boolean by key. Nothing here writes the registry; the fresh
// process after the restart checks what the driver made of the value.
#pragma once

#include "common.h"

namespace druta::ui::overrides {

struct RegistryFlagGroup {
    const char* changes;    // receipt member holding the selected changes
    const char* contracts;  // receipt member holding their contracts
    const char* observation;  // member of a fresh-process snapshot
    const char* registry_name;
    // Two equal reads of the active state. Throws Error.
    Json (*read)(dc_gpu* gpu);
    // What a restart must change and keep; {} without changes.
    Json (*contract)(const Json& changes, const Json& observation);
    // The saved contracts cover exactly these changes. Null where verify() is the only check.
    void (*validate)(const Json& changes, const Json& saved);
    // registry_state with the selected bits replaced and every other value and bit kept.
    Json (*compose)(const Json& registry_state, const Json& changes, const Json& observation);
    // The value already present is understood and active; otherwise a restart would
    // activate something the user has not reviewed. observation is unused without one.
    void (*validate_existing)(const Json& registry_state, const Json& observation);
    // observation is exactly the state after the edit (or, restoring, before it).
    // Returns the keys this established.
    std::vector<std::string> (*verify)(const Json& observation, const Json& saved, bool restore);
};
extern const RegistryFlagGroup perf_limit_flags, all_pstate_flags, clock_vf_flags;

}  // namespace druta::ui::overrides
