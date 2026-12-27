// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// MS (memory system power gating, controller 4). Its rows also decide part of
// controller 1's mask, a role in each of the two groups, and through the union
// of the enabled rows' flags the features of controller 4.
#include "idle_power.h"

namespace druta::ui::overrides {
namespace {

using namespace idle;

constexpr const char* kNoun = "MS";
const TableSpec kMs{"ms", 0x84, 0x3A, 7, 9, 255}, kDifrWitness{"difr", 0xE8, 0x8E, 11, 4, 255};
const TableSet kTables{kNoun, {kMs}, true}, kWitnessedTables{kNoun, {kMs, kDifrWitness}, true};
constexpr std::size_t kHeader = 7, kSelector = 8, kDifrHeader = 11, kRouteByte = 2;

constexpr Word kEnabled = 1, kAuxiliaryRole = 0x10, kType7Role = 0x20;
// {row flag, the feature bit of controller 4 it provides}
constexpr std::pair<Word, Word> kFeatures[] = {{0x04, 0x02},     {0x08, 0x01},     {0x10, 0x2000}, {0x20, 0x100},
                                               {0x40, 0x100000}, {0x80, 0xC00000}, {0x400, 0x1000}};
// {feature bit, the bits the driver drops without it}, applied in this order.
constexpr std::pair<Word, Word> kFeatureNeeds[] = {{0x02, 0x21},      {0x01, 0x10A100},      {0x20, 0x01004000},
                                                   {0x04, 0x08},      {0x200000, 0x100000}, {0x100000, 0x200000}};

// Contract schemas by what the edit removes from the union of enabled rows:
enum Schema {
    kNoLoss = 1,       // nothing, or every enabled row
    kRoleLoss = 2,     // understood flags including the auxiliary role, with DIFR still enabled
    kRoleLossNoDifr = 3,
    kRoleKept = 4,       // understood flags without that role: the selector mapping stays
};
constexpr Word kMappedLosses = 0x6C, kRoleLosses = 0x37C;

struct Model {
    std::vector<Pick> picks;
    Bytes table;
    std::vector<Word> rows;  // flags
    std::set<std::size_t> disabled;
    bool shutdown;  // no enabled row is left
    Word before = 0, lost;

