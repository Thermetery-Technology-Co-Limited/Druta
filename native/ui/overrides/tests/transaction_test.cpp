// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// prepare() and execute() against a simulated machine. Its driver reads the
// registry only while it starts: it patches the BIOS image with the override
// records and rebuilds its tables and switches from both. The user's voltage
// requests are lost at every start. Receipts are real files in a private folder.
#include "overrides/transaction.h"

#include <cstdio>
#include <fstream>
#include <functional>

#include "bios_fixture.h"
#include "overrides/registry.h"
#include "overrides/voltage_requests.h"
#include "profile_io.h"
#include "voltage_fixture.h"

using namespace druta::ui::overrides;
using namespace druta::ui::overrides::fixture;

namespace {

constexpr const char *kSlot = "0000:01:00.0", *kRecord = "romOverride00", *kFlags = "RMClkVfOverride",
                     *kSpeedo = "RMHwSpeedoOverride";

Json dword(std::uint32_t value) { return {{"type", kDword}, {"value", value}}; }
Json power(int watts) { return {{"changes", {{"power.2.maximum", watts * 1000}}}}; }
const Json kPowerEdit = power(500), kCeiling{{"changes", {{"voltage.0.OV.constant", 1175000}}}},
           kStartupEdit{{"startup_changes", {{kStartupField, true}}}};

struct Crash {};  // the process dies: nothing in it runs any more

// Where one run is interrupted: at the numbered call, before or after its
// effect, or halfway through a registry write.
struct Break {
    enum When { before, halfway, after };
    int at = 0;
    When when = before;
    bool crash = false;
    int crash_at = 0;  // additionally, later
    bool disk_full = false;  // nothing can be saved from there on
};

struct Machine : Host {
    VoltageRig voltage;
    fake::Card& card = voltage.card;
    fake::RmDriver driver{card, fake::policy_abi("modern"),
                          {{2, {33, 0, 0, 100000, 360000, 450000}}, {3, {33, 0, 0, 100000, 360000, 450000}}}};
    Bytes speedo_info = Bytes(0x2B9568), speedo_control = Bytes(0x9FC8), flags = Bytes(0x3C, 0xA5);
    const Bytes bios = voltage_rom().bytes();
    Bytes running;
    Json values = {{"EnableGpuFirmware", dword(2)}};  // managed, and nobody's business here
    Target target{kSlot, "PCI\\VEN_10DE&DEV_1E02&SUBSYS_12A010DE&REV_A1\\4&1", "SYSTEM\\Class\\0001"};
    std::filesystem::path folder;

    std::vector<std::string> log;  // every call that can fail or change something
    Break stop;
    int unreadable = 0;                                  // observations that fail
    Restart outcome{true, false, "Restart completed"};
    std::function<void()> on_restart = [] {}, on_write = [] {}, on_observe = [] {};
    std::function<Bytes(Bytes)> loads = [](Bytes image) { return image; };

    Machine() {
        folder = std::filesystem::temp_directory_path() / ("druta-transaction-" + new_id());
        std::filesystem::create_directories(folder);
        flags[0] = 0xFF;
        put32(flags, 4, 0);
        for (std::size_t at = 8; at < 14; ++at) flags[at] = 0;
        flags[0x38] = 0;
        serve(0xB9DA41D6, 0x2F9568, speedo_info);
        serve(0x5D387298, 0x29FC8, speedo_control);
        for (Bytes* mask : {&speedo_info, &speedo_control}) (*mask)[4 + 17 / 8] = 1 << 17 % 8;
        put32(speedo_info, 17 * 0x2BC0 + 0x128, 13);
        put32(speedo_control, 17 * 0xA0 + 0x68, 13);
        put_f32(speedo_control, 17 * 0xA0 + 0x6C, 1800);
        put_f32(speedo_control, 17 * 0xA0 + 0x70, 2200);
        put32(speedo_info, 17 * 0x2BC0 + 0x24C, 2000);
        put32(speedo_info, 17 * 0x2BC0 + 0x268, 2000);
        speedo_info[17 * 0x2BC0 + 0x260] = speedo_info[17 * 0x2BC0 + 0x77D] = 1;

        voltage.limiting[0] = 2;
        share_transport(voltage, driver);
        driver.wire.escape = [this, others = driver.wire.escape](fake::u32* words, std::size_t count,
                                                                 const auto& request) -> long {
            if (words[14] != 0x2080901B) return others(words, count, request);
            std::memcpy(words + 17, flags.data(), flags.size());
            words[11] = 1;
            return 0;
        };
        card.nvapi[0xFC13EE11] = fake::bind<int(void*, void*)>([this](void*, void* data) {
            struct {
                fake::u32 version, size;
                std::uint8_t* buffer;
            } packet;
            std::memcpy(&packet, data, sizeof(packet));
            std::copy(running.begin(), running.end(), packet.buffer);
            packet.size = static_cast<fake::u32>(running.size());
            std::memcpy(data, &packet, sizeof(packet));
            return 0;
        });
        boot();
        request();
        card.open();
    }
    ~Machine() override {
        std::error_code ignored;
        std::filesystem::remove_all(folder, ignored);
    }
    void request() {  // what the user asked for since the start
        voltage.offsets = {{{-12000, 5000, 1000, 2000, -7, 9}, {0, 0, 3000, -4000, 5, 6}}};
        voltage.boost = 20;
    }
    void serve(std::uint32_t id, std::uint32_t version, const Bytes& packet) {
        card.nvapi[id] = fake::bind<int(void*, void*)>([version, &packet](void*, void* data) {
            if (std::memcmp(data, &version, 4) != 0) return -9;
            std::memcpy(static_cast<char*>(data) + 4, packet.data() + 4, packet.size() - 4);
            return 0;
        });
    }

