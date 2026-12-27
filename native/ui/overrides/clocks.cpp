// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Clock ranges of the v50 BIOS table. The driver builds one INFO row per table
// row and keeps its ordinal; the NVAPI user-clock block keeps the same ordinal,
// with the native row type 16 published as 15 and the request in kHz.
#include "clocks.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>

namespace druta::ui::overrides {
namespace {

constexpr std::int64_t kImageBound = 16 * 1024 * 1024;
constexpr int kLegacyTable = 0x40, kTable = 0x50;

const Json kInfoLayout{{"command", "0x20809019"}, {"parameter_bytes", kClockInfo}, {"header_bytes", kClockHeader},
                       {"row_bytes", kClockRow}, {"capacity", 32}};
const Json kControlLayout{{"version", DC_CLOCK_BIOS_CONTROL_VERSION}, {"parameter_bytes", DC_CLOCK_BIOS_CONTROL_SIZE},
                          {"header_bytes", DC_CLOCK_BIOS_CONTROL_HEADER}, {"row_bytes", DC_CLOCK_BIOS_CONTROL_ROW},
                          {"capacity", DC_CLOCK_BIOS_CONTROL_CAPACITY}};

// NVIDIA's API clock-domain bits by the name the image inspection uses.
const std::map<std::string, std::uint32_t> kDomains{
    {"GPC", 1},   {"XBAR", 2},  {"SYS", 4},       {"HUB", 8},        {"DRAM", 16},
    {"HOST", 32}, {"DISP", 64}, {"PWR", 0x80000}, {"VID", 0x100000}, {"PCIEGEN", 0x200000}};

struct Bound {
    const char* name;
    std::size_t info_at, table_at;  // the signed 16-bit MHz value in the INFO row and in the table row
};
constexpr Bound kBounds[] = {{"minimum", 0x26, 3}, {"maximum", 0x28, 5}};

struct RangeKey {
    std::int64_t row = 0;
    const Bound* bound = nullptr;  // null: not a clock range key
};
bool all_digits(const std::string& text, std::size_t from) {
    return text.size() > from &&
           std::all_of(text.begin() + static_cast<std::ptrdiff_t>(from), text.end(),
                       [](char c) { return c >= '0' && c <= '9'; });
}
RangeKey range_key(const std::string& key) {
    const std::size_t dot = key.rfind('.');
    if (key.compare(0, 6, "clock.") != 0 || dot < 6) return {};
    const std::string row = key.substr(6, dot - 6);
    if (!all_digits(row, 0) || (row.size() > 1 && row[0] == '0')) return {};
    for (const Bound& bound : kBounds)
        if (key.compare(dot + 1, std::string::npos, bound.name) == 0)
            return {row.size() > 9 ? kImageBound : std::stoll(row), &bound};
    return {};
}
Json ranges_of(const Json& changes) {
    require(changes.is_object(), "Clock changes must be a mapping");
    Json ranges = Json::object();
    for (const auto& [key, value] : changes.items())
        if (range_key(key).bound) ranges[key] = value;
    return ranges;
}
std::int64_t range_mhz(const Json& value) {
    return whole_mhz(value, -32768, 32767, "Clock range requires a whole MHz value",
                     "Clock range exceeds signed 16-bit MHz");
}
std::int64_t bound_mhz(const dc_clock_bios_row& row, const Bound& bound) {
    return &bound == kBounds ? row.minimum_mhz : row.maximum_mhz;
}
std::size_t info_offset(const RangeKey& range) {
    return kClockHeader + static_cast<std::size_t>(range.row) * kClockRow + range.bound->info_at;
}

Json rows_json(const Bytes& info) {
    const dc_clock_bios_rows all = clock_rows(info);
    Json rows = Json::object();
    for (unsigned i = 0; i < 32; ++i) {
        if (!(all.present >> i & 1)) continue;
        const dc_clock_bios_row& row = all.rows[i];
        rows[std::to_string(i)] = {{"type", row.type},
                                   {"base_type", row.base_type},
                                   {"api_domain_mask", row.api_domain_mask},
                                   {"minimum_mhz", row.typed ? Json(row.minimum_mhz) : Json()},
                                   {"maximum_mhz", row.typed ? Json(row.maximum_mhz) : Json()}};
    }
    return rows;
}
dc_clock_bios_requests user_requests(const Json& control) {
    require(control.is_object() && control.size() == kControlLayout.size() + 2 && control.contains("mask") &&
                control.contains("payload_hex"),
            "Complete user-clock requests are unavailable");
    for (const auto& [name, value] : kControlLayout.items())
        require(same(member(control, name), value), "User-clock request layout is not understood");
    const Json &mask = control["mask"], &payload = control["payload_hex"];
    require(integer_in(mask, 1, 0xFFFFFFFF), "User-clock request inventory is invalid");
    require(payload.is_string() && payload.get_ref<const std::string&>().size() == 2 * DC_CLOCK_BIOS_CONTROL_SIZE,
            "Clock readback has invalid packet geometry");
    dc_clock_bios_requests requests{};
    requests.size = sizeof(requests);
    dc_error error{};
    error.size = sizeof(error);
    if (dc_clock_bios_control_shape(payload.get_ref<const std::string&>().data(), 2 * DC_CLOCK_BIOS_CONTROL_SIZE,
                                    mask.get<std::uint64_t>(), &requests, &error) != DC_OK)
        fail(error.message);
    return requests;
}

// The selected ranges this family covers. GPC and DRAM of a v40 table have their own contract.
Json selected_ranges(const Json& inspection, const Json& changes) {
    const Json ranges = ranges_of(changes);
    Json selected = Json::object();
    for (const auto& [key, value] : ranges.items()) {
        const Json& field = field_of(inspection, key);
        require(!field.is_null(), "Selected clock field is missing from BIOS inspection");
        const Json& domain = member(field, "domain");
        if (member(field, "clock_table_version") != kLegacyTable || (domain != "GPC" && domain != "DRAM"))
            selected[key] = value;
    }
    if (!selected.empty())
        for (const auto& item : changes.items())
            require(item.key().compare(0, 8, "factory.") != 0,
                    "Apply BIOS ranges and factory clock deltas in separate transactions");
    return selected;
}

Json read_table(dc_gpu* gpu) {
    const auto got = std::make_unique<dc_clock_bios_observation>();
    got->size = sizeof(*got);
    dc_error error{};
    error.size = sizeof(error);
    if (dc_clock_bios_read(gpu, got.get(), &error) != DC_OK || !got->available)
        fail(*error.message ? error.message : "Clock INFO is unavailable",
             dc_nvapi_interface_present(gpu, DC_CLOCK_BIOS_INFO_EXPORT) ? Fault::transient : Fault::unsupported);
    const Bytes info(std::begin(got->info), std::end(got->info));
    Json observation = kInfoLayout;
    observation["identity"] = {{"slot", got->identity.slot},
                               {"architecture", got->identity.architecture},
                               {"device_id", got->identity.device_id},
                               {"subsystem_id", got->identity.subsystem_id}};
    observation["info_hex"] = hex(info);
    observation["user_control"] = nullptr;
    if (got->has_user_control) {
        Json control = kControlLayout;
        control["mask"] = got->user_control_mask;
        control["payload_hex"] = hex({std::begin(got->user_control), std::end(got->user_control)});
        observation["user_control"] = std::move(control);
    }
    observation["rows"] = rows_json(info);
    observation["stable_reads"] = got->stable_reads;
    observation["user_control_error"] = got->has_user_control_error ? Json(got->user_control_error) : Json();
    return observation;
}

Json plan_table(dc_gpu* gpu, const Image& image, const Json& changes) {
    if (selected_ranges(image.inspection, changes).empty()) return Json::object();
    return clock_table_contract(read_table(gpu), image.inspection, changes);
}

void validate_table(const Json& changes, const Json& saved) {
    require(ranges_of(changes).size() == changes.size(),
            "Clock contract changes need exact range keys");
    if (changes.empty() && is_empty_object(saved)) return;
    check_clock_contract(changes, saved, "Clock changes and saved contracts disagree");
    const Json& before = saved["before"];
    check_clock_state(before, true);
    const Bytes old_info = unhex(before["info_hex"], kClockInfo);
    Bytes info = old_info;
    Json table;
    std::map<std::int64_t, Json> bindings;
    for (const auto& [key, wanted] : changes.items()) {
        const RangeKey range = range_key(key);
        const Json& entry = saved["selected"][key];
        require(has_exactly(entry, {"binding", "domain", "api_domain_mask", "before_mhz", "after_mhz"}),
                "Malformed selected clock contract");
        const Json& binding = entry["binding"];
        check_clock_binding(binding);
        require(binding["bios_index"] == range.row, "Clock BIOS ordinal is invalid");
        Json shared = binding;
        shared.erase("bios_index");
        shared.erase("bios_row_type");
        require(table.is_null() || same(table, shared), "Selected clock fields disagree about their BIOS table");
        table = std::move(shared);
        require(same(bindings.emplace(range.row, binding).first->second, binding),
                "Selected clock bounds disagree about their BIOS row");
        const dc_clock_bios_row row = clock_row(before, entry["domain"], binding);
        const std::int64_t mhz = range_mhz(wanted);
        require(same(entry["api_domain_mask"], row.api_domain_mask) &&
                    same(entry["before_mhz"], bound_mhz(row, *range.bound)) && same(entry["after_mhz"], mhz),
                "Selected clock range disagrees with its saved raw baseline or request");
        put16(info, info_offset(range), mhz);
    }
    Json expected = before;
    expected["info_hex"] = hex(info);
    require(same(saved["after"], expected), "Clock contract changes an unselected header, peer or user request");

    const dc_clock_bios_rows was = clock_rows(old_info), now = clock_rows(info);
    const dc_clock_bios_requests requests = user_requests(before["user_control"]);
    for (const auto& one : bindings) {
        const auto i = static_cast<std::size_t>(one.first);
        const std::int64_t low = now.rows[i].minimum_mhz, high = now.rows[i].maximum_mhz;
        require(low <= high, "Selected clock range would become inverted");
        if (low <= was.rows[i].minimum_mhz && high >= was.rows[i].maximum_mhz) continue;
        // The driver re-applies the retained request at start; it must still fit.
        require(requests.present >> i & 1, "Tightening needs the selected type15 user-clock request");
        require(low * 1000 <= requests.khz[i] && requests.khz[i] <= high * 1000,
                "The selected retained user-clock request is outside the proposed range");
    }
}

Json writable_state(const Json& observation) { return clock_state(observation, true); }
std::vector<std::string> verify_table(const Json& observation, const Json& saved, bool restore) {
    return verify_clock_contract(
        observation, saved, restore, validate_table, writable_state, "Malformed saved clock contract",
        "Clock range, full INFO peers or retained user requests differ from the exact expectation");
}

}  // namespace

const Family clock_table_family{"clock_bios_contracts", "clock_bios", read_table,  plan_table,
                                validate_table,         nullptr,      verify_table, false};

Json clock_table_contract(const Json& observation, const Json& inspection, const Json& changes) {
    const Json selected = selected_ranges(inspection, changes);
    if (selected.empty()) return selected;
    const Json before = clock_state(observation, true);
    Bytes info = unhex(before["info_hex"], kClockInfo);
    Json entries = Json::object();
    for (const auto& [key, wanted] : selected.items()) {
        const RangeKey range = range_key(key);
        const Json &field = field_of(inspection, key), &binding = member(field, "clock_binding"),
                   &domain = member(field, "domain");
        check_clock_binding(binding);
        require(binding["bios_index"] == range.row, "Clock BIOS ordinal is invalid");
        const dc_clock_bios_row row = clock_row(before, domain, binding);
        const auto part = [&](const char* name) { return binding[name].get<std::int64_t>(); };
        const std::int64_t start = part("table_offset") + part("header_size") +
                                   range.row * (part("entry_size") + part("subentry_count") * part("subentry_size"));
        for (const Bound& bound : kBounds) {
            const Json& peer = field_of(inspection, "clock." + std::to_string(range.row) + "." + bound.name);
            require(same(member(peer, "clock_binding"), binding) && member(peer, "domain") == domain &&
                        is_raw_field(peer, "h", 2, 1, start + static_cast<std::int64_t>(bound.table_at)) &&
                        range_mhz(member(peer, "current")) == bound_mhz(row, bound),
                    "BIOS clock peer or raw field differs from the active bound");
        }
        require(member(field, "capability") == "editable", "Selected BIOS range is not editable");
        const std::int64_t mhz = range_mhz(wanted);
        entries[key] = {{"binding", binding},
                        {"domain", domain},
                        {"api_domain_mask", row.api_domain_mask},
                        {"before_mhz", bound_mhz(row, *range.bound)},
                        {"after_mhz", mhz}};
        put16(info, info_offset(range), mhz);
    }
    Json saved{{"schema", 1}, {"selected", entries}, {"before", before}, {"after", before}};
    saved["after"]["info_hex"] = hex(info);
    validate_table(selected, saved);
    return saved;
}

ClockScope clock_bios_scope(const Json& inspection, const Json& changes) {
    Json selected = ranges_of(changes), version;
    for (const auto& item : selected.items()) {
        const Json& found = member(field_of(inspection, item.key()), "clock_table_version");
        require((same(found, kLegacyTable) || same(found, kTable)) && (version.is_null() || same(version, found)),
                "Selected BIOS clock table is not understood; refresh the preview");
        version = found;
    }
    return {version, version == kTable ? selected : Json::object()};
}

void validate_clock_bios_receipt(const Json& receipt, const std::string& slot) {
    const char* const names[] = {"clock_bios_contract_version", "clock_bios_table_version", "clock_bios_changes",
                                 "clock_bios_contracts"};
    require(receipt.is_object(), "Invalid override receipt");
    const auto present =
        std::count_if(std::begin(names), std::end(names), [&](const char* name) { return receipt.contains(name); });
    if (!present) return;
    require(present == 4 && same(receipt["clock_bios_contract_version"], 1),
            "Missing or unrecognized BIOS clock contracts");
    const Json selected = ranges_of(member(receipt, "changes"));
    const Json &version = receipt["clock_bios_table_version"], &saved = receipt["clock_bios_contracts"];
    if (selected.empty())
        require(version.is_null(), "Saved BIOS clock scope has no selected fields");
    else
        require(same(version, kLegacyTable) || same(version, kTable), "Saved BIOS clock table version is invalid");
    const Json expected = version == kTable ? selected : Json::object();
    require(same(expected, receipt["clock_bios_changes"]), "Saved BIOS clock contracts omit or change selected fields");
    validate_table(expected, saved);
    require(saved.empty() || saved["before"]["identity"]["slot"] == slot,
            "Saved BIOS clock contract does not match the selected GPU");
}

// ---- shared by the override families --------------------------------------------------------------------

void check_identity(const Json& identity, const std::array<const char*, 4>& messages) {
    require(has_exactly(identity, {"slot", "architecture", "device_id", "subsystem_id"}), messages[0]);
    std::uint32_t domain = 1, bus = 0, device = 0, function = 0;
    const Json &slot = identity["slot"], &architecture = identity["architecture"];
    require(slot.is_string() && slot.get_ref<const std::string&>().find('\0') == std::string::npos &&
                dc_parse_slot(slot.get_ref<const std::string&>().c_str(), &domain, &bus, &device, &function) == DC_OK &&
                domain == 0 && bus <= 255 && device <= 31 && function <= 7,
            messages[1]);
    require(integer_in(architecture, 0, 0xFFFFFFFF) && integer_in(identity["device_id"], 0, 0xFFFF) &&
                integer_in(identity["subsystem_id"], 0, 0xFFFFFFFF),
            messages[2]);
    require(dc_perf_probe_architecture(architecture) != 0, messages[3]);
}

// ---- shared by the clock families -----------------------------------------------------------------------

void put16(Bytes& bytes, std::size_t at, std::int64_t value) {
    bytes.at(at) = static_cast<std::uint8_t>(value);
    bytes.at(at + 1) = static_cast<std::uint8_t>(value >> 8);
}
std::int64_t whole_mhz(const Json& value, std::int64_t low, std::int64_t high, const char* not_whole,
                       const char* out_of_range) {
    const double mhz = is_number(value) ? value.get<double>() : 0.5;
    require(mhz == std::floor(mhz), not_whole);
    require(mhz >= static_cast<double>(low) && mhz <= static_cast<double>(high), out_of_range);
    return static_cast<std::int64_t>(mhz);
}
bool is_raw_field(const Json& field, const char* encoding, int width, int scale, std::int64_t offset) {
    return member(field, "units") == "MHz" && member(field, "encoding") == encoding &&
           member(field, "width") == width && member(field, "scale") == scale && member(field, "mask").is_null() &&
           member(field, "offsets") == Json::array({offset});
}

dc_clock_bios_rows clock_rows(const Bytes& info) {
    dc_clock_bios_rows rows{};
    rows.size = sizeof(rows);
    require(dc_clock_bios_decode(info.data(), static_cast<std::uint32_t>(info.size()), &rows, nullptr) == DC_OK,
            "Clock INFO geometry is not understood");
    return rows;
}
void check_clock_state(const Json& state, bool with_requests) {
    require(has_exactly(state, {"identity", "info_hex", "user_control"}), "Malformed saved clock observation");
    check_identity(state["identity"],
                   {"Clock range needs an exact paired adapter identity", "Clock range has an invalid PCI identity",
                    "Clock range has an invalid adapter identity", "Clock INFO needs a supported modern architecture"});
    unhex(state["info_hex"], kClockInfo);
    if (with_requests || !state["user_control"].is_null()) user_requests(state["user_control"]);
}
Json clock_state(const Json& observation, bool with_requests) {
    require(observation.is_object(), "Clock INFO observation is unavailable");
    for (const auto& [name, value] : kInfoLayout.items())
        require(same(member(observation, name), value), "Clock INFO layout is not understood");
    require(same(member(observation, "stable_reads"), 2), "Two stable fresh clock INFO reads are required");
    Json state;
    for (const char* name : {"identity", "info_hex", "user_control"}) state[name] = member(observation, name);
    check_clock_state(state, with_requests);
    require(same(member(observation, "rows"), rows_json(unhex(state["info_hex"], kClockInfo))),
            "Decoded clock ranges disagree with their raw packet");
    return state;
}
void check_clock_binding(const Json& binding) {
    require(has_exactly(binding, {"schema", "table_version", "bios_row_type", "bios_index", "bios_hal_selector",
                                  "table_offset", "header_size", "entry_size", "entry_count", "subentry_count",
                                  "subentry_size"}),
            "Clock field lacks the exact BIOS builder binding");
    for (const Json& value : binding)
        require(integer_in(value, 0, kImageBound), "Clock BIOS binding contains an invalid integer");
    const auto part = [&](const char* name) { return binding[name].get<std::int64_t>(); };
    const auto within = [&](const char* name, std::int64_t low, std::int64_t high) {
        return part(name) >= low && part(name) <= high;
    };
    require(part("schema") == 1 && part("table_version") == kTable && part("bios_row_type") <= 255 &&
                (part("bios_row_type") & 31) == 2,
            "Clock field is not a traced v50 programmable entry");
    require(part("bios_index") < part("entry_count") && part("entry_count") <= 32, "Clock BIOS ordinal is invalid");
    require(within("header_size", 13, 255) && within("entry_size", 15, 255) && within("subentry_count", 3, 255) &&
                within("subentry_size", 0, 7) && within("bios_hal_selector", 0, 255),
            "Clock BIOS geometry is not understood");
    require(part("table_offset") + part("header_size") +
                    part("entry_count") * (part("entry_size") + part("subentry_count") * part("subentry_size")) <=
                kImageBound,
            "Clock BIOS table exceeds the image parser bound");
}
dc_clock_bios_row clock_row(const Json& state, const Json& domain, const Json& binding) {
    const Bytes info = unhex(state.at("info_hex"), kClockInfo);
    const dc_clock_bios_rows rows = clock_rows(info);
    const auto index = binding.at("bios_index").get<std::size_t>();
    const dc_clock_bios_row row = rows.rows[index];
    require(info[8] == binding.at("table_version") && (rows.present >> index & 1) && row.typed,
            "Selected runtime row does not match the v50 programmable builder");
    const std::uint32_t mask = row.api_domain_mask;
    const auto sharing = std::count_if(std::begin(rows.rows), std::end(rows.rows),
                                       [&](const dc_clock_bios_row& one) { return one.api_domain_mask == mask; });
    require(mask && !(mask & (mask - 1)) && sharing == 1, "Selected runtime API domain is not unique and one-bit");
    require(domain.is_string(), "Clock field has an unrecognized domain label");
    const auto& label = domain.get_ref<const std::string&>();
    const auto known = kDomains.find(label);
    require(known != kDomains.end() || (label.compare(0, 6, "domain") == 0 && all_digits(label, 6)),
            "Clock field has an unrecognized domain label");
    require(known == kDomains.end() || known->second == mask,
            "Clock field name disagrees with the primary API domain identifier");
    require(row.minimum_mhz <= row.maximum_mhz, "Clock runtime bounds are inverted");
    return row;
}

void check_clock_contract(const Json& changes, const Json& saved, const char* message) {
    require(!changes.empty() && has_exactly(saved, {"schema", "selected", "before", "after"}) &&
                same(saved["schema"], 1) && saved["selected"].is_object() &&
                saved["selected"].size() == changes.size(),
            message);
    for (const auto& item : changes.items()) require(saved["selected"].contains(item.key()), message);
}
Json sample_twice(dc_gpu* gpu, Json (*once)(dc_gpu*), const char* changed) {
    for (int attempt = 0;; ++attempt) {
        try {
            GpuLock lock(gpu);
            const Json first = once(gpu);
            Json second = once(gpu);
            require(same(first, second), changed, Fault::unstable);
            return {{"stable_reads", 2}, {"state", std::move(second)}};
        } catch (const Error&) {
            if (attempt) throw;
        }
    }
}
std::vector<std::string> verify_clock_contract(const Json& observation, const Json& saved, bool restore,
                                               void (*validate)(const Json&, const Json&), Json (*state)(const Json&),
                                               const char* malformed, const char* differs) {
    if (is_empty_object(saved)) return {};
    const Json& selected = member(saved, "selected");
    require(selected.is_object(), malformed);
    Json changes = Json::object();
    std::vector<std::string> keys;
    for (const auto& [key, entry] : selected.items()) {
        require(entry.is_object() && entry.contains("after_mhz"), malformed);
        changes[key] = entry["after_mhz"];
        keys.push_back(key);
    }
    validate(changes, saved);
    require(same(state(observation), saved[restore ? "before" : "after"]), differs);
    return keys;
}

}  // namespace druta::ui::overrides
