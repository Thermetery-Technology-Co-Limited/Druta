// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Installing and removing the voltage policy offset definitions on the
// simulated machine, and the file the live offset controls recognise them with.
#include "overrides/voltage_scaffold.h"

#include "machine.h"
#include "voltage_scaffold_receipt.h"

using namespace druta::ui;
using namespace druta::ui::overrides;
using namespace druta::ui::overrides::fixture;

namespace {

const Json kInstall{{"scaffold_changes", "all"}};
constexpr const char *kRel = "voltage.0.REL.offset", *kAlt = "voltage.0.ALT.offset", *kOvOffset = "voltage.0.OV.offset",
                     *kVmin = "voltage.0.VMIN.offset";
using State = ScaffoldStatus::State;

struct Installer : Machine {
    using Machine::Machine;
    std::filesystem::path profile() { return scaffold_profile_path(*this, kSlot); }
    bool has_profile() { return std::filesystem::exists(profile()); }
    Json saved() { return read_profile(profile().wstring(), voltage_scaffold_receipt_max_bytes); }
    void save_profile(const Json& document) { std::ofstream(profile(), std::ios::binary) << document.dump(); }
    // What the live controls find: the offset of every definition the driver has loaded.
    std::map<std::string, std::int64_t> offsets() {
        const Json now = read_observation(card.gpu, "voltage_scaffold", Json::object());
        dc_target bound{};
        bound.size = sizeof(bound);
        dc_error error{};
        error.size = sizeof(error);
        CHECK_EQ(dc_gpu_target_bind(card.gpu, 1, &bound, &error), DC_OK);
        const auto receipt = read_voltage_scaffold_receipt(
            folder.wstring(), bound, {target.slot, target.instance_id, target.driver_key});
        const auto bytes = [](const Json& text) { return unhex(text, text.get<std::string>().size() / 2); };
        const Json& equations = now["voltage"]["equations"];
        const auto found = recognize_installed_voltage_scaffold(
            receipt.original_image, receipt.before, bytes(now["variable_info_hex"]), receipt.requests, running,
            {bound, bytes(equations["info_hex"]), bytes(equations["control_hex"])});
        if (!CHECK(found.ok)) std::printf("  %s\n", found.message.c_str());
        std::map<std::string, std::int64_t> loaded;
        for (const auto& head : found.heads) loaded[name(head)] = head.value_uv;
        return loaded;
    }
    void set_offset(const std::string& key, int uv) {  // a live write, saved as the offset controls do
        Json document = saved();
        for (const Json& head : document["heads"])
            if (head["key"] == key) voltage.constant(head["index"], uv, head["next_index"]);
        document["values"][key] = uv;
        save_profile(document);
    }
    bool has_undo() {
        for (const auto& file : std::filesystem::directory_iterator(directory()))
            if (file.path().filename().u8string().rfind("active-", 0) == 0)
                return member(read_profile(file.path().wstring()), "receipt").is_string();
        return false;
    }
    // Whenever the next start would load the definitions, the file and the undo exist.
    void never_forget() {
        always = [this] {
            if (values.contains(kRecord)) CHECK(has_profile() && has_undo());
        };
    }

private:
    static std::string name(const InstalledVoltageScaffoldHead& head) {
        const char* roles[] = {"REL", "ALT", "OV", "VMIN"};
        return "voltage." + std::to_string(head.rail) + "." + roles[static_cast<int>(head.role)] + ".offset";
    }
};

}  // namespace

