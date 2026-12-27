// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The user's rail requests across a GPU restart: a capture of every rail's six
// signed offsets and the voltage boost, their exact replay, and the startup REL
// adjustment (registry value FixBlackScreenIssue) the driver applies by itself.
//
// Capture: {"schema": 1, "identity", "info_hex", "native_hex", "public": {rail: packet hex},
// "rail_identity": {rail: {"name", "policy_type", "control_type"}}, "boost_percent",
// "complete", "missing_indices", "policy"}. A rail the driver reports without a
// readable request leaves the capture incomplete: readable, but never replayable.
#pragma once

#include "common.h"

namespace druta::ui::overrides {

// ---- capture and replay ------------------------------------------------------------------------------------

Json read_requests(dc_gpu* gpu);           // the capture; an Error keeps the failed read's fault
void check_requests(const Json& capture);  // a capture is self-consistent; its policy member is only context
// The capture with six new offsets per named rail ({rail: [6 x int32 uV]}) and a new boost; null keeps the old.
Json project_requests(const Json& capture, const Json& offsets_uv, const Json& boost_percent);
Json requested(const Json& capture);  // every request and opaque byte: the capture without the firmware's policy
Json opaque(const Json& capture);     // what a replay must find unchanged: requested() with all requests zeroed

// A replay that was dispatched but not verified. The rails may hold any mix of old and
// new requests; the caller owns recovery. result is what replay_requests would have returned.
struct ReplayError : Error {
    ReplayError(const std::string& message, Json details) : Error(message), result(std::move(details)) {}
    Json result;
};
// Issues exactly one SET of the captured requests, never repeated, and reads everything back.
// Returns {"attempted", "status", "before", "desired", "after", "write_error",
// "readback_error", "verified"}. Any Error other than ReplayError precedes the SET.
// The caller records the attempt durably before calling.
Json replay_requests(dc_gpu* gpu, const Json& capture);

// Throws unless the capture holds exactly the requests of observation (a voltage limits
// observation) and belongs to the GPU at slot.
void bind_replay(const Json& capture, const Json& observation, const std::string& slot);
// The receipt's "voltage_replay_contracts" for the two voltage contracts: {"schema": 1, "before": capture},
// or {} without a voltage edit or, at zero boost, without a complete replay capability.
Json prepare_replay(dc_gpu* gpu, const std::string& slot, const Json& ceiling_contract, const Json& rel_contract);
// The receipt's saved replay after checking it against the same two contracts; {} when it has none.
Json validate_replay(const Json& receipt, const std::string& slot, const Json& ceiling_contract,
                     const Json& rel_contract);

// ---- startup REL adjustment ----------------------------------------------------------------------------------

inline constexpr const char* kStartupField = "rail_rel_adjustment";  // the only key of "startup_changes"
inline constexpr const char* kStartupValue = "FixBlackScreenIssue";

Json startup_selected(const Json& changes);     // {} or the one startup change, which must stand alone
int startup_dword(const Json& enabled);         // 1 forces the adjustment, 2 suppresses it; absent is neither
Json compose_startup(const Json& snapshot, const Json& changes);  // the registry state with the value set

Json read_startup(dc_gpu* gpu);                 // {"schema": 1, "requests": capture, "equations"}
void check_startup(const Json& observation);
Json startup_contract(const Json& observation, const Json& changes);  // pure; {} when nothing is selected
Json plan_startup(dc_gpu* gpu, const Json& changes);                  // reads, then startup_contract
void validate_startup(const Json& changes, const Json& saved);
// The saved startup contract of a receipt after checking the whole receipt around it; {} when it has none.
Json validate_startup_receipt(const Json& receipt, const std::string& slot);

// After the restart and before the replay: the driver applied the adjustment. Offsets and boost
// it reset are still pending, so this never stands in for verify_startup.
std::vector<std::string> verify_startup_requests(const Json& capture, const Json& saved);
std::vector<std::string> verify_startup_activation(const Json& observation, const Json& saved);
// After the replay, or after a restore: the exact final state.
std::vector<std::string> verify_startup(const Json& observation, const Json& saved, bool restore);

}  // namespace druta::ui::overrides
