// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "registry.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <map>
#include <set>

namespace druta::ui::overrides {
namespace {

constexpr std::size_t kRecordHeader = 10, kRecordPayload = 246;  // the driver reads 256 bytes per record
constexpr std::array<const char*, 3> kSpeedo{"RMHwSpeedoOverride", "RMHwSpeedo1Override", "RMHwSpeedo2Override"};
constexpr std::array<const char*, 2> kIddq{"RmPmgrIddqNvvddOverride", "RmPmgrIddqMsvddOverride"};

int record_index(const std::string& name) {  // -1 for another value
    const std::string folded = fold(name);
    if (folded.size() != 13 || folded.compare(0, 11, "romoverride") != 0) return -1;
    int index = 0;
    for (std::size_t i = 11; i < 13; ++i) {
        const char c = folded[i];
        if (c >= '0' && c <= '9') index = index * 16 + (c - '0');
        else if (c >= 'a' && c <= 'f') index = index * 16 + (c - 'a' + 10);
        else return -1;
    }
    return index;
}
Bytes binary(const Json& entry) {
    const Json& text = member(entry, "value");
    require(text.is_string(), "A saved binary registry value is malformed");
    return unhex(text, text.get_ref<const std::string&>().size() / 2);
}
std::map<int, std::string> records(const Json& state) {
    std::map<int, std::string> found;
    for (const auto& [name, entry] : state.items()) {
        const int index = record_index(name);
        if (index < 0) continue;
        require(found.emplace(index, name).second, "Duplicate registry record indices");
        if (member(entry, "type") != kBinary)
            fail("Existing " + name + " is not binary; preserve it and resolve the conflict first");
    }
    int expected = 0;
    for (const auto& one : found)
        require(one.first == expected++, "Existing override records have a gap; appending would activate hidden records");
    return found;
}
std::map<std::string, std::string> names(const Json& state, const char* label) {
    if (!state.is_object()) fail(std::string(label) + " registry state must be a mapping");
    std::map<std::string, std::string> found;
    for (const auto& item : state.items())
        if (!found.emplace(fold(item.key()), item.key()).second)
            fail(std::string(label) + " registry state contains duplicate case-insensitive name " + item.key());
    return found;
}

}  // namespace

std::string fold(std::string name) {
    for (char& c : name)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return name;
}
std::string existing_name(const Json& state, const std::string& name) {
    const std::string wanted = fold(name);
    for (const auto& item : state.items())
        if (fold(item.key()) == wanted) return item.key();
    return name;
}
const Json& entry_of(const Json& state, const std::string& name) { return member(state, existing_name(state, name)); }

bool is_iddq_value(const std::string& name) { return std::find(kIddq.begin(), kIddq.end(), name) != kIddq.end(); }
bool is_model_value(const std::string& name) {
    return is_iddq_value(name) || std::find(kSpeedo.begin(), kSpeedo.end(), name) != kSpeedo.end();
}
bool is_managed(const std::string& name) {
    static const std::set<std::string> known = [] {
        std::set<std::string> all;
        for (const char* one : {"vbios", "EnableGpuFirmware", "RmPerfLimitsOverride", "FixBlackScreenIssue",
                                "RMEnableOverclockingAllPstates", "RMClkVfOverride"})
            all.insert(fold(one));
        for (const char* one : kSpeedo) all.insert(fold(one));
        for (const char* one : kIddq) all.insert(fold(one));
        return all;
    }();
    return record_index(name) >= 0 || known.count(fold(name)) != 0;
}
bool has_image_records(const Json& state) {
    for (const auto& item : state.items())
        if (record_index(item.key()) >= 0 || fold(item.key()) == "vbios") return true;
    return false;
}

Json append_records(const Bytes& image, const Json& plan, const Json& state, std::int64_t version, std::int64_t oem,
                    const std::string& firmware_policy) {
    require(firmware_policy == "preserve" || firmware_policy == "legacy-enable",
            "Unknown saved firmware-selector policy");
    require(plan.at("baseline_sha256") == sha256(image), "The running BIOS changed since the preview");
    require(version > 0 && version <= 0xFFFFFFFFLL && oem >= 0 && oem <= 255, "The BIOS selector is not understood");
    int next = static_cast<int>(records(state).size());
    Bytes expected = image;
    std::vector<bool> touched(image.size());
    std::vector<Bytes> payloads;
    for (const Json& patch : plan.at("patches")) {
        const Json& offset = member(patch, "offset");
        const Bytes before = binary({{"value", member(patch, "before")}}), after = binary({{"value", member(patch, "after")}});
        const bool fits = integer_in(offset, 0, static_cast<std::int64_t>(image.size())) && !before.empty() &&
                          before.size() == after.size() && before.size() <= image.size() - offset.get<std::size_t>();
        require(fits && std::equal(before.begin(), before.end(), image.begin() + offset.get<std::ptrdiff_t>()),
                "A patch does not match the captured image");
        const std::size_t at = offset;
        for (std::size_t i = 0; i < after.size(); ++i) {
            require(!touched[at + i], "Planned patches overlap");
            touched[at + i] = true;
            expected[at + i] = after[i];
        }
        for (std::size_t start = 0; start < after.size(); start += kRecordPayload) {
            const std::size_t size = std::min(kRecordPayload, after.size() - start), where = at + start;
            // selector (big endian version, OEM revision), little-endian offset, length, bytes
            Bytes payload{static_cast<std::uint8_t>(version >> 24), static_cast<std::uint8_t>(version >> 16),
                          static_cast<std::uint8_t>(version >> 8),  static_cast<std::uint8_t>(version),
                          static_cast<std::uint8_t>(oem),           static_cast<std::uint8_t>(where),
                          static_cast<std::uint8_t>(where >> 8),    static_cast<std::uint8_t>(where >> 16),
                          static_cast<std::uint8_t>(where >> 24),   static_cast<std::uint8_t>(size)};
            payload.insert(payload.end(), after.begin() + static_cast<std::ptrdiff_t>(start),
                           after.begin() + static_cast<std::ptrdiff_t>(start + size));
            payloads.push_back(std::move(payload));
        }
    }
    require(!payloads.empty(), "No BIOS field changes were selected");
    require(static_cast<std::size_t>(next) + payloads.size() <= 256,
            "The existing overrides leave insufficient record slots; restore previous changes first");
    require(plan.at("expected_sha256") == sha256(expected), "Patch result differs from the planner's expected image");
    Json desired = state;
    for (const Bytes& payload : payloads) {
        char name[16];
        std::snprintf(name, sizeof(name), "romOverride%02X", static_cast<unsigned>(next++) & 0xFF);
        desired[name] = {{"type", kBinary}, {"value", hex(payload)}};
    }
    // Receipts prepared by older builds also selected the GPU firmware.
    if (firmware_policy == "legacy-enable")
        desired[existing_name(desired, "EnableGpuFirmware")] = {{"type", kDword}, {"value", 0x11}};
    return desired;
}

void validate_records(const Json& state, const Bytes& image, std::int64_t version, std::int64_t oem) {
    const auto indices = records(state);
    Bytes expected = image;
    const Json& whole = entry_of(state, "vbios");
    if (!whole.is_null()) {
        require(member(whole, "type") == kBinary, "The existing vbios override format is not understood");
        expected = binary(whole);
        require(expected.size() == image.size(), "The existing vbios override does not match the captured image extent");
    }
    for (const auto& [index, name] : indices) {
        const Bytes raw = binary(state.at(name));
        require(raw.size() >= kRecordHeader && raw.size() <= 256 && raw.size() == kRecordHeader + raw[9],
                "Existing BIOS patch has an unrecognized record extent");
        const std::int64_t selected = std::int64_t{raw[0]} << 24 | raw[1] << 16 | raw[2] << 8 | raw[3];
        if (selected && (selected != version || (raw[4] && raw[4] != oem))) continue;  // for another image
        const std::size_t offset = u32(raw, 5), size = raw[9];
        require(offset <= expected.size() && size <= expected.size() - offset,
                "Existing BIOS patch extends beyond the captured image");
        std::copy(raw.begin() + kRecordHeader, raw.end(), expected.begin() + static_cast<std::ptrdiff_t>(offset));
    }
    require(expected == image,
            "Existing registry BIOS overrides differ from the running image; reconcile pending settings first");
}

Json undo(const Json& before, const Json& after, const Json& current) {
    const auto old_names = names(before, "Before"), new_names = names(after, "After"),
               live_names = names(current, "Current");
    std::set<std::string> keys;
    for (const auto* table : {&old_names, &new_names})
        for (const auto& one : *table) keys.insert(one.first);
    const auto value = [](const Json& state, const std::map<std::string, std::string>& table, const std::string& key) {
        const auto found = table.find(key);
        return found == table.end() ? nullptr : &state.at(found->second);
    };
    const auto equal = [](const Json* a, const Json* b) { return a && b ? *a == *b : a == b; };
    Json restored = current;
    std::string conflicts;
    for (const std::string& key : keys) {
        const Json *was = value(before, old_names, key), *planned = value(after, new_names, key),
                   *live = value(current, live_names, key);
        if (equal(was, planned)) continue;
        const std::string& name = live ? live_names.at(key) : was ? old_names.at(key) : new_names.at(key);
        if (!equal(live, was) && !equal(live, planned)) conflicts += (conflicts.empty() ? "" : ", ") + name;
        else if (was) restored[name] = *was;
        else restored.erase(name);
    }
    if (!conflicts.empty()) fail("Registry recovery conflicts with outside changes to: " + conflicts);
    return restored;
}

}  // namespace druta::ui::overrides
