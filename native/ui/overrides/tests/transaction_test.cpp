// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// prepare() and execute() against a simulated machine.
#include "machine.h"
#include "power_relationships.h"

using namespace druta::ui::overrides;
using namespace druta::ui::overrides::fixture;

TEST(transaction_applies_and_restores_one_edit_of_every_group) {
    Machine machine;
    const Original original(machine);
    Json edit = kPowerEdit;
    edit["clock_vf_changes"] = {{"clock_vf.monotonicity", false}};
    edit["named_changes"] = {{kSpeedo, 2100}};
    const Json receipt = prepare(machine.card.gpu, edit, machine);
    CHECK(original.in(machine, true));
    CHECK_EQ(receipt["state"], "prepared");
    CHECK_EQ(receipt["uuid"], "GPU-aaaa");
    std::ifstream backup(path_of(receipt).replace_extension(".rom"), std::ios::binary);
    CHECK(Bytes(std::istreambuf_iterator<char>(backup), {}) == machine.bios);

    machine.quiet();
    const Json applied = machine.run(load_receipt(machine, path_of(receipt)));
    CHECK_EQ(applied["state"], "active");
    CHECK_EQ(applied["ok"], true);
    CHECK_EQ(applied["message"], "Registry overrides active; exact running BIOS image verified; "
                                 "selected driver readbacks verified");
    CHECK_EQ(applied["runtime_verified_fields"], (Json{"power.2.maximum", kSpeedo, "clock_vf.monotonicity"}));
    CHECK_EQ(machine.maximum(), 500000);
    CHECK_EQ(machine.flags[0xA], 0);
    CHECK_EQ(machine.count("write"), 1u);
    CHECK_EQ(machine.count("restart"), 1u);
    CHECK_EQ(machine.count("replay"), 0u);  // no voltage setting is part of this edit
    CHECK_EQ(machine.values.size(), 4u);
    // The undo is on disk and findable before the first registry write.
    const std::vector<std::string> start(machine.log.begin() + 1, machine.log.begin() + 5);
    CHECK_EQ(start, (std::vector<std::string>{"registry", "save", "point", "write"}));

    const Json active = active_receipt(machine, machine.target);
    CHECK(active == applied);
    CHECK_EQ(refusal([&] { prepare(machine.card.gpu, edit, machine); }),
             "The selected settings already match the registry");
    const Json restored = machine.run(active, true);
    CHECK_EQ(restored["state"], "restored");
    CHECK(original.in(machine, false));
    CHECK(active_receipt(machine, machine.target).is_null());
}

TEST(transaction_stacks_edits_and_undoes_them_in_order) {
    Machine machine;
    const Original original(machine);
    const Json first = machine.apply(kPowerEdit), second = machine.apply(power(520));
    const Json third = machine.apply({{"clock_vf_changes", {{"clock_vf.smoothening", false}}}});
    CHECK_EQ(first["parent"], nullptr);
    CHECK_EQ(second["parent"], first["path"]);
    CHECK_EQ(third["parent"], second["path"]);
    CHECK(third["verify_bios"] == true);  // earlier BIOS records are still in effect
    CHECK_EQ(machine.values.size(), 4u);  // the later record is appended, never merged into the first
    const int maxima[] = {520000, 500000, 450000};
    for (const int maximum : maxima) {
        CHECK_EQ(state_of(machine.run(active_receipt(machine, machine.target), true)), "restored");
        CHECK_EQ(machine.maximum(), maximum);
    }
    CHECK(original.in(machine, false) && active_receipt(machine, machine.target).is_null());
}

TEST(crash_anywhere_keeps_the_original_settings) {
    Machine machine;
    interrupt_everywhere(machine, kPowerEdit, false);
}
TEST(crash_anywhere_keeps_the_voltage_requests) {
    Machine machine;
    interrupt_everywhere(machine, kStartupEdit, true);
}

TEST(transaction_without_disk_space_keeps_the_original_settings) {
    for (const Json& edit : {kPowerEdit, kStartupEdit}) {
        Machine machine;
        const Original original(machine);
        const Json receipt = prepare(machine.card.gpu, edit, machine);
        machine.quiet();
        machine.run(receipt);
        const std::vector<std::string> calls = machine.log;
        check_recovery(machine, original, edit == kStartupEdit, "the whole run");
        for (int at = 1; at <= static_cast<int>(calls.size()); ++at) {
            const std::string& call = calls[static_cast<std::size_t>(at) - 1];
            if (call != "save" && call != "point") continue;
            machine.quiet();
            machine.stop.at = at;
            machine.stop.disk_full = true;
            const Json result = machine.run(receipt);
            CHECK_EQ(result["ok"], false);
            CHECK(machine.values == original.values);
            CHECK(result["journal_errors"].is_array());
            check_recovery(machine, original, edit == kStartupEdit, "a full disk at " + std::to_string(at));
        }
    }
}

