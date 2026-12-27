// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "transaction.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <random>

#include "bios_fields.h"
#include "clocks.h"
#include "driver_flags.h"
#include "fans.h"
#include "idle_power.h"
#include "model_inputs.h"
#include "power.h"
#include "power_relationships.h"
#include "power_weight_receipt.h"
#include "profile_io.h"
#include "public_limits.h"
#include "registry.h"
#include "voltage_limits.h"
#include "voltage_policy.h"
#include "voltage_requests.h"
#include "voltage_scaffold.h"

namespace druta::ui::overrides {
namespace {

// version: of the contract, saved beside it; 0 for contracts older than that rule.
struct Entry {
    const Family* family;
    int version;
};
const Entry kFamilies[] = {
    {&power_policy_family, 0},    {&clock_range_family, 0},  {&thermal_family, 0},      {&fan_bounds_family, 0},
    {&voltage_floor_family, 0},   {&fan_curve_family, 2},    {&clock_table_family, 1},  {&fan_stop_family, 1},
    {&factory_clock_family, 1},   {&rated_clock_family, 1},  {&voltage_ceiling_family, 1}, {&voltage_rel_family, 1},
    {&linked_current_family, 1},  {&power_weight_family, 1}, {&difr_family, 1},         {&gr_family, 1},
    {&ms_family, 1},              {&nvdec_family, 1},        {&media_family, 1},
    {&voltage_scaffold_family, 1},
};
const Family* const kIdleFamilies[] = {&difr_family, &gr_family, &ms_family, &nvdec_family, &media_family};
const RegistryFlagGroup* const kFlagGroups[] = {&perf_limit_flags, &all_pstate_flags, &clock_vf_flags};
constexpr const char *kModelInputs = "vfe", *kRequests = "voltage_requests", *kStartup = "voltage_startup";

std::string version_member(const Family& family) {
    std::string name = family.contracts;  // "x_contracts" -> "x_contract_version"
    name.replace(name.size() - 1, 1, "_version");
    return name;
}
const Json& group(const Json& receipt, const char* name) {
    static const Json none = Json::object();
    const Json& changes = member(receipt, name);
    return changes.is_object() ? changes : none;
}
bool empty(const Json& value) { return value.is_null() || value.empty(); }
const Json& changes_of(const Json& receipt, const Family& family) {
    return group(receipt, &family == &voltage_scaffold_family ? kScaffoldChanges : "changes");
}
bool any_key(const Json& changes, const char* prefix) {
    for (const auto& change : changes.items())
        if (change.key().rfind(prefix, 0) == 0) return true;
    return false;
}

// An IDDQ value is shared by the whole model, so its contract covers every input.
bool selects_iddq(const Json& named) {
    for (const auto& change : named.items())
        if (is_iddq_value(change.key())) return true;
    return false;
}

// ---- rules between the groups ----------------------------------------------------------------------------

bool registry_controls(const Json& receipt) {
    return std::any_of(std::begin(kChangeGroups) + 1, std::end(kChangeGroups),
                       [&](const char* name) { return !group(receipt, name).empty(); });
}
void check_selection(const Json& receipt) {
    const Json& changes = group(receipt, "changes");
    require(!changes.empty() || registry_controls(receipt), "No changes selected");
    const auto groups = std::count_if(std::begin(kChangeGroups), std::end(kChangeGroups),
                                      [&](const char* name) { return !group(receipt, name).empty(); });
    require(group(receipt, "startup_changes").empty() || groups == 1,
            "Apply startup voltage adjustment separately from other controls");
    require(group(receipt, kScaffoldChanges).empty() || groups == 1,
            "Install the voltage offset definitions separately from other changes");
    if (!any_key(changes, "clock.")) return;
    require(group(receipt, "pstate_changes").empty(),
            "Apply all-P-state editability and BIOS clock-range changes in separate transactions");
    require(group(receipt, "clock_vf_changes").empty(),
            "Apply clock VF flags and BIOS clock-range changes in separate transactions");
}
void check_separate(const Json& receipt, const Family& family, const Json& saved) {
    require(!family.separate || empty(saved) || !registry_controls(receipt),
            "Apply this BIOS change separately from other registry controls");
}

// Every adapter identity saved anywhere in a contract names this GPU.
void check_slots(const Json& saved, const std::string& slot) {
    if (saved.is_object()) {
        const Json& named = member(saved, "slot");
        require(!named.is_string() || named == slot, "A saved contract does not match the selected GPU");
    }
    if (saved.is_structured())
        for (const Json& child : saved) check_slots(child, slot);
}

// ---- the saved contracts ---------------------------------------------------------------------------------

struct Contracts {
    std::vector<std::pair<const Family*, Json>> families;  // only those with a contract
    Json model_inputs;  // the whole-model contract, or null
    Json startup;       // empty when not selected
    Json requests;      // the voltage requests a restart would lose, or null

