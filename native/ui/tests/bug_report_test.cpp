// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "app_version.h"
#include "bug_report.h"
#include "power_weights_service.h"
#include "profile_io.h"
#include "session.h"
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <string>

using namespace druta::ui;
namespace {
int failures = 0;
void check(bool ok, const char* message) {
    if (!ok) { ++failures; std::printf("FAIL: %s\n", message); }
}
const std::string& file(const BugReport& report, const char* name) {
    const auto it = std::find_if(report.files.begin(), report.files.end(), [name](const auto& f) { return f.first == name; });
    if (it == report.files.end()) { ++failures; static const std::string empty; return empty; }
    return it->second;
}
std::uint16_t word(const std::vector<std::uint8_t>& bytes, std::size_t offset) {
    return static_cast<std::uint16_t>(bytes.at(offset) | (bytes.at(offset+1) << 8));
}
std::uint32_t dword(const std::vector<std::uint8_t>& bytes, std::size_t offset) {
    return std::uint32_t(word(bytes, offset)) | (std::uint32_t(word(bytes, offset+2)) << 16);
}
}
int main(int argc, char** argv) {
    SessionSnapshot s;
    s.generation = 4; s.revision = 12; s.selected_slot = "0000:01:00.0"; s.data.connected = true;
    std::snprintf(s.data.identity.name, sizeof(s.data.identity.name), "NVIDIA GeForce GTX 980");
    std::snprintf(s.data.identity.driver, sizeof(s.data.identity.driver), "472.21");
    std::snprintf(s.data.identity.vbios, sizeof(s.data.identity.vbios), "84.04.1F.40.81");
    std::snprintf(s.data.identity.uuid, sizeof(s.data.identity.uuid), "GPU-private-uuid");
    std::snprintf(s.data.identity.nvml_path, sizeof(s.data.identity.nvml_path), "C:\\Users\\Example\\nvml.dll");
    s.data.identity.nvapi_ok = 1; s.data.identity.nvapi_devid = 0x13c0;
    s.data.controls[static_cast<std::size_t>(ControlId::power)].availability = Availability::available;
    s.data.controls[static_cast<std::size_t>(ControlId::power)].current = 263.2;
    s.data.controls[static_cast<std::size_t>(ControlId::power)].high = 300;
    s.data.controls[static_cast<std::size_t>(ControlId::power)].unit = "W";
    s.data.curve.push_back({3, 850.0, 1550.0, 15000});
    PowerPolicy policy; policy.id = 7; policy.channel = 3; policy.policy_type = 2;
    policy.state.current = 200; policy.state.availability = Availability::transient;
    s.data.power_policies.push_back(policy);
    auto power = std::make_shared<PowerWeightsData>();
    power->image.ok = true; power->image.table_version = 0x30;
    power->image.stride = 0x42; power->image.count = 3;
    s.data.power_weights = power;
    s.log.push_back({1, "Core request refused on C:\\Users\\Example\\profile.json", false});
    s.log.push_back({2, "Core offset readback differed for GPU-other-private-uuid", false});
    const auto report = capture_bug_report(s, "6.1.7601");
    check(report.target.generation == 4 && report.files.size() == 4,
          "bug report keeps selected adapter binding and four reviewed entries");
    const auto& device = file(report, "device-report.txt");
    const auto& events = file(report, "recent-operations.txt");
    check(device.find("GTX 980") != std::string::npos && device.find("472.21") != std::string::npos,
          "readable report keeps the adapter and driver context");
    check(device.find("GPU-private-uuid") == std::string::npos && device.find("C:\\Users") == std::string::npos,
          "readable report excludes GPU UUID and local paths");
    check(events.find("#1 [error]") != std::string::npos && events.find("#2 [error]") != std::string::npos &&
          events.find("C:\\Users") == std::string::npos && events.find("GPU-other-private-uuid") == std::string::npos,
          "bounded event log retains failures without paths or GPU UUIDs");
    const auto info = ProfileJson::parse(file(report, "session.json"));
    check(info.at("app_version") == DRUTA_APP_VERSION && info.at("windows_version") == "6.1.7601" &&
          info.at("adapter").at("nvapi_device_id") == 0x13c0 &&
          info.at("controls").at("board_power").at("current") == 263.2 &&
          info.at("power_policies").at(0).at("policy") == 7 &&
          info.at("power_table").at("row_stride") == 0x42 &&
          info.at("vf_points").at(0).at("delta_khz") == 15000,
          "structured report carries card, OS, power-policy, V/F and V30 layout evidence");
    check(file(report, "session.json").find("GPU-private-uuid") == std::string::npos &&
          file(report, "session.json").find("C:\\Users") == std::string::npos,
          "structured data omits identifiers and paths by construction");
    const auto zip = encode_bug_report_zip(report);
    check(dword(zip, 0) == 0x04034b50 && dword(zip, zip.size()-22) == 0x06054b50 &&
          word(zip, zip.size()-12) == 4, "archive has valid local and central ZIP record counts");
    std::size_t cursor = 0;
    for (const auto& entry : report.files) {
        check(dword(zip, cursor) == 0x04034b50 && word(zip, cursor+8) == 0,
              "every report entry is a stored ZIP member");
        const auto length = word(zip, cursor+26);
        const auto size = dword(zip, cursor+18);
        check(std::string(zip.begin()+static_cast<std::ptrdiff_t>(cursor+30),
                          zip.begin()+static_cast<std::ptrdiff_t>(cursor+30+length)) == entry.first &&
              size == entry.second.size(), "ZIP members preserve reviewed names and byte lengths");
        cursor += 30 + length + size;
    }
    check(dword(zip, cursor) == 0x02014b50, "ZIP central directory follows all file bytes");
    auto bad = report; bad.files[0].first = "../leak";
    bool rejected = false;
    try { (void)encode_bug_report_zip(bad); } catch (const std::invalid_argument&) { rejected = true; }
    check(rejected, "ZIP refuses a traversing file name");
    if (argc > 1) {
        std::ofstream output(argv[1], std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(zip.data()), static_cast<std::streamsize>(zip.size()));
        check(bool(output), "fixture ZIP can be written for a standard archive reader");
    }
    std::printf("Bug report: %d failures\n", failures);
    return failures ? 1 : 0;
}