TEST(crash_during_a_rollback) {
    Machine machine;
    const Original original(machine);
    const Json receipt = prepare(machine.card.gpu, kPowerEdit, machine);
    machine.quiet();
    machine.run(receipt);
    const std::vector<std::string> calls = machine.log;
    check_recovery(machine, original, false, "the whole run");
    for (Break stop : interruptions(calls)) {
        if (stop.crash) continue;
        for (stop.crash_at = stop.at + 1;; ++stop.crash_at) {
            machine.quiet();
            machine.stop = stop;
            bool crashed = false;
            try {
                machine.run(receipt);
            } catch (const Crash&) {
                crashed = true;
            }
            check_recovery(machine, original, false,
                           describe(stop, calls) + ", then a crash at call " + std::to_string(stop.crash_at));
            if (!crashed) break;
        }
    }
}

TEST(crash_during_a_restore_never_brings_the_override_back) {
    Machine machine;
    interrupt_restore(machine, kPowerEdit, false);
}

TEST(transaction_reports_why_an_apply_was_undone) {
    Machine machine;
    const Original original(machine);
    const auto attempt = [&](const std::function<void()>& arrange) {
        const Json receipt = prepare(machine.card.gpu, kPowerEdit, machine);
        machine.quiet();
        arrange();
        const Json result = machine.run(receipt);
        CHECK_EQ(result["ok"], false);
        CHECK(machine.values == original.values);
        CHECK(load_receipt(machine, path_of(result)) == result);
        machine.loads = [](Bytes image) { return image; };
        machine.on_restart = [] {};
        machine.outcome = {true, false, "Restart completed"};
        machine.driver.policies[3].channel = 0;
        return result;
    };
    // A driver that loads something else is only believed about the image it runs.
    Json result = attempt([&] {
        machine.loads = [&](Bytes image) {
            if (image != machine.bios) image[policy_at(5) + 13] ^= 1;
            return image;
        };
    });
    CHECK_EQ(result["message"], "The driver did not load exactly the expected BIOS image; "
                                "previous registry and running image restored");
    CHECK_EQ(result["state"], "rolled-back");
    CHECK_EQ(machine.count("restart"), 2u);

    result = attempt([&] { machine.on_restart = [&] { machine.driver.policies[3].channel ^= 1; }; });
    CHECK(contains(result["message"], "unselected policy 3 metadata changed"));

    // The rollback is held to the same checks: the edited image is still loaded, then another driver state.
    result = attempt([&] {
        machine.on_restart = [&] {
            if (machine.count("restart") == 1) machine.outcome = {false, false, "The restart was refused"};
            else machine.outcome = {true, false, "Restart completed"}, machine.loads = [edited = machine.running](Bytes) {
                Bytes image = edited;
                put32(image, policy_at(2) + 21, 500000);
                return image;
            };
        };
    });
    CHECK(contains(result["message"], "recovery required: Rollback image differs from the captured original"));
    CHECK_EQ(result["state"], "recovery-required");
    CHECK(machine.values == original.values);
    check_recovery(machine, original, false, "a rollback to another image");
    result = attempt([&] {
        machine.on_restart = [&] {
            if (machine.count("restart") == 1) machine.outcome = {false, false, "The restart was refused"};
            else machine.outcome = {true, false, "Restart completed"}, machine.driver.policies[3].channel ^= 1;
        };
    });
    CHECK(contains(result["message"], "The restart was refused; recovery required: "));
    CHECK(contains(result["message"], "unselected policy 3 metadata changed"));
    CHECK_EQ(result["state"], "recovery-required");
    check_recovery(machine, original, false, "a rollback to another driver state");

    // Windows wants a reboot: the registry is original again, and no second restart is tried.
    result = attempt([&] { machine.outcome = {false, true, "Windows requested a reboot"}; });
    CHECK_EQ(result["message"], "Windows requested a reboot; recovery required: Registry restored; "
                                "Windows requested reboot, which was not performed");
    CHECK_EQ(result["state"], "recovery-required");
    CHECK_EQ(result["reboot_required"], true);
    CHECK_EQ(machine.count("restart"), 1u);
    CHECK_EQ(machine.count("observe"), 1u);
    check_recovery(machine, original, false, "a requested reboot");

    result = attempt([&] { machine.outcome = {false, false, "The restart was refused"}; });
    CHECK_EQ(result["state"], "recovery-required");
    CHECK_EQ(machine.count("restart"), 2u);
    CHECK(!recovery_receipt(machine, kSlot).is_null());
    check_recovery(machine, original, false, "a refused restart");
    CHECK(original.in(machine, false));
}