TEST(scaffold_is_installed_and_removed) {
    Installer machine;
    const Original original(machine);
    ScaffoldStatus status = scaffold_status(machine.card.gpu, machine);
    CHECK(status.state == State::available);
    CHECK_EQ(status.supported, (std::vector<std::string>{kRel, kAlt, kOvOffset, kVmin}));

    const Json receipt = prepare(machine.card.gpu, kInstall, machine);
    CHECK(original.in(machine, true) && !machine.has_profile());
    CHECK_EQ(receipt["scaffold_changes"], (Json{{kRel, 0}, {kAlt, 0}, {kOvOffset, 0}, {kVmin, 0}}));
    machine.quiet();
    machine.never_forget();
    const Json active = machine.run(load_receipt(machine, path_of(receipt)));
    CHECK_EQ(active["state"], "active");
    CHECK_EQ(active["message"], "Registry overrides active; exact running BIOS image verified; "
                                "selected driver readbacks verified");
    CHECK_EQ(active["runtime_verified_fields"], (Json{kRel, kAlt, kOvOffset, kVmin}));
    CHECK_EQ(machine.count("restart"), 1u);
    CHECK_EQ(machine.count("replay"), 1u);  // the rail requests and the boost came back
    CHECK(machine.voltage.offsets == original.offsets && machine.voltage.boost == original.boost);
    const std::vector<std::string> start(machine.log.begin() + 1, machine.log.begin() + 6);
    CHECK_EQ(start, (std::vector<std::string>{"registry", "save", "point", "profile", "write"}));
    CHECK(machine.offsets() == (std::map<std::string, std::int64_t>{{kRel, 0}, {kAlt, 0}, {kOvOffset, 0}, {kVmin, 0}}));
    status = scaffold_status(machine.card.gpu, machine);
    CHECK(status.state == State::installed && status.receipt == active);

    // Each definition moves its own policy only.
    const auto before = machine.limits();
    machine.set_offset(kOvOffset, -25000);
    machine.set_offset(kVmin, 5000);
    CHECK(machine.limits() == (std::array{before[0], before[1], before[2] - 25000, before[3] + 5000}));
    CHECK_EQ(machine.offsets()[kOvOffset], -25000);

    // The offsets are values of the running driver: the restart ends them, the file goes with the definitions.
    machine.quiet();
    const Json restored = machine.run(active_receipt(machine, machine.target), true);
    CHECK_EQ(restored["state"], "restored");
    CHECK_EQ(restored["message"], "Transaction registry settings restored; exact running BIOS image verified; "
                                  "selected driver readbacks verified");
    CHECK(original.in(machine, true) && !machine.has_profile());
    CHECK(active_receipt(machine, machine.target).is_null());
    CHECK(scaffold_status(machine.card.gpu, machine).state == State::available);
}

TEST(scaffold_offers_what_the_gpu_supports) {
    // Every definition needs an unused equation of its own.
    {
        Installer machine(3);
        const ScaffoldStatus status = scaffold_status(machine.card.gpu, machine);
        CHECK(status.state == State::available);
        CHECK_EQ(status.supported, (std::vector<std::string>{kRel, kAlt, kOvOffset}));
        CHECK_EQ(status.unsupported, (std::vector<std::string>{kVmin}));
        CHECK_EQ(status.message, "Policies that get no offset on this GPU: rail 0 VMIN");
        const Json active = machine.apply(kInstall);
        CHECK_EQ(active["voltage_scaffold_contracts"]["unsupported"], (Json{kVmin}));
        CHECK_EQ(machine.offsets().size(), 3u);
    }
    {
        Installer machine(0);
        const ScaffoldStatus status = scaffold_status(machine.card.gpu, machine);
        CHECK(status.state == State::unavailable);
        CHECK_EQ(status.message, "Not enough canonical inactive equation slots");
        CHECK_EQ(refusal([&] { prepare(machine.card.gpu, kInstall, machine); }), status.message);
    }

    Installer machine;
    const auto refused = [&](const Json& edit, const char* message) {
        const std::string why = refusal([&] { prepare(machine.card.gpu, edit, machine); });
        if (!CHECK(contains(why, message))) std::printf("  %s\n", why.c_str());
        CHECK(std::filesystem::is_empty(machine.directory()));
    };
    refused({{"scaffold_changes", {"voltage.0.VCRIT.offset"}}}, "Unknown voltage offset definition");
    refused({{"scaffold_changes", {{kRel, 0}}}}, "by name");
    refused({{"scaffold_changes", "every"}}, "by name");
    refused({{"scaffold_changes", {kRel, kRel}}}, "twice");
    refused({{"scaffold_changes", {"voltage.1.REL.offset"}}}, "Unknown scaffold rail");
    refused({{"scaffold_changes", Json::array()}}, "No changes selected");
    Json both = kPowerEdit;
    both["scaffold_changes"] = "all";
    refused(both, "separately");
    both = kStartupEdit;
    both["scaffold_changes"] = {kRel};
    refused(both, "separately");

    // A failed read is not a missing capability.
    machine.voltage.control_get_status = -1;
    CHECK(refusal([&] { scaffold_status(machine.card.gpu, machine); }) != "accepted");
    machine.voltage.control_get_status = 0;
    const Json chosen = machine.apply({{"scaffold_changes", {kVmin, kRel}}});
    CHECK_EQ(chosen["voltage_scaffold_contracts"]["requests"], Json::parse(R"([[0, "VMIN"], [0, "REL"]])"));
    CHECK_EQ(machine.offsets().size(), 2u);
}

