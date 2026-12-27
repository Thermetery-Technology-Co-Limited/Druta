// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The voltage frequency equations (VFE) the driver has loaded: two complete GET
// packets, INFO and CONTROL, holding up to 8192 rows each. They are definitions,
// not evaluated or measured rail voltages. A BIOS type 1 row is a loaded type 3
// constant and a BIOS type 7 row a loaded type 6 clamped polynomial, both at the
// same ordinal.
//
// Observation: {"schema": 1, "identity", "stable_reads": 2, "info_hex", "control_hex"}.
// Contract: {"schema": 1, "selected": {field key: row}, "before", "after"} plus a
// "kind" member for the two clamp edits. Every byte outside the selected floats
// must survive the edit and its restore.
#pragma once

#include "common.h"

namespace druta::ui::overrides {

enum class EquationEdit {
    constant,        // type 3: both bounds and the constant term
    upper_clamp,     // type 6: the upper bound only
    voltage_bounds,  // type 6: the lower and the upper bound
};

// Throws unless identity is exactly a binding() of a supported PCI adapter. subject starts the message.
void check_identity(const Json& identity, const char* subject);

// once() under the GPU lock, with one more attempt after a transient failure, or
// after any failure when any_fault is set. recover runs before the second attempt.
Json with_retry(dc_gpu* gpu, const std::function<Json()>& once, bool any_fault = false,
                void (*recover)(dc_gpu*) = nullptr);
// The second of two samples whose canonical() agree; otherwise a transient failure with this message.
Json two_samples(const std::function<Json()>& once, const char* changed, Json (*canonical)(const Json&) = nullptr);

Json read_equations(dc_gpu* gpu);
void check_equations(const Json& observation);

// The typed definition of one loaded row, which must be a present and understood row of this kind.
Json equation_row(EquationEdit edit, const Json& observation, const Json& index);
// observation with the selected floats replaced, once every selected row matched its captured binding.
Json project_equations(EquationEdit edit, const Json& observation, const Json& selections);
Json equation_contract(EquationEdit edit, const Json& observation, const Json& selections);  // {} when none
void check_equation_contract(EquationEdit edit, const Json& selections, const Json& saved);
std::vector<std::string> verify_equations(EquationEdit edit, const Json& observation, const Json& saved, bool restore);

}  // namespace druta::ui::overrides
