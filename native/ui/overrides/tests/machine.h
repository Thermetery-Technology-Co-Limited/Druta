// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A simulated machine for prepare() and execute(). Its driver reads the registry
// only while it starts: it patches the BIOS image with the override records and
// rebuilds its tables, equations and switches from both. The user's voltage
// requests are lost at every start. Receipts are real files in a private folder.
#pragma once

#include <cstdio>
#include <fstream>
#include <functional>
#include <map>
#include <set>

#include "bios_fixture.h"
#include "overrides/registry.h"
#include "overrides/transaction.h"
#include "overrides/voltage_requests.h"
#include "overrides/voltage_scaffold.h"
#include "profile_io.h"
#include "voltage_fixture.h"

namespace druta::ui::overrides::fixture {

inline constexpr const char *kSlot = "0000:01:00.0", *kRecord = "romOverride00", *kFlags = "RMClkVfOverride",
                     *kSpeedo = "RMHwSpeedoOverride";

inline Json dword(std::uint32_t value) { return {{"type", kDword}, {"value", value}}; }
inline Json power(int watts) { return {{"changes", {{"power.2.maximum", watts * 1000}}}}; }
inline const Json kPowerEdit = power(500), kCeiling{{"changes", {{"voltage.0.OV.constant", 1175000}}}},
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

// Json::dump() without its slow walk through the megabytes of captured packets.
inline std::string dump(Json document) {
    std::vector<std::string> packets;
    const std::function<void(Json&)> take = [&](Json& value) {
        if (value.is_string() && value.get_ref<const std::string&>().size() > 10000) {
            packets.push_back(value.get<std::string>());
            value = "\x01";
        } else if (value.is_structured()) {
            for (Json& child : value) take(child);
        }
    };
    take(document);
    const std::string rest = document.dump(), mark = "\\u0001";
    std::string text;
    std::size_t from = 0;
    for (const std::string& packet : packets) {
        const std::size_t to = rest.find(mark, from);
        text.append(rest, from, to - from).append(packet);
        from = to + mark.size();
    }
    return text.append(rest, from);
}

struct Machine : Host {
    VoltageRig voltage;
    fake::Card& card = voltage.card;
    fake::RmDriver driver{card, fake::policy_abi("modern"),
                          {{2, {33, 0, 0, 100000, 360000, 450000}}, {3, {33, 0, 0, 100000, 360000, 450000}}}};
    Bytes speedo_info = Bytes(0x2B9568), speedo_control = Bytes(0x9FC8), flags = Bytes(0x3C, 0xA5);
    const Bytes bios;
    Bytes running;
    Json values = {{"EnableGpuFirmware", dword(2)}};  // managed, and nobody's business here
    Target target{kSlot, "PCI\\VEN_10DE&DEV_1E02&SUBSYS_12A010DE&REV_A1\\4&1",
                  "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\0001"};
    std::filesystem::path folder;

    std::vector<std::string> log;  // every call that can fail or change something
    Break stop;
    int unreadable = 0;                                  // observations that fail
    Restart outcome{true, false, "Restart completed"};
    std::function<void()> on_restart = [] {}, on_write = [] {}, on_observe = [] {}, always = [] {};
    std::function<Bytes(Bytes)> loads = [](Bytes image) { return image; };