    void boot() {
        const auto number = [&](const char* name) {
            const Json& entry = entry_of(values, name);
            return entry.is_null() ? 0u : entry.at("value").get<std::uint32_t>();
        };
        running = bios;
        for (const auto& [name, entry] : values.items()) {
            if (name.rfind("romOverride", 0) != 0) continue;
            const std::string text = entry.at("value");
            const Bytes record = unhex(text, text.size() / 2);
            const Bytes selector(record.begin(), record.begin() + 5);
            if (selector == Bytes{0x12, 0x34, 0x56, 0x78, 0x9A})
                std::copy(record.begin() + 10, record.end(), running.begin() + druta::ui::overrides::i32(record, 5));
        }
        running = loads(running);
        for (auto& [index, policy] : driver.policies) {
            const std::size_t row = policy_at(index);
            policy.minimum = druta::ui::overrides::u32(running, row + 13);
            policy.standard = druta::ui::overrides::u32(running, row + 17);
            policy.maximum = druta::ui::overrides::u32(running, row + 21);
        }
        voltage.constant(2, static_cast<int>(f32(running, equation_at(2) + 3)), 0xFFFF);
        voltage.offsets = {};
        voltage.boost = 0;
        if (number(kStartupValue) == 1) voltage.offsets[1][0] = -50000;
        flags[0xA] = (number(kFlags) & 3) != 3;
        flags[0xB] = (number(kFlags) & 12) != 12;
        const std::uint32_t speedo = number(kSpeedo);
        put32(speedo_info, 17 * 0x2BC0 + 0x244, speedo ? speedo : 2000);
        put32(speedo_info, 17 * 0x2BC0 + 0x264, speedo ? speedo : 2000);
        put32(speedo_info, 17 * 0x2BC0 + 0x258, speedo);
        speedo_info[17 * 0x2BC0 + 0x25C] = speedo != 0;
        if (card.gpu) dc_rails_refresh(card.gpu);
    }

    // ---- the host -----------------------------------------------------------------------------------------

    template <typename Call>
    auto step(const std::string& name, Call&& call) {
        log.push_back(name);
        const int now = static_cast<int>(log.size());
        const auto interrupt = [&](Break::When when) {
            if (now == stop.crash_at && when == Break::before) throw Crash{};
            if (stop.disk_full && now > stop.at && (name == "save" || name == "point")) fail("The disk is full");
            if (now != stop.at || when != stop.when) return;
            if (stop.crash) throw Crash{};
            fail("Broken at " + name);
        };
        interrupt(Break::before);
        if constexpr (std::is_void_v<decltype(call())>) {
            call();
            interrupt(Break::after);
        } else {
            auto result = call();
            interrupt(Break::after);
            return result;
        }
    }
    std::filesystem::path directory() override { return folder; }
    void save(const std::filesystem::path& path, const Json& document) override {
        step(path.filename().u8string().rfind("active-", 0) == 0 ? "point" : "save", [&] {
            std::ofstream(path, std::ios::binary) << document.dump();
        });
    }
    Target resolve(dc_gpu*) override { return target; }
    Json registry(const Target& asked) override {
        require(asked == target, "Windows maps this device to another driver key", Fault::identity);
        return step("registry", [&] { return values; });
    }
    void write_registry(const Target&, const Json& expected, const Json& desired) override {
        on_write();
        step("write", [&] {
            require(values == expected, "Registry settings changed since the preview; refresh before applying");
            const bool half = static_cast<int>(log.size()) == stop.at && stop.when == Break::halfway;
            for (const Json& state : {expected, desired})
                for (const auto& item : state.items()) {
                    if (member(values, item.key()) == member(desired, item.key())) continue;
                    if (desired.contains(item.key())) values[item.key()] = desired[item.key()];
                    else values.erase(item.key());
                    if (half && stop.crash) throw Crash{};
                    if (half) fail("Broken halfway through the registry write");
                }
        });
    }
    Snapshot observe(const Json& receipt, const std::vector<std::string>& names) override {
        on_observe();
        return step("observe", [&] {
            if (unreadable > 0 && unreadable--) fail("The driver is still starting", Fault::transient);
            Snapshot snapshot{target, {}, Json::object()};
            for (const std::string& name : names) {
                if (name == kImage) {
                    snapshot.image = read_image(card.gpu);
                    continue;
                }
                try {
                    snapshot.values[name] = read_observation(card.gpu, name, receipt);
                } catch (const Error& error) {
                    snapshot.values[name + "_error"] = error.what();
                }
            }
            return snapshot;
        });
    }
    Restart restart(const Target&) override {
        return step("restart", [&] {
            on_restart();
            if (outcome.ok) boot();
            return outcome;
        });
    }
    Json replay(const Target&, const Json& capture, const std::string& image) override {
        return step("replay", [&] {
            require(sha256(running) == image, "Fresh running image differs before voltage replay");
            return on_replay(replay_requests(card.gpu, capture));
        });
    }
    void pause(unsigned) override { ++pauses; }