TEST(transaction_repeats_reads_within_a_bound) {
    Machine machine;
    const Original original(machine);
    const auto attempt = [&](int unreadable, const char* state) {
        const Json receipt = prepare(machine.card.gpu, kPowerEdit, machine);
        machine.quiet();
        machine.on_restart = [&, unreadable] { machine.unreadable = unreadable; };
        const Json result = machine.run(receipt);
        machine.on_restart = [] {};
        CHECK_EQ(result["state"], state);
        return result;
    };
    attempt(7, "active");
    CHECK_EQ(machine.pauses, 7);
    CHECK_EQ(machine.count("restart"), 1u);
    check_recovery(machine, original, false, "slow reads");

    const Json result = attempt(1000, "recovery-required");
    CHECK(contains(result["message"], "Fresh driver read failed: The driver is still starting; recovery required"));
    CHECK_EQ(machine.count("restart"), 2u);
    CHECK_EQ(machine.count("observe"), 17u);
    CHECK(machine.values == original.values);
    check_recovery(machine, original, false, "no reads at all");

    // One observation of the snapshot is late. The others are read again with it.
    const Json receipt = prepare(machine.card.gpu, {{"named_changes", {{kSpeedo, 2100}}}}, machine);
    void* const variables = machine.card.nvapi[0x5D387298];
    machine.quiet();
    machine.on_restart = [&] {
        machine.card.nvapi[0x5D387298] = fake::bind<int(void*, void*)>([](void*, void*) { return -1; });
    };
    machine.on_observe = [&] {
        if (machine.pauses == 3) machine.card.nvapi[0x5D387298] = variables;
    };
    CHECK_EQ(state_of(machine.run(receipt)), "active");
    CHECK_EQ(machine.pauses, 3);
}

TEST(transaction_keeps_outside_registry_changes_and_refuses_conflicts) {
    Machine machine;
    const Json original = machine.values, other = dword(7);
    const Json active = machine.apply(kPowerEdit);
    machine.values["RmPerfLimitsOverride"] = other;  // set by another program meanwhile
    CHECK_EQ(state_of(machine.run(active, true)), "restored");
    Json expected = original;
    expected["RmPerfLimitsOverride"] = other;
    CHECK(machine.values == expected);
    machine.values = original;

    // The record was replaced: whose bytes would the undo remove?
    const Json again = machine.apply(kPowerEdit);
    machine.values[kRecord]["value"] = "00";
    const Json conflict = machine.values;
    machine.quiet();
    const Json refused = machine.run(again, true);
    CHECK_EQ(refused["ok"], false);
    CHECK(machine.values == conflict);
    CHECK_EQ(machine.count("write"), 0u);
    CHECK_EQ(machine.count("restart"), 0u);
    machine.values = again["after"];
    CHECK_EQ(state_of(machine.run(again, true)), "restored");

    // Between the comparison and the write, and between the write and the rollback.
    const Json receipt = prepare(machine.card.gpu, kPowerEdit, machine);
    machine.quiet();
    machine.on_write = [&] {
        if (machine.count("write") == 0) machine.values["RmPerfLimitsOverride"] = other;
    };
    CHECK_EQ(state_of(machine.run(receipt)), "rolled-back");
    CHECK(machine.values == expected && !machine.count("restart"));  // the driver never saw the edit
    machine.on_write = [] {};
    machine.values = original;
    machine.quiet();
    machine.outcome = {false, false, "The restart was refused"};
    machine.on_restart = [&] {
        if (machine.count("restart") == 1) machine.values[kRecord]["value"] = "00";
    };
    const Json stuck = machine.run(receipt);
    CHECK_EQ(stuck["state"], "recovery-required");
    CHECK_EQ(machine.values[kRecord]["value"], "00");
    CHECK_EQ(machine.count("write"), 1u);
    CHECK(recovery_receipt(machine, kSlot)["path"] == receipt["path"]);
}