    const Json& of(const Family& family) const {
        static const Json none = Json::object();
        for (const auto& one : families)
            if (one.first == &family) return one.second;
        return none;
    }
};

// Receipts written before the runtime contracts existed restored fan curve
// coordinates by image alone. Their undo must keep working.
Json legacy_fan_changes(const Json& changes, const Json& saved) {
    Json kept = Json::object();
    for (const auto& change : changes.items()) {
        const auto key = fans::split_key(change.key(), "fan_curve");
        if (key && !saved.contains(change.key())) {
            const std::string role = key->role.substr(key->role.rfind('.') + 1);
            if (role == "level" || role == "rpm") continue;
        }
        kept[change.key()] = change.value();
    }
    return kept;
}

bool is_power_limit(const std::string& key) {
    return field_index(key, "power.", ".minimum") >= 0 || field_index(key, "power.", ".default") >= 0 ||
           field_index(key, "power.", ".maximum") >= 0;
}

// Pure: undo must stay possible when the GPU does not start.
Contracts check_contracts(const Json& receipt, const Target& target, bool restore) {
    Contracts out;
    const Json& changes = group(receipt, "changes");
    if (!restore)
        for (const char* name : kChangeGroups)
            require(!receipt.contains(name) || receipt[name].is_object(), "The selected changes are malformed");
    for (const Entry& entry : kFamilies) {
        const Family& family = *entry.family;
        const std::string version = version_member(family);
        const bool present = receipt.contains(family.contracts), versioned = receipt.contains(version);
        if (!present && !versioned && restore) continue;  // an older receipt; its image and registry still bind it
        Json saved = present ? receipt.at(family.contracts) : Json::object();
        require(restore || saved.is_null() || saved.is_object(), "A saved contract is malformed");
        const bool fan_curves = &family == &fan_curve_family;
        if (entry.version && (present || versioned)) {
            const bool unversioned_fans = !versioned && (fan_curves || &family == &fan_stop_family);
            if (!unversioned_fans && (!present || !versioned || !same(receipt.at(version), entry.version)))
                fail("Missing or unrecognized " + std::string(family.contracts));
        }
        if (&family == &clock_table_family) {
            validate_clock_bios_receipt(receipt, target.slot);
        } else if (!restore || &family != &power_policy_family) {  // undoing, a power limit is judged by its readback
            const Json& selected = changes_of(receipt, family);
            family.validate(fan_curves && restore && !versioned ? legacy_fan_changes(selected, saved) : selected, saved);
        }
        if (empty(saved)) continue;
        check_slots(saved, target.slot);
        if (!restore) check_separate(receipt, family, saved);
        if (saved.contains("before_image_sha256"))
            require(member(receipt, "verify_bios") == true &&
                        saved["before_image_sha256"] == member(receipt, "before_image_sha256"),
                    "A saved contract does not match the captured BIOS image");
        out.families.emplace_back(&family, std::move(saved));
    }

    if (!restore)  // the family accepts limits without a contract for the undo of older receipts
        for (const auto& change : changes.items())
            require(!is_power_limit(change.key()) || out.of(power_policy_family).contains(change.key()),
                    "This power limit preview has no contract; prepare it again");

    const Json& named = group(receipt, "named_changes");
    const Json& model = member(receipt, "model_peer_contracts");
    if (!empty(model) || selects_iddq(named)) {
        validate_model_input_contract(named, model);
        check_slots(model, target.slot);
        Json inputs = Json::object();
        for (const auto& change : named.items()) inputs[change.key()] = model_input(model.at("before"), change.key());
        require(same(inputs, member(receipt, "model_contracts")), "Saved model-input contracts disagree");
        out.model_inputs = model;
    }
    for (const RegistryFlagGroup* flags : kFlagGroups) {
        const Json& saved = group(receipt, flags->contracts);
        if (flags->validate) flags->validate(group(receipt, flags->changes), saved);
        check_slots(saved, target.slot);
    }

    out.startup = validate_startup_receipt(receipt, target.slot);
    // The definitions stand alone, so they take the place of the other edit that captures the limits.
    const Json &scaffold = out.of(voltage_scaffold_family), &rel = out.of(voltage_rel_family),
               &ceiling = scaffold.empty() ? out.of(voltage_ceiling_family) : scaffold;
    const Json replay = validate_replay(receipt, target.slot, ceiling, rel);
    if (!empty(out.startup)) out.requests = out.startup["before"]["requests"];
    else if (!empty(replay)) out.requests = replay.at("before");
    else if (!restore)
        for (const Json* voltage : {&ceiling, &rel})
            if (!empty(*voltage)) require_restartable(voltage->at("before"));
    require(restore || out.requests.is_null() || member(receipt, "verify_bios") == true,
            "Voltage requests can only be sent to a verified BIOS image");
    return out;
}

// ---- observations ----------------------------------------------------------------------------------------

const Json& seen(const Snapshot& snapshot, const std::string& name) {
    const Json& value = member(snapshot.values, name);
    if (!value.is_null()) return value;
    const Json& error = member(snapshot.values, name + "_error");
    fail(error.is_string() ? error.get<std::string>() : "The driver observation " + name + " is unavailable");
}
// Model inputs are also requested when nothing depends on them: older GPUs have none.
bool complete(const Snapshot& snapshot, const std::vector<std::string>& names, bool needs_model_inputs) {
    return std::all_of(names.begin(), names.end(), [&](const std::string& name) {
        if (name == kImage) return !snapshot.image.empty();
        return (name == kModelInputs && !needs_model_inputs) || !member(snapshot.values, name).is_null();
    });
}
void want(std::vector<std::string>& names, const char* name) {
    if (std::find(names.begin(), names.end(), name) == names.end()) names.push_back(name);
}

// What the contracts of this receipt are checked against.
std::vector<std::string> contract_names(const Json& receipt, const Contracts& contracts) {
    std::vector<std::string> names;
    if (member(receipt, "verify_bios") == true || !contracts.requests.is_null()) want(names, kImage);
    for (const auto& one : contracts.families) want(names, one.first->observation);
    if (!group(receipt, "named_changes").empty()) want(names, kModelInputs);
    for (const RegistryFlagGroup* flags : kFlagGroups)
        if (!group(receipt, flags->contracts).empty()) want(names, flags->observation);
    if (!empty(contracts.startup)) want(names, kStartup);
    return names;
}

// The driver state is exactly the one after the edit or, restoring, before it.
std::vector<std::string> verify(const Json& receipt, const Contracts& contracts, const Snapshot& snapshot,
                                bool restore) {
    std::vector<std::string> checked;
    const auto add = [&](const std::vector<std::string>& keys) {
        for (const std::string& key : keys)
            if (std::find(checked.begin(), checked.end(), key) == checked.end()) checked.push_back(key);
    };
    for (const auto& [family, saved] : contracts.families) {
        const Json& observation = seen(snapshot, family->observation);
        if (family != &power_policy_family) {
            add(family->verify(observation, saved, restore));
            continue;
        }
        require(saved.is_object(), "Saved power policy contracts are malformed");
        Json limits = Json::object();  // older contracts leave what was requested to the caller
        for (const auto& limit : saved.items())
            limits[limit.key()] =
                restore ? member(limit.value(), "before") : member(group(receipt, "changes"), limit.key());
        add(verify_power_policies(observation, limits, saved, restore));
    }
    if (!group(receipt, "named_changes").empty())
        add(verify_named_inputs(seen(snapshot, kModelInputs), receipt, restore));
    for (const RegistryFlagGroup* flags : kFlagGroups) {
        const Json& saved = member(receipt, flags->contracts);
        require(saved.is_null() || saved.is_object(), "Saved driver flag contracts are malformed");
        if (!saved.empty()) add(flags->verify(seen(snapshot, flags->observation), saved, restore));
    }
    if (!empty(contracts.startup)) add(verify_startup(seen(snapshot, kStartup), contracts.startup, restore));
    return checked;
}

// ---- composing the registry state ------------------------------------------------------------------------

struct Baseline {
    const Json& registry;
    Image image;       // empty without a BIOS edit
    Snapshot current;  // the observations below
};
std::vector<std::string> compose_names(const Json& receipt, const Json& registry) {
    std::vector<std::string> names{kModelInputs};
    for (const RegistryFlagGroup* flags : kFlagGroups)
        if (!group(receipt, flags->changes).empty() || !entry_of(registry, flags->registry_name).is_null())
            want(names, flags->observation);
    return names;
}
// The registry state after the edit. Refuses values already waiting in the
// registry that the driver has not loaded: the restart would activate them.
Json compose(const Json& receipt, const Baseline& base) {
    Json desired = base.registry;
    if (!base.image.bytes.empty()) {
        const Json& identity = base.image.inspection.at("identity");
        const std::int64_t version = identity.at("vbios_version_raw"), oem = identity.at("oem_revision");
        validate_records(base.registry, base.image.bytes, version, oem);
        if (!receipt.at("plan").at("patches").empty())
            desired = append_records(base.image.bytes, receipt["plan"], base.registry, version, oem,
                                     receipt.value("firmware_selector_policy", "legacy-enable"));
    }
    const Json& vfe = member(base.current.values, kModelInputs);
    validate_existing_model_inputs(base.registry, vfe);
    const Json& named = group(receipt, "named_changes");
    if (!named.empty()) desired = compose_model_inputs(desired, named, seen(base.current, kModelInputs));
    for (const RegistryFlagGroup* flags : kFlagGroups) {
        const Json& changes = group(receipt, flags->changes);
        if (changes.empty() && entry_of(base.registry, flags->registry_name).is_null()) continue;
        const Json& observation = seen(base.current, flags->observation);
        flags->validate_existing(base.registry, observation);
        if (!changes.empty()) desired = flags->compose(desired, changes, observation);
    }
    return compose_startup(desired, group(receipt, "startup_changes"));
}

double now() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}
std::filesystem::path active_path(Host& host, const Target& target) {
    return registry_override_pointer_path(host.directory().wstring(), target.instance_id);
}

// ---- one writer of override records at a time ------------------------------------------------------------

// Names the active weight, power or clock override of this GPU; empty when there is none.
std::string other_override(Host& host, const Target& target) {
    const auto store = host.directory().parent_path() / "power-weights";
    for (const PowerWeightReceipt& one : active_weight_receipts(store.wstring(), {}))
        // At another slot only what discover_weight_receipt takes over counts: anything else could not be removed.
        if (one.phase != "removed" && fold(one.windows.instance_id) == fold(target.instance_id) &&
            (one.windows.slot == target.slot ||
             (!one.is_pascal_clocks() && fold(one.windows.driver_key) == fold(target.driver_key))))
            return weight_override_name(one);
    return "";
}
bool has_record(const Json& state, int number) {
    char name[16];
    std::snprintf(name, sizeof(name), "romOverride%02X", static_cast<unsigned>(number) & 0xFF);
    return !entry_of(state, name).is_null();
}
int loaded_records(const Json& state) {  // the driver stops at the first missing number
    int count = 0;
    while (count < 256 && has_record(state, count)) ++count;
    return count;
}
// Taking our records away in front of later ones would switch those off. Records
// that are behind a gap already do nothing, so they never block a removal.
std::string gap_conflict(Host& host, const Target& target, const Json& current, const Json& desired) {
    const int before = loaded_records(current);
    for (int number = loaded_records(desired); number < before; ++number) {
        if (!has_record(desired, number)) continue;
        std::string other;
        try {
            other = other_override(host, target);
        } catch (const std::exception&) {
            // Only its name is unknown.
        }
        return override_conflict(other, true);
    }
    return "";
}

// ---- execution -------------------------------------------------------------------------------------------

class Execution {
public:
    Execution(Json receipt, bool restore, Host& host)
        : receipt_(std::move(receipt)), target_(target_of(receipt_)), restore_(restore), host_(host) {
        if (!receipt_.contains("verify_bios"))  // an older receipt
            receipt_["verify_bios"] = !empty(member(member(receipt_, "plan"), "patches"));
        receipt_["reboot_required"] = false;  // of an earlier run
        const Json& state = member(receipt_, "state");
        if (state.is_string() && state != "prepared") used_as_ = state;
    }

