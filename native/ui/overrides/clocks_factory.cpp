// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Factory clock offsets (records 0 and 1 of the v1.0 factory table). The driver
// loads the kHz delta into the domain's INFO row, and the GPC one also into an
// XBAR row that has an enabled type-1 subentry. Evaluated V/F points follow from
// it; the user's own V/F deltas and clock requests must not move.
#include "clocks.h"

#include <set>

namespace druta::ui::overrides {
namespace {

constexpr std::size_t kSubentryMask = 0x3C, kSubentries = 0x40, kSubentrySize = 24, kSubentryCount = 7;
constexpr std::size_t kDeltaType = 0x2C, kDelta = 0x30;  // type 0: signed kHz
constexpr std::uint32_t kXbar = 2;                       // API clock-domain bit
constexpr std::uint32_t kBoostTableGet = 0x23F1B133, kBoostVersion = 0x12420;
constexpr std::size_t kBoostSize = 9248, kPointMask = 4, kMaxPoints = 128;

const char* const kKeys[] = {"factory.0.offset", "factory.1.offset"};
const char* const kRatedKeys[] = {"factory.2.rated", "factory.3.rated"};

std::int64_t offset_mhz(const Json& value) {  // whole MHz whose kHz fit a signed 32-bit word
    return whole_mhz(value, -2147483, 2147483, "Factory offset requires whole MHz",
                     "Factory offset exceeds signed kHz encoding");
}
int record_of(const std::string& key) { return key == kKeys[1]; }

Json selected_offsets(const Json& changes) {
    require(changes.is_object(), "Factory changes need a field/value mapping");
    Json selected = Json::object();
    for (const auto& [key, value] : changes.items()) {
        if (key == kKeys[0] || key == kKeys[1]) selected[key] = value;
        else
            require(key.compare(0, 8, "factory.") != 0 || key == kRatedKeys[0] || key == kRatedKeys[1],
                    "Only array-A effective factory offsets can be changed");
    }
    return selected;
}
Json offsets_alone(const Json& changes) {
    Json selected = selected_offsets(changes);
    require(selected.empty() || selected.size() == changes.size(),
            "Apply factory offsets separately from other BIOS fields");
    return selected;
}

// One bit per point the card's table has; asking for more fails the whole call.
Bytes point_mask(std::int64_t count) {
    Bytes mask(kMaxPoints / 8);
    for (std::size_t i = 0; i < static_cast<std::size_t>(count); ++i)
        mask[i / 8] = static_cast<std::uint8_t>(mask[i / 8] | 1u << i % 8);
    return mask;
}
void check_boost(const Json& boost) {
    require(has_exactly(boost, {"n_entries", "payload_hex"}), "Complete VF tuning requests are unavailable");
    require(integer_in(boost["n_entries"], 1, kMaxPoints), "VF request inventory is invalid");
    const Bytes table = unhex(boost["payload_hex"], kBoostSize), mask = point_mask(boost["n_entries"]);
    require(u32(table, 0) == kBoostVersion, "VF tuning request layout is not understood");
    require(std::equal(mask.begin(), mask.end(), table.begin() + kPointMask),
            "VF tuning requests changed their inventory");
}
Json read_boost(dc_gpu* gpu) {
    dc_vf_layout layout{};
    layout.size = sizeof(layout);
    require(dc_gpu_vf_layout(gpu, 0, &layout) == DC_OK, "Complete VF tuning request GET is unavailable",
            dc_nvapi_interface_present(gpu, kBoostTableGet) ? Fault::transient : Fault::unsupported);
    require(layout.n_entries >= 1 && layout.n_entries <= kMaxPoints, "VF request inventory is invalid");
    Bytes table(kBoostSize);
    put32(table, 0, kBoostVersion);
    const Bytes mask = point_mask(layout.n_entries);
    std::copy(mask.begin(), mask.end(), table.begin() + kPointMask);
    if (const int status = nvapi_call(gpu, kBoostTableGet, table))
        fail("VF tuning request GET failed: " + std::to_string(status), Fault::transient);
    Json boost{{"n_entries", layout.n_entries}, {"payload_hex", hex(table)}};
    check_boost(boost);
    return boost;
}
Json read_once(dc_gpu* gpu) {
    Json state{{"clock", clock_state(clock_table_family.read(gpu), true)}, {"boost", read_boost(gpu)}};
    require(same(binding(gpu), state["clock"]["identity"]), "Factory clock target changed during GET", Fault::identity);
    return state;
}
Json read_factory(dc_gpu* gpu) {
    return sample_twice(gpu, read_once, "Factory clock metadata or user requests changed between reads");
}

// The INFO rows the record is loaded into.
Json affected_rows(const Json& state, const Json& binding) {
    const Json &clock = state["clock"], &table = binding["clock_binding"];
    clock_row(clock, binding["domain"], table);
    const Bytes info = unhex(clock["info_hex"], kClockInfo);
    const dc_clock_bios_rows rows = clock_rows(info);
    Json affected = Json::array({table["bios_index"]});
    if (binding["record_index"] == 0) {
        int xbar = -1;
        for (int i = 0; i < 32; ++i) {
            if (!(rows.present >> i & 1) || rows.rows[i].api_domain_mask != kXbar) continue;
            require(xbar < 0, "XBAR API domain is not unique");
            xbar = i;
        }
        if (xbar >= 0) {
            require(rows.rows[xbar].typed != 0, "XBAR factory eligibility needs a typed programmable domain");
            const std::size_t at = kClockHeader + static_cast<std::size_t>(xbar) * kClockRow;
            const std::uint32_t enabled = u32(info, at + kSubentryMask);
            require(!(enabled >> kSubentryCount), "XBAR factory eligibility exceeds the understood subentry inventory");
            bool eligible = false;
            for (std::size_t i = 0; i < kSubentryCount; ++i)
                eligible |= (enabled >> i & 1) && info[at + kSubentries + kSubentrySize * i] == 1;
            if (eligible) affected.push_back(xbar);
        }
    }
    for (const Json& row : affected) {
        const auto i = row.get<std::size_t>();
        require(rows.rows[i].typed && info[kClockHeader + i * kClockRow + kDeltaType] == 0,
                "Selected factory delta is not typed signed kHz");
    }
    return affected;
}
void replace_delta(Bytes& info, const Json& rows, std::int64_t before, std::int64_t after, const char* mismatch) {
    for (const Json& row : rows) {
        const std::size_t at = kClockHeader + row.get<std::size_t>() * kClockRow + kDelta;
        require(i32(info, at) == before * 1000, mismatch);
        put32(info, at, static_cast<std::uint32_t>(after * 1000));
    }
}

std::int64_t check_field(const Json& field, int record) {  // returns the stored MHz
    const Json& binding = member(field, "factory_binding");
    check_factory_binding(binding, record);
    const auto at = binding["record_offset"].get<std::int64_t>();  // a flag byte, then the value
    require(member(field, "capability") == "editable" && is_raw_field(field, "i", 4, 1000, at + 1) &&
                member(field, "factory_flag_offset") == at && member(field, "factory_effective") == true,
            "Factory offset field or encoding differs from its BIOS record");
    return offset_mhz(member(field, "current"));
}

Json plan_factory(dc_gpu* gpu, const Image& image, const Json& changes) {
    if (offsets_alone(changes).empty()) return Json::object();
    return factory_clock_contract(read_factory(gpu), image.inspection, changes);
}

void validate_factory(const Json& changes, const Json& saved) {
    const Json selected = selected_offsets(changes);
    if (selected.empty() && is_empty_object(saved)) return;
    const char* const disagree = "Factory changes and saved contracts disagree";
    require(selected.size() == changes.size(), disagree);
    check_clock_contract(selected, saved, disagree);
    const Json& before = saved["before"];
    check_factory_state(before);
    Bytes info = unhex(before["clock"]["info_hex"], kClockInfo);
    std::set<int> used;
    const Json* first = nullptr;
    for (const auto& [key, wanted] : selected.items()) {
        const Json& entry = saved["selected"][key];
        require(has_exactly(entry, {"binding", "indices", "before_mhz", "after_mhz"}),
                "Malformed selected factory contract");
        const Json& binding = entry["binding"];
        check_factory_binding(binding, record_of(key));
        if (!first) first = &binding;
        require(same((*first)["table_offset"], binding["table_offset"]) &&
                    same((*first)["header_hex"], binding["header_hex"]),
                "Factory records disagree about their BIOS table");
        const Json rows = affected_rows(before, binding);
        bool distinct = same(rows, entry["indices"]);
        for (const Json& row : rows) distinct &= used.insert(row.get<int>()).second;
        require(distinct, "Saved factory targets omit, duplicate or change an affected domain");
        const std::int64_t was = offset_mhz(entry["before_mhz"]), now = offset_mhz(entry["after_mhz"]);
        require(is_integer(entry["before_mhz"]) && is_integer(entry["after_mhz"]) && now == offset_mhz(wanted),
                "Saved factory values disagree with the requested change");
        replace_delta(info, rows, was, now, "Saved factory baseline disagrees with the raw INFO delta");
    }
    Json expected = before;
    expected["clock"]["info_hex"] = hex(info);
    require(same(saved["after"], expected),
            "Factory contract changes an unselected INFO field or a user tuning request");
}

void validate_factory_image(const Image& image, const Json& changes, const Json& saved) {
    validate_factory(changes, saved);
    const Json selected = selected_offsets(changes);
    for (const auto& item : selected.items()) {
        const Json &field = field_of(image.inspection, item.key()), &entry = saved["selected"][item.key()];
        const std::int64_t stored = check_field(field, record_of(item.key()));
        require(same(member(field, "factory_binding"), entry["binding"]) && entry["before_mhz"] == stored,
                "Factory BIOS binding changed since preview");
    }
}

std::vector<std::string> verify_factory(const Json& observation, const Json& saved, bool restore) {
    return verify_clock_contract(observation, saved, restore, validate_factory, factory_state,
                                 "Malformed saved factory clock contract",
                                 "Factory clock INFO or retained user tuning requests differ from expectation");
}

}  // namespace

const Family factory_clock_family{"factory_clock_contracts", "factory_clock",        read_factory,  plan_factory,
                                  validate_factory,          validate_factory_image, verify_factory, true};

Json factory_clock_contract(const Json& observation, const Json& inspection, const Json& changes) {
    const Json selected = offsets_alone(changes);
    if (selected.empty()) return selected;
    const Json before = factory_state(observation);
    Bytes info = unhex(before["clock"]["info_hex"], kClockInfo);
    Json entries = Json::object();
    for (const auto& [key, wanted] : selected.items()) {
        const Json& field = field_of(inspection, key);
        const std::int64_t was = check_field(field, record_of(key)), now = offset_mhz(wanted);
        const Json &binding = field["factory_binding"], rows = affected_rows(before, binding);
        entries[key] = {{"binding", binding}, {"indices", rows}, {"before_mhz", was}, {"after_mhz", now}};
        replace_delta(info, rows, was, now, "Loaded factory delta differs from the selected BIOS record");
    }
    Json saved{{"schema", 1}, {"selected", entries}, {"before", before}, {"after", before}};
    saved["after"]["clock"]["info_hex"] = hex(info);
    validate_factory(changes, saved);
    return saved;
}

void check_factory_binding(const Json& binding, int record) {
    const bool rated = record >= 2;
    require(has_exactly(binding, {"schema", "table_offset", "header_hex", "record_index", "record_offset", "domain",
                                  "clock_binding"}),
            rated ? "Rated clock lacks its exact BIOS binding" : "Factory field lacks its exact BIOS binding");
    require(same(binding["schema"], 1), "Factory BIOS binding schema is invalid");
    // A 7-byte header and four 5-byte records, inside the 16 MiB image bound.
    require(integer_in(binding["table_offset"], 0, 16 * 1024 * 1024 - 27), "Factory table offset is invalid");
    const std::string header = hex(unhex(binding["header_hex"], 7));
    require(header == "10070502050200" || header == "10070502050201", "Factory table geometry is not understood");
    require(same(binding["record_index"], record) &&
                same(binding["record_offset"], binding["table_offset"].get<std::int64_t>() + 7 + 5 * record) &&
                binding["domain"] == (record == 1 ? "DRAM" : "GPC"),
            rated ? "Rated clock record/domain binding differs"
                  : "Factory record does not match its selected domain");
    check_clock_binding(binding["clock_binding"]);
}
void check_factory_state(const Json& state) {
    require(has_exactly(state, {"clock", "boost"}), "Malformed factory clock observation");
    check_clock_state(state["clock"], true);
    check_boost(state["boost"]);
}
Json factory_state(const Json& observation) {
    require(has_exactly(observation, {"stable_reads", "state"}), "Factory clock observation is unavailable");
    require(same(observation["stable_reads"], 2), "Factory clocks need two stable fresh reads");
    check_factory_state(observation["state"]);
    return observation["state"];
}

}  // namespace druta::ui::overrides