    Model(const Json& changes, Bytes ms) : picks(select(changes, kNoun, {"ms"})), table(std::move(ms)) {
        for (std::size_t row = 0; row < table[3]; ++row) rows.push_back(u32(table, at(row)));
        for (const Pick& pick : picks) {
            require(static_cast<std::size_t>(pick.row) < rows.size() && rows[pick.row] & kEnabled,
                    "Selected MS row is not enabled");
            disabled.insert(pick.row);
        }
        Word after = 0;
        for (std::size_t row = 0; row < rows.size(); ++row) {
            if (!(rows[row] & kEnabled)) continue;
            before |= rows[row];
            if (!disabled.count(row)) after |= rows[row];
        }
        shutdown = !after;
        lost = before & ~after;
    }
    std::size_t at(std::size_t row) const { return kHeader + std::size_t{table[2]} * row; }
    bool mapped() const { return !(lost & ~kMappedLosses); }
    bool role_lost() const { return !(lost & ~kRoleLosses) && lost & kAuxiliaryRole; }
};

std::vector<Word> difr_rows(const Bytes& table) {
    std::vector<Word> rows;
    for (std::size_t at = kDifrHeader; at < table.size(); at += table[2]) rows.push_back(u32(table, at));
    return rows;
}
bool any_with(const std::vector<Word>& rows, Word flags) {
    return std::any_of(rows.begin(), rows.end(), [&](Word row) { return (row & flags) == flags; });
}

// What an edit that keeps MS running but loses some row flags relies on.
Schema check_partial_loss(const Model& model, const Observation& seen, const std::vector<Word>& difr) {
    require(model.mapped() || model.role_lost(), "Partial MS aggregate flags are not understood");
    const Schema schema = model.mapped() ? kRoleKept : any_with(difr, kEnabled) ? kRoleLoss : kRoleLossNoDifr;
    require(schema == kRoleLossNoDifr || any_with(difr, 0x31), "Independent DIFR witness is unavailable");
    require(schema != kRoleLossNoDifr || (model.lost & 0x60) == 0x60,
            "MS no-DIFR projection requires all DIFR rows disabled and last raw bits 0x20 and 0x40 lost");
    if (schema == kRoleKept) {
        Word removed = 0, retained = 0;
        for (std::size_t row = 0; row < model.rows.size(); ++row)
            if ((model.rows[row] & (kEnabled | kAuxiliaryRole)) == (kEnabled | kAuxiliaryRole))
                (model.disabled.count(row) ? removed : retained) |= model.table[model.at(row) + kSelector];
        require(retained && !(removed & ~retained), "MS retained selector coverage is insufficient");
    }
    const Cell& feature = seen.main->features.at(4);
    require(feature && *feature & 0x100000, "MS feature predicate witness is unavailable");
    for (const auto& [flag, bit] : kFeatures)
        require(model.before & flag || !(*feature & bit), "MS before feature disagrees with enabled row flags");
    const Group &auxiliary = seen.auxiliary->group, &type7 = seen.main->group;
    require(auxiliary.any == 1u && auxiliary.support[1] == 1u && type7.any == 1u && type7.support[1] == 1u,
            "MS auxiliary support witness is unavailable");
    require(auxiliary.pstates[1] && type7.pstates[1], "MS auxiliary route masks are unavailable");
    require(schema != kRoleLossNoDifr || (type7.support[0] && type7.support[2]), "MS type7 peer support is unknown");
    return schema;
}

// Role 1 of the type 7 group disappears; without another role the group does too.
void drop_type7_role(Group& group) {
    group.support[1] = 0;
    if (!group.any_supported()) return group.clear();
    if (group.pstates[1]) group.pstates[1] = 0;
    if (group.any) group.any = 1;
}

Json build(const Json& changes, const Json& inputs) {
    const Json &before = member(inputs, "before"), &tables = member(inputs, "tables");
    const bool partial = tables.is_object() && tables.contains("difr");
    const auto data = check_tables(tables, partial ? kWitnessedTables : kTables);
    const Model model(changes, data.at("ms"));
    require(!model.disabled.empty(), "No MS row selected");
    require(partial == (!model.shutdown && model.lost), "MS table evidence does not match its aggregate flags");
    const bool mapped = partial && model.mapped();
    require(!mapped || has_exactly(before, {"core", "mapping_hex"}), "Missing MS mapping witness");
    if (mapped) check_mapping(before["mapping_hex"]);
    const Observation seen = decode(mapped ? before["core"] : before, kGraphics);
    require(seen.complete(), "MS needs complete independent readback");
    require(seen.controllers.at(6).off() && seen.controllers.at(16).off(),
            "MS requires independently unsupported controllers 6 and 16");
    require(seen.controllers.at(4).on() && seen.controllers.at(4).pstates,
            "MS controller 4 support and mask are required");
    const Schema schema = partial ? check_partial_loss(model, seen, difr_rows(data.at("difr"))) : kNoLoss;

    const auto routes = routed(seen.routes, data.at("index"), kRouteByte, kNoun);
    // The mask without the P-states that only disabled rows with this flag asked
    // for. Routes to rows the table does not have are kept: their source is unknown.
    const auto remaining = [&](Word mask, Word flag) {
        const Word needed = kEnabled | flag;
        Word known = 0, expected = 0, removed = 0, kept = 0;
        for (const auto& [row, ids] : routes) {
            if (row >= model.rows.size()) {
                kept |= ids;
                continue;
            }
            known |= ids;
            if ((model.rows[row] & needed) != needed) continue;
            expected |= ids;
            (model.disabled.count(row) ? removed : kept) |= ids;
        }
        require((mask & known) == expected, "MS loaded mask disagrees with known routes");
        return mask & ~(removed & ~kept);
    };

    Loaded after = seen;
    Group &auxiliary = after.auxiliary->group, &type7 = after.main->group;
    for (const int index : {1, 4}) {
        Controller& one = after.controllers[index];
        if (!one.on()) continue;
        require(one.pstates.has_value(), "MS controller mask is unavailable");
        one.pstates = remaining(*one.pstates, 0);
    }
    if (auxiliary.pstates[1]) auxiliary.pstates[1] = remaining(*auxiliary.pstates[1], kAuxiliaryRole);
    if (type7.pstates[1]) type7.pstates[1] = remaining(*type7.pstates[1], kType7Role);

    if (partial) {
        Word& word = *after.main->features[4];
        for (const auto& [flag, bit] : kFeatures)
            if (model.lost & flag) word &= ~bit;
        if (schema == kRoleLossNoDifr) word &= ~0x100100u;  // losing the type 7 role clears both
        for (const auto& [bit, dropped] : kFeatureNeeds)
            if (!(word & bit)) word &= ~dropped;
        if (schema != kRoleKept) {
            auxiliary.support[1] = 0;
            auxiliary.any = auxiliary.any_supported();
        }
        if (schema == kRoleLossNoDifr) drop_type7_role(type7);
    }
    if (model.shutdown) {
        after.controllers[4] = kSwitchedOff;
        after.main->features[4].reset();
        if (after.controllers[1].on()) after.controllers[1].pstates = 0;
        (*after.roles)[2] = false;
        if (auxiliary.support[1]) auxiliary.support[1] = 0;
        if (auxiliary.pstates[1]) auxiliary.pstates[1] = 0;
        if (auxiliary.any) auxiliary.any = auxiliary.any_supported();
        require(type7.support[1].has_value(), "MS type7 role support is unknown");
        drop_type7_role(type7);
    }
    const Json loaded = after.json();
    require(!same(loaded, seen.json()), "MS disable has no independently observable configured-state effect");

    Json selected = Json::object();
    for (const Pick& pick : model.picks)
        selected[pick.key] = {{"index", pick.row},
                              {"offset", tables["ms"]["offset"].get<std::size_t>() + model.at(pick.row)},
                              {"before", model.rows[pick.row]},
                              {"after", model.rows[pick.row] & ~kEnabled}};
    Json contract = contract_json("lpwr_ms_disable", schema, inputs, selected);
    contract["after"] = loaded;
    return contract;
}

Json make(const Image& image, const Json& changes, const Read& read) {
    if (select(changes, kNoun, {"ms"}).empty()) return Json::object();
    Json tables = read_tables(image.bytes, kTables);
    const Model model(changes, check_tables(tables, kTables).at("ms"));
    const bool partial = !model.shutdown && model.lost;
    if (partial) {
        require(model.mapped() || model.role_lost(), "Partial MS aggregate flags are not understood");
        try {
            tables = read_tables(image.bytes, kWitnessedTables);
        } catch (const Error& error) {
            fail("Partial MS aggregate flags need an understood DIFR witness", error.fault);
        }
    }
    const unsigned scope = partial && model.mapped() ? kMapped : kEverything;
    return build(changes, contract_inputs(image, std::move(tables), captured(read, scope, kNoun)));
}

void validate(const Json& changes, const Json& saved) {
    if (!has_contract(select(changes, kNoun, {"ms"}), saved, kNoun)) return;
    require(same(build(changes, saved), saved),
            "Saved MS projection differs from its inputs");
}

std::vector<std::string> verify(const Json& observation, const Json& saved, bool restore) {
    if (saved.is_object() && saved.empty()) return {};
    const Json changes = changes_of(saved, kNoun);
    validate(changes, saved);
    const bool mapped = saved["schema"] == static_cast<int>(kRoleKept);
    require(!mapped || has_exactly(observation, {"core", "mapping_hex"}), "Missing MS mapping observation");
    require(!mapped || same(observation["mapping_hex"], saved["before"]["mapping_hex"]), "MS mapping readback changed");
    const Observation before = decode(mapped ? saved["before"]["core"] : saved["before"], kGraphics);
    const Observation actual = decode(mapped ? observation["core"] : observation, kGraphics);
    check_loaded(actual, before, restore ? before.json() : saved["after"], kNoun);
    return keys_of(changes);
}

}  // namespace

Json ms_contract(const Json& observation, const Image& image, const Json& changes) {
    return make(image, changes, [&](unsigned) { return observation; });
}

const Family ms_family{
    "ms_contracts",
    "ms",
    [](dc_gpu* gpu) { return read(gpu, kEverything); },
    [](dc_gpu* gpu, const Image& image, const Json& changes) {
        return make(image, changes, [&](unsigned scope) { return read(gpu, scope); });
    },
    validate,
    nullptr,
    verify,
    true,
};

}  // namespace druta::ui::overrides