    Json run() {
        try {
            contracts_ = check_contracts(receipt_, target_, restore_);
            require(restore_ || member(receipt_, "state") == "prepared",
                    "This preview was already used; refresh before applying");
            if (!restore_) preflight();
            change();
        } catch (const std::exception& error) {
            recover(readable(error));
        }
        return std::move(receipt_);
    }

private:
    // A rollback must not end at a malformed journal.
    void append(const char* list, Json value) {
        Json& all = receipt_[list];
        if (!all.is_array()) all = Json::array();
        all.push_back(std::move(value));
    }
    void journal(const char* event, Json details = Json::object(), bool critical = true) {
        details["time"] = now();
        details["event"] = event;
        append("events", std::move(details));
        try {
            host_.save(path(), receipt_);
        } catch (const std::exception& error) {
            append("journal_errors", readable(error));
            if (critical) throw;
        }
    }
    std::string path() const { return receipt_.at("path").get<std::string>(); }
    void activate(const Json& receipt_path) { host_.save(active_path(host_, target_), {{"receipt", receipt_path}}); }
    bool requires_image() const { return member(receipt_, "verify_bios") == true || !contracts_.requests.is_null(); }
    Json parent() const { return member(receipt_, "parent"); }
    bool installs_offsets() const { return !contracts_.of(voltage_scaffold_family).empty(); }
    // The definitions are not loaded any more: drop the file, before the pointer to this receipt.
    std::string forget_offsets() {
        const std::string problem = installs_offsets() ? remove_scaffold_profile(host_, receipt_) : "";
        return problem.empty() ? "" : "; " + problem;
    }