    // ---- what a test looks at -------------------------------------------------------------------------------

    std::size_t count(const std::string& name) const {
        return static_cast<std::size_t>(std::count(log.begin(), log.end(), name));
    }
    void quiet() {  // a new process, nothing wrong with it
        log.clear();
        stop = {};
        unreadable = pauses = 0;
    }
    Json run(const Json& receipt, bool restore = false) { return execute(receipt, restore, *this); }
    Json apply(const Json& edit) {
        const Json result = run(prepare(card.gpu, edit, *this));
        CHECK_EQ(result["state"], "active");
        return result;
    }
    int maximum() const { return static_cast<int>(driver.policies.at(2).maximum); }
    int pauses = 0;
    std::function<Json(Json)> on_replay = [](Json result) { return result; };
};

// Everything a user could lose.
struct Original {
    explicit Original(const Machine& machine)
        : values(machine.values), running(machine.running), offsets(machine.voltage.offsets), boost(machine.voltage.boost) {}
    bool in(const Machine& machine, bool requests) const {
        return machine.values == values && machine.running == running &&
               (!requests || (machine.voltage.offsets == offsets && machine.voltage.boost == boost));
    }
    Json values;
    Bytes running;
    std::array<std::array<fake::i32, 6>, 2> offsets;
    int boost;
};

template <typename Call>
std::string refusal(Call&& call) {
    try {
        call();
    } catch (const std::exception& error) {
        return error.what();
    }
    return "accepted";
}
std::filesystem::path path_of(const Json& receipt) { return std::filesystem::u8path(receipt.at("path").get<std::string>()); }
std::string state_of(const Json& receipt) { return receipt.at("state"); }
bool contains(const Json& text, const char* part) {
    return text.is_string() && text.get<std::string>().find(part) != std::string::npos;
}

// Druta starts again after an interrupted run and offers the undo it finds.
void check_recovery(Machine& machine, const Original& original, bool requests, const std::string& where) {
    machine.quiet();
    const Json receipt = recovery_receipt(machine, kSlot);
    if (!receipt.is_null()) {
        const Json restored = machine.run(receipt, true);
        if (restored["state"] != "restored") std::printf("  %s: %s\n", where.c_str(), restored["message"].dump().c_str());
        CHECK_EQ(restored["state"], "restored");
        CHECK(recovery_receipt(machine, kSlot).is_null());
    }
    if (!CHECK(original.in(machine, requests))) std::printf("  after %s\n", where.c_str());
}

// Interrupts an apply at every call the machine sees, in every way.
void interrupt_everywhere(const Json& edit, bool requests) {
    Machine machine;
    const Original original(machine);
    const Json receipt = prepare(machine.card.gpu, edit, machine);
    machine.quiet();
    CHECK_EQ(state_of(machine.run(receipt)), "active");
    const std::vector<std::string> calls = machine.log;
    check_recovery(machine, original, requests, "the whole run");
    for (int at = 1; at <= static_cast<int>(calls.size()); ++at)
        for (const Break::When when : {Break::before, Break::halfway, Break::after})
            for (const bool crash : {false, true}) {
                const std::string& call = calls[static_cast<std::size_t>(at) - 1];
                if (when == Break::halfway && call != "write") continue;
                if (when == Break::before && crash && at > 1) continue;  // as after the call before
                const std::string where = std::string(crash ? "a crash " : "a failure ") + std::to_string(when) + " at " +
                                          std::to_string(at) + " " + call;
                machine.quiet();
                machine.stop = {at, when, crash};
                Json result;
                try {
                    result = machine.run(receipt);
                } catch (const Crash&) {
                }
                // Without a crash the run ends by itself: applied after a read that is
                // simply repeated, untouched when nothing was written, rolled back otherwise.
                if (!crash) {
                    const std::string state = result["state"];
                    const bool applied = state == "active", undone = state == "rolled-back" || state == "failed";
                    if (!CHECK(applied ? call == "observe" : undone && original.in(machine, requests)))
                        std::printf("  %s after %s\n", state.c_str(), where.c_str());
                    CHECK(!applied || machine.maximum() != 450000 || !edit.contains("changes") || requests);
                }
                CHECK(machine.count("restart") <= 2 && machine.count("replay") <= 2);
                check_recovery(machine, original, requests, where);
            }
}

}  // namespace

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

