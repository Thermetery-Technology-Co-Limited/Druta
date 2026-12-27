// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// GR power gating (controller 0). Disabling a row removes its P-states from the
// configured mask. When it was the last enabled row carrying a flag, the role
// behind that flag loses its support too, and when no enabled row is left the
// controller itself goes, along with what depends on it.
#include "idle_power.h"

namespace druta::ui::overrides {
namespace {

using namespace idle;

constexpr const char* kNoun = "GRPG";
const TableSet kTables{kNoun, {{"grpg", 0x80, 0x39, 10, 5, 5}}, true};
constexpr std::size_t kHeader = 10, kStride = 5, kRouteByte = 1;

// Row flags, and the feature bits of controller 0 behind the group flags.
constexpr Word kEnabled = 1, kRole0 = 2, kAuxiliaryRole = 8, kType7Role = 16;
constexpr Word kAuxiliaryFeature = 0x10, kType7Feature = 8;

// Contract schemas. An edit removes flags from the union of the enabled rows;
// the first schema is the one new contracts of that loss get.
//   1 none      2 auxiliary role      6 type 7 role      7 type 7 with other roles
//   8 role 0    9 role 0 and auxiliary; older versions saved 3 and 4 with fewer readbacks
//   5 the controller, with another role left to witness the role query
//   10 the controller, also when no such role is left
struct Loss {
    Word flags;
    int schema, other_schema;
};
constexpr Loss kLosses[] = {{0, 1, 1},   {8, 2, 2},    {2, 8, 3},    {10, 9, 4},   {1, 5, 10}, {3, 5, 10},
                            {9, 5, 10},  {11, 5, 10},  {17, 10, 10}, {19, 10, 10}, {25, 10, 10}, {27, 10, 10},
                            {16, 6, 6},  {18, 7, 7},   {24, 7, 7},   {26, 7, 7}};

struct Model {
    std::vector<Pick> picks;
    Bytes index;
    std::int64_t offset;     // of row 0
    std::vector<Word> rows;  // flags of the loaded rows
    std::set<std::size_t> disabled;
    Word lost;

