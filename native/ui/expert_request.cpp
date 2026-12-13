// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "expert_request.h"

namespace druta::ui {
std::optional<std::uint16_t> expert_device_id(const dc_gpu_identity& id) {
    if (id.pairing_error[0] || !id.slot[0] || !id.uuid[0]) return {};
    const auto nvapi = id.nvapi_ok && id.nvapi_selected ? id.nvapi_devid : 0u;
    const auto nvml = id.nvml_ok && id.nvml_selected && id.nvml_has_devid ? id.nvml_devid : 0u;
    // The core pairs providers and supplies the canonical slot. NVAPI
    // reports a zero PCI domain even when NVML reports a different one.
    if (nvapi && nvml && nvapi != nvml) return {};
    const auto value = nvapi ? nvapi : nvml;
    if (!value || value >= 0xffff) return {};
    return static_cast<std::uint16_t>(value);
}

bool ExpertRequest::matches(const dc_gpu_identity& id) const {
    return device_id == expert_device_id(id) && uuid == id.uuid && slot == id.slot &&
        (profile.device_id == device_id || override_mismatch);
}
}
