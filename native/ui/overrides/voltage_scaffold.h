// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Installing the voltage policy offset definitions ("scaffold"): for each rail
// policy one constant equation of 0 uV in front of the policy's own equation.
// The driver can then change that constant while it runs, which moves only this
// policy. The equations need a BIOS override and a GPU restart, so they are a
// transaction of their own; the planner and the check of what the driver loaded
// are shared with the live offset controls.
//
// The live controls recognise the definitions through a file in Druta's state
// folder (voltage_scaffold_receipt.h), a format shared with the former Python
// frontend. The transaction creates that file before the registry can load the
// definitions and deletes it once a restart has shown that they are gone.
#pragma once

#include "transaction.h"

namespace druta::ui::overrides {

// The receipt member and change group: {"voltage.<rail>.<REL|ALT|OV|VMIN>.offset": 0}.
inline constexpr const char* kScaffoldChanges = "scaffold_changes";

// Contract: {"schema": 1, "before": the voltage limits observation, "before_image_sha256",
// "original_image_hex", "variable_info_hex", "requests": [[rail, role]], "heads", "unsupported"}.
// Its image patches depend on several reads at once, so plan is null; see plan_scaffold().
extern const Family voltage_scaffold_family;

// What an edit asked for, "all" or a list of keys, as a change group.
Json scaffold_selected(const Json& asked);
// Reads the GPU and plans the definitions. For "all" these are the ones this image and
// driver support, the others are listed in "unsupported".
Json plan_scaffold(dc_gpu* gpu, const Bytes& image, const Json& asked);
Json scaffold_changes(const Json& contract);  // the change group of a contract
Json scaffold_patches(const Json& contract);  // in the form of plan_bios_edit()

std::filesystem::path scaffold_profile_path(Host& host, const std::string& slot);
void require_no_profile(Host& host, const Target& target);  // someone's definitions are or were installed
Json scaffold_profile(const Json& receipt);  // the file of a receipt, all offsets 0, as the live controls accept it
// Deletes the file if it is the one of this receipt, whatever offsets were saved in it since.
// Returns why it is still there, or an empty text.
std::string remove_scaffold_profile(Host& host, const Json& receipt);

// A restart resets the live offsets, so a voltage edit captured with them could not be verified.
void require_zero_offsets(dc_gpu* gpu, Host& host, const Target& target);

// Whether the definitions can be installed now. Reads the GPU; throws when a read failed that may succeed later.
struct ScaffoldStatus {
    enum class State { available, installed, unavailable };
    State state = State::unavailable;
    std::string message;  // what is not available and why, or what stands in the way of removing them
    Json receipt;         // execute() with restore removes the definitions; null when it cannot
    std::vector<std::string> supported, unsupported;  // when available
};
ScaffoldStatus scaffold_status(dc_gpu* gpu, Host& host);

}  // namespace druta::ui::overrides