    Model(const Json& changes, const Json& tables) : picks(select(changes, kNoun, {"gr_pg"})) {
        const auto data = check_tables(tables, kTables);
        index = data.at("index");
        offset = tables["grpg"]["offset"].get<std::int64_t>() + kHeader;
        const Bytes& table = data.at("grpg");
        for (std::size_t at = kHeader; at < table.size(); at += kStride) rows.push_back(table[at]);
        for (const Pick& pick : picks) {
            require(static_cast<std::size_t>(pick.row) < rows.size() && rows[pick.row] & kEnabled,
                    "Selected GRPG entry is absent or already disabled");
            disabled.insert(pick.row);
        }
        Word before = 0, after = 0;
        for (std::size_t row = 0; row < rows.size(); ++row) {
            if (!(rows[row] & kEnabled)) continue;
            before |= rows[row];
            if (!disabled.count(row)) after |= rows[row];
        }
        lost = before & ~after & (kEnabled | kRole0 | kAuxiliaryRole | kType7Role);
    }
    const Loss& loss() const {
        for (const Loss& one : kLosses)
            if (one.flags == lost) return one;
        fail("GRPG disable would remove an unqualified auxiliary capability");
    }
};

// ---- losing the controller ---------------------------------------------------------------------------------

// Controllers 2 and 4 may depend on controller 0. Which of them follow is not
// known, so each combination gives one candidate; anything else is refused.
Loaded without_controllers(const Loaded& before, const std::set<int>& lost, bool witness_needed) {
    Loaded after = before;
    Loaded::Main& main = *after.main;
    for (const int index : lost) {
        after.controllers[index] = kSwitchedOff;
        main.features[index].reset();
    }
    after.auxiliary->feature.reset();

    // Bit 3 of controller 9's features needs one provider among these controllers.
    if (Cell& word = main.features[9]; word && *word & 8) {
        bool provided = false, unknown = false;
        for (const int index : {1, 2, 20}) {
            const Controller& one = after.controllers[index];
            const Cell& feature = main.features[index];
            if (one.on() && feature) provided |= (*feature & 0x200000) != 0;
            else unknown |= !one.off();
        }
        require(provided || !unknown, "Controller 9 feature provider is unknown");
        if (!provided) *word &= ~8u;
    }

    const bool four = lost.count(4) != 0;
    std::set<int> roles{0};
    if (lost.count(2)) roles.insert(3);
    if (four) roles.insert(2);
    bool had_role = false, has_role = false;
    for (const int role : roles) {
        had_role |= (*after.roles)[role];
        (*after.roles)[role] = false;
    }
    for (const bool role : *after.roles) has_role |= role;
    require(!witness_needed || !had_role || has_role, "Bit1 group has no remaining supported query witness");

    Group& group = after.auxiliary->group;
    const auto drop = [&](std::size_t role) {
        if (group.support[role]) group.support[role] = 0;
        if (group.pstates[role]) group.pstates[role] = 0;
    };
    drop(0);
    if (four) {
        const Controller& six = after.controllers[6];
        require(six.available || group.support[1] == 0u, "Controller 6 support is unknown");
        if (six.off()) drop(1);
    }
    if (group.any) group.any = group.any_supported();

    Group& type7 = main.group;
    require(type7.any == 1u, "Type7 group support is not available and active");
    for (std::size_t role = 0; role <= (four ? 1u : 0u); ++role) {
        require(type7.support[role].has_value(), "Affected type7 support is unknown");
        type7.support[role] = 0;
    }
    if (!type7.any_supported()) type7.clear();
    else if (type7.pstates[0]) type7.pstates[0] = 0;
    return after;
}
Json candidates(const Loaded& before, bool witness_needed) {
    Json result = Json::array();
    for (const std::set<int>& lost : {std::set<int>{0}, {0, 2}, {0, 4}, {0, 2, 4}}) {
        if (!std::all_of(lost.begin(), lost.end(), [&](int index) { return before.controllers.at(index).on(); }))
            continue;
        try {
            Json one = without_controllers(before, lost, witness_needed).json();
            one["cleared"] = lost;
            result.push_back(std::move(one));
        } catch (const Error&) {  // this combination cannot be determined
        }
    }
    require(!result.empty(), "No qualified main-loss projection");
    return result;
}

// ---- the projection ----------------------------------------------------------------------------------------

// The members of the contract that say what must be observed after the edit.
Json project(const Model& model, const Observation& seen, int schema) {
    const Controller& controller = seen.controllers.at(0);
    require(controller.on() && controller.pstates, "GRPG needs available support and a configured Pstate mask");

    const auto routes = routed(seen.routes, model.index, kRouteByte, kNoun);
    // The P-states routed to rows with all these flags, of every row or of the disabled ones.
    const auto pstates = [&](Word flags, bool only_disabled = false) {
        Word mask = 0;
        for (const auto& [row, ids] : routes)
            if (row < model.rows.size() && (model.rows[row] & flags) == flags &&
                (!only_disabled || model.disabled.count(row)))
                mask |= ids;
        return mask;
    };
    // The driver's mask agrees with the rows its P-states are routed to.
    const auto check_mask = [&](Word mask, Word flags, const char* message) {
        for (const auto& [row, ids] : routes)
            if (row < model.rows.size())
                require((mask & ids) == ((model.rows[row] & flags) == flags ? ids : 0), message);
    };
    check_mask(*controller.pstates, kEnabled, "Loaded GRPG membership differs from a consumed BIOS entry");

    const bool complete = seen.complete();
    if (model.lost & kEnabled) {
        require(complete, "Main GRPG removal requires independent dependency readbacks");
        if (model.lost & kType7Role) {
            const Cell& feature = seen.main->features.at(0);
            const Group& group = seen.main->group;
            require(feature && *feature & kType7Feature && group.any == 1u && group.support[0] == 1u &&
                        group.pstates[0],
                    "Main GRPG bit4 removal requires active feature, role and configured mask");
            require(group.pstates[0] == pstates(kEnabled | kType7Role),
                    "GRPG bit4 configured mask differs from the known BIOS routes");
        }
        require(schema != 10 || !(model.lost & kRole0) || (*seen.roles)[0],
                "Main GRPG bit1 removal needs an available role0 witness");
        return {{"after_profiles", candidates(seen, schema != 10)}};
    }

    Word removed = 0, untouched = 0;
    std::set<std::size_t> active;
    for (const auto& [row, ids] : routes) {
        if (model.disabled.count(row)) active.insert(row);
        (model.disabled.count(row) ? removed : untouched) |= ids;
    }
    require(active == model.disabled, "Every selected GRPG entry must have an active configured Pstate route");
    require(!(removed & untouched), "Selected GRPG routes overlap untouched Pstate membership");

    Loaded after = seen;
    after.controllers[0].pstates = *controller.pstates & ~removed;
    const bool everything = schema >= 6;
    Cell* feature = nullptr;  // of controller 0, from the complete readback
    if (everything) {
        require(complete, model.lost & kType7Role ? "Last GRPG bit4 contributor requires complete independent readback"
                                                  : "GRPG bit1 removal requires complete main feature readback");
        feature = &after.main->features[0];
        require(feature->has_value(), "GRPG role removal requires complete main feature readback");
    }

    if (model.lost & kAuxiliaryRole) {
        require(after.auxiliary.has_value(), "Last GRPG auxiliary contributor requires independent auxiliary readback");
        Group& group = after.auxiliary->group;
        const Cell word = after.auxiliary->feature ? after.auxiliary->feature : feature ? *feature : Cell();
        require(word && *word & kAuxiliaryFeature && group.any == 1u && group.support[0] == 1u && group.pstates[0],
                "GRPG auxiliary role, configured mask and controller feature must be available and active");
        check_mask(*group.pstates[0], kEnabled | kAuxiliaryRole,
                   "Loaded GRPG auxiliary membership differs from a consumed BIOS entry");
        require(!(*group.pstates[0] & ~removed),
                "Untouched or fallback auxiliary membership prevents removing role support");
        group.support[0] = group.pstates[0] = 0;
        group.any = group.any_supported();
        if (after.auxiliary->feature) *after.auxiliary->feature &= ~kAuxiliaryFeature;
        if (feature) **feature &= ~kAuxiliaryFeature;
    } else if (const Word mask = pstates(kEnabled | kAuxiliaryRole, true); everything && mask) {
        Group& group = after.auxiliary->group;
        require(group.support[0] == 1u && group.pstates[0], "GRPG bit3 routed mask and support must be available");
        check_mask(*group.pstates[0], kEnabled | kAuxiliaryRole,
                   "Loaded GRPG bit3 membership differs from the known BIOS routes");
        *group.pstates[0] &= ~mask;
    }
    if (model.lost & kRole0) {
        require(after.roles && (*after.roles)[0],
                "Last GRPG bit1 contributor requires independently available role0 support");
        (*after.roles)[0] = false;
        // Without the complete readback, a supported role must be left to show that the query still works.
        require(everything || *after.roles != std::array<bool, 11>{},
                "GRPG bit1 removal requires another supported role as a query witness");
    }
    if (model.lost & kType7Role) {
        Group& group = after.main->group;
        require(**feature & kType7Feature && group.any == 1u && group.support[0] == 1u,
                "GRPG bit4 removal requires the active role");
        const Word mask = pstates(kEnabled | kType7Role);
        require(mask && group.pstates[0] == mask, "GRPG bit4 configured mask differs from the known BIOS routes");
        **feature &= ~kType7Feature;
        if (after.auxiliary->feature) *after.auxiliary->feature &= ~kType7Feature;
        group.support[0] = 0;
        if (group.any_supported()) group.pstates[0] = 0;
        else group.clear();
    }

    if (everything) return {{"after", after.json()}};
    const Json loaded = after.json();
    Json result = {{"after", loaded["controllers"]}};
    if (model.lost & kAuxiliaryRole) result["after_auxiliary"] = loaded["auxiliary"];
    if (model.lost & kRole0) result["after_bit1"] = loaded["bit1"];
    return result;
}

bool strict(int schema) { return schema <= 5; }

Json build(const Json& changes, const Json& inputs, int schema) {
    const Json &before = member(inputs, "before"), &tables = member(inputs, "tables");
    const Model model(changes, tables);
    const Loss& loss = model.loss();
    const unsigned scope = gr_scope(schema);
    require((schema == loss.schema || schema == loss.other_schema) && before.is_object() &&
                before.contains("auxiliary") == ((scope & kAuxiliary) != 0) &&
                before.contains("bit1") == ((scope & kRoles) != 0) && before.contains("main") == ((scope & kMain) != 0),
            "GRPG contract schema does not match its auxiliary scope");
    Json selected = Json::object();
    for (const Pick& pick : model.picks)
        selected[pick.key] = {{"index", pick.row},
                              {"offset", model.offset + static_cast<std::int64_t>(kStride) * pick.row},
                              {"before_byte", model.rows[pick.row]},
                              {"after_byte", model.rows[pick.row] & ~kEnabled}};
    Json contract = contract_json("lpwr_grpg_disable", schema, inputs, selected);
    contract.update(project(model, decode(before, kGraphics, strict(schema)), schema));
    return contract;
}

Json make(const Image& image, const Json& changes, const Read& read) {
    if (select(changes, kNoun, {"gr_pg"}).empty()) return Json::object();
    Json tables = read_tables(image.bytes, kTables);
    const int schema = Model(changes, tables).loss().schema;
    const Json inputs = contract_inputs(image, std::move(tables), captured(read, gr_scope(schema), kNoun));
    if (schema != 5) return build(changes, inputs, schema);

    // Prefer the narrower projection of the lost controller unless the wider one says more.
    Json narrow;
    try {
        narrow = build(changes, inputs, 5);
    } catch (const Error&) {
        return build(changes, inputs, 10);
    }
    try {
        Json wide = build(changes, inputs, 10);
        if (!same(wide["after_profiles"], narrow["after_profiles"])) return wide;
    } catch (const Error&) {  // the narrow projection stands
    }
    return narrow;
}

void validate(const Json& changes, const Json& saved) {
    if (!has_contract(select(changes, kNoun, {"gr_pg"}), saved, kNoun)) return;
    const Json& schema = member(saved, "schema");
    require(integer_in(schema, 1, 10), "Unknown GRPG disable contract");
    require(same(build(changes, saved, schema.get<int>()), saved),
            "Saved GRPG contract differs from the selected fields or the BIOS model");
}

std::vector<std::string> verify(const Json& observation, const Json& saved, bool restore) {
    if (saved.is_object() && saved.empty()) return {};
    const Json changes = changes_of(saved, kNoun);
    validate(changes, saved);
    const int schema = saved["schema"].get<int>();
    const Observation before = decode(saved["before"], kGraphics, strict(schema));
    const Observation actual = decode(observation, kGraphics, strict(schema));
    check_routes(actual, before, kNoun);
    // Each outcome lists the members that must match.
    std::vector<Json> outcomes;
    if (restore) {
        outcomes.push_back(before.json());
    } else if (saved.contains("after_profiles")) {
        for (Json one : saved["after_profiles"]) {
            one.erase("cleared");
            outcomes.push_back(std::move(one));
        }
    } else if (schema >= 6) {
        outcomes.push_back(saved["after"]);
    } else {
        Json one = {{"controllers", saved["after"]}};
        if (saved.contains("after_auxiliary")) one["auxiliary"] = saved["after_auxiliary"];
        if (saved.contains("after_bit1")) one["bit1"] = saved["after_bit1"];
        outcomes.push_back(std::move(one));
    }
    const Json loaded = actual.json();
    const bool expected = std::any_of(outcomes.begin(), outcomes.end(), [&](const Json& outcome) {
        for (const auto& [name, value] : outcome.items())
            if (!same(member(loaded, name), value)) return false;
        return true;
    });
    require(expected, "Loaded GRPG support, features or configured masks differ from the expected state");
    return keys_of(changes);
}

}  // namespace

unsigned idle::gr_scope(int schema) {
    switch (schema) {
        case 1: return kGraphics;
        case 2: return kAuxiliary;
        case 3: return kRoles;
        case 4: return kAuxiliary | kRoles;
        default: return kEverything;
    }
}

Json gr_contract(const Json& observation, const Image& image, const Json& changes) {
    return make(image, changes, [&](unsigned) { return observation; });
}

const Family gr_family{
    "grpg_contracts",
    "grpg",
    [](dc_gpu* gpu) { return read(gpu, kGraphics); },
    [](dc_gpu* gpu, const Image& image, const Json& changes) {
        return make(image, changes, [&](unsigned scope) { return read(gpu, scope); });
    },
    validate,
    nullptr,
    verify,
    true,
};

}  // namespace druta::ui::overrides
