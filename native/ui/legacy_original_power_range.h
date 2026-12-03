// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "power_weight_capture.h"
#include "power_weight_registry_host.h"
#include <filesystem>

namespace druta::ui {
// An active Python registry journal must prove the original from its entire chain.
// Missing/inactive pointer returns nullopt. Invalid evidence throws.
std::optional<std::vector<uint8_t>> legacy_original_power_image(const PowerWeightCapture& capture);
std::optional<std::vector<uint8_t>> legacy_original_power_image(
    const PowerWeightCapture& capture, const std::filesystem::path& state_directory,
    const PowerWeightRegistryReader& registry_reader);
}
