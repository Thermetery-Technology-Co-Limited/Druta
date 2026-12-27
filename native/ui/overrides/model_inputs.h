// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Speedo and IDDQ inputs of the driver's voltage/frequency model, and the registry values
// (RMHwSpeedo*Override, RmPmgrIddq*Override) that substitute them. IDDQ values are raw model units.
//
// A capture ("vfe") is {"slot", "architecture", "captured_at", "variables", "inputs", "issues",
// "info_sha256", "control_sha256", "model_static_sha256"}. A row the driver reports in a form that is
// not understood stays out of "inputs" and is listed in "issues"; it never hides the others.
#pragma once

#include "common.h"

namespace druta::ui::overrides {

// One fresh capture, with one retry of a transient failure. Throws Error.
Json read_model_inputs(dc_gpu* gpu);
// The capture held by one pair of INFO and CONTROL packets.
Json decode_model_inputs(const Bytes& info, const Bytes& control, const std::string& slot, const Json& architecture);

// The unique, ready, unsigned input a registry value substitutes. Throws when there is none.
const Json& model_input(const Json& vfe, const std::string& name);
// The registry state with the requested substitutions ({value name: number}) set.
Json compose_model_inputs(const Json& state, const Json& changes, const Json& vfe);
// Refuses a substitution in the registry that is not active yet: a restart would activate it.
void validate_existing_model_inputs(const Json& state, const Json& vfe);

// The contract used when an IDDQ value is selected: every input and variable of the model before and after,
// {"schema", "selected", "before", "after"}, or {} without changes.
Json model_input_contract(const Json& vfe, const Json& changes);
void validate_model_input_contract(const Json& changes, const Json& saved);
std::vector<std::string> verify_model_input_contract(const Json& vfe, const Json& saved, bool restore);
// The part of a capture that contract compares. Throws when the capture is incomplete.
Json model_input_state(const Json& vfe);

// Checks a fresh capture against a receipt: its "model_peer_contracts" when present, otherwise each of its
// "named_changes" against the row saved in "model_contracts".
std::vector<std::string> verify_named_inputs(const Json& vfe, const Json& receipt, bool restore);

}  // namespace druta::ui::overrides