    // What runs is neither the edit nor the image saved before it, although the registry is original
    // again. The saved image contained an override that is gone since, for example clocks that were
    // loaded for one start only. Nothing of this edit is left, and that image does not come back.
    bool runs_other_image(const Snapshot& snapshot, const Json& desired) {
        if (!requires_image()) return false;
        const std::string running = sha256(snapshot.image);
        if (running == receipt_.at("before_image_sha256") || running == receipt_.at("after_image_sha256") ||
            running == loaded("after_image_sha256"))
            return false;
        require(host_.registry(target_) == desired, "Registry settings changed during the GPU restart");
        return true;
    }
    std::string other_image_note() const {
        return "; the running BIOS image differs from the one saved before this change, so the driver settings were not "
               "compared" +
               std::string(contracts_.requests.is_null() ? "" : " and the saved voltage requests were not sent again");
    }

    // Bounded recovery for reads alone; never repeats a restart or a SET.
    Snapshot observe(const std::vector<std::string>& names) {
        const bool needs_model_inputs = !group(receipt_, "named_changes").empty();
        for (int attempt = 0;; ++attempt) {
            try {
                Snapshot fresh = host_.observe(receipt_, names);
                require(fresh.target == target_, "Selected GPU or its driver registry mapping changed",
                        Fault::identity);
                require(!requires_image() || !fresh.image.empty(), "Fresh BIOS image readback is unavailable",
                        Fault::transient);
                if (attempt == kReads - 1 || complete(fresh, names, needs_model_inputs)) return fresh;
            } catch (const std::exception& error) {
                if (attempt == kReads - 1) fail("Fresh driver read failed: " + readable(error));
            }
            host_.pause(500);
        }
    }

    // Everything the preview was based on still holds.
    void preflight() {
        check_selection(receipt_);
        const Json &changes = group(receipt_, "changes"), &before = receipt_.at("before"),
                   &scaffold = contracts_.of(voltage_scaffold_family);
        std::vector<std::string> names = contract_names(receipt_, contracts_);
        for (const std::string& name : compose_names(receipt_, before)) want(names, name.c_str());
        if (!contracts_.requests.is_null()) want(names, kRequests);
        Baseline base{before, {}, observe(names)};
        if (requires_image()) {
            require(sha256(base.current.image) == receipt_.at("before_image_sha256"),
                    "The running BIOS changed after the preview");
            base.image = {base.current.image, inspect_bios(base.current.image)};
            const Json& plan = receipt_.at("plan");
            require(!scaffold.empty() ? same(scaffold_patches(scaffold), plan)
                                      : plan.at("patches").empty() ||
                                            same_bios_plan(plan_bios_edit(base.image.bytes, changes), plan),
                    "Saved changes no longer match the typed BIOS plan");
            planned_ = base.image.bytes;
            for (const Json& patch : plan.at("patches")) {
                const Bytes bytes = unhex(patch.at("after"), patch.at("after").get_ref<const std::string&>().size() / 2);
                const std::size_t offset = patch.at("offset");
                require(offset <= planned_.size() && bytes.size() <= planned_.size() - offset, "Malformed BIOS plan");
                std::copy(bytes.begin(), bytes.end(), planned_.begin() + static_cast<std::ptrdiff_t>(offset));
            }
            require(plan.at("expected_sha256") == receipt_.at("after_image_sha256"),
                    "Saved image digest differs from the typed BIOS plan");
            const ClockScope scope = clock_bios_scope(base.image.inspection, changes);
            if (receipt_.contains("clock_bios_contract_version"))
                require(same(scope.table_version, member(receipt_, "clock_bios_table_version")) &&
                            same(scope.changes, group(receipt_, "clock_bios_changes")),
                        "Saved BIOS clock scope differs from the actual selected table");
            else
                require(scope.changes.empty(), "This preview has no BIOS clock contracts; prepare it again");
            for (const auto& [family, saved] : contracts_.families)
                if (family->validate_image) family->validate_image(base.image, changes, saved);
        }
        if (!contracts_.model_inputs.is_null())
            verify_model_input_contract(seen(base.current, kModelInputs), contracts_.model_inputs, true);
        for (const auto& change : group(receipt_, "named_changes").items())
            require(same(model_input(seen(base.current, kModelInputs), change.key()),
                         member(member(receipt_, "model_contracts"), change.key())),
                    "An active model input changed after the preview");
        for (const RegistryFlagGroup* flags : kFlagGroups) {
            const Json &selected = group(receipt_, flags->changes), &saved = group(receipt_, flags->contracts);
            require((selected.empty() && saved.empty()) ||
                        same(saved, flags->contract(selected, seen(base.current, flags->observation))),
                    "Saved driver flag contracts do not match the selected changes");
        }
        require(compose(receipt_, base) == receipt_.at("after"),
                "Saved registry transaction does not match its bounded image plan");
        if (!contracts_.requests.is_null())
            require(same(seen(base.current, kRequests), contracts_.requests),
                    "Voltage requests changed after the preview");
        verify(receipt_, contracts_, base.current, true);
        if (scaffold.empty()) return;
        require(same(member(seen(base.current, voltage_scaffold_family.observation), "voltage"), scaffold["before"]),
                "Voltage limits or requests changed after the preview");
        require_no_profile(host_, target_);
        offset_profile_ = scaffold_profile(receipt_);
    }