TEST(transaction_refuses_an_altered_or_used_receipt_before_any_write) {
    Machine machine;
    const Original original(machine);
    Json edit = kPowerEdit;
    edit["clock_vf_changes"] = {{"clock_vf.monotonicity", false}};
    edit["named_changes"] = {{kSpeedo, 2100}};
    const Json receipt = prepare(machine.card.gpu, edit, machine);
    const auto refused = [&](const std::string& what, const Json& altered) {
        machine.quiet();
        const Json result = machine.run(altered);
        const std::string state = altered.value("state", "");
        if (!CHECK(result["ok"] == false && result["state"] == (state.empty() || state == "prepared" ? "failed" : state) &&
                   !machine.count("write") &&
                   !machine.count("restart") && !machine.count("replay") && original.in(machine, true)))
            std::printf("  altered %s: %s\n", what.c_str(), result["message"].dump().c_str());
        machine.quiet();
        std::filesystem::remove(path_of(altered));
    };
    for (const char* state : {"active", "restored", "rolled-back", "failed", "recovery-required"}) {
        Json used = receipt;
        used["state"] = state;
        refused(state, used);
    }
    const std::pair<const char*, Json> alterations[] = {
        {"/changes/power.2.maximum", 510000},
        {"/changes/power.3.maximum", 510000},
        {"/changes/clock.0.maximum", 1},
        {"/changes", Json::object()},
        {"/clock_vf_changes/clock_vf.monotonicity", true},
        {"/clock_vf_changes/clock_vf.smoothening", false},
        {"/clock_vf_contracts", Json::object()},
        {"/clock_vf_contracts/clock_vf.monotonicity/after", true},
        {"/named_changes/RMHwSpeedoOverride", 2150},
        {"/model_contracts", Json::object()},
        {"/model_contracts/RMHwSpeedoOverride/label", "Other"},
        {"/policy_contracts", Json::object()},
        {"/policy_contracts/power.2.maximum/before_bounds/maximum", 460000},
        {"/policy_contracts/power.2.maximum/after_bounds/default", 360001},
        {"/policy_contracts/power.2.maximum/schema", 3},
        {"/clock_bios_contract_version", 2},
        {"/fan_stop_contract_version", 2},
        {"/lpwr_contract_version", 7},
        {"/voltage_startup_contracts", {{"schema", 1}}},
        {"/voltage_replay_contracts", {{"schema", 1}, {"before", Json::object()}}},
        {"/startup_changes", {{kStartupField, true}}},
        {"/pstate_changes", {{"pstates.all_editable", true}}},
        {"/plan/patches", Json::array()},
        {"/plan/patches/0/after", "0000"},
        {"/plan/patches/0/offset", 14618},
        {"/plan/baseline_sha256", std::string(64, '0')},
        {"/plan/expected_sha256", std::string(64, '0')},
        {"/before", Json::object()},
        {"/before/EnableGpuFirmware/value", 0x11},
        {"/after", Json::object()},
        {"/after/romOverride00/value", "00"},
        {"/after/EnableGpuFirmware/value", 0x11},
        {"/before_image_sha256", std::string(64, '0')},
        {"/after_image_sha256", std::string(64, '0')},
        {"/verify_bios", false},
        {"/target/slot", "0000:02:00.0"},
        {"/target/driver_key", "SYSTEM\\Class\\0002"},
        {"/target/instance_id", machine.target.instance_id + "2"},
        {"/firmware_selector_policy", "legacy-enable"},
    };
    for (const auto& [where, value] : alterations) {
        Json altered = receipt;
        altered[Json::json_pointer(where)] = value;
        if (altered != receipt) refused(where, altered);
        else CHECK_EQ(where, "nothing altered");
    }
    CHECK_EQ(state_of(machine.run(receipt)), "active");
}

TEST(transaction_writes_nothing_when_the_preview_is_out_of_date) {
    Machine machine;
    const Json receipt = prepare(machine.card.gpu, kPowerEdit, machine);
    const auto refused = [&](const char* message, const std::function<void()>& change) {
        const Json values = machine.values;
        const Bytes running = machine.running;
        machine.quiet();
        change();
        const Json present = machine.values, result = machine.run(receipt);
        if (!CHECK(contains(result["message"], message))) std::printf("  %s\n", result["message"].dump().c_str());
        CHECK_EQ(result["state"], "failed");
        CHECK(machine.values == present && machine.count("write") + machine.count("restart") == 0);
        CHECK(active_receipt(machine, machine.target).is_null());
        machine.values = values;
        machine.running = running;
        machine.target.slot = kSlot;
        machine.driver.policies[2].maximum = 450000;
    };
    refused("The running BIOS changed after the preview", [&] { machine.running[policy_at(5) + 13] ^= 1; });
    refused("power.2.maximum", [&] { machine.driver.policies[2].maximum = 460000; });
    refused("Registry settings differ from the saved transaction",
            [&] { machine.values["RmPerfLimitsOverride"] = dword(1); });
    refused("Selected GPU or its driver registry mapping changed", [&] { machine.target.slot = "0000:02:00.0"; });
    refused("Fresh driver read failed", [&] { machine.unreadable = 8; });
    CHECK_EQ(state_of(machine.run(receipt)), "active");
}