// Other edits test the calls that only read or keep the journal.
const std::set<std::string> kChanging{"point", "profile", "write", "restart", "replay", "forget"};
TEST(install_interrupted_anywhere_leaves_nothing_behind) {
    Installer machine;
    machine.never_forget();
    interrupt_everywhere(machine, kInstall, true, kChanging);
}
TEST(install_removal_interrupted_leaves_nothing_behind) {
    Installer machine;
    machine.never_forget();
    interrupt_restore(machine, kInstall, true, kChanging);
}

TEST(scaffold_that_cannot_be_verified_is_undone) {
    Installer machine;
    const Original original(machine);
    const Json receipt = prepare(machine.card.gpu, kInstall, machine);
    const auto installed = [&] { return machine.running != machine.bios; };
    const auto attempt = [&](const char* message, const std::function<void()>& after_restart) {
        machine.quiet();
        machine.on_observe = [&] {
            if (machine.count("restart") && installed()) after_restart();
        };
        const Json result = machine.run(receipt);
        machine.on_observe = [] {};
        if (!CHECK(contains(result["message"], message))) std::printf("  %s\n", result["message"].dump().c_str());
        CHECK_EQ(result["state"], "rolled-back");
        CHECK(original.in(machine, true) && !machine.has_profile());
        CHECK(active_receipt(machine, machine.target).is_null());
    };
    const int head = receipt["voltage_scaffold_contracts"]["heads"][0]["index"];
    attempt("expected BIOS image", [&] { machine.running.back() ^= 1; });
    attempt("changed reported voltage policies", [&] { machine.voltage.constant(head, 1000, 0); });
    attempt("Loaded scaffold inventory differs", [&] { machine.voltage.constant(20, 0, 0xFFFF); });
    attempt("identity differs", [&] { machine.voltage.constant(head, 0, 1); });
    attempt("equation packet bytes changed", [&] { machine.voltage.info[info_at(1) + 30] = 1; });

    // Limits set in this session end with the restart. The apply notices, and its undo is still complete.
    machine.voltage.constant(2, 1100000, 0xFFFF);
    const Json limited = prepare(machine.card.gpu, kInstall, machine);
    machine.quiet();
    Json result = machine.run(limited);
    CHECK(contains(result["message"], "Pre-existing equation packet bytes changed"));
    CHECK_EQ(result["state"], "rolled-back");
    CHECK(machine.running == machine.bios && !machine.has_profile());
    machine.request();

    // As long as it is not certain that the definitions are gone, their file stays.
    machine.quiet();
    machine.never_forget();
    machine.outcome = {false, false, "The restart was refused"};
    result = machine.run(receipt);
    CHECK_EQ(result["state"], "recovery-required");
    CHECK(machine.values == original.values && machine.has_profile());
    const ScaffoldStatus status = scaffold_status(machine.card.gpu, machine);
    CHECK(status.state == State::installed && status.receipt == result && contains(status.message, "not verified"));
    machine.outcome = {true, false, "Restart completed"};
    check_recovery(machine, original, true, "a refused restart");

    // The original image is back, but the driver reports other equations: nothing is left to undo.
    const Json active = machine.apply(kInstall);
    machine.quiet();
    machine.on_observe = [&] { machine.voltage.info[info_at(1) + 30] = 1; };
    result = machine.run(active, true);
    machine.on_observe = [] {};
    CHECK(result["state"] == "restored" && contains(result["message"], "not the original ones"));
    CHECK(original.in(machine, true) && !machine.has_profile());

    // The present voltage requests are kept, not those of the day of the installation.
    machine.boot();
    machine.request();
    Json later = machine.apply(kInstall);
    machine.voltage.offsets = {};
    machine.voltage.boost = 0;
    machine.quiet();
    CHECK_EQ(state_of(machine.run(later, true)), "restored");
    CHECK(machine.voltage.boost == 0 && machine.voltage.offsets == decltype(machine.voltage.offsets){});

    // A driver that never takes them does not keep the undo open for ever.
    machine.request();
    later = machine.apply(kInstall);
    machine.quiet();
    machine.on_replay = [](Json) -> Json { fail("Rail CONTROL SET returned -1"); };
    result = machine.run(later, true);
    CHECK_EQ(result["state"], "recovery-required");
    result = machine.run(result, true);
    CHECK(result["state"] == "restored" && contains(result["message"], "could not be sent again"));
    CHECK(active_receipt(machine, machine.target).is_null() && !machine.has_profile());
}

