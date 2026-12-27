// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Cooler limits and PWM frequency (fan.N.*), fan curves and stop temperatures
// (fan_curve.N.*, fan_stop.N.*) and the zero-RPM switch (fan.zero_rpm), each
// bound to what the driver loaded. Which policy wins and how a fan physically
// responds is not inferred.
//
// Two inventories are read. The coolers' INFO gives the client-role map and the
// PWM frequency and their CONTROL the raw duty and RPM bounds (the public cooler
// STATUS may normalise those to 30..100 and is no substitute). The policies' INFO and
// CONTROL give the curves, and the routes name the coolers each policy drives.
#pragma once

#include <map>
#include <optional>

#include "common.h"

namespace druta::ui::overrides {

extern const Family fan_bounds_family, fan_curve_family, fan_stop_family;

// The contracts from a driver observation, or {} when the changes select nothing here.
Json fan_bounds_contract(const Json& observation, const Json& inspection, const Json& changes);
Json fan_curve_contract(const Json& observation, const Json& inspection, const Json& changes);
Json fan_stop_contract(const Json& observation, const Json& inspection, const Json& changes);

// What the three families share.
namespace fans {

inline constexpr int kCapacity = 16;  // rows of every inventory below

// An RM GET whose parameters hold the inventory mask in word 1 and row r at first + r * stride.
struct Packet {
    std::uint32_t command;
    std::size_t bytes, first, stride;
};
inline constexpr Packet kCoolerInfo{0x2080852E, 0x598, 0x18, 0x58}, kCoolerControl{0x20808530, 0x3D4, 0x14, 0x3C},
    kPolicyInfo{0x20808532, 336, 16, 20}, kPolicyControl{0x20808534, 1556, 20, 96}, kRoutes{0x20808547, 332, 12, 20};

std::string command_name(const Packet& packet);         // "0x2080852E"
std::vector<int> rows_in(std::uint32_t mask);
Bytes row_of(const Bytes& bytes, const Packet& packet, int index);
Bytes get(dc_gpu* gpu, const Json& identity, const Packet& packet, const char* what, std::uint32_t mask = 0);

// The adapter an observation belongs to, and the mark of a sample that stable_read() returns.
void stamp(Json& observation, const Json& identity);
void require_stamp(const Json& observation, const std::string& what);
void require_identity(const Json& identity, const std::string& what);

// "<group>.<index>.<role>". An index that no inventory can hold becomes INT32_MAX.
struct Key {
    int index;
    std::string role;
};
std::optional<Key> split_key(const std::string& key, const std::string& group);
Json without(Json values, const std::vector<std::string>& keys);
// {index: row} of a list of rows with unique indices.
std::map<int, const Json*> indexed(const Json& rows, const char* what);
void require_unique_fields(const Json& inspection);

std::int64_t whole(const Json& value, std::int64_t low, std::int64_t high, const std::string& what);
std::int64_t duty_q16(std::int64_t percent);  // as the driver rounds the BIOS percentage

Json decode_coolers(const Bytes& info, const Bytes& control);
Json read_coolers(dc_gpu* gpu);
// {"state": identity and inventory, "bounds": {key: value}, "pwm": {"bindings", "values"}} of the understood rows.
Json cooler_shape(const Json& observation);
std::vector<int> client_ids(const Json& roles, int index);  // the client roles mapped to a cooler

Json decode_policies(const Bytes& info, const Bytes& control, const Bytes* routes);
// The BIOS tables must describe the same routes and cooler roles as the driver.
// Returns the BIOS record of each policy.
std::map<int, const Json*> bios_policies(const Json& inspection, const Json& decoded, const Json& roles);
// One policy's BIOS record and fields must equal the loaded row: identity, modes, stop flags and every value.
void require_bios_policy(const Json& bios, const Json& row, const Json& inspection, const std::string& what);

}  // namespace fans
}  // namespace druta::ui::overrides