TEST(transaction_refuses_settings_waiting_in_the_registry) {
    Machine machine;
    const Json original = machine.values, active = machine.apply(kPowerEdit);
    const Json record = machine.values[kRecord];
    CHECK_EQ(state_of(machine.run(active, true)), "restored");
    const std::size_t files = static_cast<std::size_t>(
        std::distance(std::filesystem::directory_iterator(machine.directory()), std::filesystem::directory_iterator()));
    const auto refused = [&](const char* name, const Json& value, const Json& edit) {
        machine.values = original;
        machine.values[name] = value;  // written by something else, not loaded yet
        CHECK(refusal([&] { prepare(machine.card.gpu, edit, machine); }) != "accepted");
    };
    const Json flag{{"clock_vf_changes", {{"clock_vf.smoothening", false}}}};
    for (const Json& edit : {power(510), flag}) {
        refused(kRecord, record, edit);
        refused("romOverride01", record, edit);
        refused("vbios", {{"type", kBinary}, {"value", "55aa"}}, edit);
        refused(kFlags, dword(3), edit);
        refused(kSpeedo, dword(2100), edit);
    }
    machine.values = original;
    CHECK_EQ(refusal([&] { prepare(machine.card.gpu, Json::object(), machine); }), "No changes selected");
    // A startup adjustment stands alone, and a refused preview leaves no receipt.
    Json both = kPowerEdit;
    both["startup_changes"] = kStartupEdit["startup_changes"];
    CHECK(contains(refusal([&] { prepare(machine.card.gpu, both, machine); }), "separately"));
    both = kCeiling;
    both["clock_vf_changes"] = flag["clock_vf_changes"];
    CHECK(contains(refusal([&] { prepare(machine.card.gpu, both, machine); }), "separately"));
    CHECK_EQ(static_cast<std::size_t>(std::distance(std::filesystem::directory_iterator(machine.directory()),
                                                    std::filesystem::directory_iterator())), files);

    // Druta's own state and the registry disagree: something else removed the edit.
    machine.apply(kPowerEdit);
    machine.values = original;
    machine.boot();
    CHECK(contains(refusal([&] { prepare(machine.card.gpu, power(520), machine); }), "last saved state"));
}