TEST(transaction_interrupted_anywhere_keeps_the_original_settings) {
    interrupt_everywhere(kPowerEdit, false);
}
TEST(transaction_interrupted_anywhere_keeps_the_voltage_requests) {
    interrupt_everywhere(kStartupEdit, true);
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

TEST(transaction_crash_during_a_rollback) {
    Machine machine;
    const Original original(machine);
    const Json receipt = prepare(machine.card.gpu, kPowerEdit, machine);
    machine.quiet();
    machine.run(receipt);
    const int calls = static_cast<int>(machine.log.size());
    check_recovery(machine, original, false, "the whole run");
    for (int at = 1; at <= calls; ++at)
        for (const Break::When when : {Break::before, Break::halfway, Break::after})
            for (int crash_at = at + 1;; ++crash_at) {
                machine.quiet();
                machine.stop = {at, when, false, crash_at};
                bool crashed = false;
                try {
                    machine.run(receipt);
                } catch (const Crash&) {
                    crashed = true;
                }
                check_recovery(machine, original, false, std::to_string(at) + " then " + std::to_string(crash_at));
                if (!crashed) break;
            }
}

TEST(transaction_interrupted_restore_never_brings_the_override_back) {
    Machine machine;
    const Original original(machine);
    const Json active = machine.apply(kPowerEdit), edited = machine.values;
    machine.quiet();
    CHECK_EQ(state_of(machine.run(active, true)), "restored");
    const std::vector<std::string> calls = machine.log;
    for (int at = 1; at <= static_cast<int>(calls.size()); ++at)
        for (const Break::When when : {Break::before, Break::halfway, Break::after})
            for (const bool crash : {false, true}) {
                machine.quiet();
                CHECK_EQ(state_of(machine.run(prepare(machine.card.gpu, kPowerEdit, machine))), "active");
                const Json receipt = active_receipt(machine, machine.target);
                bool original_seen = false;
                machine.on_write = [&] { original_seen |= machine.values == original.values; };
                machine.quiet();
                machine.stop = {at, when, crash};
                try {
                    machine.run(receipt, true);
                } catch (const Crash&) {
                }
                machine.on_write = [] {};
                CHECK(machine.count("restart") <= 1);
                const auto wrote = std::find(machine.log.begin(), machine.log.end(), "write");
                const bool untouched = wrote == machine.log.end() || (wrote + 1 == machine.log.end() && crash);
                CHECK(untouched || machine.values == original.values);
                check_recovery(machine, original, false, "restore " + std::to_string(at));
            }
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

    // The rollback is held to the same checks: another image, then another driver state.
    result = attempt([&] {
        machine.loads = [](Bytes image) {
            image.back() ^= 1;
            return image;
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
    machine.on_restart = [&] { machine.card.nvapi[0x5D387298] = fake::bind<int(void*, void*)>([](void*, void*) { return -1; }); };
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
    CHECK(machine.values == expected);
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
        if (!CHECK(result["ok"] == false && result["state"] == "failed" && !machine.count("write") &&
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
        std::distance(std::filesystem::directory_iterator(machine.folder), std::filesystem::directory_iterator()));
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
    CHECK_EQ(static_cast<std::size_t>(std::distance(std::filesystem::directory_iterator(machine.folder),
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
    CHECK_EQ(state_of(machine.run(altered, true)), "failed");
    CHECK(machine.values == present && !machine.count("write") && !machine.count("restart"));
    CHECK_EQ(state_of(machine.run(active, true)), "restored");
}

TEST(transaction_receipts_on_disk) {
    Machine machine;
    const Json receipt = machine.apply(kPowerEdit);
    const std::filesystem::path path = path_of(receipt), folder = machine.folder;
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
    std::filesystem::remove(folder / "active-other.json");
    for (const char* damaged : {"", "{", "{\"receipt\": 5}", "{\"receipt\": \"C:\\\\none.json\"}"}) {
        std::ofstream(pointer, std::ios::binary) << damaged;
        CHECK(refusal([&] { recovery_receipt(machine, kSlot); }) != "accepted");
        CHECK(refusal([&] { prepare(machine.card.gpu, power(520), machine); }) != "accepted");
    }
}