    Snapshot restart_and_observe(bool critical) {
        restarted_ = true;
        const Restart outcome = host_.restart(target_);
        receipt_["reboot_required"] = outcome.reboot_required;
        journal("restart",
                {{"result",
                  {{"ok", outcome.ok}, {"reboot_required", outcome.reboot_required}, {"message", outcome.message}}}},
                critical);
        if (!outcome.ok) fail(outcome.message);
        return observe(contract_names(receipt_, contracts_));
    }
    void check_image(const Snapshot& snapshot, const char* expected, const char* message) {
        if (!requires_image()) return;
        const std::string running = sha256(snapshot.image);
        if (running == loaded(expected)) return;
        // A driver that finds an override record can move a working region of the firmware and
        // writes the new address into the image it reports.
        require(!receipt_.contains("loaded_image_sha256") && !planned_.empty() &&
                    frts_relocation_only(planned_, snapshot.image, receipt_.value("architecture", 0u)),
                message);
        receipt_["loaded_image_sha256"] = running;
    }
    // The digest that the image of this name has when the driver reports it.
    Json loaded(const char* image) const {
        const Json& reported = member(receipt_, "loaded_image_sha256");
        return image == std::string("after_image_sha256") && reported.is_string() ? reported : receipt_.at(image);
    }

    // The driver forgot the user's voltage requests; send them once.
    Snapshot replay(const Json& desired, const char* phase, const char* image) {
        const Json expected = loaded(image);
        journal("voltage-replay-attempted", {{"phase", phase}, {"expected_image_sha256", expected}});
        try {
            const Json result = host_.replay(target_, desired, expected);
            require(member(result, "verified") == true && same(requested(member(result, "after")), requested(desired)),
                    "Voltage replay did not preserve the full captured requests");
            journal("voltage-replay-verified", {{"phase", phase}, {"status", member(result, "status")}});
        } catch (const std::exception& error) {
            journal("voltage-replay-failed", {{"phase", phase}, {"error", readable(error)}}, false);
            throw;
        }
        Snapshot fresh = observe(contract_names(receipt_, contracts_));
        check_image(fresh, image, "Running BIOS changed after voltage replay");
        return fresh;
    }

    // Months can pass before voltage offset definitions are removed. The requests to send again are
    // then the present ones, not those of the installation. Kept for a restore that is interrupted.
    Json requests_to_keep() {
        if (!installs_offsets() || contracts_.requests.is_null()) return contracts_.requests;
        if (used_as_ == "active") {
            try {
                receipt_["restore_requests"] = seen(observe({kImage, kRequests}), kRequests);
            } catch (const std::exception&) {
                receipt_["restore_requests"] = nullptr;  // unknown requests are not sent
            }
            journal("requests-captured");
        }
        return receipt_.contains("restore_requests") ? receipt_["restore_requests"] : contracts_.requests;
    }
    // The registry is original and so is the running image: nothing of the edit is left. A comparison
    // that fails now, for example because the driver was updated since, is reported but does not keep
    // the undo open. Requests that could not be sent get one more Restore.
    std::string finish_original(Snapshot& fresh, const Json& requests) {
        receipt_["runtime_verified_fields"] = Json::array();
        try {
            if (!requests.is_null()) fresh = replay(requests, "restore", "before_image_sha256");
        } catch (const std::exception& error) {
            if (used_as_ != "recovery-required") throw;
            return "; the voltage requests could not be sent again: " + readable(error);
        }
        try {
            receipt_["runtime_verified_fields"] = verify(receipt_, contracts_, fresh, true);
        } catch (const std::exception& error) {
            return "; the driver settings could not be compared with the original ones: " + readable(error);
        }
        return "";
    }

    // Another window can have added an edit since this receipt was read. Restoring it would drop the
    // undo of the newer one. A pointer that cannot be read does not stand in the way.
    bool newer_edit() const {
        try {
            const Json saved = read_profile(active_path(host_, target_).wstring());
            const Json& active = member(saved, "receipt");
            if (!active.is_string()) return false;
            const auto other = std::filesystem::u8path(active.get<std::string>());
            return other.stem() != std::filesystem::u8path(path()).stem() && std::filesystem::exists(other);
        } catch (const std::exception&) {
            return false;
        }
    }