TEST(transaction_sends_the_voltage_requests_once_per_phase) {
    for (const Json& edit : {kCeiling, kStartupEdit}) {
        Machine machine;
        const Original original(machine);
        const Json receipt = prepare(machine.card.gpu, edit, machine);
        CHECK(Json(receipt).dump().size() < kReceiptBytes / 2);
        machine.quiet();
        const Json active = machine.run(receipt);
        CHECK_EQ(active["state"], "active");
        CHECK_EQ(machine.count("replay"), 1u);
        CHECK_EQ(machine.voltage.sets.size(), 1u);
        CHECK_EQ(machine.voltage.boost, original.boost);
        auto expected = original.offsets;
        if (edit == kStartupEdit) expected[1][0] -= 50000;  // the adjustment on top of the user's request
        CHECK(machine.voltage.offsets == expected);
        CHECK_EQ(state_of(machine.run(active, true)), "restored");
        CHECK_EQ(machine.voltage.sets.size(), 2u);
        CHECK(original.in(machine, true));

        // The send fails: undone, with one send of the original requests after the second restart.
        machine.quiet();
        machine.voltage.sets.clear();
        machine.voltage.on_set = [&](const std::uint8_t* packet) {
            return machine.voltage.sets.size() == 1 ? -5 : machine.voltage.accept(packet);
        };
        Json failed = machine.run(receipt);
        CHECK_EQ(failed["state"], "rolled-back");
        CHECK_EQ(machine.voltage.sets.size(), 2u);
        CHECK_EQ(machine.count("restart"), 2u);
        CHECK(original.in(machine, true));

        // It fails for good: two attempts, the registry is original, and the undo stays available.
        machine.quiet();
        machine.voltage.sets.clear();
        machine.voltage.on_set = [](const std::uint8_t*) { return -5; };
        failed = machine.run(receipt);
        CHECK_EQ(failed["state"], "recovery-required");
        CHECK_EQ(machine.voltage.sets.size(), 2u);
        CHECK(machine.values == original.values);
        machine.voltage.on_set = [&](const std::uint8_t* packet) { return machine.voltage.accept(packet); };
        check_recovery(machine, original, true, "a failed send");

        // Another image is running than the one verified: nothing is sent.
        machine.quiet();
        machine.voltage.sets.clear();
        machine.loads = [&](Bytes image) {
            if (machine.values != original.values) image[policy_at(5) + 13] ^= 1;
            return image;
        };
        CHECK_EQ(state_of(machine.run(receipt)), "rolled-back");
        CHECK_EQ(machine.voltage.sets.size(), 1u);
        CHECK(original.in(machine, true));
        machine.loads = [](Bytes image) { return image; };

        // The answer names other requests, or another image runs afterwards.
        const auto answered = [&](const char* message, const std::function<void(Json&)>& change) {
            machine.quiet();
            machine.on_replay = [&](Json answer) {
                if (machine.count("replay") == 1) change(answer);
                return answer;
            };
            const Json result = machine.run(receipt);
            machine.on_replay = [](Json answer) { return answer; };
            CHECK_EQ(result["state"], "rolled-back");
            CHECK(contains(result["message"], message));
            CHECK_EQ(machine.count("replay"), 2u);
            CHECK(original.in(machine, true));
        };
        answered("did not preserve", [](Json& answer) { answer["after"]["boost_percent"] = 21; });
        answered("did not preserve", [](Json& answer) { answer["verified"] = false; });
        answered("Running BIOS changed after voltage replay", [&](Json&) { machine.running.back() ^= 1; });

        // The user moved a slider after the preview.
        machine.quiet();
        machine.voltage.offsets[0][0] += 1000;
        failed = machine.run(receipt);
        CHECK_EQ(failed["state"], "failed");
        CHECK_EQ(failed["message"], "Voltage requests changed after the preview");
        CHECK_EQ(machine.count("write"), 0u);
    }

    // The driver ignored the startup setting. Sending requests that include it would only look like success.
    Machine machine;
    const Original original(machine);
    const Json receipt = prepare(machine.card.gpu, kStartupEdit, machine);
    machine.quiet();
    machine.on_observe = [&] {
        if (machine.count("restart") == 1 && !machine.count("replay")) machine.voltage.offsets[1][0] = 0;
    };
    CHECK_EQ(state_of(machine.run(receipt)), "rolled-back");
    CHECK_EQ(machine.count("replay"), 1u);  // of the original requests
    CHECK(original.in(machine, true));
}

TEST(transaction_refuses_altered_voltage_receipts) {
    const auto refused = [](const Json& edit, std::initializer_list<std::pair<const char*, Json>> alterations) {
        Machine machine;
        const Original original(machine);
        const Json receipt = prepare(machine.card.gpu, edit, machine);
        for (const auto& [where, value] : alterations) {
            Json altered = receipt;
            altered[Json::json_pointer(where)] = value;
            CHECK(altered != receipt);
            machine.quiet();
            const Json result = machine.run(altered);
            if (!CHECK(result["state"] == "failed" && !machine.count("write") && !machine.count("replay") &&
                       original.in(machine, true)))
                std::printf("  altered %s: %s\n", where, result["message"].dump().c_str());
        }
    };
    const Json none = Json::object();
    refused(kCeiling, {{"/voltage_replay_contracts", none},
                       {"/voltage_replay_contracts/before/boost_percent", 30},
                       {"/voltage_replay_contracts/before/policy", none},
                       {"/voltage_replay_contract_version", 2},
                       {"/voltage_ceiling_contracts", none},
                       {"/voltage_ceiling_contracts/before/boost_percent", 30},
                       {"/voltage_ceiling_contract_version", nullptr},
                       {"/clock_vf_changes", {{"clock_vf.monotonicity", false}}},
                       {"/verify_bios", false}});
    refused(kStartupEdit, {{"/voltage_startup_contracts", none},
                           {"/voltage_startup_contracts/after_requests/boost_percent", 30},
                           {"/voltage_startup_contracts/before/requests/boost_percent", 30},
                           {"/voltage_startup_contract_version", 0},
                           {"/startup_changes/rail_rel_adjustment", false},
                           {"/verify_bios", false}});
}

