// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Pure operations on a captured registry state: {value name: {"type", "value"}}
// with REG_BINARY (3) as lower-case hex and REG_DWORD (4) as a number. Nothing
// here touches the registry.
#pragma once

#include "common.h"

namespace druta::ui::overrides {

inline constexpr int kBinary = 3, kDword = 4;

std::string fold(std::string name);  // Windows compares value names without case
// The name already used in state for this value, or name itself.
std::string existing_name(const Json& state, const std::string& name);
// The entry for name whatever its case, or null.
const Json& entry_of(const Json& state, const std::string& name);

// The Speedo and IDDQ model-input substitutions.
bool is_model_value(const std::string& name);
bool is_iddq_value(const std::string& name);
// Values this editor captures and restores; every other value of the key is ignored.
bool is_managed(const std::string& name);
bool has_image_records(const Json& state);

// state plus one romOverrideXX record per 246 bytes of each planned patch,
// appended after the existing records, whose bytes are never touched. The driver
// replays the records over the image it reads from the card.
Json append_records(const Bytes& image, const Json& plan, const Json& state, std::int64_t version, std::int64_t oem,
                    const std::string& firmware_policy = "preserve");
// The records already in state must reproduce the running image; otherwise a
// restart would activate something the user has not reviewed.
void validate_records(const Json& state, const Bytes& image, std::int64_t version, std::int64_t oem);

// current with the names changed between before and after put back to before.
// Other values keep outside changes; a third value on a changed name is a conflict.
Json undo(const Json& before, const Json& after, const Json& current);

}  // namespace druta::ui::overrides
