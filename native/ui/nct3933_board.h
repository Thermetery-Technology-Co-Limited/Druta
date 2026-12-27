// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <filesystem>
#include <string>

namespace druta::ui {
// How the outputs of an NCT3933U are shown, remembered per card UUID and controller address
// in nct3933-board.json (shared with the Python app). It never changes what is written.
enum class Nct3933Display { raw_ua, board_mv };
struct Nct3933Board { std::string uuid; std::uint32_t port = 0, addr7 = 0; };
// Raw for a card without a UUID or a stored choice. Both throw std::runtime_error for a file
// that is not a valid settings document; it is then left as it is.
Nct3933Display load_nct3933_display(const std::filesystem::path&, const Nct3933Board&);
// False when the card has no UUID to remember it by.
bool save_nct3933_display(const std::filesystem::path&, const Nct3933Board&, Nct3933Display);
}
