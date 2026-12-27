// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "public_limits.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "backend/structs.h"

namespace druta::ui::overrides {
namespace {

namespace nv = druta::backend;

// Neither contract can be judged without the driver's readback, and refusing a
// saved one here would also block its undo.
void accept_saved(const Json&, const Json&) {}

// ---- P0 clock offset ranges --------------------------------------------------------------------------

constexpr std::uint32_t kPstates20Get = 0x6FF81213;
constexpr int kIncompatibleVersion = -9;
constexpr const char* kBounds[] = {"minimum", "maximum"};

// The BIOS clock names with a public counterpart, and NVAPI's public domain ids.
struct Clock {
    const char* name;
    std::uint32_t domain;
};
constexpr Clock kClocks[] = {{"GPC", 0}, {"DRAM", 4}};

nv::Pstates20V2 read_pstates(dc_gpu* gpu) {
    require(dc_nvapi_interface_present(gpu, kPstates20Get) != 0, "NVAPI Pstates20 is unavailable", Fault::unsupported);
    for (const std::uint32_t version : {3u, 2u, 1u}) {
        // Version 1 is the same table without the trailing overvoltage rows.
        const std::size_t size = version == 1 ? sizeof(nv::Pstates20V1) : sizeof(nv::Pstates20V2);
        const std::uint32_t expected = static_cast<std::uint32_t>(size) | version << 16;
        Bytes packet(size);
        put32(packet, 0, expected);
        const int status = nvapi_call(gpu, kPstates20Get, packet);
        if (status == kIncompatibleVersion) continue;
        if (status) fail("NVAPI Pstates20 read failed: status " + std::to_string(status), Fault::transient);
        nv::Pstates20V2 table{};
        std::memcpy(&table, packet.data(), size);
        require(table.version == expected && table.num_pstates >= 1 && table.num_pstates <= 16 &&
                    table.num_clocks >= 1 && table.num_clocks <= 8 && table.num_voltages <= 4 &&
                    table.num_ov_voltages <= 4,
                "NVAPI Pstates20 returned an invalid table", Fault::transient);
        return table;
    }
    fail("NVAPI Pstates20 structure version is unsupported", Fault::unsupported);
}

// The only element that satisfies wanted, or null when there is none or more than one.
template <typename T, typename Wanted>
const T* only(const T* rows, std::uint32_t count, Wanted wanted) {
    const T* found = std::find_if(rows, rows + count, wanted);
    return found != rows + count && std::none_of(found + 1, rows + count, wanted) ? found : nullptr;
}

Json read_clock_ranges(dc_gpu* gpu) {
    GpuLock lock(gpu);
    nv::Pstates20V2 table{};
    for (int attempt = 0;; ++attempt) {
        try {
            table = read_pstates(gpu);
            break;
        } catch (const Error& error) {
            if (error.fault != Fault::transient || attempt) throw;
        }
    }
    Json rows = Json::object();
    const auto* p0 = only(table.pstates, table.num_pstates, [](const auto& state) { return state.pstate == 0; });
    if (!p0) return rows;
    for (const Clock& known : kClocks) {
        const auto* clock =
            only(p0->clocks, table.num_clocks, [&](const auto& row) { return row.domain == known.domain; });
        const bool editable = clock && clock->kind <= 1 && clock->flags & 1;
        if (!editable || clock->delta.minimum > clock->delta.maximum) continue;
        rows[known.name] = {{"domain", clock->domain},
                            {"kind", clock->kind},
                            {"flags", clock->flags},
                            {"minimum", clock->delta.minimum},
                            {"maximum", clock->delta.maximum}};
    }
    return rows;
}

// "clock.<row>.minimum" or "clock.<row>.maximum", split before the bound.
bool split_clock_key(const std::string& key, std::string& prefix, std::string& bound) {
    const std::size_t dot = key.rfind('.');
    if (key.rfind("clock.", 0) != 0 || dot <= 6) return false;
    prefix = key.substr(0, dot + 1);
    bound = key.substr(dot + 1);
    return (bound == kBounds[0] || bound == kBounds[1]) &&
           std::all_of(key.begin() + 6, key.begin() + static_cast<std::ptrdiff_t>(dot),
                       [](char c) { return c >= '0' && c <= '9'; });
}

struct ClockChange {
    std::string key, prefix, bound, domain;
};
std::vector<ClockChange> selected_clocks(const Json& inspection, const Json& changes) {
    require(changes.is_object(), "Clock range changes must be a mapping");
    std::vector<ClockChange> selected;
    for (const auto& [key, value] : changes.items()) {
        ClockChange change{key, {}, {}, {}};
        if (!split_clock_key(key, change.prefix, change.bound)) continue;
        const Json& field = field_of(inspection, key);
        if (field.is_null()) fail(key + ": the BIOS has no such clock range");
        for (const Clock& clock : kClocks)
            if (member(field, "domain") == clock.name) change.domain = clock.name;
        if (!change.domain.empty()) selected.push_back(change);
    }
    return selected;
}

Json khz(const Json& mhz) {
    if (is_integer(mhz)) {
        require(integer_in(mhz, INT32_MIN, INT32_MAX), "A clock range is out of bounds");
        return mhz.get<std::int64_t>() * 1000;
    }
    require(is_number(mhz), "A clock range needs a number in MHz");
    return mhz.get<double>() * 1000;
}

Json plan_clock_ranges(dc_gpu* gpu, const Image& image, const Json& changes) {
    if (selected_clocks(image.inspection, changes).empty()) return Json::object();
    Json ranges;
    try {
        ranges = read_clock_ranges(gpu);
    } catch (const Error& error) {
        fail(std::string("Clock range metadata is unavailable: ") + error.what(), error.fault);
    }
    return clock_range_contract(ranges, image.inspection, changes);
}

std::vector<std::string> verify_clock_ranges(const Json& observation, const Json& saved, bool restore) {
    require(saved.is_object(), "Clock range contracts must be a mapping");
    std::vector<std::string> checked;
    for (const auto& [name, contract] : saved.items()) {
        const Json& row = member(observation, name);
        if (!row.is_object()) fail(name + ": public clock range readback is unavailable");
        const Json &identity = member(contract, "identity"), &expected = member(contract, restore ? "before" : "after"),
                   &keys = member(contract, "keys");
        if (!identity.is_object() || !expected.is_object() || !keys.is_array())
            fail(name + ": malformed clock range contract");
        for (const auto& [part, value] : identity.items())
            if (member(row, part) != value) fail(name + ": public clock range identity changed");
        for (const auto& [bound, value] : expected.items())
            if (member(row, bound) != value)
                fail(name + ": public clock range does not match the expected BIOS bounds");
        for (const Json& key : keys) {
            require(key.is_string(), "Malformed clock range contract");
            checked.push_back(key);
        }
    }
    return checked;
}

// ---- temperature thresholds ---------------------------------------------------------------------------

constexpr const char* kOperatingMaximum = "thermal.operating.maximum";
// In nvmlTemperatureThresholds_t order. These are absolute; the relative
// T.Limit values of newer architectures are no substitute.
constexpr const char* kThresholds[] = {"shutdown", "slowdown", "memory_max", "gpu_max"};
constexpr int kNotSupported = 3;

Json read_thermal(dc_gpu* gpu) {
    dc_gpu_identity identity{};
    identity.size = sizeof(identity);
    void* device = nullptr;
    require(dc_gpu_identity_get(gpu, &identity) == DC_OK && !identity.pairing_error[0] &&
                dc_gpu_nvml_device(gpu, &device) == DC_OK && device,
            "A paired NVML adapter is unavailable", Fault::unsupported);
    const auto getter = reinterpret_cast<int(DC_CALL*)(void*, unsigned, unsigned*)>(
        nvml_export("nvmlDeviceGetTemperatureThreshold"));
    require(getter != nullptr, "The absolute temperature-threshold getter is unavailable", Fault::unsupported);
    GpuLock lock(gpu);
    Json rows = Json::object();
    for (unsigned index = 0; index < 4; ++index) {
        unsigned value = 0;
        int status = getter(device, index, &value);
        if (status != 0 && status != kNotSupported) status = getter(device, index, &value);
        rows[kThresholds[index]] = {{"status", status}, {"degrees_c", status ? Json() : Json(value)}};
    }
    return rows;
}

Json plan_thermal(dc_gpu* gpu, const Image& image, const Json& changes) {
    if (!changes.contains(kOperatingMaximum)) return Json::object();
    Json thresholds;
    try {
        thresholds = read_thermal(gpu);
    } catch (const Error& error) {
        fail(std::string("Operating-temperature metadata is unavailable: ") + error.what(), error.fault);
    }
    return thermal_contract(thresholds, image.inspection, changes);
}

std::vector<std::string> verify_thermal(const Json& observation, const Json& saved, bool restore) {
    require(saved.is_object(), "Thermal contracts must be a mapping");
    if (saved.empty()) return {};
    require(saved.size() == 1 && saved.contains(kOperatingMaximum), "Unknown thermal readback contract");
    const Json &contract = saved[kOperatingMaximum], &wanted = member(contract, restore ? "before" : "after");
    Json expected = member(contract, "unchanged");
    require(expected.is_object() && is_number(wanted), "Malformed thermal readback contract");
    expected["gpu_max"] = wanted;
    for (const auto& [name, degrees] : expected.items()) {
        const Json& row = member(observation, name);
        if (member(row, "status") != 0 || member(row, "degrees_c") != degrees)
            fail(name + ": temperature-threshold readback differs from the expected value");
    }
    return {kOperatingMaximum};
}

}  // namespace

Json clock_range_contract(const Json& ranges, const Json& inspection, const Json& changes) {
    Json contracts = Json::object();
    for (const ClockChange& change : selected_clocks(inspection, changes)) {
        const Json& row = member(ranges, change.domain);
        if (!row.is_object()) fail(change.key + ": public P0 offset range is unavailable");
        for (const char* bound : kBounds) {
            const Json& peer = field_of(inspection, change.prefix + bound);
            if (member(peer, "domain") != change.domain || member(peer, "units") != "MHz" ||
                member(row, bound) != khz(member(peer, "current")))
                fail(change.key + ": driver clock range differs from the decoded BIOS range");
        }
        if (!contracts.contains(change.domain)) {
            const Json bounds = {{"minimum", member(row, "minimum")}, {"maximum", member(row, "maximum")}};
            contracts[change.domain] = {{"identity",
                                         {{"domain", member(row, "domain")},
                                          {"kind", member(row, "kind")},
                                          {"flags", member(row, "flags")}}},
                                        {"before", bounds},
                                        {"after", bounds},
                                        {"keys", Json::array()}};
        }
        Json& contract = contracts[change.domain];
        contract["after"][change.bound] = khz(changes.at(change.key));
        contract["keys"].push_back(change.key);
    }
    return contracts;
}

Json thermal_contract(const Json& thresholds, const Json& inspection, const Json& changes) {
    require(changes.is_object(), "Thermal changes must be a mapping");
    if (!changes.contains(kOperatingMaximum)) return Json::object();
    const Json& wanted = changes.at(kOperatingMaximum);
    const double degrees = is_number(wanted) ? wanted.get<double>() : 0.5;
    require(degrees == std::floor(degrees) && std::abs(degrees) <= INT32_MAX,
            "Operating-temperature readback requires a whole Celsius value");
    const Json &field = field_of(inspection, kOperatingMaximum), &current = member(thresholds, "gpu_max");
    if (member(current, "status") != 0)
        fail("Operating-temperature metadata is unavailable: " + member(current, "status").dump());
    const Json& before = member(current, "degrees_c");
    require(member(field, "units") == "C" && is_number(member(field, "current")) && member(field, "current") == before,
            "The driver operating-temperature limit differs from the decoded BIOS value");
    Json unchanged = Json::object();
    for (const auto& [name, row] : thresholds.items())
        if (name != "gpu_max" && member(row, "status") == 0) unchanged[name] = member(row, "degrees_c");
    return {{kOperatingMaximum,
             {{"before", before}, {"after", static_cast<std::int64_t>(degrees)}, {"unchanged", std::move(unchanged)}}}};
}

const Family clock_range_family{"clock_contracts", "clock_ranges", read_clock_ranges,   plan_clock_ranges,
                                accept_saved,      nullptr,        verify_clock_ranges, false};
const Family thermal_family{"thermal_contracts", "thermal_thresholds", read_thermal,   plan_thermal,
                            accept_saved,        nullptr,              verify_thermal, false};

}  // namespace druta::ui::overrides
