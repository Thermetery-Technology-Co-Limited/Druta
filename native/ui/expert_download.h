// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "expert_profile.h"
#include <chrono>
#include <functional>
#include <optional>

namespace druta::ui {
// Blocking, for a worker thread. Throws on transport or validation failure.
std::vector<ExpertProfile> download_expert_profiles();

namespace detail {
// The reader returns a byte count, zero on EOF, or throws on failure.
std::string read_expert_response(unsigned status, std::optional<std::size_t> length,
    std::chrono::steady_clock::time_point deadline,
    const std::function<std::size_t(char*, std::size_t)>& read);
}
}