    void change() {
        require(!restore_ || !newer_edit(),
                "The overrides were changed in another window. Read them again before restoring");
        const Json current = host_.registry(target_);
        require(restore_ || current == receipt_.at("before"), "Registry settings differ from the saved transaction");
        const Json& after = receipt_.at("after");
        const Json desired = restore_ ? undo(receipt_.at("before"), after, current) : after;
        const std::string conflict =
            restore_ ? gap_conflict(host_, target_, current, desired) : writer_conflict(host_, target_);
        if (!conflict.empty()) fail(conflict);
        receipt_["state"] = restore_ ? "restoring" : "staging";
        journal("begin", {{"action", restore_ ? "restore" : "apply"}});
        // Whatever stops this process from here on, Druta can find the undo.
        activate(path());
        const Json requests = restore_ ? requests_to_keep() : contracts_.requests;
        attempted_ = true;
        if (!offset_profile_.is_null()) host_.save(scaffold_profile_path(host_, target_.slot), offset_profile_);
        host_.write_registry(target_, current, desired);
        receipt_["state"] = "restarting";
        journal("registry-verified");

        const char* image = restore_ ? "before_image_sha256" : "after_image_sha256";
        Snapshot fresh = restart_and_observe(true);
        if (restore_ && runs_other_image(fresh, desired)) {
            receipt_["state"] = "restored";
            receipt_["ok"] = true;
            receipt_["message"] = "Transaction registry settings restored" + other_image_note() + forget_offsets();
            activate(parent());
            journal("restored-with-other-image", {{"observed_image_sha256", sha256(fresh.image)}});
            return;
        }
        check_image(fresh, image, "The driver did not load exactly the expected BIOS image");
        std::string note;
        if (restore_) {
            note = finish_original(fresh, requests);
        } else {
            const bool starting = !empty(contracts_.startup);
            if (starting) verify_startup_activation(seen(fresh, kStartup), contracts_.startup);
            if (!requests.is_null())
                fresh = replay(starting ? contracts_.startup.at("after_requests") : requests, "apply", image);
            receipt_["runtime_verified_fields"] = verify(receipt_, contracts_, fresh, false);
        }
        receipt_["state"] = restore_ ? "restored" : "active";
        receipt_["ok"] = true;
        std::string message = restore_ ? "Transaction registry settings restored" : "Registry overrides active";
        if (requires_image()) message += "; exact running BIOS image verified";
        if (!receipt_["runtime_verified_fields"].empty()) message += "; selected driver readbacks verified";
        receipt_["message"] = message + note + (restore_ ? forget_offsets() : "");
        activate(restore_ ? parent() : Json(path()));
        journal("verified", {{"observed_image_sha256", requires_image() ? Json(sha256(fresh.image)) : Json()}});
    }

    void recover(const std::string& reason) {
        std::string message = reason;
        const auto settle = [&](const char* state) {
            receipt_["state"] = state;
            receipt_["message"] = message;
        };
        receipt_["ok"] = false;
        // Nothing was written: a receipt that was in use before stays what it was.
        settle(attempted_ || used_as_.empty() ? "failed" : used_as_.c_str());
        journal("failure", {{"error", reason}}, false);
        if (!attempted_) return;
        try {
            const Json actual = host_.registry(target_),
                       original_registry = undo(receipt_.at("before"), receipt_.at("after"), actual);
            const std::string conflict = gap_conflict(host_, target_, actual, original_registry);
            if (!conflict.empty()) fail(conflict);
            host_.write_registry(target_, actual, original_registry);
            journal("registry-rollback-verified", Json::object(), false);
            require(member(receipt_, "reboot_required") != true,
                    "Registry restored; Windows requested reboot, which was not performed");
            // The user wanted the original settings; never bring the override back.
            require(!restore_, "Previous registry settings restored; GPU activation still needs recovery");
            if (!restarted_) {  // the driver never saw the edit
                message += "; previous registry restored, the GPU was not restarted" + forget_offsets();
                settle("rolled-back");
                activate(parent());
                journal("rollback-verified", Json::object(), false);
                return;
            }
            Snapshot original = restart_and_observe(false);
            if (runs_other_image(original, original_registry)) {
                message += "; previous registry restored" + other_image_note();
            } else {
                check_image(original, "before_image_sha256", "Rollback image differs from the captured original");
                if (!contracts_.requests.is_null())
                    original = replay(contracts_.requests, "rollback", "before_image_sha256");
                verify(receipt_, contracts_, original, true);
                message += "; previous registry and running image restored";
            }
            message += forget_offsets();
            settle("rolled-back");
            activate(parent());
            journal("rollback-verified", Json::object(), false);
        } catch (const std::exception& error) {
            message += "; recovery required: " + readable(error);
            settle("recovery-required");
            try {
                activate(path());
            } catch (const std::exception&) {
                // The pointer saved before the first write already names this receipt.
            }
            journal("rollback-failure", {{"error", readable(error)}}, false);
        }
    }

    static constexpr int kReads = 8;
    Json receipt_;
    const Target target_;
    const bool restore_;
    Host& host_;
    Contracts contracts_;
    Json offset_profile_;     // to save before the registry can load the definitions; null for any other edit
    bool attempted_ = false;  // to write the registry
    bool restarted_ = false;  // the GPU, or tried to
    Bytes planned_;           // the image the edit should load, when applying one
    std::string used_as_;     // the state this run found, when the receipt was used before
};

}  // namespace

void Host::remove(const std::filesystem::path& path) { std::filesystem::remove(path); }
std::optional<Target> Host::present(const std::string&) { return std::nullopt; }

Target target_of(const Json& receipt) {
    const Json& target = member(receipt, "target");
    const auto text = [&](const char* name) {
        const Json& value = member(target, name);
        require(value.is_string() && !value.get_ref<const std::string&>().empty(),
                "The receipt has no complete target");
        return value.get<std::string>();
    };
    return {text("slot"), text("instance_id"), text("driver_key")};
}

std::string readable(const std::exception& error) {
    return Json::parse(Json(error.what()).dump(-1, ' ', false, Json::error_handler_t::replace)).get<std::string>();
}

Json read_observation(dc_gpu* gpu, const std::string& name, const Json& receipt) {
    if (name == kModelInputs) return read_model_inputs(gpu);
    if (name == kRequests) return read_requests(gpu);
    if (name == kStartup) return read_startup(gpu);
    for (const RegistryFlagGroup* flags : kFlagGroups)
        if (name == flags->observation) return flags->read(gpu);
    for (const Family* family : kIdleFamilies)  // what these read depends on the contract
        if (name == family->observation) return read_idle_observation(gpu, group(receipt, family->contracts));
    for (const Entry& entry : kFamilies)
        if (name == entry.family->observation) return entry.family->read(gpu);
    fail("Unknown driver observation " + name);
}

