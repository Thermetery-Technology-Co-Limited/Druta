// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "bug_report.h"
#include "app_version.h"
#include "backend.h"
#include "power_weights_service.h"
#include "profile_io.h"
#include "session.h"
#include "vbios_override_inventory.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace druta::ui {
namespace {
using Json = ProfileJson;
Json number(const std::optional<double>& n) {
    return n && std::isfinite(*n) ? Json(*n) : Json(nullptr);
}
Json number(double n) { return std::isfinite(n) ? Json(n) : Json(nullptr); }
const char* availability(Availability a) {
    switch (a) {
    case Availability::available: return "available";
    case Availability::unsupported: return "unsupported";
    case Availability::transient: return "transient";
    default: return "unknown";
    }
}
Json control(const ControlState& c) {
    return {{"availability", availability(c.availability)}, {"writable", c.writable},
        {"stock_writable", c.stock_writable}, {"current", number(c.current)},
        {"minimum", number(c.low)}, {"maximum", number(c.high)},
        {"initial_restore_reference", number(c.stock)}, {"step", number(c.step)},
        {"unit", c.unit}};
}
bool path_line(const std::string& line) {
    for (std::size_t i = 0; i + 2 < line.size(); ++i) {
        if (std::isalpha(static_cast<unsigned char>(line[i])) && line[i+1] == ':' &&
            (line[i+2] == '\\' || line[i+2] == '/')) return true;
        if (line[i] == '\\' && line[i+1] == '\\') return true;
    }
    return line.find("/Users/") != std::string::npos || line.find("/home/") != std::string::npos;
}
// Error strings come from several backends and can contain a local helper or
// profile path. Drop that entire line instead of guessing where a path ends.
std::string public_text(const std::string& input, const std::string& selected_uuid) {
    std::istringstream in(input);
    std::ostringstream out;
    std::string line;
    while (std::getline(in, line)) {
        if (line.size() > 4096) line.resize(4096);
        if (path_line(line)) { out << "[line omitted: local path]\n"; continue; }
        if (!selected_uuid.empty()) for (std::size_t pos = 0; (pos = line.find(selected_uuid, pos)) != std::string::npos;) {
            line.replace(pos, selected_uuid.size(), "[GPU UUID omitted]");
            pos += sizeof("[GPU UUID omitted]") - 1;
        }
        for (std::size_t pos = 0; (pos = line.find("GPU-", pos)) != std::string::npos;) {
            std::size_t end = pos + 4;
            while (end < line.size() && (std::isalnum(static_cast<unsigned char>(line[end])) || line[end] == '-')) ++end;
            line.replace(pos, end-pos, "[GPU UUID omitted]");
            pos += sizeof("[GPU UUID omitted]") - 1;
        }
        for (char& ch : line) if (static_cast<unsigned char>(ch) < 0x20 && ch != '\t') ch = '?';
        out << line << '\n';
    }
    return out.str();
}
void u16(std::vector<std::uint8_t>& out, std::uint16_t n) {
    out.push_back(static_cast<std::uint8_t>(n)); out.push_back(static_cast<std::uint8_t>(n >> 8));
}
void u32(std::vector<std::uint8_t>& out, std::uint32_t n) {
    u16(out, static_cast<std::uint16_t>(n)); u16(out, static_cast<std::uint16_t>(n >> 16));
}
void bytes(std::vector<std::uint8_t>& out, const std::string& s) {
    out.insert(out.end(), s.begin(), s.end());
}
std::uint32_t crc32(const std::string& s) {
    std::uint32_t crc = 0xffffffffu;
    for (unsigned char c : s) {
        crc ^= c;
        for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}
}

BugReport capture_bug_report(const SessionSnapshot& s, const std::string& windows_version) {
    BugReport result; result.target = app_target(s);
    const auto& d = s.data;
    const auto& id = d.identity;
    Json info = {
        {"schema", 1}, {"app_version", DRUTA_APP_VERSION}, {"windows_version", windows_version},
        {"adapter", {{"name", id.name}, {"driver", id.driver}, {"vbios", id.vbios},
            {"nvapi_device_id", id.nvapi_devid}, {"nvapi_subsystem_id", id.nvapi_subsys},
            {"nvml_device_id", id.nvml_has_devid ? Json(id.nvml_devid) : Json(nullptr)},
            {"nvml_subsystem_id", id.nvml_has_devid ? Json(id.nvml_subsys) : Json(nullptr)},
            {"nvapi_available", bool(id.nvapi_ok)}, {"nvml_available", bool(id.nvml_ok)},
            {"pairing_verified", id.pairing_error[0] == 0}}},
        {"session", {{"generation", s.generation}, {"revision", s.revision},
            {"completed_reads", s.completed_reads}, {"completed_actions", s.completed_actions},
            {"connected", d.connected}, {"opening", s.opening}, {"busy", s.busy}, {"paused", s.paused},
            {"telemetry_stale_mask", s.telemetry_stale_mask}, {"curve_stale", s.curve_stale},
            {"fan_duty_stale_mask", s.fan_duty_stale_mask}, {"fan_rpm_stale_mask", s.fan_rpm_stale_mask},
            {"last_action_ok", s.last_action_ok}, {"last_action_may_have_changed", s.last_action_may_have_changed},
            {"last_action_requested", number(s.last_action_requested)},
            {"last_action_readback", number(s.last_action_readback)}}},
        {"controls", Json::object()}, {"clock_offsets", Json::array()},
        {"power_policies", Json::array()}, {"rail_limits", Json::array()},
        {"rail_readouts", Json::array()}, {"cached_rail_getters", Json::array()},
        {"vf_points", Json::array()},
        {"clock_domain_pairs", Json::array()},
        {"curve", {{"points", d.curve.size()}, {"writable", d.curve_writable},
            {"reset_writable", d.curve_reset_writable}, {"step_khz", d.curve_step_khz},
            {"wire_divisor", d.curve_freq_div}, {"max_abs_delta_khz", d.curve_max_abs_delta_khz}}},
        {"power", {{"nvml_enforced_w", number(d.enforced_power_w)},
            {"native_effective_w", number(d.native_power_limit_w)},
            {"inspected_xoc_max_w", number(d.inspected_xoc_max_w)}}},
        {"modes", {{"xoc_known", d.xoc_known}, {"xoc_enabled", d.xoc_enabled},
            {"rail_known", d.rail_mode_known}, {"rail_enabled", d.rail_mode_enabled},
            {"i2c_gate", d.i2c.gate}}}
    };
    const char* names[]{"core_offset", "memory_offset", "board_power", "fan_duty", "voltage_boost"};
    for (std::size_t i = 0; i < d.controls.size(); ++i) info["controls"][names[i]] = control(d.controls[i]);
    for (const auto& row : d.advanced_controls) info["clock_offsets"].push_back({
        {"kind", static_cast<int>(row.id.kind)}, {"control_index", row.id.domain},
        {"private_domain", row.observed_private_domain ? Json(*row.observed_private_domain) : Json(nullptr)},
        {"request", control(row.state)}, {"can_verify", row.can_verify},
        {"clock_check", row.clock_check ? Json(static_cast<int>(*row.clock_check)) : Json(nullptr)}});
    for (const auto& row : d.power_policies) info["power_policies"].push_back({
        {"policy", row.id}, {"channel", row.channel ? Json(*row.channel) : Json(nullptr)},
        {"type", row.policy_type ? Json(*row.policy_type) : Json(nullptr)},
        {"named_current", row.named_current}, {"core_current", row.core_current},
        {"request", control(row.state)}, {"observed_amps", number(row.observed_amps)},
        {"limit_amps", number(row.limit_amps)}, {"observed_watts", number(row.observed_watts)},
        {"limit_watts", number(row.limit_watts)}});
    for (const auto& row : d.rail_controls) info["rail_limits"].push_back({
        {"rail", row.id.rail}, {"field", row.id.field}, {"request", control(row.state)},
        {"estimated_base_mv", number(row.estimated_base_mv)}, {"request_available", row.request_available}});
    for (std::size_t rail = 0; rail < DC_RAILS_COUNT; ++rail) {
        Json readout = {{"rail", rail}, {"writer_evidence", d.rail_writer_evidence[rail]}};
        if (d.rail_readouts) {
            const auto& r = (*d.rail_readouts)[rail];
            readout["listed"] = r.listed; readout["stale"] = r.stale;
            readout["boost_mv"] = number(r.boost_mv);
            if (r.state) readout["state"] = {{"live_mv", number(r.state->live)},
                {"reliability_mv", number(r.state->reliability)},
                {"alt_reliability_mv", number(r.state->alt_reliability)},
                {"overvoltage_mv", number(r.state->overvoltage)},
                {"effective_mv", number(r.state->effective)}, {"vmin_mv", number(r.state->vmin)}};
        }
        info["rail_readouts"].push_back(std::move(readout));
    }
    if (d.rail_getter_cache) for (int which = 0; which < 2; ++which)
        for (int rail = 0; rail < 2; ++rail) {
            const auto& entry = d.rail_getter_cache->diagnostics[which][rail];
            if (entry.present) info["cached_rail_getters"].push_back({
                {"function", which}, {"rail", rail}, {"version", entry.version},
                {"status", entry.status}, {"valid", bool(entry.valid)}, {"attempts", entry.attempts}});
        }
    for (const auto& pair : d.clock_domain_pairs)
        info["clock_domain_pairs"].push_back({{"control_index", pair.control}, {"private_domain", pair.domain}});
    for (const auto& point : d.curve) info["vf_points"].push_back({
        {"index", point.idx}, {"voltage_mv", number(point.volt_mv)},
        {"frequency_mhz", number(point.freq_mhz)}, {"delta_khz", point.delta_khz}});
    if (d.power_weights) {
        const auto& p = *d.power_weights;
        info["power_table"] = {{"image_available", p.image.ok}, {"table_version", p.image.table_version},
            {"header_size", p.image.header_size}, {"row_stride", p.image.stride},
            {"row_count", p.image.count}, {"maxwell_experiment_available", p.maxwell_power},
            {"maxwell_min_mw", p.maxwell_min_mw}, {"maxwell_rated_mw", p.maxwell_rated_mw},
            {"maxwell_max_request_mw", p.maxwell_max_request_mw},
            {"relationship_count", p.image.relationship_count}, {"policies", Json::array()},
            {"relationships", Json::array()}};
        if (p.maxwell_current) info["power_table"]["maxwell_current"] = {
            {"policy", p.maxwell_current->policy}, {"expected_max_mw", p.maxwell_current->expected_max_mw},
            {"requested_max_mw", p.maxwell_current->requested_max_mw}};
        for (const auto& row : p.image.policies) {
            Json item = {{"index", row.index}, {"bios_type", row.bios_type}, {"qualified", row.qualified}};
            if (row.metadata) item["metadata"] = {{"policy", row.metadata->policy}, {"type", row.metadata->type},
                {"channel", row.metadata->channel}, {"unit", row.metadata->unit},
                {"minimum", row.metadata->minimum}, {"default", row.metadata->default_value},
                {"maximum", row.metadata->maximum}};
            info["power_table"]["policies"].push_back(std::move(item));
        }
        for (const auto& row : p.image.relationships) info["power_table"]["relationships"].push_back({
            {"index", row.index}, {"kind", row.kind}, {"target", row.target},
            {"weight_raw", row.weight_raw ? Json(*row.weight_raw) : Json(nullptr)},
            {"qualified", row.qualified}});
    } else info["power_table"] = nullptr;
    if (d.firmware_inventory) {
        info["vbios_override"] = Json::array();
        for (const auto& family : d.firmware_inventory->families)
            info["vbios_override"].push_back({{"family", family.name}, {"identified", family.identified}});
    } else info["vbios_override"] = nullptr;

    const auto device = public_text(selected_device_report(s).text, id.uuid);
    std::ostringstream log;
    log << "Last " << std::min<std::size_t>(100, s.log.size()) << " retained session entries (oldest first).\n"
        << "No extra hardware read was made for this export.\n\n";
    const auto first = s.log.size() > 100 ? s.log.size() - 100 : 0;
    for (std::size_t i = first; i < s.log.size(); ++i) {
        const auto& entry = s.log[i];
        log << '#' << entry.id << (entry.ok ? " [ok] " : " [error] ") << public_text(entry.message, id.uuid);
    }
    std::string readme =
        "# Druta bug report\n\n"
        "Attach this ZIP to a GitHub issue after reviewing its contents. Druta did not upload anything.\n"
        "This report contains cached readings only. A missing value is not zero, and a request is not proof of physical effect.\n"
        "The archive excludes GPU UUIDs, local path lines, profiles, ROM bytes, registry images, and screenshots.\n"
        "Other free-form driver messages may still identify your setup; review before publishing.\n\n"
        "For V/F curve failures, also run the bundled druta-probe.exe and attach its\n"
        "druta-probe-report.txt. That separate read-only probe captures complete NVAPI\n"
        "V/F and boost getter replies, including unknown fields. Review its raw data\n"
        "before publishing. This cached ZIP alone cannot decode an unavailable curve.\n\n"
        "## Describe the problem\n\n"
        "- What did you ask Druta to do?\n"
        "- What happened, and what did you expect?\n"
        "- Steps to reproduce:\n"
        "- Does the same request work in another driver or application?\n\n"
        "Files: `session.json` (structured state), `device-report.txt` (readable snapshot), "
        "`recent-operations.txt` (up to 100 retained events).\n";
    result.files = {{"README.md", std::move(readme)},
        {"session.json", info.dump(2, ' ', false, Json::error_handler_t::replace)},
        {"device-report.txt", device}, {"recent-operations.txt", log.str()}};
    return result;
}

std::vector<std::uint8_t> encode_bug_report_zip(const BugReport& report) {
    if (report.files.empty() || report.files.size() > 16) throw std::invalid_argument("Unexpected bug-report file count");
    std::vector<std::uint8_t> out, directory;
    for (const auto& file : report.files) {
        const auto& name = file.first;
        const auto& data = file.second;
        if (name.empty() || name.size() > 255 || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") != std::string::npos ||
            data.size() > 2 * 1024 * 1024 || out.size() + data.size() > 8 * 1024 * 1024)
            throw std::invalid_argument("Bug-report entry exceeds its bounds");
        const auto offset = static_cast<std::uint32_t>(out.size());
        const auto size = static_cast<std::uint32_t>(data.size());
        const auto checksum = crc32(data);
        u32(out, 0x04034b50); u16(out, 20); u16(out, 0); u16(out, 0);
        u16(out, 0); u16(out, 0); u32(out, checksum); u32(out, size); u32(out, size);
        u16(out, static_cast<std::uint16_t>(name.size())); u16(out, 0); bytes(out, name); bytes(out, data);
        u32(directory, 0x02014b50); u16(directory, 20); u16(directory, 20); u16(directory, 0); u16(directory, 0);
        u16(directory, 0); u16(directory, 0); u32(directory, checksum); u32(directory, size); u32(directory, size);
        u16(directory, static_cast<std::uint16_t>(name.size())); u16(directory, 0); u16(directory, 0);
        u16(directory, 0); u16(directory, 0); u32(directory, 0); u32(directory, offset); bytes(directory, name);
    }
    if (out.size() + directory.size() + 22 > 8 * 1024 * 1024) throw std::invalid_argument("Bug-report ZIP exceeds its bounds");
    const auto start = static_cast<std::uint32_t>(out.size());
    out.insert(out.end(), directory.begin(), directory.end());
    u32(out, 0x06054b50); u16(out, 0); u16(out, 0);
    u16(out, static_cast<std::uint16_t>(report.files.size())); u16(out, static_cast<std::uint16_t>(report.files.size()));
    u32(out, static_cast<std::uint32_t>(directory.size())); u32(out, start); u16(out, 0);
    return out;
}
}
