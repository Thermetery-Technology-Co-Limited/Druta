// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Power gating of the media engines: NVDEC, NVENC, OFA and NVJPG. Each has a
// table of u16 row flags, one controller and one role. NVDEC is a family of its
// own; the other three share one, and an edit covers a single engine.
#include "idle_power.h"

namespace druta::ui::overrides {
namespace {

using namespace idle;

constexpr std::uint8_t kHeader = 10, kStride = 2;
struct Engine {
    const char* name;
    std::uint16_t pointer;
    Word owner;
    int controller;
    int alternate;  // the controller that could stand in and must be off; -1: none
    int role;
    std::size_t route_byte;
    Word enable;     // the row flag an edit clears
    Word needed;     // the flags of a row that feeds the controller
    Word role_flag;  // with these, the row also supports the role
};
constexpr Engine kEngines[] = {{"nvdec", 0x11C, 0xB4, 12, 17, 4, 13, 1, 3, 8},
                               {"nvenc", 0x120, 0xB5, 13, 18, 5, 14, 1, 3, 8},
                               {"ofa", 0x124, 0xB6, 14, 19, 7, 15, 1, 3, 8},
                               {"nvjpg", 0x128, 0xB7, 15, -1, 6, 16, 2, 2, 4}};

struct Nvdec {
    static constexpr const char *noun = "NVDEC", *kind = "lpwr_nvdec_disable";
    static constexpr std::initializer_list<const char*> tables{"nvdec"};
    static constexpr bool names_engine = false;
};
struct Media {
    static constexpr const char *noun = "Media LPWR", *kind = "lpwr_media_disable";
    static constexpr std::initializer_list<const char*> tables{"nvenc", "ofa", "nvjpg"};
    static constexpr bool names_engine = true;
};

template <typename F>
std::vector<Pick> picked(const Json& changes) {
    auto picks = select(changes, F::noun, F::tables);
    for (const Pick& pick : picks) require(pick.table == picks[0].table, "Apply Media LPWR disables separately");
    return picks;
}
const Engine& engine_of(const std::vector<Pick>& picks) {
    require(!picks.empty(), "No media row selected");
    return *std::find_if(std::begin(kEngines), std::end(kEngines),
                         [&](const Engine& engine) { return picks[0].table == engine.name; });
}
template <typename F>
TableSet tables_of(const Engine& engine) {
    return {F::noun, {{engine.name, engine.pointer, engine.owner, kHeader, kStride, kStride}}};
}

template <typename F>
Json build(const Json& changes, const Json& inputs) {
    const Json& tables = member(inputs, "tables");
    const std::string noun = F::noun;
    const auto check = [&](bool ok, const char* problem) {
        if (!ok) fail(noun + problem);
    };
    const std::vector<Pick> picks = picked<F>(changes);
    const Engine& engine = engine_of(picks);
    const auto data = check_tables(tables, tables_of<F>(engine));
    const Bytes& table = data.at(engine.name);
    const Observation seen = decode(member(inputs, "before"), kGraphics);
    check(seen.complete(), " needs complete independent readback");
    const Controller& controller = seen.controllers.at(engine.controller);
    check(controller.on() && controller.pstates, " controller support and configured mask are required");
    check(engine.alternate < 0 || seen.controllers.at(engine.alternate).off(),
          " requires its alternate controller to be independently unsupported");
    check(seen.main->features.at(engine.controller).has_value(), " controller feature readback is unavailable");

    std::vector<Word> rows;
    for (std::size_t at = kHeader; at < table.size(); at += kStride) rows.push_back(u16(table, at));
    const auto feeds = [&](Word row) { return (row & engine.needed) == engine.needed; };
    std::vector<Word> left = rows;
    Json selected = Json::object();
    for (const Pick& pick : picks) {
        const std::size_t row = pick.row;
        if (row >= rows.size() || !feeds(rows[row]))
            fail("Selected " + noun + " row must be an enabled contributor to its controller");
        left[row] &= ~engine.enable;
        selected[pick.key] = {{"index", row},
                              {"offset", tables[engine.name]["offset"].get<std::int64_t>() + kHeader + kStride * row},
                              {"before", rows[row]},
                              {"after", left[row]}};
    }
    // What the other flags do together is not established, so a partial edit must not change their union.
    const auto union_of = [&](const std::vector<Word>& flags) {
        Word all = 0;
        for (const Word row : flags)
            if (row & engine.enable) all |= row;
        return all;
    };
    const bool shutdown = !union_of(left);
    if (!shutdown && union_of(left) != union_of(rows))
        fail("Partial " + noun + " disable changes unresolved aggregate flags");

    const bool has_role =
        std::any_of(rows.begin(), rows.end(), [&](Word row) { return feeds(row) && row & engine.role_flag; });
    check((*seen.roles)[engine.role] == has_role, " role support disagrees with the loaded row flags");
    Word loaded_mask = 0, left_mask = 0;
    for (const auto& [row, pstates] : routed(seen.routes, data.at("index"), engine.route_byte, F::noun, true)) {
        if (row >= rows.size()) continue;
        if (feeds(rows[row])) loaded_mask |= pstates;
        if (feeds(left[row])) left_mask |= pstates;
    }
    check(controller.pstates == loaded_mask, " configured mask disagrees with all routes");

    Loaded after = seen;
    after.controllers[engine.controller].pstates = left_mask;
    if (shutdown) {
        after.controllers[engine.controller] = kSwitchedOff;
        after.main->features[engine.controller].reset();
        (*after.roles)[engine.role] = false;
    }
    const Json loaded = after.json();
    check(!same(loaded, seen.json()), " disable has no independently observable configured-state effect");

    Json contract = contract_json(F::kind, 1, inputs, selected);
    contract["after"] = loaded;
    if (F::names_engine) contract["family"] = engine.name;
    return contract;
}

template <typename F>
Json make(const Image& image, const Json& changes, const Read& read) {
    const std::vector<Pick> picks = picked<F>(changes);
    if (picks.empty()) return Json::object();
    Json tables = read_tables(image.bytes, tables_of<F>(engine_of(picks)));
    return build<F>(changes, contract_inputs(image, std::move(tables), captured(read, kEverything, F::noun)));
}

template <typename F>
void validate(const Json& changes, const Json& saved) {
    if (!has_contract(picked<F>(changes), saved, F::noun)) return;
    if (!same(build<F>(changes, saved), saved))
        fail(std::string("Saved ") + F::noun + " projection differs from its inputs");
}

template <typename F>
std::vector<std::string> verify(const Json& observation, const Json& saved, bool restore) {
    if (saved.is_object() && saved.empty()) return {};
    const Json changes = changes_of(saved, F::noun);
    validate<F>(changes, saved);
    const Observation before = decode(saved["before"], kGraphics), actual = decode(observation, kGraphics);
    check_loaded(actual, before, restore ? before.json() : saved["after"], F::noun);
    return keys_of(changes);
}

template <typename F>
constexpr Family family(const char* contracts, const char* observation) {
    return {contracts,
            observation,
            [](dc_gpu* gpu) { return read(gpu, kEverything); },
            [](dc_gpu* gpu, const Image& image, const Json& changes) {
                return make<F>(image, changes, [&](unsigned scope) { return read(gpu, scope); });
            },
            validate<F>,
            nullptr,
            verify<F>,
            true};
}

}  // namespace

Json nvdec_contract(const Json& observation, const Image& image, const Json& changes) {
    return make<Nvdec>(image, changes, [&](unsigned) { return observation; });
}
Json media_contract(const Json& observation, const Image& image, const Json& changes) {
    return make<Media>(image, changes, [&](unsigned) { return observation; });
}

const Family nvdec_family = family<Nvdec>("nvdec_contracts", "nvdec");
const Family media_family = family<Media>("media_contracts", "media");

}  // namespace druta::ui::overrides