Json prepare(dc_gpu* gpu, const Json& edit, Host& host) {
    const Target target = host.resolve(gpu);
    const std::string id = new_id();
    const std::filesystem::path path = host.directory() / (id + ".json");
    Json receipt = {{"schema", 1},
                    {"id", id},
                    {"path", path.u8string()},
                    {"target",
                     {{"slot", target.slot}, {"instance_id", target.instance_id}, {"driver_key", target.driver_key}}},
                    {"created_at", now()},
                    {"state", "prepared"},
                    {"events", Json::array()},
                    {"ok", false},
                    {"reboot_required", false},
                    {"firmware_selector_policy", "preserve"},
                    {"message", "Prepared; registry unchanged"}};
    dc_gpu_identity identity{};
    identity.size = sizeof(identity);
    if (dc_gpu_identity_get(gpu, &identity) == DC_OK && identity.uuid[0]) receipt["uuid"] = identity.uuid;
    for (const char* name : kChangeGroups) receipt[name] = group(edit, name);
    const Json& definitions = member(edit, kScaffoldChanges);
    receipt[kScaffoldChanges] = scaffold_selected(definitions);
    check_selection(receipt);
    const Json& changes = receipt["changes"];
    const bool offsets = !receipt[kScaffoldChanges].empty();

    const std::string conflict = writer_conflict(host, target);
    if (!conflict.empty()) fail(conflict);
    const Json before = host.registry(target);
    if (offsets) {
        require(active_receipt(host, target).is_null(), "An existing registry transaction is active");
        require_no_profile(host, target);
    }
    Baseline base{before, {}, {target, {}, Json::object()}};
    const bool verify_bios =
        !changes.empty() || offsets || !receipt["startup_changes"].empty() || has_image_records(before);
    Json digest;
    if (verify_bios) {
        base.image.bytes = read_image(gpu);
        base.image.inspection = inspect_bios(base.image.bytes);
        digest = sha256(base.image.bytes);
    }
    const Json scaffold = offsets ? plan_scaffold(gpu, base.image.bytes, definitions) : Json::object();
    if (offsets) receipt[kScaffoldChanges] = scaffold_changes(scaffold);
    receipt["plan"] =
        offsets           ? scaffold_patches(scaffold)
        : changes.empty() ? Json{{"baseline_sha256", digest}, {"expected_sha256", digest}, {"patches", Json::array()}}
                          : plan_bios_edit(base.image.bytes, changes);
    receipt["verify_bios"] = verify_bios;
    receipt["architecture"] = binding(gpu).at("architecture");
    receipt["before_image_sha256"] = digest;
    receipt["after_image_sha256"] = receipt["plan"]["expected_sha256"];

    for (const Entry& entry : kFamilies) {
        const Family& family = *entry.family;
        receipt[family.contracts] = &family == &voltage_scaffold_family ? scaffold
                                    : changes.empty()                   ? Json::object()
                                                                        : family.plan(gpu, base.image, changes);
        if (entry.version) receipt[version_member(family)] = entry.version;
        check_separate(receipt, family, receipt[family.contracts]);
    }
    const ClockScope scope = clock_bios_scope(base.image.inspection, changes);
    receipt["clock_bios_table_version"] = scope.table_version;
    receipt["clock_bios_changes"] = scope.changes;
    receipt["voltage_replay_contract_version"] = 1;
    receipt["voltage_replay_contracts"] =
        prepare_replay(gpu, target.slot, offsets ? scaffold : receipt[voltage_ceiling_family.contracts],
                       receipt[voltage_rel_family.contracts]);
    receipt["voltage_startup_contract_version"] = 1;
    receipt["voltage_startup_contracts"] = plan_startup(gpu, receipt["startup_changes"]);
    for (const char* voltage : {voltage_ceiling_family.contracts, voltage_rel_family.contracts,
                                voltage_floor_family.contracts, "voltage_startup_contracts"})
        if (!empty(receipt[voltage])) {
            require_zero_offsets(gpu, host, target);
            break;
        }

    for (const std::string& name : compose_names(receipt, before)) {
        try {
            base.current.values[name] = read_observation(gpu, name, receipt);
        } catch (const Error& error) {
            base.current.values[name + "_error"] = error.what();
        }
    }
    const Json& named = receipt["named_changes"];
    receipt["model_contracts"] = receipt["model_peer_contracts"] = Json::object();
    if (!named.empty()) {
        const Json& vfe = seen(base.current, kModelInputs);
        for (const auto& change : named.items())
            receipt["model_contracts"][change.key()] = model_input(vfe, change.key());
        if (selects_iddq(named)) receipt["model_peer_contracts"] = model_input_contract(vfe, named);
    }
    for (const RegistryFlagGroup* flags : kFlagGroups) {
        const Json& selected = receipt[flags->changes];
        receipt[flags->contracts] =
            selected.empty() ? Json::object() : flags->contract(selected, seen(base.current, flags->observation));
    }
    receipt["before"] = before;
    receipt["after"] = compose(receipt, base);
    require(receipt["after"] != before, "The selected settings already match the registry");

    const Json parent = active_receipt(host, target);
    require(parent.is_null() || (member(parent, "state") == "active" && member(parent, "after") == before),
            "Registry differs from Druta's last saved state; inspect and restore before composing changes");
    receipt["parent"] = member(parent, "path");
    check_contracts(receipt, target, false);
    if (offsets) scaffold_profile(receipt);  // the live controls could read it

    host.save(path, receipt);
    if (verify_bios) {  // the exact original, beside the receipt
        std::ofstream backup(std::filesystem::path(path).replace_extension(".rom"), std::ios::binary);
        backup.write(reinterpret_cast<const char*>(base.image.bytes.data()),
                     static_cast<std::streamsize>(base.image.bytes.size()));
        backup.close();
        require(!backup.fail(), "The original BIOS image could not be saved");
    }
    return receipt;
}