TEST(transaction_undo_is_bound_to_the_gpu_of_every_contract) {
    Machine machine;
    const Json active = machine.apply({{"clock_vf_changes", {{"clock_vf.smoothening", false}}}});
    const std::function<int(Json&)> move = [&](Json& value) {
        int moved = 0;
        if (value.is_object() && value.contains("slot")) value["slot"] = "0000:02:00.0", ++moved;
        if (value.is_structured())
            for (Json& child : value) moved += move(child);
        return moved;
    };
    Json altered = active;
    CHECK(move(altered["clock_vf_contracts"]) > 0);
    const Json present = machine.values;
    machine.quiet();
    CHECK_EQ(state_of(machine.run(altered, true)), "active");
    CHECK(machine.values == present && !machine.count("write") && !machine.count("restart"));
    CHECK_EQ(state_of(machine.run(active, true)), "restored");
}

TEST(transaction_undo_after_the_pc_changed) {
    // A clean driver installation: another key without the records.
    {
        Machine machine;
        machine.apply(kPowerEdit);
        machine.apply({{"clock_vf_changes", {{"clock_vf.smoothening", false}}}});
        const Json with_records = machine.values;
        machine.target.driver_key.back() = '7';
        CHECK(!active_receipt(machine, machine.target).is_null());  // the records came along
        machine.values = Json::object();
        machine.boot();
        CHECK(active_receipt(machine, machine.target).is_null() && recovery_receipt(machine, kSlot).is_null());
        CHECK_EQ(state_of(machine.run(prepare(machine.card.gpu, kPowerEdit, machine))), "active");
    }
    // Another device was added in front of the GPU.
    {
        Machine machine;
        const Original original(machine);
        machine.apply(kPowerEdit);
        const std::string slot = "0000:02:00.0";
        const Target moved{slot, machine.target.instance_id, machine.target.driver_key};
        const Json receipt = active_receipt(machine, moved);
        CHECK(target_of(receipt) == moved && load_receipt(machine, path_of(receipt)) == receipt);
        CHECK(receipt["plan"] == load_receipt(machine, path_of(receipt))["plan"]);
    }
    // Another GPU took the slot; Windows keeps the key of the old one.
    {
        struct Pc : Machine {
            std::optional<Target> present(const std::string&) override { return target; }
        } machine;
        machine.apply(kPowerEdit);
        CHECK(!recovery_receipt(machine, kSlot).is_null());
        machine.target.instance_id.replace(machine.target.instance_id.find("DEV_") + 4, 4, "2C02");
        machine.target.driver_key.back() = '2';
        CHECK(recovery_receipt(machine, kSlot).is_null());
    }
}

TEST(transaction_accepts_a_relocated_firmware_region) {
    Bytes command(0x7C);
    const std::pair<std::size_t, std::uint32_t> words[] = {
        {0, 0x50414D44}, {4, 0x00400003}, {0x0C, 44}, {0x2C, 0x15}, {0x50, 1}, {0x54, 24}, {0x64, 2},
        {0x68, 1}, {0x6C, 20}, {0x70, 0x1FE000}, {0x74, 0x100}, {0x78, 2}};
    for (const auto& [at, value] : words) put32(command, at, value);
    Bytes planned(0x200);
    std::copy(command.begin(), command.end(), planned.begin() + 0x40);
    Bytes running = planned;
    put32(running, 0x40 + 0x70, 0x123456);
    put32(running, 0x40 + 0x78, 1);
    CHECK(druta::ui::frts_relocation_only(planned, running, 6) && !druta::ui::frts_relocation_only(planned, running, 7));
    running[0x1F0] ^= 1;
    CHECK(!druta::ui::frts_relocation_only(planned, running, 6));

    // The driver moves the region at every start that finds an override record.
    Machine machine;
    const std::size_t at = machine.bios.size() - 0x100;
    bool more = false;
    machine.loads = [&](Bytes image) {
        std::copy(command.begin(), command.end(), image.begin() + static_cast<std::ptrdiff_t>(at));
        if (entry_of(machine.values, "romOverride00").is_null()) return image;
        put32(image, at + 0x70, 0x123456);
        put32(image, at + 0x78, 1);
        if (more) image[at + 0x90] ^= 1;
        return image;
    };
    machine.card.set_nvml_architecture(6);
    machine.boot();
    const Original original(machine);
    const Json active = machine.apply(kPowerEdit);
    CHECK(active["loaded_image_sha256"] == sha256(machine.running) &&
          active["loaded_image_sha256"] != active["after_image_sha256"]);
    CHECK_EQ(state_of(machine.run(active, true)), "restored");
    CHECK(machine.running == original.running && machine.values == original.values);
    more = true;  // any other difference is refused as before
    CHECK_EQ(state_of(machine.run(prepare(machine.card.gpu, kPowerEdit, machine))), "rolled-back");
}