TEST(scaffold_needs_the_state_it_was_prepared_for) {
    Installer machine;
    const Original original(machine);
    const Json receipt = prepare(machine.card.gpu, kInstall, machine);
    const auto refused = [&](const std::string& what, const Json& altered, const char* message = "") {
        machine.quiet();
        const Json result = machine.run(altered);
        if (!CHECK(result["state"] == "failed" && !machine.count("write") && !machine.count("restart") &&
                   !machine.count("profile") && contains(result["message"], message)))
            std::printf("  %s: %s\n", what.c_str(), result["message"].dump().c_str());
    };
    const std::pair<const char*, Json> alterations[] = {
        {"/scaffold_changes", {{kRel, 0}}},
        {"/scaffold_changes/voltage.0.REL.offset", 1000},
        {"/changes/power.2.maximum", 500000},
        {"/voltage_scaffold_contracts", Json::object()},
        {"/voltage_scaffold_contract_version", 2},
        {"/voltage_scaffold_contracts/schema", 2},
        {"/voltage_scaffold_contracts/heads/0/index", 9},
        {"/voltage_scaffold_contracts/requests/0/1", "OV"},
        {"/voltage_scaffold_contracts/unsupported", {"voltage.7.REL.offset"}},
        {"/voltage_scaffold_contracts/before/boost_percent", 30},
        {"/voltage_scaffold_contracts/variable_info_hex", std::string(2 * 0xC364, '0')},
        {"/voltage_scaffold_contracts/original_image_hex", hex(machine.bios) + "00"},
        {"/voltage_replay_contracts", Json::object()},
        {"/plan/patches/0/after", "02"},
        {"/plan/patches", Json::array()},
        {"/after_image_sha256", std::string(64, '0')},
        {"/target/driver_key", "SYSTEM\\Class\\0001"},
    };
    for (const auto& [where, value] : alterations) {
        Json altered = receipt;
        altered[Json::json_pointer(where)] = value;
        CHECK(altered != receipt);
        refused(where, altered);
    }
    Json altered = receipt;
    altered["plan"]["patches"][0]["after"] = "02";
    refused("a patch", altered, "no longer match the typed BIOS plan");
    CHECK(original.in(machine, true) && !machine.has_profile());
    machine.voltage.constant(2, 1150000, 0xFFFF);  // a limit changed after the preview
    refused("a limit", receipt, "changed after the preview");
    machine.voltage.constant(2, 1200000, 0xFFFF);

    // The definitions of someone else are never overwritten or deleted.
    const Json foreign{{"schema", 1}, {"slot", kSlot}};
    machine.save_profile(foreign);
    refused("a file", receipt, "Saved voltage offset definitions already exist");
    CHECK(contains(refusal([&] { prepare(machine.card.gpu, kInstall, machine); }), "already exist"));
    const ScaffoldStatus status = scaffold_status(machine.card.gpu, machine);
    CHECK(status.state == State::unavailable && contains(status.message, "do not match the running GPU"));
    CHECK(machine.saved() == foreign);
    std::filesystem::remove(machine.profile());
    const Json active = machine.apply(kInstall);
    machine.save_profile(foreign);
    machine.quiet();
    const Json restored = machine.run(active, true);
    CHECK_EQ(restored["state"], "restored");
    CHECK(contains(restored["message"], "belongs to another installation and was kept"));
    CHECK(machine.saved() == foreign && machine.running == machine.bios);
}

TEST(scaffold_keeps_a_file_it_cannot_delete) {
    Installer machine;
    const Json active = machine.apply(kInstall);
    machine.quiet();
    std::ifstream held(machine.profile());
    const Json restored = machine.run(active, true);
    held.close();
    CHECK_EQ(restored["state"], "restored");
    CHECK(contains(restored["message"], "the saved offset definition file could not be deleted"));
    CHECK_EQ(machine.count("forget"), 3u);
    CHECK(machine.has_profile());
}

