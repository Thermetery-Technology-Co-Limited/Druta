// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "expert_profile.h"
#include <drutacore/drutacore.h>
#include <optional>

namespace druta::ui {
// Local, single-load authorization. Never parsed from a catalog or a saved tune.
struct ExpertRequest {
    ExpertProfile profile;
    std::uint64_t generation;
    std::string slot, uuid;
    std::uint16_t device_id;
    bool override_mismatch = false;

    bool matches(const dc_gpu_identity& id) const;
};
std::optional<std::uint16_t> expert_device_id(const dc_gpu_identity&);
}
