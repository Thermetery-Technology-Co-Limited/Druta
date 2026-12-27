// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "driver_flags.h"

#include "clocks.h"
#include "registry.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <set>

namespace druta::ui::overrides {
namespace {

// The value of the group's DWORD, or nothing when it is absent.
std::optional<std::uint32_t> dword(const Json& registry, const std::string& name) {
    require(registry.is_object(), "Registry snapshot must be a mapping");
    std::set<std::string> seen;
    for (const auto& item : registry.items())
        require(seen.insert(fold(item.key())).second, "Registry snapshot has invalid or duplicate value names");
    if (!seen.count(fold(name))) return std::nullopt;
    const Json& entry = entry_of(registry, name);
    if (!has_exactly(entry, {"type", "value"}) || !same(entry["type"], kDword) ||
        !integer_in(entry["value"], 0, 0xFFFFFFFF))
        fail(name + ": existing value is not an understood DWORD; preserve and reconcile it first");
    return entry["value"].get<std::uint32_t>();
}
Json with_dword(const Json& registry, const std::string& name, std::uint32_t value) {
    Json desired = registry;
    desired[existing_name(registry, name)] = {{"type", kDword}, {"value", value}};
    return desired;
}
void check_switches(const Json& changes, bool allow_empty, std::initializer_list<const char*> keys, const char* none,
                    const char* unknown) {
    require(changes.is_object() && (allow_empty || !changes.empty()), none);
    for (const auto& [key, value] : changes.items())
        require(value.is_boolean() && std::find(keys.begin(), keys.end(), key) != keys.end(), unknown);
}

// ---- a DWORD of two-bit switches ------------------------------------------------------------------------
//
// Both PERF limits and clock V/F have two switches whose active state is one
// Boolean each. A contract keeps the rest of the state in "unchanged", with the
// other switch as captured, whether or not it changes in the same restart.

struct Switch {
    const char* key;
    const char* flag;      // name in the state's "flags"
    const char* observed;  // the observation's Boolean member
    unsigned shift;        // of its bit pair in the DWORD
    std::size_t header_at;  // its byte in the clock V/F header
};
struct SwitchPair {
    const char* registry_name;
    Switch switches[2];
    std::uint32_t on, off;  // bit-pair values
    const char *none, *unknown, *unrecognized, *malformed, *baseline, *untouched, *inactive;
};

void check_changes(const SwitchPair& pair, const Json& changes, bool allow_empty) {
    check_switches(changes, allow_empty, {pair.switches[0].key, pair.switches[1].key}, pair.none, pair.unknown);
}
Json contracts_for(const SwitchPair& pair, const Json& changes, const Json& state) {
    Json saved = Json::object();
    for (const Switch& one : pair.switches) {
        if (!changes.contains(one.key)) continue;
        Json unchanged = state;
        unchanged["flags"].erase(one.flag);
        saved[one.key] = {{"schema", 1},
                          {"registry_name", pair.registry_name},
                          {"registry_mask", 3u << one.shift},
                          {"before", state["flags"][one.flag] != 0},
                          {"after", changes[one.key]},
                          {"unchanged", std::move(unchanged)}};
    }
    return saved;
}
Json compose_switches(const SwitchPair& pair, const Json& registry, const Json& changes) {
    std::uint32_t value = dword(registry, pair.registry_name).value_or(0);
    for (const Switch& one : pair.switches)
        if (changes.contains(one.key))
            value = (value & ~(3u << one.shift)) | (changes[one.key] == true ? pair.on : pair.off) << one.shift;
    return with_dword(registry, pair.registry_name, value);
}
void check_contracts(const SwitchPair& pair, const Json& saved) {
    require(saved.is_object(), pair.unrecognized);
    for (const auto& [key, contract] : saved.items()) {
        const auto one = std::find_if(std::begin(pair.switches), std::end(pair.switches),
                                      [&, name = key](const Switch& candidate) { return name == candidate.key; });
        require(one != std::end(pair.switches), pair.unrecognized);
        require(has_exactly(contract, {"schema", "registry_name", "registry_mask", "before", "after", "unchanged"}) &&
                    same(contract["schema"], 1) && contract["registry_name"] == pair.registry_name &&
                    same(contract["registry_mask"], 3u << one->shift) && contract["before"].is_boolean() &&
                    contract["after"].is_boolean() && member(contract["unchanged"], "flags").is_object(),
                pair.malformed);
    }
}
std::vector<std::string> verify_switches(const SwitchPair& pair, const Json& state, const Json& saved, bool restore) {
    const char* const phase = restore ? "before" : "after";
    std::vector<std::string> verified;
    for (int i : {0, 1}) {
        const Switch &one = pair.switches[i], &peer = pair.switches[1 - i];
        if (!saved.contains(one.key)) continue;
        const Json& contract = saved[one.key];
        Json current = state, expected = contract["unchanged"];
        current["flags"].erase(one.flag);
        if (saved.contains(peer.key)) {  // it changes too: its own contract says to what
            const Json& other = saved[peer.key];
            require(same(member(expected["flags"], peer.flag), static_cast<int>(other["before"] == true)),
                    pair.baseline);
            expected["flags"][peer.flag] = static_cast<int>(other[phase] == true);
        }
        require(same(current, expected), pair.untouched);
        require((state["flags"][one.flag] != 0) == (contract[phase] == true), pair.inactive);
        verified.push_back(one.key);
    }
    return verified;
}

// ---- PERF limits ----------------------------------------------------------------------------------------

// cache: reuse of limit calculations. skip_updates: the host's limit update requests.
constexpr SwitchPair kLimits{
    "RmPerfLimitsOverride",
    {{"perf_limits.cache", "limits_control_0x4d", "cache_enabled", 2, 0},
     {"perf_limits.skip_updates", "limits_control_0x4c", "skip_updates", 0, 0}},
    2, 1,
    "No validated registry flag change selected",
    "Only Boolean PERF limits cache or skip-updates flags can be changed",
    "Unrecognized registry flag contract",
    "Malformed PERF limits flag contract",
    "PERF limits flag contracts disagree on the captured baseline",
    "PERF limits identity, inventory or untouched flags changed",
    "PERF limits flag differs from the expected active state"};
// Every bit pair with a readable flag: 1 clears it, 2 sets it, 0 keeps the default.
const std::pair<unsigned, const char*> kLimitFields[] = {
    {0, "limits_control_0x4c"}, {2, "limits_control_0x4d"}, {6, "limits_info_0x7a88"}};
constexpr std::uint32_t kLimitKnownBits = 0xCF;
constexpr std::size_t kLimitMaskBytes = 64;
constexpr std::int64_t kLimitCapacity = 512;
const Json kLimitLayout{{"group", "limits"},     {"capacity", kLimitCapacity},
                        {"info_command", "0x2080A022"}, {"control_command", "0x2080A024"},
                        {"info_bytes", 0x7A8C},  {"control_bytes", 0x16850}};

Json limit_inventory(const Json& observation, const std::string& mask, bool editable) {
    const Bytes bits = unhex(mask, kLimitMaskBytes);
    std::vector<std::int64_t> indices;
    for (std::int64_t i = 0; i < kLimitCapacity; ++i)
        if (bits[static_cast<std::size_t>(i / 8)] >> i % 8 & 1) indices.push_back(i);
    require(same(member(observation, "present_count"), indices.size()),
            "PERF limits observation count differs from its mask");
    require(!editable || !indices.empty(), "A stable, populated PERF limits inventory is required");
    const Json& entries = member(observation, "entries");
    require(entries.is_array(), "PERF limits observation has no typed inventory");
    std::map<std::int64_t, Json> rows;
    for (const Json& entry : entries) {
        const Json &index = member(entry, "index"), &info = member(entry, "type"),
                   &control = member(entry, "control_type");
        require(integer_in(index, 0, kLimitCapacity - 1) && integer_in(info, 0, 255) && integer_in(control, 0, 255),
                "PERF limits observation contains an invalid inventory row");
        require(!editable || info == control, "PERF limits INFO and CONTROL row types disagree");
        rows.emplace(index, Json::array({index, info, control}));
    }
    require(entries.size() == indices.size() && rows.size() == indices.size() &&
                std::all_of(indices.begin(), indices.end(), [&](std::int64_t i) { return rows.count(i) != 0; }),
            "PERF limits typed inventory differs from its mask");
    Json types = Json::array();
    for (auto& row : rows) types.push_back(std::move(row.second));
    return types;
}

// The part of an observation a restart must reproduce; the limits themselves are
// dynamic. editable adds what an edit needs, for the switches in selected.
Json limit_state(const Json& observation, bool editable = false, const Json& selected = Json::object()) {
    require(observation.is_object(), "PERF limits observation is unavailable");
    for (const auto& [name, value] : kLimitLayout.items())
        require(same(member(observation, name), value), "PERF limits observation has an unrecognized layout");
    const Json& identity = member(observation, "identity");
    check_identity(identity, {"PERF limits observation has no exact adapter identity",
                              "PERF limits observation has an unrecognized PCI address",
                              "PERF limits observation has an invalid adapter identity",
                              "Modern PERF groups require a Pascal-or-later architecture"});
    require(same(identity["slot"], member(observation, "slot")) &&
                same(identity["architecture"], member(observation, "architecture")),
            "PERF limits observation disagrees with its adapter identity");
    const Json &mask_text = member(observation, "mask_hex"), &raw_flags = member(observation, "flags");
    require(mask_text.is_string(), "PERF limits observation has an invalid inventory mask");
    const std::string mask = fold(mask_text);
    Json rows = limit_inventory(observation, mask, editable);
    require(raw_flags.is_object(), "PERF limits observation has no flags");
    Json flags = Json::object();
    for (const auto& [name, entry] : raw_flags.items()) {
        require(integer_in(member(entry, "raw"), 0, 255), "PERF limits observation has malformed flag data");
        flags[name] = entry["raw"];
    }
    if (editable) {
        require(same(member(observation, "stable_reads"), 2), "A stable, populated PERF limits inventory is required");
        std::size_t understood = 0;
        for (const auto& field : kLimitFields) understood += flags.count(field.second);
        require(understood == flags.size() && flags.contains("limits_control_0x4c") &&
                    flags.contains("limits_control_0x4d"),
                "PERF limits flag layout is not understood");
        for (const Json& flag : flags)
            require(flag == 0 || flag == 1, "PERF limits flags must have Boolean driver readback");
        const auto agrees = [&](const Switch& one) {
            return same(member(observation, one.observed), flags[one.flag] != 0);
        };
        const auto& [cache, skip] = kLimits.switches;
        require(agrees(cache), "PERF limits cache state disagrees with its raw flag");
        // Receipts from before the skip-updates control have observations without it.
        require((!selected.contains(skip.key) && !observation.contains(skip.observed)) || agrees(skip),
                "PERF limits skip-updates state disagrees with its raw flag");
    }
    return {{"identity", identity}, {"layout", kLimitLayout}, {"mask_hex", mask},
            {"row_types", std::move(rows)}, {"flags", std::move(flags)}};
}

std::string command_text(std::uint32_t command) {
    char text[16];
    std::snprintf(text, sizeof(text), "0x%08X", command);
    return text;
}
Json read_limits_once(dc_gpu* gpu) {
    const auto got = std::make_unique<dc_perf_group_result>();
    got->size = sizeof(*got);
    got->snapshot.size = sizeof(got->snapshot);
    dc_error error{};
    error.size = sizeof(error);
    if (dc_perf_read_group(gpu, "limits", 2, got.get(), &error) != DC_OK || got->status == DC_PERF_STATUS_FAILED)
        fail(*error.message ? error.message : "PERF limits observation is unavailable",
             error.kind == DC_ERR_TRANSIENT     ? Fault::transient
             : error.kind == DC_ERR_UNSUPPORTED ? Fault::unsupported
                                                : Fault::invalid);
    const dc_perf_snapshot& shot = got->snapshot;
    Json entries = Json::array(), flags = Json::object(), issues = Json::array();
    for (std::uint32_t i = 0; i < shot.entry_count; ++i) {
        const dc_perf_entry& row = shot.entries[i];
        entries.push_back({{"index", row.index},
                           {"type", row.type},
                           {"control_type", row.control_type},
                           {"driver_label", row.has_driver_label ? Json(row.driver_label) : Json()},
                           {"info_hex", hex({row.info_raw, row.info_raw + row.info_bytes})},
                           {"control_hex", hex({row.control_raw, row.control_raw + row.control_bytes})},
                           {"issues", row.issue_count ? Json::array({row.issue}) : Json::array()}});
    }
    for (std::uint32_t i = 0; i < shot.flag_count; ++i) {
        const dc_perf_flag& flag = shot.flags[i];
        flags[flag.label] = {{"raw", flag.raw}, {"boolean", flag.has_boolean ? Json(flag.boolean != 0) : Json()}};
    }
    for (std::uint32_t i = 0; i < shot.issue_count; ++i) issues.push_back(shot.issues[i]);
    const Json target = binding(gpu);
    Json observation{
        {"group", shot.group},
        {"slot", got->slot},
        {"architecture", got->architecture},
        {"captured_at", std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count()},
        {"capacity", shot.capacity},
        {"mask_hex", hex({shot.mask, shot.mask + shot.mask_bytes})},
        {"present_count", shot.entry_count},
        {"info_command", command_text(shot.info_command)},
        {"control_command", command_text(shot.control_command)},
        {"info_bytes", shot.info_bytes},
        {"control_bytes", shot.control_bytes},
        {"info_sha256", shot.info_sha256},
        {"control_sha256", shot.has_control_sha256 ? Json(shot.control_sha256) : Json()},
        {"entries", std::move(entries)},
        {"registry_targets", Json::array()},
        {"issues", std::move(issues)},
        {"identity", {{"slot", got->slot},
                      {"architecture", got->architecture},
                      {"device_id", target["device_id"]},
                      {"subsystem_id", target["subsystem_id"]}}}};
    for (const Switch& one : kLimits.switches) observation[one.observed] = member(member(flags, one.flag), "boolean");
    observation["flags"] = std::move(flags);
    return observation;
}
Json read_limits(dc_gpu* gpu) {
    dc_perf_reset(gpu);
    const Json first = read_limits_once(gpu);
    Json second = read_limits_once(gpu);
    require(same(limit_state(first), limit_state(second)),
            "PERF limits identity, inventory or flags changed between reads; retry", Fault::unstable);
    second["stable_reads"] = 2;
    return second;
}

void validate_existing_limits(const Json& registry, const Json& observation) {
    const std::uint32_t value = dword(registry, kLimits.registry_name).value_or(0);
    const std::string name = kLimits.registry_name;
    if (value & ~kLimitKnownBits)
        fail(name + ": undecoded bits are set; preserve and reconcile the existing value first");
    for (const auto& [shift, flag] : kLimitFields) {
        const std::uint32_t encoded = value >> shift & 3;
        if (encoded == 3) fail(name + ": reserved field encoding; preserve and reconcile the existing value first");
        if (encoded && member(limit_state(observation)["flags"], flag) != encoded - 1)
            fail(name + ": registry and active flags disagree; reconcile pending settings first");
    }
}
Json contract_limits(const Json& changes, const Json& observation) {
    check_changes(kLimits, changes, true);
    return changes.empty() ? Json::object() : contracts_for(kLimits, changes, limit_state(observation, true, changes));
}
Json compose_limits(const Json& registry, const Json& changes, const Json& observation) {
    check_changes(kLimits, changes, false);
    limit_state(observation, true, changes);
    validate_existing_limits(registry, observation);
    return compose_switches(kLimits, registry, changes);
}
std::vector<std::string> verify_limits(const Json& observation, const Json& saved, bool restore) {
    check_contracts(kLimits, saved);
    if (saved.empty()) return {};
    return verify_switches(kLimits, limit_state(observation, true, saved), saved, restore);
}

// ---- clock V/F enforcement ------------------------------------------------------------------------------

constexpr std::uint32_t kVfCommand = 0x2080901B;
constexpr std::size_t kVfBytes = 0x83C, kVfHeader = 0x3C;
constexpr std::uint8_t kUnwritten = 0xA5;  // the request is filled with it, so untouched bytes show
const Json kVfLayout{{"group", "clock_domains"}, {"control_command", "0x2080901B"},
                     {"control_bytes", kVfBytes}, {"request_mask", 0}};
constexpr SwitchPair kVf{
    "RMClkVfOverride",
    {{"clock_vf.monotonicity", "vf_monotonicity_enforced", "vf_monotonicity_enforced", 0, 0xA},
     {"clock_vf.smoothening", "vf_smoothening_enforced", "vf_smoothening_enforced", 2, 0xB}},
    1, 3,
    "No validated clock VF policy change selected",
    "Only Boolean clock VF monotonicity or smoothening policies can be changed",
    "Unrecognized clock VF contract",
    "Malformed clock VF contract",
    "Clock VF contracts disagree about the captured peer baseline",
    "Clock VF target, header or untouched policy changed",
    "Clock VF policy differs from the expected active state"};

void check_vf_header(const Bytes& raw) {
    require(raw[0] != kUnwritten && u32(raw, 4) == 0,
            "Clock VF group identifier was not overwritten or empty mask changed", Fault::malformed);
    require(std::all_of(raw.begin() + 8, raw.begin() + 14, [](std::uint8_t flag) { return flag <= 1; }) &&
                raw[0x38] == raw[8],
            "Clock VF header flags are not canonical or the duplicate flag disagrees", Fault::malformed);
    for (const std::size_t at : {1, 2, 3, 14, 15, 0x39, 0x3A, 0x3B})
        require(raw[at] == kUnwritten, "Clock VF response changed an unrecognized reserved header field",
                Fault::malformed);
}
Json vf_observation(const Json& identity, const Bytes& header) {
    Json observation = kVfLayout;
    observation["identity"] = identity;
    observation["header_hex"] = hex(header);
    for (const Switch& one : kVf.switches) observation[one.observed] = header[one.header_at] != 0;
    return observation;
}
Json read_vf(dc_gpu* gpu) {
    Json observation = stable_read(
        gpu,
        [gpu] {
            const Json identity = binding(gpu);
            Bytes request(kVfBytes, kUnwritten);
            put32(request, 4, 0);  // no domain selected: the group header only
            const Bytes reply = rm_get(gpu, identity, kVfCommand, kVfBytes, "Clock VF", &request);
            require(std::all_of(reply.begin() + kVfHeader, reply.end(),
                                [](std::uint8_t byte) { return byte == kUnwritten; }),
                    "Clock VF empty-mask GET changed a per-domain entry", Fault::malformed);
            const Bytes header(reply.begin(), reply.begin() + kVfHeader);
            check_vf_header(header);
            return vf_observation(identity, header);
        },
        "Clock VF header changed between fresh reads");
    observation["stable_reads"] = 2;
    return observation;
}

Json vf_state(const Json& observation) {
    require(observation.is_object(), "Clock VF observation is unavailable");
    for (const auto& [name, value] : kVfLayout.items())
        require(same(member(observation, name), value), "Clock VF observation has an unrecognized layout");
    const Json& identity = member(observation, "identity");
    check_identity(identity, {"Clock VF observation needs an exact paired adapter identity",
                              "Clock VF observation has an invalid PCI address",
                              "Clock VF observation has an invalid adapter identity",
                              "The understood clock VF path requires Pascal or later"});
    Bytes header = unhex(member(observation, "header_hex"), kVfHeader);
    check_vf_header(header);
    require(same(member(observation, "stable_reads"), 2), "Two stable fresh clock VF reads are required");
    Json flags = Json::object();
    for (const Switch& one : kVf.switches) {
        std::uint8_t& flag = header[one.header_at];
        require(same(member(observation, one.observed), flag != 0), "Clock VF policy disagrees with its raw header");
        flags[one.flag] = flag;
        flag = 0;
    }
    return {{"identity", identity}, {"layout", kVfLayout}, {"header_hex", hex(header)}, {"flags", std::move(flags)}};
}

void check_active_vf(std::uint32_t value, const Json& state) {
    const std::string name = kVf.registry_name;
    // The higher bits have consumers this readback does not show.
    if (value & ~0xFu)
        fail(name + ": unsupported high-bit consumers are set; preserve and reconcile the existing value first");
    for (const Switch& one : kVf.switches)  // the driver enforces both unless told 3
        if (state["flags"][one.flag] != static_cast<int>((value >> one.shift & 3) != kVf.off))
            fail(name + ": registry and active policies disagree; reconcile pending or runtime settings first");
}
void validate_existing_vf(const Json& registry, const Json& observation) {
    if (const auto value = dword(registry, kVf.registry_name)) check_active_vf(*value, vf_state(observation));
}
Json contract_vf(const Json& changes, const Json& observation) {
    check_changes(kVf, changes, true);
    return changes.empty() ? Json::object() : contracts_for(kVf, changes, vf_state(observation));
}
Json compose_vf(const Json& registry, const Json& changes, const Json& observation) {
    check_changes(kVf, changes, false);
    const Json state = vf_state(observation);
    check_active_vf(dword(registry, kVf.registry_name).value_or(0), state);
    return compose_switches(kVf, registry, changes);
}
void validate_vf(const Json& changes, const Json& saved) {
    check_changes(kVf, changes, true);
    check_contracts(kVf, saved);
    require(changes.size() == saved.size() &&
                std::all_of(saved.items().begin(), saved.items().end(),
                            [&](const auto& item) { return changes.contains(item.key()); }),
            "Clock VF selected changes and contracts disagree");
    if (changes.empty()) return;
    // Rebuild the captured observation from one contract; it must yield all of them again.
    const int first = saved.contains(kVf.switches[0].key) ? 0 : 1;
    const Switch &one = kVf.switches[first], &peer = kVf.switches[1 - first];
    const Json &captured = saved[one.key], &kept = captured["unchanged"];
    require(has_exactly(kept, {"identity", "layout", "header_hex", "flags"}), "Malformed clock VF preserved state");
    require(has_exactly(kept["flags"], {peer.flag}) && integer_in(kept["flags"][peer.flag], 0, 1),
            "Malformed clock VF captured peer flags");
    Bytes header = unhex(kept["header_hex"], kVfHeader);
    require(header[one.header_at] == 0 && header[peer.header_at] == 0,
            "Clock VF contract header is not canonical preserved state");
    header[one.header_at] = captured["before"] == true;
    header[peer.header_at] = kept["flags"][peer.flag];
    Json before = vf_observation(kept["identity"], header);
    before["stable_reads"] = 2;
    require(same(contract_vf(changes, before), saved),
            "Clock VF contracts do not match the selected changes and captured state");
}
std::vector<std::string> verify_vf(const Json& observation, const Json& saved, bool restore) {
    check_contracts(kVf, saved);
    if (saved.empty()) return {};
    return verify_switches(kVf, vf_state(observation), saved, restore);
}

// ---- editable clocks and voltages outside P0 ------------------------------------------------------------
//
// The registry value makes the driver mark, in every other P-state, the domains
// editable that P0 has editable. NVAPI publishes the native table through a map
// from public to native clock domains with a scale in percent. An NVAPI version
// word holds the structure size in its low half.

constexpr const char* kEditableKey = "pstates.all_editable";
constexpr const char* kEditableName = "RMEnableOverclockingAllPstates";
constexpr std::uint32_t kPublicGet = 0x6FF81213, kNativeGet = 0xC5DDF56E, kMapGet = 0x1B46D4CC;
constexpr std::uint32_t kPublicVersions[] = {0x31CF8, 0x21CF8, 0x11C94}, kNativeVersion = 0x23D98;
constexpr std::uint32_t kMapV1 = 0x10188, kMapV2 = 0x20188;
constexpr std::uint32_t kNoDomain = 32;
constexpr std::size_t version_size(std::uint32_t version) { return version & 0xFFFF; }
constexpr std::uint32_t map_version(std::uint32_t public_version) {
    return public_version == 0x31CF8 ? kMapV2 : kMapV1;
}

struct TableLayout {
    std::uint32_t clocks, voltages, kinds;                      // capacities; highest clock kind
    std::size_t state_size, voltage_at, voltage_size, flags_at;  // flags, microvolts, delta in a voltage row
    std::size_t overvoltage_at;
};
constexpr TableLayout kPublicTable{8, 4, 1, 456, 360, 24, 4, 0x1C94}, kNativeTable{16, 8, 3, 968, 712, 32, 8, 0x3C94};
constexpr std::size_t kStates = 20, kClocksAt = 8, kClockSize = 44, kClockFlags = 8, kClockDelta = 12;

const char* const kDeltaParts[] = {"value", "minimum", "maximum"};
const char* const kRowGroups[] = {"clocks", "voltages"};

Json delta_at(const Bytes& raw, std::size_t at) {
    return {{"value", i32(raw, at)}, {"minimum", i32(raw, at + 4)}, {"maximum", i32(raw, at + 8)}};
}
void put_delta(Bytes& raw, std::size_t at, const Json& delta) {
    for (const char* part : kDeltaParts) {
        put32(raw, at, static_cast<std::uint32_t>(delta[part].get<std::int32_t>()));
        at += 4;
    }
}
const Json& row_with(const Json& rows, const char* name, const Json& value) {  // or null
    static const Json none;
    const auto found = std::find_if(rows.begin(), rows.end(), [&](const Json& row) { return row[name] == value; });
    return found == rows.end() ? none : *found;
}
void malformed_unless(bool ok, const char* message) { require(ok, message, Fault::malformed); }

Json decode_table(const Bytes& raw, const TableLayout& layout) {
    const bool native = &layout == &kNativeTable;
    const std::uint32_t version = raw.size() >= kStates ? u32(raw, 0) : 0;
    const bool known = native ? version == kNativeVersion
                              : std::count(std::begin(kPublicVersions), std::end(kPublicVersions), version) != 0;
    malformed_unless(known && raw.size() == version_size(version), "Pstates20 packet version/size is not understood");
    const std::uint32_t states = u32(raw, 8), clocks = u32(raw, 12), voltages = u32(raw, 16);
    malformed_unless(states >= 1 && states <= 16 && clocks >= 1 && clocks <= layout.clocks &&
                         voltages <= layout.voltages,
                     "Pstates20 counts exceed packet geometry");
    Json rows = Json::array();
    std::set<std::uint32_t> seen;
    for (std::size_t s = 0; s < states; ++s) {
        const std::size_t at = kStates + s * layout.state_size;
        const std::uint32_t pstate = u32(raw, at);
        malformed_unless(pstate <= 15 && seen.insert(pstate).second, "Pstates20 has duplicate/invalid state IDs");
        Json clock_rows = Json::array(), voltage_rows = Json::array();
        std::set<std::uint32_t> domains;
        for (std::size_t c = 0; c < clocks; ++c) {
            const std::size_t row = at + kClocksAt + c * kClockSize;
            const std::uint32_t domain = u32(raw, row), kind = u32(raw, row + 4);
            malformed_unless(domain < 32 && domains.insert(domain).second && kind <= layout.kinds,
                             "Pstates20 has duplicate/invalid clock domains or kinds");
            Json data = Json::array();
            for (std::size_t i = 0; i < 5; ++i) data.push_back(u32(raw, row + 24 + 4 * i));
            clock_rows.push_back({{"domain", domain}, {"kind", kind}, {"flags", u32(raw, row + kClockFlags)},
                                  {"delta", delta_at(raw, row + kClockDelta)}, {"data_raw", std::move(data)},
                                  {"offset", row}});
        }
        domains.clear();
        for (std::size_t v = 0; v < voltages; ++v) {
            const std::size_t row = at + layout.voltage_at + v * layout.voltage_size, fields = row + layout.flags_at;
            const std::uint32_t domain = u32(raw, row);
            malformed_unless(domain < 16 && domains.insert(domain).second,
                             "Pstates20 has duplicate/invalid voltage domains");
            const auto first = raw.begin() + static_cast<std::ptrdiff_t>(row);
            voltage_rows.push_back({{"domain", domain}, {"flags", u32(raw, fields)},
                                    {"voltage_uv", u32(raw, fields + 4)}, {"delta", delta_at(raw, fields + 8)},
                                    {"raw_hex", hex({first, first + static_cast<std::ptrdiff_t>(layout.voltage_size)})},
                                    {"offset", row}});
        }
        rows.push_back({{"pstate", pstate}, {"flags", u32(raw, at + 4)}, {"clocks", std::move(clock_rows)},
                        {"voltages", std::move(voltage_rows)}, {"offset", at}});
    }
    const std::uint32_t overvoltages = raw.size() > layout.overvoltage_at ? u32(raw, layout.overvoltage_at) : 0;
    malformed_unless(overvoltages <= layout.voltages, "Pstates20 overvoltage count exceeds geometry");
    return {{"version", version}, {"bytes", raw.size()}, {"flags", u32(raw, 4)}, {"num_pstates", states},
            {"num_clocks", clocks}, {"num_voltages", voltages}, {"pstates", std::move(rows)},
            {"overvoltage_count", overvoltages}};
}
Json decode_map(const Bytes& raw, std::uint32_t public_version) {
    const std::uint32_t version = map_version(public_version);
    malformed_unless(raw.size() == version_size(version) && u32(raw, 0) == version,
                     "Pstates20 domain-map version/size differs from its public layout");
    Json rows = Json::array();
    for (std::size_t i = 0; i < 32; ++i) {
        const std::uint32_t native = u32(raw, 8 + 12 * i), flags = u32(raw, 12 + 12 * i), scale = u32(raw, 16 + 12 * i);
        malformed_unless(native <= kNoDomain && scale >= 1 && scale <= 0x7FFFFFFF,
                         "Pstates20 domain mapping or scale is invalid");
        // Version 1 has no public name for native domain 8.
        malformed_unless(version != kMapV1 || i != 8 || (native == kNoDomain && flags == 0 && scale == 100),
                         "Pstates20 V1 domain map did not suppress public domain8");
        rows.push_back({{"public_domain", i}, {"native_domain", native}, {"flags", flags}, {"scale", scale}});
    }
    return rows;
}

// What the public table shows of a native row.
struct Shown {
    std::uint32_t flags;
    Json delta;
};
Shown shown_clock(const Json& native, const Json& mapping) {
    Shown shown{native["flags"].get<std::uint32_t>() & mapping["flags"].get<std::uint32_t>() & 1, native["delta"]};
    for (Json& part : shown.delta) {
        const std::int64_t product = shown.flags ? part.get<std::int64_t>() * mapping["scale"].get<std::int64_t>() : 0;
        malformed_unless(product >= INT32_MIN && product <= INT32_MAX,
                         "Pstates20 scale would overflow the traced signed conversion");
        part = product / 100;
    }
    return shown;
}
Shown shown_voltage(const Json& native) {
    Shown shown{native["flags"], native["delta"]};
    if (!shown.flags)
        for (Json& part : shown.delta) part = 0;
    return shown;
}

struct PstateTables {
    Json state;  // {"identity", "public_hex", "extended_hex", "map_hex"}
    Bytes shown_raw, native_raw;
    Json shown, native, map;
};
PstateTables tables_of(const Json& observation) {
    PstateTables t;
    for (const char* name : {"identity", "public_hex", "extended_hex", "map_hex"})
        t.state[name] = member(observation, name);
    check_identity(t.state["identity"], {"Pstates20 needs an exact paired adapter identity",
                                         "Pstates20 adapter PCI address is invalid",
                                         "Pstates20 adapter identity is invalid",
                                         "The understood all-state editability path requires Pascal or later"});
    const auto raw = [&](const char* name) {
        const Json& text = t.state[name];
        malformed_unless(text.is_string(), "Missing/invalid Pstates20 raw payload");
        return unhex(text, text.get_ref<const std::string&>().size() / 2);
    };
    t.shown_raw = raw("public_hex");
    t.native_raw = raw("extended_hex");
    t.shown = decode_table(t.shown_raw, kPublicTable);
    t.native = decode_table(t.native_raw, kNativeTable);
    t.map = decode_map(raw("map_hex"), t.shown["version"]);

    const Json &shown_states = t.shown["pstates"], &native_states = t.native["pstates"];
    Json mapped = Json::array();
    for (const Json& row : t.map)
        if (row["native_domain"] != kNoDomain) mapped.push_back(row["public_domain"]);
    malformed_unless(shown_states.size() == native_states.size(), "Public and native Pstate inventories disagree");
    for (std::size_t i = 0; i < shown_states.size(); ++i) {
        const Json &shown = shown_states[i], &native = native_states[i];
        malformed_unless(shown["pstate"] == native["pstate"], "Public and native Pstate inventories disagree");
        malformed_unless(shown["flags"] == native["flags"] && shown["flags"] <= 1,
                         "Public/native Pstate flags disagree");
        for (const char* group : kRowGroups)
            for (const Json& row : native[group])
                malformed_unless(row["flags"] <= 1, "Native clock or voltage flags are not Boolean");
        Json domains = Json::array();
        for (const Json& row : shown["clocks"]) domains.push_back(row["domain"]);
        malformed_unless(domains == mapped, "Public clock inventory disagrees with domain mapping");
        for (const Json& row : shown["clocks"]) {
            const Json& mapping = t.map[row["domain"].get<std::size_t>()];
            const Json& source = row_with(native["clocks"], "domain", mapping["native_domain"]);
            malformed_unless(!source.is_null(), "Public clock has no mapped native row");
            const Shown expected = shown_clock(source, mapping);
            malformed_unless(row["flags"] == expected.flags && row["delta"] == expected.delta &&
                                 row["kind"] == static_cast<int>(source["kind"] >= 2),
                             "Public clock flags/kind/delta differ from native projection");
        }
        for (const Json& row : shown["voltages"]) {
            const Json& source = row_with(native["voltages"], "domain", row["domain"]);
            malformed_unless(!source.is_null() && row["flags"] == source["flags"],
                             "Public and native voltage inventories/flags disagree");
            malformed_unless(row["voltage_uv"] == source["voltage_uv"] && row["delta"] == shown_voltage(source).delta,
                             "Public voltage data differs from native projection");
        }
    }
    return t;
}

// Whether the domains P0 can edit are editable in the other states, and which
// rows those are. A mixture cannot come from the registry value.
struct Editability {
    bool enabled = false;
    Json targets = Json::array();
};
Editability editability_of(const Json& native) {
    const Json &states = native["pstates"], &p0 = row_with(states, "pstate", 0);
    malformed_unless(!p0.is_null(), "No P0 baseline establishes the editable domain masks");
    Editability found;
    std::set<bool> seen;
    for (const Json& state : states) {
        if (&state == &p0) continue;
        bool any = false;
        for (const char* group : kRowGroups) {
            std::set<std::uint32_t> wanted;
            for (const Json& row : p0[group])
                if (row["flags"] == 1) wanted.insert(row["domain"].get<std::uint32_t>());
            for (const Json& row : state[group]) {
                const bool editable = row["flags"] == 1;
                any |= editable;
                if (wanted.erase(row["domain"].get<std::uint32_t>())) {
                    seen.insert(editable);
                    found.targets.push_back({{"pstate", state["pstate"]}, {"group", group}, {"domain", row["domain"]}});
                } else {
                    malformed_unless(!editable, "Non-P0 editable domain has no matching P0 capability");
                }
            }
            malformed_unless(wanted.empty(), "Non-P0 inventory lacks a P0 editable domain");
        }
        malformed_unless(state["flags"] == static_cast<int>(any),
                         "Non-P0 aggregate editability disagrees with its domains");
    }
    malformed_unless(seen.size() == 1, "Non-P0 editability is empty or mixed; the registry gate cannot be inferred");
    found.enabled = *seen.begin();
    return found;
}

struct PstateObservation : PstateTables {
    Editability editability;
};
PstateObservation pstates_of(const Json& observation, bool stable) {
    require(observation.is_object(), "All-state editability observation is unavailable");
    PstateObservation seen{tables_of(observation), {}};
    seen.editability = editability_of(seen.native);
    malformed_unless(!observation.contains("enabled") || same(observation["enabled"], seen.editability.enabled),
                     "Derived editability disagrees with raw Pstates20 flags");
    malformed_unless(!stable || same(member(observation, "stable_reads"), 2),
                     "Two stable fresh Pstates20 reads are required");
    return seen;
}

// The four saved members once editability is enabled or not, everything else kept.
Json projected_state(const PstateObservation& seen, bool enabled) {
    Bytes native = seen.native_raw, shown = seen.shown_raw;
    const Json &native_states = seen.native["pstates"], &shown_states = seen.shown["pstates"];
    for (const Json& state : native_states)
        if (state["pstate"] != 0) put32(native, state["offset"].get<std::size_t>() + 4, enabled);
    for (const Json& target : seen.editability.targets) {
        const Json& state = row_with(native_states, "pstate", target["pstate"]);
        const Json& row = row_with(state[target["group"].get_ref<const std::string&>()], "domain", target["domain"]);
        put32(native, row["offset"].get<std::size_t>() + 8, enabled);  // the flags of a clock and of a voltage row
    }
    const Json changed = decode_table(native, kNativeTable);
    for (std::size_t i = 0; i < shown_states.size(); ++i) {
        const Json &state = shown_states[i], &source = changed["pstates"][i];
        if (state["pstate"] == 0) continue;
        put32(shown, state["offset"].get<std::size_t>() + 4, source["flags"]);
        for (const Json& row : state["clocks"]) {
            const Json& mapping = seen.map[row["domain"].get<std::size_t>()];
            const Shown next = shown_clock(row_with(source["clocks"], "domain", mapping["native_domain"]), mapping);
            put32(shown, row["offset"].get<std::size_t>() + kClockFlags, next.flags);
            put_delta(shown, row["offset"].get<std::size_t>() + kClockDelta, next.delta);
        }
        for (const Json& row : state["voltages"]) {
            const Shown next = shown_voltage(row_with(source["voltages"], "domain", row["domain"]));
            const std::size_t at = row["offset"].get<std::size_t>() + kPublicTable.flags_at;
            put32(shown, at, next.flags);
            put_delta(shown, at + 8, next.delta);
        }
    }
    Json state = seen.state;
    state["public_hex"] = hex(shown);
    state["extended_hex"] = hex(native);
    return state;
}

Bytes read_public_table(dc_gpu* gpu) {
    for (const std::uint32_t version : kPublicVersions) {
        Bytes packet(version_size(version));
        put32(packet, 0, version);
        const int status = nvapi_call(gpu, kPublicGet, packet);
        if (status == -9) continue;  // this structure version is not supported
        if (status) fail("NVAPI Pstates20 read failed: status " + std::to_string(status), Fault::transient);
        const std::uint32_t states = u32(packet, 8), clocks = u32(packet, 12);
        const std::size_t extra = kPublicTable.overvoltage_at;
        require(u32(packet, 0) == version && states >= 1 && states <= 16 && clocks >= 1 && clocks <= 8 &&
                    u32(packet, 16) <= 4 && (packet.size() == extra || u32(packet, extra) <= 4),
                "NVAPI Pstates20 returned an invalid table", Fault::transient);
        return packet;
    }
    fail("NVAPI Pstates20 structure version is unsupported", Fault::unsupported);
}
Bytes read_table(dc_gpu* gpu, std::uint32_t interface_id, std::uint32_t version) {
    Bytes packet(version_size(version));
    put32(packet, 0, version);
    if (const int status = nvapi_call(gpu, interface_id, packet)) {
        char text[64];
        std::snprintf(text, sizeof(text), "Pstates20 GET %08X returned %d", interface_id, status);
        const bool absent = status == -3 || status == -9 || status == -104 || status == -175;
        fail(text, absent ? Fault::unsupported : Fault::transient);
    }
    return packet;
}
Json read_pstates_once(dc_gpu* gpu) {
    Json observation{{"identity", binding(gpu)}};
    const Bytes shown = read_public_table(gpu);
    const std::uint32_t version = decode_table(shown, kPublicTable)["version"];
    observation["public_hex"] = hex(shown);
    observation["map_hex"] = hex(read_table(gpu, kMapGet, map_version(version)));
    observation["extended_hex"] = hex(read_table(gpu, kNativeGet, kNativeVersion));
    require(same(binding(gpu), observation["identity"]), "Paired adapter identity changed during Pstates20 GET",
            Fault::identity);
    PstateTables tables = tables_of(observation);
    observation.update({{"public", std::move(tables.shown)}, {"extended", tables.native},
                        {"domain_map", std::move(tables.map)}, {"enabled", nullptr}, {"targets", Json::array()},
                        {"issues", Json::array()}});
    try {  // readable tables stay available for diagnosis when the editability cannot be told
        Editability found = editability_of(tables.native);
        observation["enabled"] = found.enabled;
        observation["targets"] = std::move(found.targets);
    } catch (const Error& error) {
        observation["issues"].push_back(error.what());
    }
    return observation;
}
Json read_pstates(dc_gpu* gpu) {
    for (int attempt = 0;; ++attempt) {
        try {
            GpuLock lock(gpu);
            const Json first = read_pstates_once(gpu);
            Json second = read_pstates_once(gpu);
            require(same(first, second), "Pstates20 metadata changed between reads; retry", Fault::transient);
            second["stable_reads"] = 2;
            return second;
        } catch (const Error& error) {
            if (error.fault != Fault::transient || attempt == 2) throw;
        }
    }
}

void check_editable_change(const Json& changes, bool allow_empty) {
    const char* const only = "Only a Boolean all-state OC editability change is supported";
    check_switches(changes, allow_empty, {kEditableKey}, only, only);
}
void validate_existing_pstates(const Json& registry, const Json& observation) {
    if (!dword(registry, kEditableName).value_or(0)) return;
    if (!pstates_of(observation, false).editability.enabled)
        fail(std::string(kEditableName) + ": registry and active editability disagree; reconcile pending settings");
}
Json contract_pstates(const Json& changes, const Json& observation) {
    check_editable_change(changes, true);
    if (changes.empty()) return Json::object();
    const PstateObservation seen = pstates_of(observation, true);
    const bool before = seen.editability.enabled, after = changes[kEditableKey];
    if (before == after) return Json::object();
    const Json state = projected_state(seen, before);
    require(same(state, seen.state), "Pstates20 baseline is not an exact projection of native state");
    return {{kEditableKey,
             {{"schema", 1},
              {"registry_name", kEditableName},
              {"before", before},
              {"after", after},
              {"before_state", state},
              {"after_state", projected_state(seen, after)}}}};
}
Json compose_pstates(const Json& registry, const Json& changes, const Json& observation) {
    check_editable_change(changes, false);
    const bool enabled = pstates_of(observation, true).editability.enabled;
    validate_existing_pstates(registry, observation);
    const bool wanted = changes[kEditableKey];
    if (wanted == enabled) return registry;
    if (wanted) return with_dword(registry, kEditableName, 1);
    require(dword(registry, kEditableName).value_or(0) != 0,
            "Editability is already enabled by the driver default; removing an override cannot disable it");
    // The value can only enable. Without it the driver's default returns, and the readback tells if that is off.
    Json desired = registry;
    desired.erase(existing_name(registry, kEditableName));
    return desired;
}
std::vector<std::string> verify_pstates(const Json& observation, const Json& saved, bool restore) {
    if (is_empty_object(saved)) return {};
    require(has_exactly(saved, {kEditableKey}), "Unrecognized all-state editability contract");
    const Json& contract = saved[kEditableKey];
    require(has_exactly(contract, {"schema", "registry_name", "before", "after", "before_state", "after_state"}) &&
                same(contract["schema"], 1) && contract["registry_name"] == kEditableName &&
                contract["before"].is_boolean() && contract["after"].is_boolean(),
            "Malformed all-state editability contract");
    const auto captured = [&](const char* phase) {
        Json state = contract[std::string(phase) + "_state"];
        require(has_exactly(state, {"identity", "public_hex", "extended_hex", "map_hex"}),
                "Malformed saved Pstates20 state");
        state["stable_reads"] = 2;
        state["enabled"] = contract[phase];
        return pstates_of(state, true);
    };
    const PstateObservation before = captured("before");
    captured("after");
    require(same(projected_state(before, contract["after"]), contract["after_state"]),
            "All-state contract contains unrelated metadata changes");
    const PstateObservation seen = pstates_of(observation, true);
    const std::string phase = restore ? "before" : "after";
    require(same(contract[phase], seen.editability.enabled) && same(seen.state, contract[phase + "_state"]),
            "All-state editability or preserved adapter/state metadata differs from expected readback");
    return {kEditableKey};
}

}  // namespace

const RegistryFlagGroup perf_limit_flags{"flag_changes", "flag_contracts", "driver_flags", kLimits.registry_name,
                                         read_limits,    contract_limits,  nullptr,        compose_limits,
                                         validate_existing_limits, verify_limits};
const RegistryFlagGroup all_pstate_flags{"pstate_changes", "all_pstate_contracts", "all_pstates", kEditableName,
                                         read_pstates,     contract_pstates,       nullptr,       compose_pstates,
                                         validate_existing_pstates, verify_pstates};
const RegistryFlagGroup clock_vf_flags{"clock_vf_changes", "clock_vf_contracts", "clock_vf",  kVf.registry_name,
                                       read_vf,            contract_vf,          validate_vf, compose_vf,
                                       validate_existing_vf, verify_vf};

}  // namespace druta::ui::overrides
