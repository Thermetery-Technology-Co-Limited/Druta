// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "voltage_requests.h"

#include <algorithm>
#include <map>
#include <set>

#include "registry.h"
#include "voltage_equations.h"
#include "voltage_limits.h"
#include "voltage_policy.h"

namespace druta::ui::overrides {
namespace {

constexpr std::uint32_t kInfoCommand = 0x2080B201, kControlCommand = 0x2080B213, kRailControlSet = 0x87C55C8A;
constexpr std::size_t kInfoBytes = 0x98C, kControlBytes = 0x40C, kMaskAt = 4, kBoostAt = 8;
constexpr std::size_t kRequestWords = 6;
constexpr std::int64_t kStartupOffset = -50000;  // microvolts
constexpr int kAdjustedRailType = 3;             // the INFO type the driver's startup adjustment selects

constexpr std::size_t info_row(std::size_t rail) { return 12 + rail * 76; }
constexpr std::size_t rail_type_at(std::size_t rail) { return info_row(rail) + 0x33; }
constexpr std::size_t control_row(std::size_t rail) { return 12 + rail * 32; }

// The native row type behind each public control type a replay understands, or -1.
int native_type(const Json& control_type) {
    static const std::map<std::int64_t, int> types{{0, 2}, {2, 4}, {3, 5}};
    const auto found = integer_in(control_type, 0, 3) ? types.find(control_type.get<std::int64_t>()) : types.end();
    return found == types.end() ? -1 : found->second;
}
std::size_t rail_of(const std::string& index) { return index == "0" ? 0 : 1; }
bool active(const Bytes& info, std::size_t rail) { return u32(info, kMaskAt) >> rail & 1; }

Json six(const Bytes& packet, std::size_t row) {
    Json words = Json::array();
    for (std::size_t i = 0; i < kRequestWords; ++i) words.push_back(i32(packet, row + 4 + 4 * i));
    return words;
}
void put_six(Bytes& packet, std::size_t row, const Json& words) {
    for (std::size_t i = 0; i < kRequestWords; ++i)
        put32(packet, row + 4 + 4 * i, static_cast<std::uint32_t>(words[i].get<std::int32_t>()));
}
Bytes public_packet(const Json& capture, const std::string& index) {
    return unhex(capture["public"][index], kRailControlBytes);
}
Json public_six(const Json& capture, const std::string& index) {
    return six(public_packet(capture, index), rail_row(rail_of(index)));
}
Json all_offsets(const Json& capture) {
    Json offsets = Json::object();
    for (const auto& item : capture["public"].items()) offsets[item.key()] = public_six(capture, item.key());
    return offsets;
}
Json missing_rails(const Bytes& info, const Json& captured) {
    Json missing = Json::array();
    for (int rail = 0; rail < 32; ++rail)
        if (active(info, static_cast<std::size_t>(rail)) && !captured.contains(std::to_string(rail)))
            missing.push_back(rail);
    return missing;
}
std::uint32_t mask_of(const Json& captured) {
    std::uint32_t mask = 0;
    for (const auto& item : captured.items()) mask |= 1u << rail_of(item.key());
    return mask;
}

// ---- capture ------------------------------------------------------------------------------------------------

Json capture_sample(dc_gpu* gpu) {
    constexpr const char* reader = "Rail replay";
    const Json identity = binding(gpu);
    const Bytes info = rm_get(gpu, identity, kInfoCommand, kInfoBytes, reader);
    std::map<int, int> types;
    for (int rail = 0; rail < static_cast<int>(kVoltageRails.size()); ++rail)
        if (active(info, static_cast<std::size_t>(rail)))
            types[rail] = info[rail_type_at(static_cast<std::size_t>(rail))];
    Json policy;
    try {
        policy = read_voltage_policy(gpu, &types);
    } catch (const Error& error) {
        fail(error.what(), Fault::transient);
    }
    require(same(policy["identity"], identity), "Rail replay policy identifies another adapter", Fault::identity);

    Json packets = Json::object(), identities = Json::object();
    for (const auto& [index, row] : policy["rails"].items()) {
        require(active(info, rail_of(index)), "Policy rail is absent from native INFO", Fault::malformed);
        if (info[info_row(rail_of(index))] != native_type(row["control_type"])) continue;
        try {
            const Json control = rail_control(gpu, index, kRailControlV2, policy);
            if (control.is_null()) continue;
            packets[index] = control["payload_hex"];
        } catch (const Error& error) {
            if (error.fault != Fault::unstable) throw;
            fail("Rail requests changed between policy and CONTROL GET", Fault::transient);
        }
        identities[index] = {
            {"name", row["name"]}, {"policy_type", row["type"]}, {"control_type", row["control_type"]}};
    }
    require(!packets.empty(), "No independently paired rail requests", Fault::unsupported);

    Bytes request(kControlBytes);
    put32(request, kMaskAt, mask_of(packets));
    const Bytes native = rm_get(gpu, identity, kControlCommand, kControlBytes, reader, &request);
    require(u32(native, kMaskAt) == mask_of(packets), "Native CONTROL changed its requested inventory",
            Fault::malformed);
    const Json boost = read_voltage_boost(gpu);
    require(!boost.is_null(), "Independent boost request GET is unavailable", Fault::unsupported);
    require(boost == native[kBoostAt], "Boost request changed between native and independent GET", Fault::transient);
    for (const auto& [index, text] : packets.items()) {
        const Bytes packet = unhex(text, kRailControlBytes);
        require(boost == packet[kBoostAt] &&
                    six(packet, rail_row(rail_of(index))) == six(native, control_row(rail_of(index))),
                "Rail requests changed between public and native GET", Fault::transient);
    }
    require(same(binding(gpu), identity), "Rail replay target changed during capture", Fault::identity);
    const Json missing = missing_rails(info, packets);
    Json capture{{"schema", 1},
                 {"identity", identity},
                 {"info_hex", hex(info)},
                 {"native_hex", hex(native)},
                 {"public", std::move(packets)},
                 {"rail_identity", std::move(identities)},
                 {"boost_percent", boost},
                 {"complete", missing.empty()},
                 {"missing_indices", missing},
                 {"policy", std::move(policy)}};
    check_requests(capture);
    return capture;
}

// ---- replay ------------------------------------------------------------------------------------------------

// Only owned fields: opaque bytes a GET returned are never sent back.
Bytes replay_packet(const Json& capture) {
    Bytes packet(kRailControlBytes);
    put32(packet, 0, kRailControlV2);
    put32(packet, kMaskAt, mask_of(capture["public"]));
    packet[kBoostAt] = capture["boost_percent"].get<std::uint8_t>();
    for (const auto& item : capture["public"].items()) {
        const std::size_t row = rail_row(rail_of(item.key()));
        put32(packet, row, capture["rail_identity"][item.key()]["control_type"].get<std::uint32_t>());
        put_six(packet, row, public_six(capture, item.key()));
    }
    return packet;
}

std::string readback_difference(const Json& before, const Json& desired, const Json& after, bool accepted) {
    static constexpr const char* words[kRequestWords]{"reliability", "alternate_reliability", "overvoltage",
                                                      "minimum_voltage", "vcrit_low", "vcrit_high"};
    std::vector<std::string> differences;
    const auto compare = [&](const std::string& name, const char* unit, const Json& wanted, const Json& actual,
                             const Json& prior) {
        if (wanted == actual) return;
        differences.push_back(name + ": requested " + wanted.dump() + unit + ", observed " + actual.dump() + unit +
                              (accepted && actual == prior ? " (SET returned 0; unchanged from before)" : ""));
    };
    const Json wanted = all_offsets(desired), actual = all_offsets(after), prior = all_offsets(before);
    for (const auto& [index, row] : wanted.items()) {
        if (!actual.contains(index)) continue;
        const auto rail = desired["rail_identity"][index]["name"].get<std::string>();
        for (std::size_t i = 0; i < kRequestWords; ++i)
            compare(rail + " " + words[i], " uV", row[i], actual[index][i],
                    prior.contains(index) ? prior[index][i] : Json());
    }
    compare("boost", "%", desired["boost_percent"], after["boost_percent"], before["boost_percent"]);
    if (!same(opaque(after), opaque(desired)))
        differences.push_back("routing, INFO, inventory or opaque metadata differs");
    if (differences.empty()) differences.push_back("request metadata differs");
    std::string text = "Rail replay readback differs: " + differences[0];
    for (std::size_t i = 1; i < differences.size(); ++i) text += "; " + differences[i];
    return text;
}

// The one SET. Returns what went wrong, or "". Throws only when nothing was dispatched.
std::string dispatch(dc_gpu* gpu, const Bytes& packet, const Json& identity, Json& status) {
    std::int32_t returned = 0;
    dc_error error{};
    error.size = sizeof(error);
    const dc_status outcome = dc_rails_request_packet_set(gpu, packet.data(), packet.size(), &returned, &error);
    require(outcome != DC_E_ARGUMENT, "Rail CONTROL SET refused the request packet");
    if (outcome == DC_E_UNAVAILABLE)
        fail(error.message, error.kind == DC_ERR_UNSUPPORTED ? Fault::unsupported : Fault::identity);
    if (outcome == DC_OK || error.kind == DC_ERR_READBACK) status = returned;
    if (outcome != DC_OK)
        return error.kind == DC_ERR_READBACK ? "Rail CONTROL SET modified its caller-owned request"
                                             : "Rail CONTROL SET failed; its outcome is unknown";
    try {
        require(same(binding(gpu), identity), "Rail replay target changed during SET");
    } catch (const std::exception& changed) {
        return changed.what();
    }
    return returned ? "Rail CONTROL SET returned " + std::to_string(returned) + "; changes may be partial" : "";
}

// ---- startup --------------------------------------------------------------------------------------------------

// In a fresh capture, unlike a projected one, the policy must agree with the requests.
void check_fresh_requests(const Json& capture) {
    check_requests(capture);
    const Json& rails = capture["policy"]["rails"];
    for (const auto& item : capture["public"].items()) {
        const Json words = public_six(capture, item.key());
        for (std::size_t i = 0; i < kRailOffsets.size(); ++i)
            require(words[i] == rails[item.key()]["offsets_uv"][kRailOffsets[i]],
                    "Startup policy offsets disagree with independently captured rail requests");
    }
    require(capture["complete"] != true || rails.size() == capture["public"].size(),
            "Complete startup capture has an unpaired policy rail");
}

Json affected_rails(const Json& capture) {
    require(capture["complete"] == true, "Startup REL adjustment needs every active rail independently captured",
            Fault::unsupported);
    const Bytes info = unhex(capture["info_hex"], kInfoBytes);
    Json affected = Json::array();
    for (std::size_t rail = 0; rail < 32; ++rail)
        if (active(info, rail) && info[rail_type_at(rail)] == kAdjustedRailType)
            affected.push_back(std::to_string(rail));
    require(!affected.empty(), "No current rail reports the understood startup adjustment selector",
            Fault::unsupported);
    return affected;
}
std::int64_t startup_offset(const Json& selected) { return selected[kStartupField] == true ? kStartupOffset : 0; }

void check_saved_startup(const Json& saved) {
    require(member(saved, "selected").is_object(), "Missing startup REL adjustment contract", Fault::malformed);
    validate_startup(saved["selected"], saved);
}
bool no_contract(const Json& saved) { return saved.is_object() && saved.empty(); }

bool truthy(const Json& value) {
    if (value.is_boolean()) return value.get<bool>();
    if (value.is_number()) return value != 0;
    if (value.is_string()) return !value.get_ref<const std::string&>().empty();
    return !value.empty();
}

}  // namespace

// ---- capture and replay --------------------------------------------------------------------------------------

Json read_requests(dc_gpu* gpu) {
    return with_retry(gpu, [gpu] {
        return two_samples([gpu] { return capture_sample(gpu); }, "Rail requests changed between fresh reads",
                           requested);
    });
}

void check_requests(const Json& capture) {
    require(has_exactly(capture, {"schema", "identity", "info_hex", "native_hex", "public", "rail_identity",
                                  "boost_percent", "complete", "missing_indices", "policy"}) &&
                integer_in(capture["schema"], 1, 1),
            "Malformed captured rail replay observation", Fault::malformed);
    try {
        check_voltage_policy(capture["policy"], true);
        check_identity(capture["identity"], "Rail replay");
    } catch (const Error& error) {
        fail(error.what(), Fault::malformed);
    }
    const Json& rails = capture["policy"]["rails"];
    require(same(capture["identity"], capture["policy"]["identity"]), "Rail request and policy identities disagree",
            Fault::malformed);
    const Bytes info = unhex(capture["info_hex"], kInfoBytes), native = unhex(capture["native_hex"], kControlBytes);
    require(u32(info, kMaskAt) != 0, "Rail INFO has no independently present inventory", Fault::unsupported);
    const Json &packets = capture["public"], &identities = capture["rail_identity"], &boost = capture["boost_percent"];
    require(packets.is_object() && identities.is_object(), "Malformed rail request inventory", Fault::malformed);
    require(!packets.empty() && packets.size() == identities.size(),
            "Rail request identity and packet inventories disagree", Fault::malformed);
    require(integer_in(boost, 0, 100) && boost == native[kBoostAt],
            "Rail replay boost must match its native request byte", Fault::malformed);
    for (const auto& [index, text] : packets.items()) {
        const std::size_t rail = rail_of(index);
        require((index == "0" || index == "1") && active(info, rail), "Rail replay contains an unpaired or absent rail",
                Fault::malformed);
        const Json &row = member(identities, index), &expected = member(rails, index);
        require(!expected.is_null() && has_exactly(row, {"name", "policy_type", "control_type"}),
                "Rail replay lacks independent rail identity", Fault::malformed);
        const int native_row_type = native_type(row["control_type"]);
        require(same(row["name"], expected["name"]) && same(row["policy_type"], expected["type"]) &&
                    row["policy_type"] == info[rail_type_at(rail)] && native_row_type >= 0 &&
                    same(row["control_type"], expected["control_type"]),
                "Rail replay requires an independently paired control type", Fault::malformed);
        const Bytes packet = unhex(text, kRailControlBytes);
        require(u32(packet, 0) == kRailControlV2 && u32(packet, kMaskAt) == 1u << rail,
                "Rail replay requires exact V2 singleton control packets", Fault::malformed);
        require(row["control_type"] == u32(packet, rail_row(rail)) && info[info_row(rail)] == native_row_type &&
                    native[control_row(rail)] == native_row_type,
                "Rail replay control/INFO native types disagree", Fault::malformed);
        require(boost == packet[kBoostAt] && six(packet, rail_row(rail)) == six(native, control_row(rail)),
                "Rail replay public/native six-offset requests disagree", Fault::malformed);
    }
    require(u32(native, kMaskAt) == mask_of(packets), "Native CONTROL requested mask differs from captured rails",
            Fault::malformed);
    const Json missing = missing_rails(info, packets);
    require(same(capture["missing_indices"], missing) && same(capture["complete"], missing.empty()),
            "Rail replay completeness disagrees with full INFO inventory", Fault::malformed);
}

Json project_requests(const Json& capture, const Json& offsets_uv, const Json& boost_percent) {
    check_requests(capture);
    require(offsets_uv.is_null() || offsets_uv.is_object(), "Replay projection selects an absent captured rail",
            Fault::malformed);
    for (const auto& item : offsets_uv.items())
        require(capture["public"].contains(item.key()), "Replay projection selects an absent captured rail",
                Fault::malformed);
    Json state = capture;
    const Json boost = boost_percent.is_null() ? capture["boost_percent"] : boost_percent;
    require(integer_in(boost, 0, 100), "Replay boost must be a whole percentage from 0 through 100", Fault::malformed);
    Bytes native = unhex(capture["native_hex"], kControlBytes);
    native[kBoostAt] = boost.get<std::uint8_t>();
    for (auto& [index, text] : state["public"].items()) {
        Bytes packet = unhex(text, kRailControlBytes);
        packet[kBoostAt] = boost.get<std::uint8_t>();
        const Json& words = member(offsets_uv, index);
        if (offsets_uv.is_object() && offsets_uv.contains(index)) {
            require(words.is_array() && words.size() == kRequestWords &&
                        std::all_of(words.begin(), words.end(),
                                    [](const Json& word) { return integer_in(word, INT32_MIN, INT32_MAX); }),
                    "Replay requires exactly six signed int32 request words", Fault::malformed);
            put_six(packet, rail_row(rail_of(index)), words);
            put_six(native, control_row(rail_of(index)), words);
        }
        text = hex(packet);
    }
    state["native_hex"] = hex(native);
    state["boost_percent"] = boost;
    check_requests(state);
    return state;
}

Json requested(const Json& capture) {
    Json state = capture;
    state.erase("policy");
    return state;
}
Json opaque(const Json& capture) {
    Json zeros = Json::object();
    for (const auto& item : member(capture, "public").items()) zeros[item.key()] = Json::array({0, 0, 0, 0, 0, 0});
    return requested(project_requests(capture, zeros, 0));
}

Json replay_requests(dc_gpu* gpu, const Json& capture) {
    check_requests(capture);
    require(capture["complete"] == true, "Complete replay needs every active INFO rail independently captured",
            Fault::unsupported);
    const Json& identity = capture["identity"];
    GpuLock lock(gpu);
    require(same(binding(gpu), identity), "Saved rail requests identify another adapter", Fault::identity);
    require(dc_nvapi_interface_present(gpu, kRailControlSet), "Public rail CONTROL SET export is unavailable",
            Fault::unsupported);
    const Json before = read_requests(gpu);
    require(before["complete"] == true && same(opaque(before), opaque(capture)),
            "Current rail inventory, types or opaque state differs from saved requests", Fault::identity);
    const Json desired = project_requests(before, all_offsets(capture), capture["boost_percent"]);
    const Bytes packet = replay_packet(desired);
    Json result{{"attempted", true},    {"status", nullptr},      {"before", before},           {"desired", desired},
                {"after", nullptr},     {"write_error", nullptr}, {"readback_error", nullptr},  {"verified", false}};
    require(same(binding(gpu), identity), "Rail replay target changed before SET", Fault::identity);

    std::string errors = dispatch(gpu, packet, identity, result["status"]);
    if (!errors.empty()) result["write_error"] = errors;
    // The readback runs whatever the SET reported: the outcome of a failed one is unknown until then.
    try {
        require(same(binding(gpu), identity), "Rail replay readback target changed", Fault::identity);
        result["after"] = read_requests(gpu);
        if (!same(requested(result["after"]), requested(desired)))
            fail(readback_difference(before, desired, result["after"], result["status"] == 0));
        result["verified"] = errors.empty();
    } catch (const std::exception& error) {
        result["readback_error"] = error.what();
        errors += (errors.empty() ? "" : "; ") + std::string(error.what());
    }
    if (result["verified"] != true) throw ReplayError(errors, std::move(result));
    return result;
}

void bind_replay(const Json& capture, const Json& observation, const std::string& slot) {
    check_requests(capture);
    require(capture["complete"] == true && capture["identity"]["slot"] == slot,
            "Voltage replay needs complete requests for the selected GPU");
    Json rails = Json::object();
    for (const auto& [index, packet] : capture["public"].items())
        rails[index] = {{"version", kRailControlV2}, {"payload_hex", packet}};
    require(same(capture["policy"], member(observation, "policy")) &&
                same({{"identity", capture["identity"]}, {"rails", rails}}, member(observation, "rail_control")) &&
                same(capture["boost_percent"], member(observation, "boost_percent")),
            "Saved voltage replay differs from the captured voltage requests");
}

Json prepare_replay(dc_gpu* gpu, const std::string& slot, const Json& ceiling_contract, const Json& rel_contract) {
    std::vector<const Json*> observations;
    for (const Json* contract : {&ceiling_contract, &rel_contract})
        if (!contract->empty()) observations.push_back(&member(*contract, "before"));
    if (observations.empty()) return Json::object();
    Json capture;
    try {
        require(dc_nvapi_interface_present(gpu, kRailControlSet), "Full voltage request SET is unavailable",
                Fault::unsupported);
        capture = read_requests(gpu);
        require(capture["complete"] == true, "Full voltage request inventory is unavailable", Fault::unsupported);
    } catch (const Error& error) {
        if (error.fault != Fault::unsupported)
            fail("Voltage request capture failed: " + std::string(error.what()), error.fault);
        // Without a replay the edit is still possible as long as the restart loses nothing.
        for (const Json* observation : observations) require_restartable(*observation);
        return Json::object();
    }
    for (const Json* observation : observations) bind_replay(capture, *observation, slot);
    return {{"schema", 1}, {"before", std::move(capture)}};
}

Json validate_replay(const Json& receipt, const std::string& slot, const Json& ceiling_contract,
                     const Json& rel_contract) {
    require(receipt.is_object(), "Malformed override receipt");
    const bool versioned = receipt.contains("voltage_replay_contract_version");
    if (!versioned && !receipt.contains("voltage_replay_contracts")) return Json::object();
    require(versioned && receipt.contains("voltage_replay_contracts") &&
                integer_in(receipt["voltage_replay_contract_version"], 1, 1),
            "Missing or unrecognized voltage replay contract");
    const Json& saved = receipt["voltage_replay_contracts"];
    if (no_contract(saved)) return saved;
    require(has_exactly(saved, {"schema", "before"}) && integer_in(saved["schema"], 1, 1),
            "Malformed voltage replay contract");
    require(!ceiling_contract.empty() || !rel_contract.empty(), "Voltage replay has no bound voltage transaction");
    for (const Json* contract : {&ceiling_contract, &rel_contract})
        if (!contract->empty()) bind_replay(saved["before"], member(*contract, "before"), slot);
    return saved;
}

// ---- startup REL adjustment ----------------------------------------------------------------------------------

Json startup_selected(const Json& changes) {
    require(changes.is_object(), "Startup voltage changes require a field/value mapping", Fault::malformed);
    if (!changes.contains(kStartupField)) return Json::object();
    require(changes.size() == 1, "Apply the startup REL adjustment separately from other controls", Fault::malformed);
    startup_dword(changes[kStartupField]);
    return changes;
}
int startup_dword(const Json& enabled) {
    require(enabled.is_boolean(), "Startup REL adjustment requires an explicit Boolean selection", Fault::malformed);
    return enabled.get<bool>() ? 1 : 2;
}
Json compose_startup(const Json& snapshot, const Json& changes) {
    const Json selected = startup_selected(changes);
    require(changes.empty() || !selected.empty(), "Unrecognized startup voltage control");
    require(snapshot.is_object(), "The registry state must be a mapping");
    Json result = snapshot;
    if (!selected.empty())
        result[existing_name(snapshot, kStartupValue)] = {{"type", kDword},
                                                          {"value", startup_dword(selected[kStartupField])}};
    return result;
}

Json read_startup(dc_gpu* gpu) {
    return with_retry(gpu, [gpu] {
        const Json first = read_requests(gpu);
        Json equations;
        try {
            equations = read_equations(gpu);
        } catch (const Error& error) {  // its own retry is spent, so another round would not help
            fail("Startup VFE definition readback unavailable: " + std::string(error.what()));
        }
        Json observation{{"schema", 1}, {"requests", read_requests(gpu)}, {"equations", std::move(equations)}};
        require(same(first, observation["requests"]), "Startup rail requests or reported policy changed during capture",
                Fault::transient);
        check_startup(observation);
        return observation;
    });
}
void check_startup(const Json& observation) {
    require(has_exactly(observation, {"schema", "requests", "equations"}) && integer_in(observation["schema"], 1, 1),
            "Malformed startup voltage observation", Fault::malformed);
    check_fresh_requests(observation["requests"]);
    check_equations(observation["equations"]);
    require(same(observation["requests"]["identity"], observation["equations"]["identity"]),
            "Startup requests and VFE definitions identify different adapters", Fault::identity);
}

Json startup_contract(const Json& observation, const Json& changes) {
    const Json selected = startup_selected(changes);
    if (selected.empty()) return Json::object();
    check_startup(observation);
    const Json& capture = observation["requests"];
    const Json affected = affected_rails(capture);
    Json offsets = Json::object();
    for (const Json& rail : affected) {
        const auto index = rail.get<std::string>();
        offsets[index] = public_six(capture, index);
        offsets[index][0] = startup_offset(selected);
    }
    // after_requests keeps the policy of the capture: context, not a prediction.
    return {{"schema", 1},
            {"selected", selected},
            {"affected_indices", affected},
            {"before", observation},
            {"after_requests", project_requests(capture, offsets, nullptr)}};
}
Json plan_startup(dc_gpu* gpu, const Json& changes) {
    return startup_selected(changes).empty() ? Json::object() : startup_contract(read_startup(gpu), changes);
}

void validate_startup(const Json& changes, const Json& saved) {
    const Json selected = startup_selected(changes);
    if (selected.empty() && no_contract(saved)) return;
    require(!selected.empty() &&
                has_exactly(saved, {"schema", "selected", "affected_indices", "before", "after_requests"}) &&
                integer_in(saved["schema"], 1, 1) && same(saved["selected"], selected),
            "Missing or malformed startup REL adjustment contract", Fault::malformed);
    require(same(saved, startup_contract(saved["before"], selected)),
            "Startup contract differs from its complete inventory and exact REL-only projection", Fault::malformed);
}
Json validate_startup_receipt(const Json& receipt, const std::string& slot) {
    require(receipt.is_object(), "Malformed override receipt");
    const Json none = Json::object();
    const Json& changes = receipt.contains("startup_changes") ? receipt["startup_changes"] : none;
    const Json& saved = receipt.contains("voltage_startup_contracts") ? receipt["voltage_startup_contracts"] : none;
    const bool versioned = receipt.contains("voltage_startup_contract_version");
    if (!versioned && !receipt.contains("voltage_startup_contracts") && !truthy(changes)) return none;
    require(versioned && receipt.contains("voltage_startup_contracts") &&
                integer_in(receipt["voltage_startup_contract_version"], 1, 1),
            "Missing or unrecognized startup voltage contract");
    validate_startup(changes, saved);
    if (saved.empty()) return none;
    for (const char* other : {"changes", "named_changes", "flag_changes", "pstate_changes", "clock_vf_changes"})
        require(!truthy(member(receipt, other)), "Apply startup voltage adjustment separately from other controls");
    require(saved["before"]["requests"]["identity"]["slot"] == slot, "Startup voltage contract identifies another GPU");
    require(truthy(member(receipt, "verify_bios")) && member(receipt, "before_image_sha256").is_string() &&
                member(receipt, "after_image_sha256") == member(receipt, "before_image_sha256"),
            "Startup adjustment must preserve the exact running BIOS");
    require(compose_startup(member(receipt, "before"), changes) == member(receipt, "after"),
            "Startup registry projection differs from the selected adjustment");
    return saved;
}

std::vector<std::string> verify_startup_requests(const Json& capture, const Json& saved) {
    if (no_contract(saved)) return {};
    check_saved_startup(saved);
    check_fresh_requests(capture);
    const Json& expected = saved["after_requests"];
    require(same(opaque(capture), opaque(expected)),
            "Startup activation changed rail identity, complete INFO, or opaque request state", Fault::malformed);
    for (const Json& rail : saved["affected_indices"])
        require(public_six(capture, rail.get<std::string>())[0] == startup_offset(saved["selected"]),
                "Startup REL adjustment did not activate before request replay");
    return {kStartupField};
}
std::vector<std::string> verify_startup_activation(const Json& observation, const Json& saved) {
    if (no_contract(saved)) return {};
    check_saved_startup(saved);
    check_startup(observation);
    require(same(observation["equations"], saved["before"]["equations"]),
            "Startup activation changed loaded VFE definitions", Fault::malformed);
    return verify_startup_requests(observation["requests"], saved);
}

std::vector<std::string> verify_startup(const Json& observation, const Json& saved, bool restore) {
    if (no_contract(saved)) return {};
    check_saved_startup(saved);
    check_startup(observation);
    const Json& before = saved["before"];
    if (restore) {
        require(same(observation, before),
                "Startup adjustment undo did not restore captured requests, definitions, and policy", Fault::malformed);
        return {kStartupField};
    }
    require(same(observation["equations"], before["equations"]), "Startup adjustment changed loaded VFE definitions",
            Fault::malformed);
    require(same(requested(observation["requests"]), requested(saved["after_requests"])),
            "Startup adjustment changed preserved requests, boost, INFO, or opaque bytes", Fault::malformed);
    // The adjustment moves the REL and effective limits of its rails; a nonzero boost is recomputed for all rails.
    const bool boosted = before["requests"]["boost_percent"] != 0;
    const Json& affected = saved["affected_indices"];
    Json expected = before["requests"]["policy"], actual = observation["requests"]["policy"];
    for (const Json& rail : affected)
        expected["rails"][rail.get<std::string>()]["offsets_uv"]["reliability"] = startup_offset(saved["selected"]);
    for (Json* policy : {&expected, &actual})
        for (auto& [index, row] : (*policy)["rails"].items()) {
            if (boosted) row.erase("boost_uv");
            if (!boosted && std::find(affected.begin(), affected.end(), index) == affected.end()) continue;
            row["policy_uv"].erase("reliability");
            row["policy_uv"].erase("effective");
        }
    require(same(actual, expected), "Startup adjustment changed preserved rail limits or policy offsets",
            Fault::malformed);
    return {kStartupField};
}

}  // namespace druta::ui::overrides
