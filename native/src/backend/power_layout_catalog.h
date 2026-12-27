// Druta - a monitor and tuner for NVIDIA GPUs.
// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The measured layouts of the current-policy packets, maintained by hand.
//
// A row is keyed by the exact unmodified power GET: its command, packet bytes
// and parameter bytes. The command belongs in the key because two families can
// present the same packet geometry with different command mappings. Where rows
// share a key, the primary layout comes first and the others follow in the
// order they are tried; read-only INFO probes tell them apart. A row holds the
// packet bytes of kPowerGetCommands and its mapped commands, then the base and
// stride of the INFO, STATUS and CONTROL records and the two mask words.
#pragma once

#include "backend/power_layouts.h"

namespace druta::backend::catalog {

struct KeyedLayout {
    PowerLayoutKey key;
    PowerLayout layout;
};

static_assert(sizeof(kPowerGetCommands) / sizeof(kPowerGetCommands[0]) == 4);
static_assert(kPowerGetCommands[0] == 0x2080A618);
static_assert(kPowerGetCommands[1] == 0x2080A619);
static_assert(kPowerGetCommands[2] == 0x2080A61A);
static_assert(kPowerGetCommands[3] == 0x2080E61B);

inline constexpr KeyedLayout kPowerLayouts[] = {
    {{0x20802612, 2524, 2456},
     {{5008, 14148, 2108, 2108}, true, {0x20802618, 0x20802619, 0x2080261A, 0x2080261B},
      52, 116, 12, 372, 4, 52, 0, 0}},
    {{0x20802612, 3548, 3480},
     {{5520, 69148, 2124, 2124}, true, {0x20802618, 0x20802619, 0x2080261A, 0x2080261B},
      60, 132, 100, 2088, 20, 52, 0, std::nullopt}},
    // The packet geometry of the row above through the A612 family, but not the
    // same records: 128-byte INFO and 2136-byte STATUS. Measured on a GP106, where
    // every 26xx size is refused; each base and stride was solved against live
    // descriptors.
    {{0x2080A612, 3548, 3480},
     {{5392, 70684, 2124, 2124}, false, {0, 0, 0, 0},
      60, 128, 100, 2136, 20, 52, 0, std::nullopt}},
    {{0x2080A612, 11748, 11680},
     {{8620, 172080, 4432, 4432}, false, {0, 0, 0, 0},
      88, 228, 112, 5204, 20, 124, std::nullopt, std::nullopt}},
    // INFO and CONTROL as above, but a STATUS block 1032 bytes shorter with an
    // 8-byte shorter header and 32-byte shorter records. Measured on a GP106, where
    // 171048 is the only size accepted between 140000 and 210000. Base 0x68 and
    // stride 0x1434 are the only pair for which all ten occupied policies' types
    // match INFO and every effective value lies inside its INFO bounds.
    {{0x2080A612, 11740, 11672},
     {{8620, 171048, 4432, 4432}, false, {0, 0, 0, 0},
      88, 228, 104, 5172, 20, 124, std::nullopt, std::nullopt}},
    // STATUS and CONTROL as above, with a 216-byte INFO record. Measured on the same
    // GP106 under another driver, where the 8620- and 8632-byte INFO GETs are both
    // refused; every block was solved again against live descriptors.
    {{0x2080A612, 3676, 3608},
     {{8236, 171048, 4432, 4432}, false, {0, 0, 0, 0},
      88, 216, 104, 5172, 20, 124, std::nullopt, std::nullopt}},
    {{0x2080A612, 54420, 54352},
     {{20000, 396024, 13840, 13840}, false, {0, 0, 0, 0},
      204, 252, 156, 5920, 20, 196, std::nullopt, std::nullopt}},
    // The same power GET as the row above, but its 20000-byte INFO GET is rejected
    // on the measured GA104. nvapi64 pairs these sizes with A618, A619 and A61A.
    // Record bases were checked against every occupied policy's
    // INFO type.
    {{0x2080A612, 54420, 54352},
     {{8632, 190272, 6356, 6356}, false, {0, 0, 0, 0},
      88, 228, 128, 5772, 20, 184, std::nullopt, std::nullopt}},
    // Sizes from the implementation DLL's own dispatch of A618, A619 and A61A. On
    // AD103 the masks were echoed and every occupied policy's type agreed, while
    // both INFO sizes above were refused. The accepted INFO GET selects the row.
    {{0x2080A612, 54420, 54352},
     {{20512, 397048, 13876, 13876}, false, {0, 0, 0, 0},
      204, 260, 156, 5936, 20, 196, std::nullopt, std::nullopt}},
    // Compact INFO, STATUS and CONTROL blocks behind the same power GET. On GP107
    // and GA104 the live masks, all occupied record types and the requested and
    // effective bounds agree at these bases and strides.
    {{0x2080A612, 3676, 3608},
     {{7724, 149928, 4172, 4172}, false, {0, 0, 0, 0},
      88, 200, 104, 4520, 20, 116, std::nullopt, std::nullopt}},
    // The 26xx commands with the compact records of the A612 family. The TITAN Xp
    // driver rejects the larger INFO and STATUS blocks; all 13 occupied policies
    // matched across INFO, CONTROL and STATUS.
    {{0x20802612, 3548, 3480},
     {{5392, 70684, 2124, 2124}, true, {0x20802618, 0x20802619, 0x2080261A, 0x2080261B},
      60, 128, 100, 2136, 20, 52, 0, std::nullopt}},
};

}  // namespace druta::backend::catalog
