// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The three groups of BIOS clock fields and what each must leave alone:
//   clock.<row>.minimum / maximum   the range of a v50 clock-table row
//   factory.<0|1>.offset            the factory offset of GPC or DRAM
//   factory.<2|3>.rated             the rated base or boost clock
// Every contract keeps the whole driver packets, so an edit that moves another
// field, or a clock request the user made, is refused.
#pragma once

#include "common.h"

#include <array>

namespace druta::ui::overrides {

// clock_table_family validates the receipt's clock_bios_changes (the v50 subset
// of the changes); the other two take all BIOS changes of the receipt.
extern const Family clock_table_family, factory_clock_family, rated_clock_family;

// The contract for changes, from a driver observation and the inspected image.
Json clock_table_contract(const Json& observation, const Json& inspection, const Json& changes);
Json factory_clock_contract(const Json& observation, const Json& inspection, const Json& changes);
Json rated_clock_contract(const Json& observation, const Json& inspection, const Json& changes);

// The clock table version behind the selected ranges (null without any), and the
// ranges a clock_table contract must cover: a v40 table is verified elsewhere.
struct ClockScope {
    Json table_version;
    Json changes;
};
ClockScope clock_bios_scope(const Json& inspection, const Json& changes);
// The receipt's clock_bios_* members agree with its changes and with the GPU at
// slot. A receipt without any of them predates the contract and passes.
void validate_clock_bios_receipt(const Json& receipt, const std::string& slot);

// ---- shared by the override families --------------------------------------------------------------------

// Exactly the members of binding(), naming one PCI function of a generation the
// readers understand. messages: members, address, ids, generation.
void check_identity(const Json& identity, const std::array<const char*, 4>& messages);

// ---- shared by the clock families -----------------------------------------------------------------------

// Clock-domain INFO: a 0x30-byte header (row mask at 4, table version at 8), then 0x180-byte rows.
inline constexpr std::size_t kClockInfo = 0x3030, kClockHeader = 0x30, kClockRow = 0x180;

inline bool is_empty_object(const Json& value) { return value.is_object() && value.empty(); }
void put16(Bytes& bytes, std::size_t at, std::int64_t value);
// A number without a fraction in low..high.
std::int64_t whole_mhz(const Json& value, std::int64_t low, std::int64_t high, const char* not_whole,
                       const char* out_of_range);
// The inspected field is stored as one plain value of this encoding at this image offset.
bool is_raw_field(const Json& field, const char* encoding, int width, int scale, std::int64_t offset);

dc_clock_bios_rows clock_rows(const Bytes& info);
// {"identity", "info_hex", "user_control"}, with null for user_control only where allowed.
void check_clock_state(const Json& state, bool with_requests);
// The state of a two-sample observation, whose decoded rows must match its packet.
Json clock_state(const Json& observation, bool with_requests);
// An inspected v50 row: where the BIOS table is and which row this is.
void check_clock_binding(const Json& binding);
// The running row of that binding: typed, alone in its API domain and named domain by the image.
dc_clock_bios_row clock_row(const Json& state, const Json& domain, const Json& binding);

// The binding of a factory record (0, 1: offsets; 2, 3: rated clocks).
void check_factory_binding(const Json& binding, int record);
void check_factory_state(const Json& state);
Json factory_state(const Json& observation);

// saved is {"schema": 1, "selected", "before", "after"} for exactly these changes.
void check_clock_contract(const Json& changes, const Json& saved, const char* message);
// {"stable_reads": 2, "state"} from two equal samples; any failure is worth one fresh attempt.
Json sample_twice(dc_gpu* gpu, Json (*once)(dc_gpu*), const char* changed);
std::vector<std::string> verify_clock_contract(const Json& observation, const Json& saved, bool restore,
                                               void (*validate)(const Json&, const Json&), Json (*state)(const Json&),
                                               const char* malformed, const char* differs);

}  // namespace druta::ui::overrides
