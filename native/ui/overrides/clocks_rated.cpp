// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Rated base and boost clocks (records 2 and 3 of the v1.0 factory table). The
// driver replaces the GPC frequency of the selected VPstate, in both the current
// and the original copy, and that of a linked VPstate whose untouched reference
// frequency equals the selected one's.
#include "clocks.h"

#include <algorithm>
#include <set>

namespace druta::ui::overrides {
namespace {

constexpr std::uint32_t kInfoCommand = 0x2080A0A4, kControlCommand = 0x2080A0A6, kQueryCommand = 0x2080A026;
constexpr std::size_t kInfoSize = 0x10744, kInfoHeader = 0x4C, kInfoRow = 0x108;
constexpr std::size_t kControlSize = 0x87A0, kControlHeader = 0x28, kControlRow = 0x88;
constexpr std::size_t kQuerySize = 0x214, kQueryRows = 20, kQueryRow = 16;  // row: domain bit, -, kHz, -
constexpr std::uint32_t kOriginalClock = 0x10000000;                        // query flag
constexpr std::size_t kInventory = 4, kInventorySize = 32, kFrequencyCount = 40, kSelectorMap = 44;
constexpr std::size_t kFrequencies = 6;  // in a row: 4 u16 MHz per domain in INFO, 2 in CONTROL
constexpr std::uint32_t kAllClocks = 0xDCB616C3, kAllClocksVersion = 0x20108;
constexpr std::size_t kAllClocksSize = 264, kPublicGpc = 12;

struct Selector {
    const char* name;
    std::size_t map_index;
    std::uint32_t query;
    std::uint32_t mode;  // the public NVAPI clock type, 0 without one
};
constexpr Selector kSelectors[] = {{"base", 16, 0x800, 1}, {"peer", 17, 0x200, 0}, {"boost", 18, 0x400, 2}};
enum { kBase, kPeer, kBoost };

const char* const kKeys[] = {"factory.2.rated", "factory.3.rated"};
int record_of(const std::string& key) { return key == kKeys[1] ? 3 : 2; }
int selector_of(int record) { return record == 2 ? kBase : kBoost; }

std::int64_t rated_mhz(const Json& value, bool inactive = false) {
    return whole_mhz(value, inactive ? 0 : 1, 65535, "Rated clock requires whole MHz",
                     "Rated clock exceeds unsigned 16-bit MHz; use Restore to remove an override");
}

Json selected_clocks(const Json& changes) {
    require(changes.is_object(), "Rated changes need a field/value mapping");
    Json selected = Json::object();
    for (const auto& [key, value] : changes.items()) {
        if (key == kKeys[0] || key == kKeys[1]) selected[key] = value;
        else
            require(key.compare(0, 8, "factory.") != 0 || key == "factory.0.offset" || key == "factory.1.offset",
                    "Unrecognized factory clock field");
    }
    return selected;
}
Json clock_alone(const Json& changes) {
    Json selected = selected_clocks(changes);
    require(selected.empty() || changes.size() == 1, "Apply one rated clock separately from other BIOS fields");
    return selected;
}

// Every API domain bit in ascending order; GPC, bit 0, is therefore the first.
struct Domains {
    std::vector<std::uint32_t> bits;
    std::size_t gpc_row = 0;
};
Domains domains_of(const Json& factory) {
    const dc_clock_bios_rows rows = clock_rows(unhex(factory["clock"]["info_hex"], kClockInfo));
    Domains found;
    for (std::size_t i = 0; i < 32; ++i) {
        if (!(rows.present >> i & 1)) continue;
        found.bits.push_back(rows.rows[i].api_domain_mask);
        if (found.bits.back() == 1) found.gpc_row = i;
    }
    std::sort(found.bits.begin(), found.bits.end());
    const bool unique = std::adjacent_find(found.bits.begin(), found.bits.end()) == found.bits.end();
    require(!found.bits.empty() && unique &&
                std::all_of(found.bits.begin(), found.bits.end(), [](auto bit) { return bit && !(bit & (bit - 1)); }),
            "Rated-clock API domain inventory is not unique");
    require(found.bits.front() == 1, "Rated clocks require one bound GPC domain");
    return found;
}

struct VPstates {
    Bytes info, control;
    Domains domains;
    std::size_t index[3];  // the VPstate of each selector