    explicit Machine(std::size_t unused_equations = 8) : bios(voltage_rom(unused_equations).bytes()) {
        folder = std::filesystem::temp_directory_path() / ("druta-transaction-" + new_id());
        std::filesystem::create_directories(directory());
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

        voltage.limits = [this](int rail) { return rail ? std::array{1060000, 1025000, 1150000, 700000} : limits(); };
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
        int number_of_records = 0;
        for (const auto& [name, entry] : values.items()) {
            if (name.rfind("romOverride", 0) != 0) continue;
            if (std::stoi(name.substr(11), nullptr, 16) != number_of_records++) break;  // it reads no further than a gap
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
        voltage.forget_equations();
        for (int row = 0; row < running[kVfe + 5]; ++row) {
            const std::size_t at = equation_at(static_cast<std::size_t>(row));
            const int next = running[at + 2] | running[at + 24] << 8, low = static_cast<int>(f32(running, at + 3));
            if (running[at] == 1) voltage.constant(row, low, next);
            if (running[at] == 7) voltage.polynomial(row, low, static_cast<int>(f32(running, at + 7)));
        }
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

    // Rail 0 as its driver evaluates it: each policy follows its equation and the ones linked behind it.
    fake::i32 evaluate(int row) const {
        const int next = u16(voltage.info, info_at(row) + 2);
        if (voltage.info[info_at(row)] == 6) return std::min(voltage.value(control_at(row) + 8), 1060000);
        return voltage.value(control_at(row) + 0x10) + (next == 0xFFFF ? 0 : evaluate(next));
    }
    std::array<fake::i32, 4> limits() const {
        std::array<fake::i32, 4> found{};
        for (std::size_t role = 0; role < 4; ++role) found[role] = evaluate(u16(running, 0x800 + 5 + 13 + 2 * role));
        return found;
    }

    // ---- the host -----------------------------------------------------------------------------------------

    template <typename Call>
    auto step(const std::string& name, Call&& call) {
        log.push_back(name);
        const int now = static_cast<int>(log.size());
        const auto interrupt = [&](Break::When when) {
            if (now == stop.crash_at && when == Break::before) throw Crash{};
            if (stop.disk_full && now > stop.at && (name == "save" || name == "point" || name == "profile"))
                fail("The disk is full");
            if (now != stop.at || when != stop.when) return;
            if (stop.crash) throw Crash{};
            fail("Broken at " + name);
        };
        interrupt(Break::before);
        if constexpr (std::is_void_v<decltype(call())>) {
            call();
            always();
            interrupt(Break::after);
        } else {
            auto result = call();
            always();
            interrupt(Break::after);
            return result;
        }
    }
    std::filesystem::path directory() override { return folder / "registry-overrides"; }
    void save(const std::filesystem::path& path, const Json& document) override {
        const std::string name = path.filename().u8string();
        step(name.rfind("active-", 0) == 0 ? "point" : name.rfind("voltage-", 0) == 0 ? "profile" : "save", [&] {
            std::ofstream(path, std::ios::binary) << dump(document);
        });
    }
    void remove(const std::filesystem::path& path) override {
        step("forget", [&] { Host::remove(path); });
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
        : values(machine.values), running(machine.running), offsets(machine.voltage.offsets),
          boost(machine.voltage.boost) {}
    bool in(const Machine& machine, bool requests) const {
        return machine.values == values && machine.running == running &&
               (!requests || (machine.voltage.offsets == offsets && machine.voltage.boost == boost));
    }
    Json values;
    Bytes running;
    std::array<std::array<fake::i32, 6>, 2> offsets;
    int boost;
};

// A machine with an edit in effect, to return to.
class Applied {
public:
    explicit Applied(const Machine& machine) : values_(machine.values), offsets_(machine.voltage.offsets) {
        for (const auto& file : std::filesystem::recursive_directory_iterator(machine.folder))
            if (file.is_regular_file()) {
                std::ifstream in(file.path(), std::ios::binary);
                files_[file.path()] = {std::istreambuf_iterator<char>(in), {}};
            }
        boost_ = machine.voltage.boost;
    }
    void again(Machine& machine) const {
        for (const auto& [path, text] : files_) std::ofstream(path, std::ios::binary) << text;
        machine.values = values_;
        machine.boot();
        machine.voltage.offsets = offsets_;
        machine.voltage.boost = boost_;
        machine.quiet();
    }

private:
    Json values_;
    std::array<std::array<fake::i32, 6>, 2> offsets_;
    int boost_ = 0;
    std::map<std::filesystem::path, std::string> files_;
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
inline std::filesystem::path path_of(const Json& receipt) {
    return std::filesystem::u8path(receipt.at("path").get<std::string>());
}
inline std::string state_of(const Json& receipt) { return receipt.at("state"); }
inline bool contains(const Json& text, const char* part) {
    return text.is_string() && text.get<std::string>().find(part) != std::string::npos;
}

// Druta starts again after an interrupted run and offers the undo it finds.
inline void check_recovery(Machine& machine, const Original& original, bool requests, const std::string& where) {
    machine.quiet();
    const Json receipt = recovery_receipt(machine, kSlot);
    if (!receipt.is_null()) {
        const Json restored = machine.run(receipt, true);
        if (restored["state"] != "restored") std::printf("  %s: %s\n", where.c_str(), restored["message"].dump().c_str());
        CHECK_EQ(restored["state"], "restored");
        CHECK(recovery_receipt(machine, kSlot).is_null());
    }
    CHECK(!std::filesystem::exists(scaffold_profile_path(machine, kSlot)));
    if (!CHECK(original.in(machine, requests))) std::printf("  after %s\n", where.c_str());
}

// Every way to interrupt one of these calls that differs from the others: a read changes nothing,
// so losing its result is the same before and after, and dying there is dying after the call before.
inline std::vector<Break> interruptions(const std::vector<std::string>& calls, const std::set<std::string>& only = {}) {
    std::vector<Break> all;
    for (int at = 1; at <= static_cast<int>(calls.size()); ++at) {
        const std::string& call = calls[static_cast<std::size_t>(at) - 1];
        if (!only.empty() && !only.count(call)) continue;
        all.push_back({at, Break::before, false});
        if (call == "observe" || call == "registry") continue;
        for (const bool crash : {false, true}) {
            all.push_back({at, Break::after, crash});
            if (call == "write") all.push_back({at, Break::halfway, crash});
        }
    }
    return all;
}
inline std::string describe(const Break& stop, const std::vector<std::string>& calls) {
    const char* when[] = {"before", "halfway", "after"};
    return std::string(stop.crash ? "a crash " : "a failure ") + when[stop.when] + " call " + std::to_string(stop.at) +
           " " + calls[static_cast<std::size_t>(stop.at) - 1];
}

// Interrupts an apply at every call the machine sees, or at the named ones, in every way.
inline void interrupt_everywhere(Machine& machine, const Json& edit, bool requests,
                                 const std::set<std::string>& only = {}) {
    const Original original(machine);
    const Json receipt = prepare(machine.card.gpu, edit, machine);
    machine.quiet();
    CHECK_EQ(state_of(machine.run(receipt)), "active");
    const std::vector<std::string> calls = machine.log;
    check_recovery(machine, original, requests, "the whole run");
    for (const Break& stop : interruptions(calls, only)) {
        const std::string where = describe(stop, calls), &call = calls[static_cast<std::size_t>(stop.at) - 1];
        machine.quiet();
        machine.stop = stop;
        Json result;
        try {
            result = machine.run(receipt);
        } catch (const Crash&) {
        }
        // Without a crash the run ends by itself: applied after a read that is
        // simply repeated, untouched when nothing was written, rolled back otherwise.
        if (!stop.crash) {
            const std::string state = result["state"];
            const bool applied = state == "active", undone = state == "rolled-back" || state == "failed";
            if (!CHECK(applied ? call == "observe" : undone && original.in(machine, requests)))
                std::printf("  %s after %s\n", state.c_str(), where.c_str());
            CHECK(!applied || machine.values == receipt["after"]);
        }
        CHECK(machine.count("restart") <= 2 && machine.count("replay") <= 2);
        check_recovery(machine, original, requests, where);
    }
}

// Interrupts the undo likewise: it never brings the override back.
inline void interrupt_restore(Machine& machine, const Json& edit, bool requests,
                              const std::set<std::string>& only = {}) {
    const Original original(machine);
    machine.apply(edit);
    const Applied applied(machine);
    machine.quiet();
    CHECK_EQ(state_of(machine.run(active_receipt(machine, machine.target), true)), "restored");
    const std::vector<std::string> calls = machine.log;
    for (const Break& stop : interruptions(calls, only)) {
        applied.again(machine);
        const Json receipt = active_receipt(machine, machine.target);
        machine.stop = stop;
        try {
            machine.run(receipt, true);
        } catch (const Crash&) {
        }
        CHECK(machine.count("restart") <= 1);
        const auto wrote = std::find(machine.log.begin(), machine.log.end(), "write");
        const bool untouched = wrote == machine.log.end() || (wrote + 1 == machine.log.end() && stop.crash);
        CHECK(untouched || machine.values == original.values);
        check_recovery(machine, original, requests, "the restore: " + describe(stop, calls));
    }
}

}  // namespace druta::ui::overrides::fixture