TEST(transaction_restore_keeps_an_edit_another_window_added) {
    Machine machine;
    machine.apply({{"clock_vf_changes", {{"clock_vf.monotonicity", false}}}});
    const Json seen = active_receipt(machine, machine.target);  // what this window shows
    machine.apply({{"named_changes", {{kSpeedo, 2100}}}});
    const Json values = machine.values, newer = active_receipt(machine, machine.target);
    CHECK(contains(machine.run(seen, true)["message"].get<std::string>(), "another window"));
    CHECK(machine.values == values && active_receipt(machine, machine.target)["path"] == newer["path"]);
    CHECK(active_receipt(machine, machine.target)["state"] == "active");
    CHECK(machine.run(newer, true)["state"] == "restored");  // newest first, then the one below it
    CHECK(machine.run(active_receipt(machine, machine.target), true)["state"] == "restored");
    CHECK(active_receipt(machine, machine.target).is_null() && machine.values != values);
}

TEST(transaction_receipts_on_disk) {
    Machine machine;
    const Json receipt = machine.apply(kPowerEdit);
    const std::filesystem::path path = path_of(receipt), folder = machine.directory();
    CHECK(load_receipt(machine, folder / "." / path.filename()) == receipt);
    const auto refused = [&](const std::filesystem::path& other) {
        return refusal([&] { load_receipt(machine, other); }) != "accepted";
    };
    const std::string id = receipt["id"], next = new_id();
    CHECK(is_id(id) && !is_id(id + "0") && !is_id(std::string(32, 'G')) && !is_id(std::string(32, 'A')));
    std::filesystem::create_directories(folder / "inner");
    for (const auto& copy : {folder / "inner" / path.filename(), folder / (next + ".json"), folder / (id + ".txt"),
                             folder / "receipt.json", folder.parent_path() / path.filename()})
        std::filesystem::copy_file(path, copy);
    CHECK(refused(folder / "inner" / path.filename()));
    CHECK(refused(folder / (next + ".json")));  // it names another receipt
    CHECK(refused(folder / (id + ".txt")));
    CHECK(refused(folder / "receipt.json"));
    CHECK(refused(folder.parent_path() / path.filename()));
    CHECK(refused(folder / (new_id() + ".json")));
    std::filesystem::remove(folder.parent_path() / path.filename());
    Json changed = receipt;
    changed["schema"] = 2;
    std::ofstream(path, std::ios::binary) << changed.dump();
    CHECK(refused(path));
    std::ofstream(path, std::ios::binary) << receipt.dump();

    // The undo is found by slot. A damaged pointer is an error, never "nothing to undo".
    CHECK(recovery_receipt(machine, kSlot) == receipt);
    CHECK(recovery_receipt(machine, "0000:02:00.0").is_null());
    std::filesystem::path pointer;
    for (const auto& file : std::filesystem::directory_iterator(folder))
        if (file.path().filename().u8string().rfind("active-", 0) == 0) pointer = file.path();
    std::filesystem::copy_file(pointer, folder / "active-other.json");
    CHECK(contains(refusal([&] { recovery_receipt(machine, kSlot); }), "Multiple saved targets"));
    std::ofstream(folder / "active-other.json", std::ios::binary) << "{";
    CHECK(recovery_receipt(machine, kSlot) == receipt);  // the damaged one may be of another GPU
    CHECK(refusal([&] { recovery_receipt(machine, "0000:02:00.0"); }) != "accepted");
    std::filesystem::remove(folder / "active-other.json");
    for (const char* damaged : {"", "{", "{\"receipt\": 5}", "{\"receipt\": \"C:\\\\none.json\"}"}) {
        std::ofstream(pointer, std::ios::binary) << damaged;
        CHECK(refusal([&] { recovery_receipt(machine, kSlot); }) != "accepted");
        CHECK(refusal([&] { prepare(machine.card.gpu, power(520), machine); }) != "accepted");
    }
}
