// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// DIFR (display idle frame refresh): a row of its table enables controllers 9
// (prefetch), 10 (self-refresh) and 11 (clock gating) for the P-states routed
// to it, so its enable bit or one of the three subfeature bits can be cleared.
#include "idle_power.h"

namespace druta::ui::overrides {
namespace {

using namespace idle;

constexpr const char* kNoun = "DIFR";
constexpr Word kEnabled = 1;
struct Subfeature {
    int controller;
    Word bit;
    const char* field;
};
constexpr Subfeature kSubfeatures[] = {{9, 2, "dfpr_enabled"}, {10, 4, "sw_asr_enabled"}, {11, 8, "cg_enabled"}};
const TableSet kTables{kNoun, {{"difr", 0xE8, 0x8E, 11, 18, 18}}};
constexpr std::size_t kHeader = 11, kStride = 18, kRouteByte = 10;

// Feature bits an enabled row contributes to a controller. Clock gating starts
// from a full word and loses the parts whose own row flags are clear.
constexpr Word kPrefetchFeatures = 0xF, kRefreshFeatures = 0x72B40FE, kGatingFeatures = 0x0E0B10D;
constexpr std::pair<Word, Word> kGatingParts[] = {{0x10, 0x2000}, {0x20, 0x100}, {0x40, 0xC00000}, {0x200, 0x1000}};

std::vector<Pick> picked(const Json& changes) {
    auto picks = select(changes, kNoun, {"difr"}, {"enabled", "dfpr_enabled", "sw_asr_enabled", "cg_enabled"});
    for (const Pick& pick : picks)
        require((pick.field == "enabled") == (picks[0].field == "enabled"),
                "Apply DIFR row and subfeature disables in separate transactions");
    return picks;
}

// The controllers the rows ask for, before any dependency between them.
Controllers model(const std::vector<Word>& rows, const std::vector<Routed>& routes) {
    Controllers result;
    for (const auto& [controller, bit, field] : kSubfeatures) {
        Controller& one = result[controller] = kSwitchedOff;
        const Word needed = kEnabled | bit;
        for (const Word row : rows)
            if ((row & needed) == needed) one = {true, true, 0};
        for (const auto& [row, pstates] : routes)
            if (row < rows.size() && (rows[row] & needed) == needed) *one.pstates |= pstates;
    }
    return result;
}
// Clock gating may depend on self-refresh, and that on prefetch. Which of the
// two chains a driver applies shows only in what it reports.
Controllers dependent(Controllers controllers, bool refresh_needs_prefetch) {
    if (refresh_needs_prefetch && !controllers[9].supported) controllers[10] = kSwitchedOff;
    if (!controllers[10].supported) controllers[11] = kSwitchedOff;
    return controllers;
}

std::map<int, Word> feature_union(const std::vector<Word>& rows) {
    std::map<int, Word> features{{9, 0}, {10, 0}, {11, 0}};
    for (const Word row : rows) {
        if (!(row & kEnabled)) continue;
        if (row & 2) features[9] |= kPrefetchFeatures;
        if (row & 4) features[10] |= kRefreshFeatures;
        if (!(row & 8)) continue;
        Word gating = kGatingFeatures;
        for (const auto& [flag, part] : kGatingParts)
            if (!(row & flag)) gating &= ~part;
        features[11] |= gating;
    }
    return features;
}

Json build(const Json& changes, const Json& inputs) {
    const Json& tables = member(inputs, "tables");
    const std::vector<Pick> picks = picked(changes);
    require(!picks.empty(), "No DIFR row selected");
    const Observation seen = decode(member(inputs, "before"), kDifr);
    const auto data = check_tables(tables, kTables);
    const auto routes = routed(seen.routes, data.at("index"), kRouteByte, kNoun);
    const Bytes& table = data.at("difr");
    std::vector<Word> rows;
    for (std::size_t at = kHeader; at < table.size(); at += kStride) rows.push_back(u32(table, at));

    std::vector<Word> after = rows;
    Json selected = Json::object();
    for (const Pick& pick : picks) {
        const std::size_t row = pick.row;
        require(row < rows.size(), "Selected DIFR entry is absent");
        require(rows[row] & kEnabled, "Selected DIFR entry is already disabled");
        Word bit = kEnabled;
        for (const Subfeature& one : kSubfeatures)
            if (pick.field == one.field) bit = one.bit;
        require(rows[row] & bit, "Selected DIFR subfeature is already disabled");
        after[row] &= ~bit;
        selected[pick.key] = {{"index", row},
                              {"offset", tables["difr"]["offset"].get<std::int64_t>() + kHeader + kStride * row},
                              {"before_byte", rows[row] & 0xFF}};
    }
    for (auto& [key, binding] : selected.items()) binding["after_byte"] = after[binding["index"].get<int>()] & 0xFF;

    const Controllers loaded = model(rows, routes), left = model(after, routes);
    const bool subfeatures = picks[0].field != "enabled";
    Json contract = contract_json("lpwr_difr_disable", subfeatures ? 2 : 1, inputs, selected);
    const char* const mismatch = "Loaded DIFR support or configured masks do not match the bounded BIOS model";
    if (!subfeatures) {
        require(loaded == seen.controllers, mismatch);
        contract["after"] = controllers_json(left);
        return contract;
    }

    require(seen.difr_features.has_value(), "DIFR subfeature changes require feature readback");
    const auto offered = feature_union(rows), kept = feature_union(after);
    for (const auto& [controller, word] : *seen.difr_features)
        require(!(word & ~offered.at(controller)), "Loaded DIFR features contradict the BIOS contribution union");
    Json alternatives = Json::array();
    for (const bool chained : {false, true}) {
        if (!(dependent(loaded, chained) == seen.controllers)) continue;
        const Controllers controllers = dependent(left, chained);
        Json features = Json::object();
        for (const auto& [controller, word] : *seen.difr_features)
            if (controllers.at(controller).supported) features[std::to_string(controller)] = word & kept.at(controller);
        Json one = {{"controllers", controllers_json(controllers)}, {"features", features}};
        if (alternatives.empty() || !same(alternatives[0], one)) alternatives.push_back(std::move(one));
    }
    require(!alternatives.empty(), mismatch);
    contract["after"] = alternatives[0]["controllers"];
    contract["after_features"] = alternatives[0]["features"];
    contract["after_alternatives"] = std::move(alternatives);
    return contract;
}

Json make(const Image& image, const Json& changes, const Read& read) {
    const std::vector<Pick> picks = picked(changes);
    if (picks.empty()) return Json::object();
    Json tables = read_tables(image.bytes, kTables);
    const unsigned scope = picks[0].field == "enabled" ? kDifr : kDifr | kDifrFeatures;
    return build(changes, contract_inputs(image, std::move(tables), captured(read, scope, kNoun)));
}

void validate(const Json& changes, const Json& saved) {
    if (!has_contract(picked(changes), saved, kNoun)) return;
    require(same(build(changes, saved), saved),
            "Saved DIFR contract differs from the selected fields or the BIOS model");
}

std::vector<std::string> verify(const Json& observation, const Json& saved, bool restore) {
    if (saved.is_object() && saved.empty()) return {};
    const Json changes = changes_of(saved, kNoun);
    validate(changes, saved);
    const Observation before = decode(saved["before"], kDifr), actual = decode(observation, kDifr);
    check_routes(actual, before, kNoun);
    const auto matches = [&](const Json& controllers, const Json& features) {
        return same(controllers_json(actual.controllers), controllers) &&
               (saved["schema"] == 1 || same(member(observation, "features"), features));
    };
    bool expected = false;
    if (restore) {
        expected = matches(saved["before"]["controllers"], member(saved["before"], "features"));
    } else if (saved["schema"] == 1) {
        expected = matches(saved["after"], {});
    } else {
        for (const Json& one : saved["after_alternatives"]) expected |= matches(one["controllers"], one["features"]);
    }
    require(expected, "Loaded DIFR controllers or features differ from the expected state");
    return keys_of(changes);
}

}  // namespace

Json difr_contract(const Json& observation, const Image& image, const Json& changes) {
    return make(image, changes, [&](unsigned) { return observation; });
}

const Family difr_family{
    "lpwr_contracts",
    "lpwr",
    [](dc_gpu* gpu) { return read(gpu, kDifr); },
    [](dc_gpu* gpu, const Image& image, const Json& changes) {
        return make(image, changes, [&](unsigned scope) { return read(gpu, scope); });
    },
    validate,
    nullptr,
    verify,
    true,
};

}  // namespace druta::ui::overrides
