// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "power_weight_registry.h"
#include <cstdint>
#include <string>
#include <vector>

namespace druta::ui {

struct MaxwellPowerRow {
    uint32_t policy = 0;
    uint32_t row_offset = 0; // Absolute offset in the supplied image, including any wrapper.
    uint32_t min_mw = 0, rated_mw = 0, max_mw = 0;
};

struct MaxwellPowerInspection {
    bool ok = false;
    std::string message;
    uint32_t selector_version = 0;
    uint8_t selector_oem = 0;
    std::vector<MaxwellPowerRow> rows; // Ordered class-1 board policies in mW.
};

struct MaxwellPowerEdit {
    uint32_t policy = 0, expected_max_mw = 0, requested_max_mw = 0;
};

struct MaxwellPowerPlan {
    bool ok = false;
    std::string message;
    std::vector<uint8_t> expected_image;
    std::vector<PowerWeightRegistryPatch> patches;
    uint32_t selector_version = 0;
    uint8_t selector_oem = 0;
    uint32_t policy = 0, before_max_mw = 0, after_max_mw = 0, min_mw = 0, rated_mw = 0;
};

// Pure inspection and planning. The caller supplies a captured ROM image and
// the adapter's independently established architecture and PCI device ID.
// A 0x800-byte NVGI wrapper is accepted; offsets and expected bytes refer to
// the complete supplied image. Planning requires an intact source ROM checksum
// so an edited image cannot be used as a new baseline. Non-no-op values that
// leave that checksum unchanged are refused. A same-value plan has no patches
// and returns the original image as expected_image.
MaxwellPowerInspection inspect_maxwell_power_table(const std::vector<uint8_t>& image,
                                                   uint32_t architecture, uint32_t device_id);
MaxwellPowerPlan plan_maxwell_power_table(const std::vector<uint8_t>& image,
                                         uint32_t architecture, uint32_t device_id,
                                         const MaxwellPowerEdit& edit);
bool verify_maxwell_power_table(const MaxwellPowerPlan& plan,
                                const std::vector<uint8_t>& actual_image) noexcept;

} // namespace druta::ui
