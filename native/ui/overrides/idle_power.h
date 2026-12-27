// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The idle power management families: DIFR, GR, MS, NVDEC and the other media
// engines. Each edit only clears an enable bit in one of the BIOS tables behind
// the low-power index. The contract projects which controllers, features and
// configured P-state masks the driver must report afterwards; everything else
// it reports must stay the same. These are configured states: nothing here
// measures whether an engine really slept.
#pragma once

#include <array>
#include <map>
#include <optional>
#include <set>

#include "common.h"

namespace druta::ui::overrides {

// Family::read captures the smallest state of its family. A saved contract may
// need more of it: use read_idle_observation when a contract is at hand.
extern const Family difr_family, gr_family, ms_family, nvdec_family, media_family;

// A fresh observation with exactly the readbacks a saved contract of any of the
// five families is verified against. The contract's "kind" and "schema" select them.
Json read_idle_observation(dc_gpu* gpu, const Json& contract);

// The contract for the selected changes given an observation of the scope the
// edit needs; {} when nothing of the family is selected. Pure.
Json difr_contract(const Json& observation, const Image& image, const Json& changes);
Json gr_contract(const Json& observation, const Image& image, const Json& changes);
Json ms_contract(const Json& observation, const Image& image, const Json& changes);
Json nvdec_contract(const Json& observation, const Image& image, const Json& changes);
Json media_contract(const Json& observation, const Image& image, const Json& changes);

// ---- shared by the idle_*.cpp files ----------------------------------------------------------------------

namespace idle {

using Word = std::uint32_t;
using Cell = std::optional<Word>;  // empty: the driver marks the row as unavailable

struct Controller {
    bool available = false, supported = false;
    Cell pstates;  // the configured P-state mask of a supported controller
    bool operator==(const Controller& o) const {
        return available == o.available && supported == o.supported && pstates == o.pstates;
    }
    bool on() const { return available && supported; }
    bool off() const { return available && !supported; }
};
inline const Controller kSwitchedOff{true, false, {}};
using Controllers = std::map<int, Controller>;
Json controllers_json(const Controllers& controllers);

// A group of roles sharing one engine: whether any role is supported, each
// role's support, and the configured P-state masks of the routed roles.
struct Group {
    Cell any;
    std::vector<Cell> support, pstates;
    // 1 when a role is known to be supported, 0 when all are known not to be; otherwise throws.
    Word any_supported() const;
    void clear();
};

struct Loaded {
    struct Auxiliary {
        Cell feature;  // controller 0's feature word
        Group group;
    };
    struct Main {
        std::map<int, Cell> features;  // of every controller
        Group group;
    };
    Controllers controllers;
    std::optional<Auxiliary> auxiliary;
    std::optional<std::array<bool, 11>> roles;
    std::optional<Main> main;
    bool complete() const { return auxiliary && roles && main; }
    Json json() const;  // the captured members only
};

struct Route {
    Word pstates;            // P-state id mask
    std::uint8_t selector;  // row of the low-power index table
};

struct Observation : Loaded {
    Json identity, inventory;  // inventory: the typed P-state rows
    std::vector<Route> routes;
    std::optional<std::map<int, Word>> difr_features;
};

// What to read. The masks and support of the controllers are always included.
enum Scope : unsigned {
    kGraphics = 0,        // all controllers
    kDifr = 1,            // only the three DIFR controllers
    kDifrFeatures = 2,
    kAuxiliary = 4,
    kRoles = 8,
    kMain = 16,  // every feature word and the type 7 group
    kEverything = kAuxiliary | kRoles | kMain,
    kMapped = 32 | kEverything,  // {"core": observation, "mapping_hex"}, with the MS selector mapping
};
Json read(dc_gpu* gpu, unsigned scope);
unsigned gr_scope(int schema);  // what a GR contract of this schema observes

// Decodes a saved observation (kDifr or kGraphics) again from its reply bytes; the
// typed members must say the same. Two captures of controller 0's feature word
// must agree; strict: also when the first is unavailable.
Observation decode(const Json& saved, Scope controllers, bool strict = false);
void check_mapping(const Json& mapping_hex);

// One selected field, "lpwr.<table>.<row>.<field>" = false.
struct Pick {
    std::string key, table, field;
    int row;
};
// The changes in these tables. They must be of the listed fields and stand alone.
std::vector<Pick> select(const Json& changes, const char* noun, std::initializer_list<const char*> tables,
                         std::initializer_list<const char*> fields = {"enabled"});
// The changes a saved contract was made for, from its "selected" member.
Json changes_of(const Json& saved, const char* noun);
// Whether there is anything to validate: false for no selection and an empty contract.
bool has_contract(const std::vector<Pick>& picks, const Json& saved, const char* noun);

// A BIOS table reached from the BIT P token, with one to five rows.
struct TableSpec {
    const char* name;
    std::uint16_t pointer;
    Word owner;
    std::uint8_t header, min_stride, max_stride;
};
struct TableSet {
    const char* noun;
    std::vector<TableSpec> tables;  // besides the low-power index and the P-state table
    bool any_perf_version = false;  // else the P-state table must be version 0x70 and populated
};
// Evidence of the tables an edit depends on: {name: {"offset", "owner", "raw_hex"}, "perf": {...}}.
Json read_tables(const Bytes& image, const TableSet& set);
// The table bytes in saved evidence, after checking its geometry, owners and extents.
std::map<std::string, Bytes> check_tables(const Json& saved, const TableSet& set);

// The row of a feature table each P-state uses: the byte its low-power index row
// has for the feature. Out-of-range values mean row 5. A selector without an
// index row is an error, except where the driver uses row 5 for it as well.
struct Routed {
    std::size_t row;
    Word pstates;
};
std::vector<Routed> routed(const std::vector<Route>& routes, const Bytes& index, std::size_t byte, const char* noun,
                           bool absent_is_row_5 = false);

// A contract is a pure function of its inputs: an object with the members
// "before" (observation), "tables" and "before_image_sha256". Validating a saved
// contract means building it again from the inputs it holds.
Json contract_inputs(const Image& image, Json tables, Json before);
Json contract_json(const char* kind, int schema, const Json& inputs, const Json& selected);
// Same target and routes, and exactly the expected controllers, roles, features and groups.
void check_routes(const Observation& actual, const Observation& before, const char* noun);
void check_loaded(const Observation& actual, const Observation& before, const Json& expected, const char* noun);

using Read = std::function<Json(unsigned scope)>;
// read, with failures reported as "<noun> configuration is unavailable".
Json captured(const Read& read, unsigned scope, const char* noun);
std::vector<std::string> keys_of(const Json& changes);

}  // namespace idle
}  // namespace druta::ui::overrides