TEST(scaffold_beside_other_transactions) {
    Installer machine;
    const Original original(machine);
    const Json earlier = machine.apply(kPowerEdit);
    ScaffoldStatus status = scaffold_status(machine.card.gpu, machine);
    CHECK(status.state == State::unavailable && contains(status.message, "Restore the active"));
    CHECK_EQ(refusal([&] { prepare(machine.card.gpu, kInstall, machine); }),
             "An existing registry transaction is active");
    CHECK_EQ(state_of(machine.run(earlier, true)), "restored");

    machine.request();
    machine.apply(kInstall);
    CHECK(refusal([&] { prepare(machine.card.gpu, kInstall, machine); }) != "accepted");
    // Voltage edits are compared with the state before the restart, which ends the offsets.
    machine.set_offset(kRel, -10000);
    CHECK(contains(refusal([&] { prepare(machine.card.gpu, kStartupEdit, machine); }), "set them to 0 mV"));
    const Json above = machine.apply(kPowerEdit);
    CHECK_EQ(machine.offsets()[kRel], 0);
    status = scaffold_status(machine.card.gpu, machine);
    CHECK(status.state == State::installed && status.receipt.is_null() && contains(status.message, "Restore them"));
    CHECK_EQ(state_of(machine.run(above, true)), "restored");
    const Json startup = machine.apply(kStartupEdit);
    CHECK_EQ(state_of(machine.run(startup, true)), "restored");
    CHECK_EQ(machine.offsets().size(), 4u);
    status = scaffold_status(machine.card.gpu, machine);
    CHECK_EQ(state_of(machine.run(status.receipt, true)), "restored");
    CHECK(machine.values == original.values && machine.running == machine.bios && !machine.has_profile());
}

TEST(scaffold_follows_the_gpu_to_another_slot) {
    // The bus was renumbered while another edit is on top: both receipts and the file belong to the new slot.
    Installer machine;
    const Json below = machine.apply(kInstall);
    const Json saved = machine.saved();
    const Json above = machine.apply(kPowerEdit);
    const std::string slot = "0000:02:00.0";
    const Target moved{slot, machine.target.instance_id, machine.target.driver_key};
    const Json found = active_receipt(machine, moved);
    CHECK(path_of(found) == path_of(above) && target_of(found) == moved);
    CHECK(target_of(load_receipt(machine, path_of(below))) == moved);
    CHECK(load_receipt(machine, path_of(found)) == found);
    CHECK(!machine.has_profile() && std::filesystem::exists(scaffold_profile_path(machine, slot)));
    const Json file = read_profile(scaffold_profile_path(machine, slot).wstring(), voltage_scaffold_receipt_max_bytes);
    CHECK(file["heads"] == saved["heads"] && file["slot"] == slot);
    CHECK(active_receipt(machine, moved) == found);
}

TEST(scaffold_installed_by_the_former_frontend) {
    // It left the registry values and the file, but no receipt.
    Installer machine;
    machine.apply(kInstall);
    machine.set_offset(kAlt, 5000);
    std::filesystem::remove_all(machine.directory());
    std::filesystem::create_directories(machine.directory());
    const Json values = machine.values, saved = machine.saved();
    const ScaffoldStatus status = scaffold_status(machine.card.gpu, machine);
    CHECK(status.state == State::installed && status.receipt.is_null() && contains(status.message, "earlier Druta"));
    CHECK(contains(refusal([&] { prepare(machine.card.gpu, kInstall, machine); }), "already exist"));
    CHECK(machine.values == values && machine.saved() == saved);
    CHECK_EQ(machine.offsets()[kAlt], 5000);
}

TEST(scaffold_does_not_lose_a_boost_it_cannot_send_again) {
    Installer machine;
    machine.card.nvapi.erase(fake::id::VoltRailsCtlSet);
    CHECK(contains(refusal([&] { prepare(machine.card.gpu, kInstall, machine); }), "set boost to 0%"));
    machine.voltage.boost = 0;
    machine.voltage.offsets = {};
    const Json receipt = prepare(machine.card.gpu, kInstall, machine);
    machine.voltage.constant(2, 1150000, 0xFFFF);
    const Json refused = machine.run(receipt);
    CHECK_EQ(refused["message"], "Voltage limits or requests changed after the preview");
    machine.voltage.constant(2, 1200000, 0xFFFF);
    CHECK_EQ(state_of(machine.run(receipt)), "active");
    CHECK_EQ(machine.count("replay"), 0u);
}