    std::size_t info_at(std::size_t vpstate) const {
        return kInfoHeader + vpstate * kInfoRow + kFrequencies + 8 * domains.gpc_row;
    }
    std::size_t control_at(std::size_t vpstate) const {
        return kControlHeader + vpstate * kControlRow + kFrequencies + 4 * domains.gpc_row;
    }
};
VPstates vpstates_of(const Json& state) {
    VPstates v{unhex(state["info_hex"], kInfoSize), unhex(state["control_hex"], kControlSize), {}, {}};
    const auto inventory = v.info.begin() + kInventory;
    const std::uint32_t count = u32(v.info, kFrequencyCount);
    const bool any = std::any_of(inventory, inventory + kInventorySize, [](std::uint8_t byte) { return byte != 0; });
    require(v.info[0] == 3 && v.info[36] == 0x30 && any && !(v.info[kInventory + kInventorySize - 1] & 0x80) &&
                count >= 1 && count <= 32,
            "VPstate INFO needs the understood type3/0x30 layout");
    require(v.control[0] == 3 && std::equal(inventory, inventory + kInventorySize, v.control.begin() + kInventory) &&
                v.control[36] == 0,
            "VPstate CONTROL inventory or copy selector differs");
    v.domains = domains_of(state["factory"]);
    require(v.domains.gpc_row < count, "GPC ordinal is outside the VPstate frequency array");
    for (int s : {kBase, kPeer, kBoost}) {
        const std::size_t index = v.index[s] = v.info[kSelectorMap + kSelectors[s].map_index];
        require(index != 255 && (v.info[kInventory + index / 8] >> index % 8 & 1),
                "A required rated-clock selector has no VPstate");
        const std::size_t row = kInfoHeader + index * kInfoRow, active = kControlHeader + index * kControlRow;
        require(u16(v.info, row) == 0x0303 && u16(v.control, active) == 0x0303,
                "Selected VPstate is not a typed MHz record");
        for (std::size_t j = 0; j < count; ++j)  // INFO is the original copy, CONTROL the active one
            require(u32(v.info, row + kFrequencies + 8 * j) == u32(v.control, active + kFrequencies + 4 * j),
                    "VPstate active/original frequency requests disagree");
    }
    return v;
}

VPstates check_rated_state(const Json& state) {
    require(has_exactly(state, {"factory", "info_hex", "control_hex", "native", "public"}),
            "Malformed rated-clock observation");
    check_factory_state(state["factory"]);
    VPstates v = vpstates_of(state);
    require(has_exactly(state["native"], {"base", "peer", "boost"}),
            "Complete base/boost/linked native queries are required");
    require(has_exactly(state["public"], {"base", "boost"}), "Complete public rated-clock queries are required");
    const auto& bits = v.domains.bits;
    for (int s : {kBase, kPeer, kBoost}) {
        const Selector& selector = kSelectors[s];
        const Bytes query = unhex(state["native"][selector.name], kQuerySize);
        require(u32(query, 0) == selector.query && query[4] == v.index[s] && u32(query, 16) == bits.size(),
                "Native rated selector, VPstate index or count differs");
        require(u32(query, 8) & kOriginalClock, "Native query lost its original-clock selector");
        for (std::size_t i = 0; i < bits.size(); ++i)
            require(u32(query, kQueryRows + kQueryRow * i) == bits[i], "Native rated query changed domain inventory");
        const std::uint32_t khz = u32(query, kQueryRows + 8);
        const std::size_t at = v.info_at(v.index[s]);
        const std::uint32_t current = u16(v.info, at), original = u16(v.info, at + 6);
        require(current && current == original && khz == current * 1000,
                "Rated queries and VPstate INFO frequency disagree");
        if (!selector.mode) continue;
        const Bytes shown = unhex(state["public"][selector.name], kAllClocksSize);
        require(u32(shown, 0) == kAllClocksVersion && (u32(shown, 4) & 15) == selector.mode && (u32(shown, 8) & 1) &&
                    u32(shown, kPublicGpc) == khz,
                "Public rated clock disagrees with the native query");
    }
    return v;
}
Json rated_state(const Json& observation) {
    require(has_exactly(observation, {"stable_reads", "state"}) && same(observation["stable_reads"], 2),
            "Rated clocks need two stable fresh reads");
    check_rated_state(observation["state"]);
    return observation["state"];
}

Json read_once(dc_gpu* gpu) {
    Json state{{"factory", factory_state(factory_clock_family.read(gpu))}};
    const Json identity = state["factory"]["clock"]["identity"];
    const Bytes info = rm_get(gpu, identity, kInfoCommand, kInfoSize, "VPstate");
    Bytes control(kControlSize);
    std::copy_n(info.begin() + kInventory, kInventorySize, control.begin() + kInventory);
    state["info_hex"] = hex(info);
    state["control_hex"] = hex(rm_get(gpu, identity, kControlCommand, kControlSize, "VPstate", &control));
    const Domains domains = domains_of(state["factory"]);
    for (const Selector& selector : kSelectors) {
        Bytes query(kQuerySize);
        put32(query, 0, selector.query);
        put32(query, 8, kOriginalClock);
        put32(query, 16, static_cast<std::uint32_t>(domains.bits.size()));
        for (std::size_t i = 0; i < domains.bits.size(); ++i)
            put32(query, kQueryRows + kQueryRow * i, domains.bits[i]);
        state["native"][selector.name] = hex(rm_get(gpu, identity, kQueryCommand, kQuerySize, "VPstate", &query));
        if (!selector.mode) continue;
        Bytes shown(kAllClocksSize);
        put32(shown, 0, kAllClocksVersion);
        put32(shown, 4, selector.mode);
        const int status = nvapi_call(gpu, kAllClocks, shown);
        require(same(binding(gpu), identity), "Public rated-clock GET changed target", Fault::identity);
        require(status == 0, "Public rated-clock GET failed", Fault::transient);
        state["public"][selector.name] = hex(shown);
    }
    check_rated_state(state);
    return state;
}
Json read_rated(dc_gpu* gpu) {
    return sample_twice(gpu, read_once, "Rated metadata or retained clock requests changed between reads");
}

// What loading mhz into the record makes of the state, and the VPstates it touches.
struct Projection {
    Json after, vpstates;
};
Projection project(const Json& before, const Json& binding, std::int64_t mhz) {
    VPstates v = vpstates_of(before);
    const Json& table = binding["clock_binding"];
    clock_row(before["factory"]["clock"], "GPC", table);
    require(table["bios_index"] == v.domains.gpc_row, "Rated GPC ordinal disagrees with its BIOS domain");
    const std::size_t selected = v.index[selector_of(binding["record_index"])], peer = v.index[kPeer];
    std::set<std::size_t> affected{selected};
    // The driver links them by the reference frequency at +4, never by the current ones.
    if (u16(v.info, v.info_at(selected) + 4) == u16(v.info, v.info_at(peer) + 4)) affected.insert(peer);
    for (const std::size_t vpstate : affected) {
        put16(v.info, v.info_at(vpstate), mhz);
        put16(v.info, v.info_at(vpstate) + 6, mhz);
        put16(v.control, v.control_at(vpstate), mhz);
    }
    Json after = before;
    after["info_hex"] = hex(v.info);
    after["control_hex"] = hex(v.control);
    const auto set_khz = [&](Json& packet, std::size_t size, std::size_t at) {
        Bytes bytes = unhex(packet, size);
        put32(bytes, at, static_cast<std::uint32_t>(mhz * 1000));
        packet = hex(bytes);
    };
    for (int s : {kBase, kPeer, kBoost}) {
        if (!affected.count(v.index[s])) continue;
        set_khz(after["native"][kSelectors[s].name], kQuerySize, kQueryRows + 8);
        if (kSelectors[s].mode) set_khz(after["public"][kSelectors[s].name], kAllClocksSize, kPublicGpc);
    }
    check_rated_state(after);
    return {std::move(after), Json(affected)};
}

std::int64_t check_field(const Json& field, int record) {  // returns the stored MHz, 0 when not enabled
    const Json &binding = member(field, "factory_binding"), &enabled = member(field, "factory_enabled");
    check_factory_binding(binding, record);
    const auto at = binding["record_offset"].get<std::int64_t>();  // a flag byte, then the value
    require(member(field, "capability") == "editable" && is_raw_field(field, "I", 4, 1000, at + 1) &&
                member(field, "factory_flag_offset") == at && member(field, "factory_rated") == true &&
                enabled.is_boolean(),
            "Rated field encoding differs from its BIOS record");
    const std::int64_t stored = rated_mhz(member(field, "current"), true);
    require(enabled == (stored != 0), "Rated enable flag and stored frequency disagree");
    return stored;
}

Json plan_rated(dc_gpu* gpu, const Image& image, const Json& changes) {
    if (clock_alone(changes).empty()) return Json::object();
    return rated_clock_contract(read_rated(gpu), image.inspection, changes);
}

void validate_rated(const Json& changes, const Json& saved) {
    const Json selected = selected_clocks(changes);
    if (selected.empty() && is_empty_object(saved)) return;
    const char* const disagree = "Rated changes and saved contracts disagree";
    require(selected.size() == 1 && changes.size() == 1, disagree);
    check_clock_contract(selected, saved, disagree);
    const std::string key = selected.begin().key();
    const Json &entry = saved["selected"][key], &before = saved["before"];
    require(has_exactly(entry, {"binding", "before_mhz", "after_mhz", "indices"}),
            "Malformed selected rated-clock contract");
    check_rated_state(before);
    const Json& binding = entry["binding"];
    check_factory_binding(binding, record_of(key));
    const std::int64_t was = rated_mhz(entry["before_mhz"], true), now = rated_mhz(entry["after_mhz"]);
    require(is_integer(entry["before_mhz"]) && is_integer(entry["after_mhz"]) && now == rated_mhz(selected[key]),
            "Saved rated value differs from the request");
    const char* const name = kSelectors[selector_of(record_of(key))].name;
    require(!was || u32(unhex(before["public"][name], kAllClocksSize), kPublicGpc) == was * 1000,
            "Loaded rated clock differs from the enabled BIOS record");
    const Projection expected = project(before, binding, now);
    require(same(expected.vpstates, entry["indices"]) && same(expected.after, saved["after"]),
            "Rated contract changes an unselected field or omits a linked record");
}

void validate_rated_image(const Image& image, const Json& changes, const Json& saved) {
    validate_rated(changes, saved);
    const Json selected = selected_clocks(changes);
    for (const auto& item : selected.items()) {
        const Json &field = field_of(image.inspection, item.key()), &entry = saved["selected"][item.key()];
        const std::int64_t stored = check_field(field, record_of(item.key()));
        require(same(member(field, "factory_binding"), entry["binding"]) && entry["before_mhz"] == stored,
                "Rated BIOS binding changed after preview");
    }
}

std::vector<std::string> verify_rated(const Json& observation, const Json& saved, bool restore) {
    return verify_clock_contract(observation, saved, restore, validate_rated, rated_state,
                                 "Malformed saved rated-clock contract",
                                 "Rated metadata or retained clock requests differ from expectation");
}

}  // namespace

const Family rated_clock_family{"rated_clock_contracts", "rated_clock",        read_rated,  plan_rated,
                                validate_rated,          validate_rated_image, verify_rated, true};

Json rated_clock_contract(const Json& observation, const Json& inspection, const Json& changes) {
    const Json selected = clock_alone(changes);
    if (selected.empty()) return selected;
    const Json before = rated_state(observation);
    const std::string key = selected.begin().key();
    const Json& field = field_of(inspection, key);
    const std::int64_t was = check_field(field, record_of(key)), now = rated_mhz(selected[key]);
    const Json& binding = field["factory_binding"];
    const Projection next = project(before, binding, now);
    const Json entry{{"binding", binding}, {"before_mhz", was}, {"after_mhz", now}, {"indices", next.vpstates}};
    Json saved{{"schema", 1}, {"selected", {{key, entry}}}, {"before", before}, {"after", next.after}};
    validate_rated(changes, saved);
    return saved;
}

}  // namespace druta::ui::overrides