std::string writer_conflict(Host& host, const Target& target) {
    const std::string other = other_override(host, target);
    return other.empty() ? "" : override_conflict(other, false);
}
std::string order_conflict(const Json& receipt, bool restore, Host& host) {
    const Target target = target_of(receipt);
    if (!restore) return writer_conflict(host, target);
    const Json current = host.registry(target);
    return gap_conflict(host, target, current, undo(receipt.at("before"), receipt.at("after"), current));
}

Json execute(Json receipt, bool restore, Host& host) { return Execution(std::move(receipt), restore, host).run(); }

// ---- receipts on disk ------------------------------------------------------------------------------------

std::string new_id() {
    std::random_device random;
    char text[33];
    std::snprintf(text, sizeof(text), "%08x%08x%08x%08x", random(), random(), random(), random());
    return text;
}
bool is_id(const std::string& text) {
    return text.size() == 32 && text.find_first_not_of("0123456789abcdef") == std::string::npos;
}

Json load_receipt(Host& host, const std::filesystem::path& given) {
    const auto path = std::filesystem::absolute(given).lexically_normal();
    std::error_code error;
    require(path.extension() == ".json" && is_id(path.stem().u8string()) &&
                std::filesystem::equivalent(path.parent_path(), host.directory(), error) && !error,
            "Invalid override receipt path");
    Json receipt = read_profile(path.wstring(), kReceiptBytes);
    require(same(member(receipt, "schema"), 1) && member(receipt, "id") == path.stem().u8string(),
            "Invalid override receipt");
    receipt["path"] = path.u8string();
    return receipt;
}

namespace {
Json pointed(Host& host, const std::filesystem::path& pointer) {
    std::error_code error;
    const bool found = std::filesystem::exists(pointer, error);
    require(!error, "Druta's saved registry state could not be read", Fault::transient);
    if (!found) return nullptr;
    const Json document = read_profile(pointer.wstring());
    const Json& receipt = member(document, "receipt");
    if (receipt.is_null()) return nullptr;
    require(receipt.is_string(), "Druta's saved registry state is malformed");
    return load_receipt(host, std::filesystem::u8path(receipt.get<std::string>()));
}

// Whether these registry values hold something that the receipt wrote.
bool holds_edit(const Json& receipt, const Json& current) {
    const Json &before = receipt.at("before"), &after = receipt.at("after");
    for (const auto& item : after.items()) {
        const Json& value = entry_of(after, item.key());
        if (value != entry_of(before, item.key()) && value == entry_of(current, item.key())) return true;
    }
    return false;
}
// Saved for the slot the GPU was in; the bus numbers change when other devices are added.
void move_slot(Json& value, const std::string& from, const std::string& to) {
    if (value.is_object() && value.contains("slot") && value["slot"] == from) value["slot"] = to;
    if (value.is_structured())
        for (Json& child : value) move_slot(child, from, to);
}
}  // namespace

Json active_receipt(Host& host, const Target& target) {
    Json receipt = pointed(host, active_path(host, target));
    if (receipt.is_null()) return receipt;
    const Target saved = target_of(receipt);
    if (fold(saved.driver_key) != fold(target.driver_key)) {
        // A clean driver installation gave the GPU another key. When that holds nothing of the
        // edits, they are gone and there is nothing left to undo.
        const Json current = host.registry(target);
        std::vector<Json> chain{receipt};
        while (member(chain.back(), "parent").is_string())
            chain.push_back(load_receipt(host, std::filesystem::u8path(chain.back()["parent"].get<std::string>())));
        for (const Json& one : chain)
            if (holds_edit(one, current)) return receipt;
        for (const Json& one : chain)
            if (!group(one, kScaffoldChanges).empty()) remove_scaffold_profile(host, one);
        host.save(active_path(host, target), {{"receipt", nullptr}});
        return nullptr;
    }
    if (saved.slot != target.slot) {
        // The edits below come first: the active one names the slot that is still to be left.
        std::vector<Json> chain{receipt};
        while (member(chain.back(), "parent").is_string())
            chain.push_back(load_receipt(host, std::filesystem::u8path(chain.back()["parent"].get<std::string>())));
        for (auto one = chain.rbegin(); one != chain.rend(); ++one) {
            const Json old = *one;
            const std::string left = target_of(old).slot;
            if (left == target.slot) continue;
            move_slot(*one, left, target.slot);
            if (!group(*one, kScaffoldChanges).empty() && remove_scaffold_profile(host, old).empty() &&
                !std::filesystem::exists(scaffold_profile_path(host, target.slot)))
                host.save(scaffold_profile_path(host, target.slot), scaffold_profile(*one));
            host.save((*one)["path"].get<std::string>(), *one);
        }
        receipt = chain.front();
    }
    return receipt;
}

Json recovery_receipt(Host& host, const std::string& slot) {
    if (const auto now = host.present(slot)) return active_receipt(host, *now);
    Json found;
    std::string unreadable;
    std::error_code error;
    for (const auto& file : std::filesystem::directory_iterator(host.directory(), error)) {
        const std::string name = file.path().filename().u8string();
        if (name.rfind("active-", 0) != 0 || file.path().extension() != ".json") continue;
        Json receipt;
        try {
            receipt = pointed(host, file.path());
            if (receipt.is_null() || target_of(receipt).slot != slot) continue;
        } catch (const std::exception& problem) {  // perhaps of another GPU
            if (unreadable.empty()) unreadable = readable(problem);
            continue;
        }
        host.registry(target_of(receipt));  // Windows still maps that device to that driver key
        require(found.is_null(), "Multiple saved targets share this PCI slot; inspect recovery receipts");
        found = std::move(receipt);
    }
    require(!error, "Druta's saved registry states could not be listed", Fault::transient);
    if (found.is_null() && !unreadable.empty()) fail(unreadable);
    return found;
}

}  // namespace druta::ui::overrides
