// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The rail limits the firmware reports, the rail CONTROL packets holding the
// retained offset requests, and the BIOS minimum-voltage (VMIN) family checked
// against them. The reported limits are quantized to the regulator's steps, so an
// edit must read back exactly; a rounded result is refused, never accepted.
//
// Policy: {"identity", "rails": {"0"|"1": {"name", "type", "control_type", "boost_uv",
// "policy_uv": {five limits}, "offsets_uv": {four signed requests}}}}. A missing
// peer rail does not hide an understood one.
#pragma once

#include <array>
#include <map>
#include <optional>

#include "common.h"

namespace druta::ui::overrides {

struct VoltageRail {
    const char* name;
    int type;  // the discriminator its status record carries
};
inline constexpr std::array<VoltageRail, 2> kVoltageRails{{{"NVVDD", 1}, {"MSVDD", 3}}};
inline constexpr std::array<const char*, 5> kRailLimits{"reliability", "alt_reliability", "overvoltage", "effective",
                                                        "vmin"};
inline constexpr std::array<const char*, 4> kRailOffsets{"reliability", "alt_reliability", "overvoltage", "vmin"};

// The members of changes named "voltage.<0|1>.<suffix>". Throws when changes is not an object.
Json rail_fields(const Json& changes, std::initializer_list<const char*> suffixes);
inline std::string rail_index(const std::string& key) { return key.substr(8, 1); }  // of such a field key
// The value of an integer or whole float; nothing for any other JSON value or beyond 2^53.
std::optional<std::int64_t> whole(const Json& value);

// identities, when given, are the rails' types from the native INFO packet; otherwise kVoltageRails applies.
Json read_voltage_policy(dc_gpu* gpu, const std::map<int, int>* identities = nullptr);
// any_type accepts the alternative rail types a read with identities can return.
void check_voltage_policy(const Json& policy, bool any_type = false);
Json voltage_floor_contract(const Json& policy, const Json& inspection, const Json& changes);
extern const Family voltage_floor_family;

// ---- raw rail CONTROL packets: {"identity", "rails": {index: {"version", "payload_hex"}}} -------------------

inline constexpr std::uint32_t kRailControlV2 = 0x20AC8, kRailControlV1 = 0x10AC8;
inline constexpr std::size_t kRailControlBytes = 0xAC8;
// The byte offset of a rail's row: its type word, then six signed microvolt requests of
// which the first four are kRailOffsets. The meaning of the remaining bytes is unknown.
constexpr std::size_t rail_row(std::size_t rail) { return 0x48 + rail * 0x54; }

// One rail's packet, or null when the driver refuses this structure version. It must agree
// with policy; requests that differ from the policy's offsets fail as Fault::unstable.
Json rail_control(dc_gpu* gpu, const std::string& index, std::uint32_t version, const Json& policy);
Json read_rail_controls(dc_gpu* gpu, const Json& policy);
void check_rail_controls(const Json& controls, const Json& policy);

}  // namespace druta::ui::overrides
