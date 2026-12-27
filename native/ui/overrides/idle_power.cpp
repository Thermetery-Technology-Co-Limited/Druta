// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "idle_power.h"

#include <algorithm>

#include "bios_fields.h"

namespace druta::ui::overrides {
namespace idle {
namespace {

// ---- driver packets --------------------------------------------------------------------------------------

constexpr Word kPstateCommand = 0x2080A0A7, kAttributeCommand = 0x2080A801;
constexpr std::size_t kPstateSize = 0x450C, kPstateHeader = 12, kPstateStride = 552;
constexpr std::size_t kAttributeSize = 0x404, kAttributeStride = 16;
constexpr std::uint8_t kUnset = 0xA5;  // the driver's fill for bytes it did not write

// One attribute query: u16 type, u16 index, u16 attribute, then the reply's u16
// availability and Word value. An available value must lie in low..high.
struct Query {
    std::uint16_t type, index, attribute;
    Word low = 0, high = UINT32_MAX;
};
using Queries = std::vector<Query>;

// Entity types and attributes.
constexpr std::uint16_t kController = 3, kSupport = 0x39, kPstates = 0x36, kFeature = 0x38;
constexpr int kControllerCount = 22;

struct GroupLayout {
    std::uint16_t type, support, pstates, supports, masks;
};
constexpr GroupLayout kAuxiliaryGroup{1, 0x800, 0x806, 4, 4}, kType7Group{7, 0x801, 0x805, 3, 2};

Queries group_queries(const GroupLayout& layout) {
    Queries queries{{layout.type, 0, 1, 0, 1}};
    for (std::uint16_t i = 0; i < layout.supports; ++i) queries.push_back({layout.type, i, layout.support, 0, 1});
    for (std::uint16_t i = 0; i < layout.masks; ++i) queries.push_back({layout.type, i, layout.pstates});
    return queries;
}
// Support of a role is only ever answered with 1; other roles have no valid row.
Queries role_queries() {
    Queries queries;
    for (std::uint16_t role = 0; role < 11; ++role) queries.push_back({4, role, 9, 1, 1});
    return queries;
}
Queries controller_queries(const std::vector<int>& controllers, std::uint16_t attribute, Word high = UINT32_MAX) {
    Queries queries;
    for (const int index : controllers)
        queries.push_back({kController, static_cast<std::uint16_t>(index), attribute, 0, high});
    return queries;
}
const Queries kMappingQueries{{1, 0, 1, 1, 1}, {1, 1, 0x800, 1, 1}, {1, 1, 0x808, 1}};

void put16(Bytes& bytes, std::size_t at, std::uint16_t value) {
    bytes[at] = static_cast<std::uint8_t>(value);
    bytes[at + 1] = static_cast<std::uint8_t>(value >> 8);
}
Bytes request_of(const Queries& queries) {
    Bytes packet(kAttributeSize);
    put32(packet, 0, static_cast<Word>(queries.size()));
    std::size_t at = 4;
    for (const Query& query : queries) {
        put16(packet, at, query.type);
        put16(packet, at + 2, query.index);
        put16(packet, at + 4, query.attribute);
        at += kAttributeStride;
    }
    return packet;
}
std::vector<Cell> reply_of(Bytes packet, const Queries& queries) {
    std::vector<Cell> cells;
    std::size_t at = 4;
    for (const Query& query : queries) {
        const std::uint16_t available = u16(packet, at + 6);
        const Word value = Word(u32(packet, at + 8));
        require(available <= 1 && (!available || (value >= query.low && value <= query.high)),
                "A low-power availability or support reply is malformed", Fault::malformed);
        cells.push_back(available ? Cell(value) : Cell());
        put16(packet, at + 6, 0);
        put32(packet, at + 8, 0);
        at += kAttributeStride;
    }
    require(packet == request_of(queries), "A low-power reply changed routing or opaque bytes", Fault::malformed);
    return cells;
}

// The typed P-state rows; routes receives what the projections need of them.
Json inventory_of(const Bytes& info, std::vector<Route>& routes) {
    require(info[0] != kUnset && info[8] != 0 && info[8] != kUnset,
            "Loaded Pstate INFO is unavailable or its layout is uninitialized", Fault::malformed);
    const Word mask = u32(info, 4);
    require(mask && mask != 0xA5A5A5A5, "Loaded Pstate inventory was not returned", Fault::malformed);
    Json rows = Json::array();
    for (Word index = 0; index < 32; ++index) {
        if (!(mask >> index & 1)) continue;
        const std::size_t at = kPstateHeader + kPstateStride * index;
        const Word pstate = u32(info, at + 4);
        require(info[at] != kUnset && info[at] == info[at + 14] && pstate && pstate != 0xA5A5A5A5,
                "Loaded Pstate type or identifier was not returned consistently", Fault::malformed);
        rows.push_back({{"index", index},
                        {"type", info[at]},
                        {"pstate_id_mask", pstate},
                        {"level", info[at + 12]},
                        {"lpwr_index", info[at + 13]}});
        routes.push_back({pstate, info[at + 13]});
    }
    return {{"group", info[0]}, {"version", info[8]}, {"mask", mask}, {"rows", std::move(rows)}};
}

void check_identity(const Json& identity) {
    require(has_exactly(identity, {"slot", "architecture", "device_id", "subsystem_id"}),
            "The low-power observation needs an exact paired adapter identity");
    const Json& slot = member(identity, "slot");
    std::uint32_t domain = 1, bus = 0, device = 0, function = 0;
    require(slot.is_string() && slot.get_ref<const std::string&>().find('\0') == std::string::npos &&
                dc_parse_slot(slot.get_ref<const std::string&>().c_str(), &domain, &bus, &device, &function) == DC_OK &&
                domain == 0 && bus <= 255 && device <= 31 && function <= 7,
            "The low-power observation has an invalid PCI address");
    require(integer_in(member(identity, "architecture"), 0, UINT32_MAX) &&
                integer_in(member(identity, "device_id"), 0, 0xFFFF) &&
                integer_in(member(identity, "subsystem_id"), 0, UINT32_MAX),
            "The low-power observation has an invalid adapter identity");
    require(integer_in(member(identity, "architecture"), 4, 10),
            "The understood low-power readback requires Pascal or later", Fault::unsupported);
}

// ---- one observation, from the driver or from its saved reply bytes ----------------------------------------

// The reply to a request, or nothing where it may be missing. section and name
// say where the observation keeps it.
using Fetch = std::function<std::optional<Bytes>(const char* section, const char* name, Word command,
                                                 const Bytes& request, bool may_be_missing)>;

struct Capture {
    Observation seen;
    Json json;
};
Capture capture(const Json& identity, unsigned scope, bool strict, const Fetch& fetch) {
    check_identity(identity);
    Capture result;
    Observation& seen = result.seen;
    Json raw = {{"schema", 1}, {"stable_reads", 2}, {"identity", identity}};
    const auto attributes = [&](const char* section, const char* name, const Queries& queries,
                                bool may_be_missing = false) {
        std::optional<Bytes> reply;
        if (!queries.empty()) reply = fetch(section, name, kAttributeCommand, request_of(queries), may_be_missing);
        (*section ? raw[section] : raw)[name] = reply ? Json(hex(*reply)) : Json();
        return reply ? reply_of(*reply, queries) : std::vector<Cell>(queries.size());
    };
    const auto group = [&](const char* section, const char* name, const GroupLayout& layout) {
        const std::vector<Cell> cells = attributes(section, name, group_queries(layout));
        const auto first = cells.begin() + 1;
        return Group{cells[0], {first, first + layout.supports}, {first + layout.supports, cells.end()}};
    };

    seen.identity = identity;
    const Bytes info = *fetch("", "pstate_info_hex", kPstateCommand, Bytes(kPstateSize), false);
    raw["pstate_info_hex"] = hex(info);
    seen.inventory = inventory_of(info, seen.routes);

    std::vector<int> all, supported;
    for (int index = scope & kDifr ? 9 : 0; index < (scope & kDifr ? 12 : kControllerCount); ++index)
        all.push_back(index);
    const std::vector<Cell> support = attributes("", "support_hex", controller_queries(all, kSupport, 1));
    for (std::size_t i = 0; i < all.size(); ++i) {
        seen.controllers[all[i]] = {support[i].has_value(), support[i] == 1u, {}};
        if (support[i] == 1u) supported.push_back(all[i]);
    }
    const std::vector<Cell> masks = attributes("", "states_hex", controller_queries(supported, kPstates), true);
    for (std::size_t i = 0; i < supported.size(); ++i) seen.controllers[supported[i]].pstates = masks[i];

    if (scope & kAuxiliary) {
        const Cell feature = attributes("auxiliary", "feature_hex", controller_queries({0}, kFeature))[0];
        seen.auxiliary = {feature, group("auxiliary", "group_hex", kAuxiliaryGroup)};
    }
    if (scope & kRoles) {
        const std::vector<Cell> cells = attributes("bit1", "support_hex", role_queries());
        auto& roles = seen.roles.emplace();
        for (std::size_t role = 0; role < roles.size(); ++role) roles[role] = cells[role].has_value();
    }
    if (scope & kMain) {
        Loaded::Main& main = seen.main.emplace();
        for (const int index : all) main.features[index];
        const std::vector<Cell> words = attributes("main", "features_hex", controller_queries(supported, kFeature));
        for (std::size_t i = 0; i < supported.size(); ++i) main.features[supported[i]] = words[i];
        main.group = group("main", "bit4_group_hex", kType7Group);
        require((!strict && !seen.auxiliary->feature) || seen.auxiliary->feature == main.features[0],
                "Independent GRPG controller0 feature captures disagree");
    }
    if (scope & kDifrFeatures) {
        const std::vector<Cell> words = attributes("", "feature_hex", controller_queries(supported, kFeature));
        auto& features = seen.difr_features.emplace();
        for (std::size_t i = 0; i < supported.size(); ++i) {
            require(words[i].has_value(), "Supported DIFR feature readback is unavailable");
            features[supported[i]] = *words[i];
        }
    }

    result.json = std::move(raw);
    result.json["pstates"] = seen.inventory;
    result.json.update(seen.json(), true);
    if (seen.difr_features) {
        Json& features = result.json["features"] = Json::object();
        for (const auto& [index, word] : *seen.difr_features) features[std::to_string(index)] = word;
    }
    return result;
}

Json cell_json(const Cell& cell) { return {{"available", cell.has_value()}, {"value", cell ? Json(*cell) : Json()}}; }
Json group_json(const Group& group, const char* support, const char* pstates) {
    Json rows = {{"1:0", cell_json(group.any)}};
    for (std::size_t i = 0; i < group.support.size(); ++i)
        rows[support + std::to_string(i)] = cell_json(group.support[i]);
    for (std::size_t i = 0; i < group.pstates.size(); ++i)
        rows[pstates + std::to_string(i)] = cell_json(group.pstates[i]);
    return rows;
}

// A saved or typed observation without its reply bytes: rows the driver marks
// as unavailable may hold anything, so two reads are compared by meaning.
Json meaning(const Json& observation) {
    Json result = Json::object();
    for (const auto& [name, value] : observation.items())
        if (value.is_object()) result[name] = meaning(value);
        else if (name == "mapping_hex" || name.size() < 4 || name.compare(name.size() - 4, 4, "_hex") != 0)
            result[name] = value;
    return result;
}

}  // namespace

// ---- typed state -----------------------------------------------------------------------------------------

Json controllers_json(const Controllers& controllers) {
    Json rows = Json::object();
    for (const auto& [index, one] : controllers)
        rows[std::to_string(index)] = {{"available", one.available},
                                       {"supported", one.available ? Json(one.supported) : Json()},
                                       {"states_available", one.pstates.has_value()},
                                       {"configured_pstate_mask", one.pstates ? Json(*one.pstates) : Json()}};
    return rows;
}
Word Group::any_supported() const {
    if (std::find(support.begin(), support.end(), Cell(1)) != support.end()) return 1;
    require(std::all_of(support.begin(), support.end(), [](const Cell& cell) { return cell == 0u; }),
            "Unavailable role support prevents determining the remaining group support");
    return 0;
}
void Group::clear() {
    any.reset();
    support.assign(support.size(), {});
    pstates.assign(pstates.size(), {});
}
Json Loaded::json() const {
    Json result = {{"controllers", controllers_json(controllers)}};
    if (auxiliary)
        result["auxiliary"] = {{"feature", cell_json(auxiliary->feature)},
                               {"group", group_json(auxiliary->group, "800:", "806:")}};
    if (roles) {
        Json& rows = result["bit1"]["roles"];
        for (std::size_t role = 0; role < roles->size(); ++role) {
            const bool supported = (*roles)[role];
            rows[std::to_string(role)] = {{"available", supported}, {"supported", supported ? Json(true) : Json()}};
        }
    }
    if (main) {
        Json& rows = result["main"]["features"];
        for (const auto& [index, word] : main->features) rows[std::to_string(index)] = cell_json(word);
        result["main"]["bit4_group"] = group_json(main->group, "801:", "805:");
    }
    return result;
}

// ---- reading and decoding ----------------------------------------------------------------------------------

Json read(dc_gpu* gpu, unsigned scope) {
    const Json identity = binding(gpu);
    const Fetch fetch = [&](const char*, const char*, Word command, const Bytes& request, bool may_be_missing) {
        try {
            return std::optional<Bytes>(rm_get(gpu, identity, command, request.size(), "LPWR", &request));
        } catch (const Error& error) {
            if (!may_be_missing || error.fault != Fault::unsupported) throw;
            return std::optional<Bytes>();
        }
    };
    const bool mapped = (scope & kMapped) == kMapped;
    const auto once = [&]() -> Json {
        Json observation = capture(identity, scope, false, fetch).json;
        if (!mapped) return observation;
        const Bytes reply = *fetch("", "", kAttributeCommand, request_of(kMappingQueries), false);
        const Json text = hex(reply);
        check_mapping(text);
        return {{"core", std::move(observation)}, {"mapping_hex", text}};
    };
    const char* changed = scope & kDifr ? "LPWR routes or controller configuration changed between reads"
                          : mapped      ? "MS mapping or configuration changed between reads"
                                        : "GRPG routes or controller configuration changed between reads";
    try {
        return stable_read(gpu, once, changed, meaning);
    } catch (const Error& error) {
        if (!mapped || error.fault != Fault::unstable) throw;
        return stable_read(gpu, once, changed, meaning);  // the mapping may settle: one more pair
    }
}

Observation decode(const Json& saved, Scope controllers, bool strict) {
    unsigned scope = controllers;
    if (saved.is_object() && controllers == kDifr && saved.contains("feature_hex")) scope |= kDifrFeatures;
    if (saved.is_object() && controllers != kDifr)
        scope |= (saved.contains("auxiliary") ? kAuxiliary : 0u) | (saved.contains("bit1") ? kRoles : 0u) |
                 (saved.contains("main") ? kEverything : 0u);
    const Fetch fetch = [&](const char* section, const char* name, Word, const Bytes& request, bool may_be_missing) {
        const Json& text = member(*section ? member(saved, section) : saved, name);
        return may_be_missing && text.is_null() ? std::nullopt : std::optional<Bytes>(unhex(text, request.size()));
    };
    Capture again = capture(member(saved, "identity"), scope, strict, fetch);
    require(same(again.json, saved), "The typed low-power observation differs from its reply bytes");
    return std::move(again.seen);
}
void check_mapping(const Json& mapping_hex) {
    const std::vector<Cell> cells = reply_of(unhex(mapping_hex, kAttributeSize), kMappingQueries);
    require(std::all_of(cells.begin(), cells.end(), [](const Cell& cell) { return cell.has_value(); }),
            "MS mapping witness is unavailable");
}

// ---- selected fields ---------------------------------------------------------------------------------------

std::vector<Pick> select(const Json& changes, const char* noun, std::initializer_list<const char*> tables,
                         std::initializer_list<const char*> fields) {
    const std::string name = noun;
    if (!changes.is_object()) fail(name + " changes need a field/value mapping");
    std::vector<Pick> picks;
    for (const auto& [key, value] : changes.items()) {
        for (const char* table : tables) {
            const std::string prefix = std::string("lpwr.") + table + ".";
            if (key.compare(0, prefix.size(), prefix) != 0) continue;
            const std::string rest = key.substr(prefix.size());
            if (rest.size() < 2 || rest[0] < '0' || rest[0] > '4' || rest[1] != '.' ||
                std::find(fields.begin(), fields.end(), rest.substr(2)) == fields.end())
                fail(name + " field index is outside the understood loaded rows");
            if (value != false) fail(name + " edits may only disable a captured enabled entry");
            picks.push_back({key, table, rest.substr(2), rest[0] - '0'});
        }
    }
    if (!picks.empty() && picks.size() != changes.size())
        fail("Apply " + name + " disables separately from other BIOS controls");
    return picks;
}
Json changes_of(const Json& saved, const char* noun) {
    const Json& selected = member(saved, "selected");
    if (!selected.is_object()) fail(std::string("Malformed ") + noun + " disable contract");
    Json changes = Json::object();
    for (const auto& [key, binding] : selected.items()) changes[key] = false;
    return changes;
}
bool has_contract(const std::vector<Pick>& picks, const Json& saved, const char* noun) {
    if (picks.empty() && saved.is_object() && saved.empty()) return false;
    if (picks.empty() || !saved.is_object()) fail(std::string("Missing or malformed ") + noun + " disable contract");
    return true;
}
std::vector<std::string> keys_of(const Json& changes) {
    std::vector<std::string> keys;
    for (const auto& [key, value] : changes.items()) keys.push_back(key);
    return keys;
}

// ---- BIOS tables -------------------------------------------------------------------------------------------

namespace {

// Rows are stepped by the size the index table declares. Each feature reads one
// byte of a row, so a short row is well formed: it has no route for the others.
const TableSpec kIndex{"index", 0x74, 0x24, 6, 1, 255};
constexpr Word kPerfOwner = 0x0E;
constexpr std::uint8_t kPerfVersion = 0x70, kPerfHeader = 14;
constexpr std::int64_t kImageLimit = 16 * 1024 * 1024;

std::vector<TableSpec> with_index(const TableSet& set) {
    std::vector<TableSpec> all{kIndex};
    all.insert(all.end(), set.tables.begin(), set.tables.end());
    return all;
}
// Header, then rows of a base part and header[4] sub-entries of header[5] bytes.
bool is_v70(const Bytes& header) {
    return header.size() == kPerfHeader && header[0] == kPerfVersion && header[1] == kPerfHeader && header[2] &&
           header[3];
}
std::size_t v70_stride(const Bytes& header) { return header[2] + std::size_t{header[4]} * header[5]; }
Bytes unhex_any(const Json& text) {
    require(text.is_string(), "Saved table bytes are missing", Fault::malformed);
    return unhex(text, text.get_ref<const std::string&>().size() / 2);
}

}  // namespace

Json read_tables(const Bytes& bytes, const TableSet& set) {
    const std::string noun = set.noun;
    const BiosImage image(bytes);
    // On images with an object directory the owner is an object; on older ones, containment in one PCI image.
    const auto owner = [&](Word object) { return image.has_objects() ? std::optional<Word>(object) : std::nullopt; };
    const auto owner_json = [&](Word object) { return image.has_objects() ? Json(object) : Json(); };
    Json tables = Json::object();
    for (const TableSpec& spec : with_index(set)) {
        std::vector<TableShape> shapes;
        for (int stride = spec.min_stride; stride <= spec.max_stride; ++stride)
            shapes.push_back({0x10, spec.header, static_cast<std::uint8_t>(stride)});
        const BiosTable table = image.table(std::string("lpwr_") + spec.name, 'P', spec.pointer, shapes, spec.owner);
        if (table.object_id != owner(spec.owner) || table.count > 5)
            fail(noun + " table ownership or row count is not understood", Fault::malformed);
        tables[spec.name] = {{"offset", table.offset},
                             {"owner", owner_json(spec.owner)},
                             {"raw_hex", hex(image.span(table.offset, table.size))}};
    }

    const std::size_t at = image.pointer('P', 0);
    Json perf = {{"offset", at}, {"owner", owner_json(kPerfOwner)}};
    if (set.any_perf_version && image.byte(at) != kPerfVersion) {
        // The rows of other versions are not traced, so only the header is
        // fingerprinted. The loaded selectors come from the driver.
        const std::uint8_t size = image.byte(at + 1);
        require(size >= 4 && image.own(at, size, kPerfOwner) == owner(kPerfOwner),
                "PERF table header is not understood", Fault::malformed);
        const Bytes header = image.span(at, size);
        perf.update({{"header_hex", hex(header)}, {"row_first_hex", ""}, {"table_sha256", sha256(header)}});
    } else {
        const Bytes header = image.span(at, kPerfHeader);
        if (!is_v70(header))
            fail(noun + " projection requires the populated PERF v70 aggregation path", Fault::malformed);
        const std::size_t stride = v70_stride(header), size = kPerfHeader + stride * header[3];
        require(image.own(at, size, kPerfOwner) == owner(kPerfOwner), "PERF table lacks its bounded object owner",
                Fault::malformed);
        const Bytes table = image.span(at, size);
        Bytes first;
        for (std::size_t row = kPerfHeader; row < size; row += stride) first.push_back(table[row]);
        perf.update({{"header_hex", hex(header)}, {"row_first_hex", hex(first)}, {"table_sha256", sha256(table)}});
    }
    tables["perf"] = std::move(perf);
    check_tables(tables, set);
    return tables;
}

std::map<std::string, Bytes> check_tables(const Json& saved, const TableSet& set) {
    const std::string noun = set.noun;
    const std::vector<TableSpec> specs = with_index(set);
    std::map<std::string, Bytes> tables;
    std::vector<std::pair<std::int64_t, std::int64_t>> spans;
    const auto place = [&](const Json& table, Word owner, std::size_t size) {
        const Json &offset = member(table, "offset"), &object = member(table, "owner");
        if (!integer_in(offset, 0, kImageLimit) || !(object.is_null() || integer_in(object, owner, owner)))
            fail(noun + " table offset or owner differs");
        spans.emplace_back(offset.get<std::int64_t>(), offset.get<std::int64_t>() + static_cast<std::int64_t>(size));
    };
    if (!saved.is_object() || saved.size() != specs.size() + 1) fail("Missing bounded " + noun + " model tables");
    for (const TableSpec& spec : specs) {
        const Json& table = member(saved, spec.name);
        if (!has_exactly(table, {"offset", "owner", "raw_hex"})) fail("Malformed " + noun + " table evidence");
        const Bytes raw = unhex_any(table["raw_hex"]);
        if (raw.size() < 4 || raw[0] != 0x10 || raw[1] != spec.header || raw[2] < spec.min_stride ||
            raw[2] > spec.max_stride || raw[3] < 1 || raw[3] > 5 || raw.size() != raw[1] + std::size_t{raw[2]} * raw[3])
            fail(noun + " table geometry differs");
        place(table, spec.owner, raw.size());
        tables[spec.name] = raw;
    }

    const Json& perf = member(saved, "perf");
    require(has_exactly(perf, {"offset", "owner", "header_hex", "row_first_hex", "table_sha256"}),
            "Malformed PERF aggregation evidence");
    const Bytes header = unhex_any(perf["header_hex"]);
    if (set.any_perf_version && header.size() >= 4 && header[0] != kPerfVersion) {
        require(header[1] == header.size() && perf["row_first_hex"] == "" && perf["table_sha256"] == sha256(header),
                "PERF header fingerprint differs");
        place(perf, kPerfOwner, header.size());
    } else {
        require(is_v70(header), "PERF v70 composite geometry is not understood");
        const Bytes first = unhex(perf["row_first_hex"], header[3]);
        require(std::any_of(first.begin(), first.end(), [](std::uint8_t type) { return type != 0xFF; }),
                "PERF is not on the populated aggregation branch");
        unhex(perf["table_sha256"], 32);
        place(perf, kPerfOwner, kPerfHeader + v70_stride(header) * header[3]);
    }
    std::sort(spans.begin(), spans.end());
    for (std::size_t i = 0; i < spans.size(); ++i)
        if (spans[i].second > kImageLimit || (i && spans[i - 1].second > spans[i].first))
            fail(noun + " model table spans overlap or exceed the bounded image");
    return tables;
}

std::vector<Routed> routed(const std::vector<Route>& routes, const Bytes& index, std::size_t byte, const char* noun,
                           bool absent_is_row_5) {
    constexpr std::size_t kFallback = 5;
    std::vector<Routed> result;
    for (const Route& from : routes) {
        std::size_t row = kFallback;
        const bool present = from.selector < index[3];
        if (present || !absent_is_row_5) {
            require(present || from.selector > kFallback, "A valid LPWR selector addresses an unloaded index row");
            if (byte >= index[2]) fail(std::string("The LPWR index rows carry no ") + noun + " route");
            const std::size_t at = kIndex.header + std::size_t{index[2]} * from.selector + byte;
            if (present) row = std::min<std::size_t>(index[at], kFallback);
        }
        result.push_back({row, from.pstates});
    }
    return result;
}

// ---- contracts ---------------------------------------------------------------------------------------------

Json contract_inputs(const Image& image, Json tables, Json before) {
    return {{"before_image_sha256", sha256(image.bytes)}, {"tables", std::move(tables)}, {"before", std::move(before)}};
}
Json contract_json(const char* kind, int schema, const Json& inputs, const Json& selected) {
    Json contract = {{"schema", schema}, {"kind", kind}, {"selected", selected}};
    for (const char* name : {"before_image_sha256", "before", "tables"}) contract[name] = member(inputs, name);
    unhex(contract["before_image_sha256"], 32);
    return contract;
}
void check_routes(const Observation& actual, const Observation& before, const char* noun) {
    if (!same(actual.identity, before.identity) || !same(actual.inventory, before.inventory))
        fail(std::string("Loaded ") + noun + " target or Pstate routing changed", Fault::identity);
}
void check_loaded(const Observation& actual, const Observation& before, const Json& expected, const char* noun) {
    check_routes(actual, before, noun);
    if (!same(actual.json(), expected))
        fail(std::string(noun) + " dependency readback differs from the qualified projection");
}
Json captured(const Read& read, unsigned scope, const char* noun) {
    try {
        return read(scope);
    } catch (const Error& error) {
        fail(std::string(noun) + " configuration is unavailable: " + error.what(), error.fault);
    }
}

}  // namespace idle

// ---- the observation a saved contract needs ------------------------------------------------------------------

Json read_idle_observation(dc_gpu* gpu, const Json& contract) {
    using namespace idle;
    const Json &kind = member(contract, "kind"), &schema = member(contract, "schema");
    require(integer_in(schema, 1, 10), "Unknown idle power contract");
    const int version = schema.get<int>();
    if (kind == "lpwr_difr_disable") return read(gpu, version == 2 ? kDifr | kDifrFeatures : kDifr);
    if (kind == "lpwr_grpg_disable") return read(gpu, gr_scope(version));
    if (kind == "lpwr_ms_disable") return read(gpu, version == 4 ? kMapped : kEverything);
    require(kind == "lpwr_nvdec_disable" || kind == "lpwr_media_disable", "Unknown idle power contract");
    return read(gpu, kEverything);
}

}  // namespace druta::ui::overrides
