// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Windows side with stand-ins: a private volatile registry key, a private
// application data folder, a fake card, and this executable itself as the
// child process, which answers before main and never sees a GPU.
#include "overrides/host.h"

#include <windows.h>
#include <shellapi.h>

#include <atomic>
#include <cstdio>
#include <fstream>
#include <functional>
#include <thread>

#include "device_recovery.h"
#include "launch_options.cpp"  // compiled into the application, not into a library
#include "overrides/registry.h"
#include "overrides/voltage_requests.h"
#include "profile_io.h"
#include "test.h"
#include "voltage_fixture.h"

using namespace druta::ui;
using namespace druta::ui::overrides;
using namespace druta::ui::overrides::fixture;

namespace {

constexpr const char* kSlot = "0000:01:00.0";
constexpr const wchar_t *kChildMode = L"DRUTA_HOST_TEST_MODE", *kChildFile = L"DRUTA_HOST_TEST_FILE";
const Json kTarget{{"slot", kSlot}, {"instance_id", "PCI\\VEN_10DE&DEV_1E02&SUBSYS_12A010DE\\4&1"},
                   {"driver_key", "SYSTEM\\Class\\0001"}};

std::wstring environment(const wchar_t* name) {
    std::wstring text(32768, L'\0');
    text.resize(GetEnvironmentVariableW(name, text.data(), static_cast<DWORD>(text.size())));
    return text;
}
std::filesystem::path path_of(const Json& receipt) {
    return std::filesystem::u8path(receipt.at("path").get<std::string>());
}
std::string utf8(const std::wstring& text) { return std::filesystem::path(text).u8string(); }

// ---- the stand-in child ------------------------------------------------------------------------------------

[[noreturn]] void answer(const std::wstring& mode) {
    int count = 0;
    wchar_t** const given = CommandLineToArgvW(GetCommandLineW(), &count);
    Json arguments = Json::array();
    for (int i = 1; i < count; ++i) arguments.push_back(utf8(given[i]));
    if (mode == L"record") {
        write_profile(environment(kChildFile), {{"arguments", arguments}});
    } else if (mode == L"snapshot") {
        write_profile(given[3], {{"target", kTarget},
                                 {"values", {{"image", "00ff10"}, {"names", arguments[4]}, {"vfe_error", "not ready"}}}});
    } else if (mode != L"silent") {  // the result of a replay
        Json result = read_profile(environment(kChildFile));
        if (!result.contains("job_id")) result["job_id"] = read_profile(given[2])["job_id"];
        write_profile(given[3], result);
    }
    ExitProcess(mode == L"silent" ? 1 : 0);
}
const bool kParent = [] {
    const std::wstring mode = environment(kChildMode);
    if (!mode.empty()) answer(mode);
    return true;
}();

// ---- a private machine --------------------------------------------------------------------------------------

struct Private {
    Private() {
        folder = std::filesystem::temp_directory_path() / ("druta-host-\xC3\xA9 " + new_id());
        folder = std::filesystem::u8path(folder.u8string());
        std::filesystem::create_directories(folder);
        SetEnvironmentVariableW(L"LOCALAPPDATA", folder.c_str());
    }
    ~Private() {
        SetEnvironmentVariableW(L"LOCALAPPDATA", before.c_str());
        SetEnvironmentVariableW(kChildMode, nullptr);
        std::error_code ignored;
        std::filesystem::remove_all(folder, ignored);
    }
    void child(const wchar_t* mode) {
        SetEnvironmentVariableW(kChildMode, mode);
        SetEnvironmentVariableW(kChildFile, (folder / "child.json").c_str());
    }
    Json recorded() const {  // what a process that is not waited for left behind
        const auto path = folder / "child.json";
        for (int i = 0; i < 1000 && !std::filesystem::exists(path); ++i) Sleep(10);
        const Json document = read_profile(path.wstring());
        std::filesystem::remove(path);
        return document.at("arguments");
    }
    const std::wstring before = environment(L"LOCALAPPDATA");
    std::filesystem::path folder;
    WindowsHost host;
};

struct TestKey {
    TestKey() {
        RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, nullptr, &key,
                        nullptr);
    }
    ~TestKey() {
        RegCloseKey(key);
        RegDeleteKeyW(HKEY_CURRENT_USER, path.c_str());
    }
    void set(const wchar_t* name, DWORD type, const Bytes& bytes) {
        Bytes padded = bytes;  // the byte after an unterminated string must not be a zero
        padded.resize(bytes.size() + 2, 1);
        RegSetValueExW(key, name, 0, type, padded.data(), static_cast<DWORD>(bytes.size()));
    }
    // Every value with its exact type and bytes.
    std::map<std::wstring, std::pair<DWORD, Bytes>> all() const {
        std::map<std::wstring, std::pair<DWORD, Bytes>> values;
        for (DWORD i = 0;; ++i) {
            wchar_t name[256];
            DWORD length = 256, size = 4096, type = 0;
            Bytes bytes(size);
            if (RegEnumValueW(key, i, name, &length, nullptr, &type, bytes.data(), &size) != ERROR_SUCCESS) return values;
            bytes.resize(size);
            values[name] = {type, bytes};
        }
    }
    const std::wstring path = L"Software\\DrutaTest-" + std::filesystem::path(new_id()).wstring();
    HKEY key = nullptr;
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
bool contains(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

// Runs the entry point and closes any message it shows; -1 when the arguments are not for it.
std::string shown;
LRESULT CALLBACK close_message(int code, WPARAM window, LPARAM data) {
    if (code == HCBT_ACTIVATE) {
        const HWND dialog = reinterpret_cast<HWND>(window);
        wchar_t text[1024]{};
        GetDlgItemTextW(dialog, 0xFFFF, text, 1024);
        shown = utf8(text);
        EndDialog(dialog, IDOK);
    }
    return CallNextHookEx(nullptr, code, window, data);
}
int run(std::vector<std::wstring> arguments, bool administrator = true) {
    arguments.insert(arguments.begin(), L"Druta.exe");
    std::vector<wchar_t*> given;
    for (std::wstring& argument : arguments) given.push_back(argument.data());
    shown.clear();
    const HHOOK hook = SetWindowsHookExW(WH_CBT, close_message, nullptr, GetCurrentThreadId());
    int code = -1;
    const bool taken = dispatch(static_cast<int>(given.size()), given.data(), code, administrator);
    UnhookWindowsHookEx(hook);
    return taken ? code : -1;
}

std::wstring dead_process() {  // the number of a process that has ended, kept from being reused
    static const PROCESS_INFORMATION process = [] {
        wchar_t path[MAX_PATH], silent[] = L"child";
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        const std::wstring mode = environment(kChildMode);
        SetEnvironmentVariableW(kChildMode, L"silent");
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION started{};
        CreateProcessW(path, silent, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &started);
        SetEnvironmentVariableW(kChildMode, mode.empty() ? nullptr : mode.c_str());
        WaitForSingleObject(started.hProcess, 10000);
        return started;
    }();
    return std::to_wstring(process.dwProcessId);
}

Json saved_receipt(Private& machine, const char* state) {
    const std::string id = new_id();
    const auto path = machine.host.directory() / (id + ".json");
    const Json receipt{{"schema", 1}, {"id", id}, {"path", path.u8string()}, {"target", kTarget}, {"state", state},
                       {"uuid", "GPU-aaaa"}, {"ok", true}, {"reboot_required", true}, {"message", "old"},
                       {"changes", Json::object()}, {"before", Json::object()}, {"after", Json::object()}};
    machine.host.save(path, receipt);
    return receipt;
}

}  // namespace

TEST(host_registry_values_are_exact) {
    TestKey key;
    const Bytes text{'o', 0, 'n', 0, 0, 0}, unterminated{'o', 0, 'n', 0}, two{'a', 0, 0, 0, 'b', 0, 0, 0, 0, 0};
    key.set(L"romOverride00", REG_BINARY, {0, 255, 16});
    key.set(L"RMOVERRIDE", REG_DWORD, {1, 0, 0, 0});
    key.set(L"enablegpufirmware", REG_SZ, text);
    key.set(L"RmPerfLimitsOverride", REG_QWORD, {1, 2, 3, 4, 5, 6, 7, 8});
    key.set(L"RMClkVfOverride", REG_DWORD, {0xFF, 0xFF, 0xFF, 0xFF});
    key.set(L"FixBlackScreenIssue", REG_DWORD, {1, 2});  // not a DWORD, whatever its type says
    key.set(L"RMHwSpeedoOverride", REG_SZ, unterminated);
    key.set(L"RMHwSpeedo1Override", REG_MULTI_SZ, two);
    key.set(L"RMHwSpeedo2Override", REG_NONE, {});
    key.set(L"DriverDesc", REG_SZ, text);
    key.set(L"romOverride0", REG_BINARY, {1});
    key.set(L"romOverride\x0660" L"0", REG_BINARY, {1});
    const auto original = key.all();

    const Json state = read_managed(key.key);
    CHECK_EQ(state.size(), 8u);
    CHECK_EQ(state["romOverride00"], (Json{{"type", 3}, {"value", "00ff10"}}));
    CHECK_EQ(state["enablegpufirmware"], (Json{{"type", 1}, {"value", "on"}}));
    CHECK_EQ(state["RMClkVfOverride"], (Json{{"type", 4}, {"value", 0xFFFFFFFFu}}));
    for (const auto& item : state.items())  // each kind is deleted and comes back byte for byte
        if (Json without = state; without.erase(item.key())) {
            replace_managed(key.key, state, without);
            CHECK(read_managed(key.key) == without);
            replace_managed(key.key, without, state);
            CHECK(key.all() == original);
        }
    replace_managed(key.key, state, Json::object());
    CHECK_EQ(key.all().size(), 4u);  // the four that are not ours
}

TEST(host_registry_replacement_is_a_transaction) {
    TestKey key;
    key.set(L"RmPerfLimitsOverride", REG_DWORD, {8, 0, 0, 0});
    const Json before = read_managed(key.key);
    Json after = before;
    after["romOverride00"] = {{"type", 3}, {"value", "0011"}};
    after["RmPerfLimitsOverride"]["value"] = 9;
    const auto original = key.all();
    CHECK(contains(refusal([&] { replace_managed(key.key, after, before); }), "changed since the preview"));
    Json foreign = after;
    foreign["DriverDesc"] = {{"type", 4}, {"value", 1}};
    CHECK(contains(refusal([&] { replace_managed(key.key, before, foreign); }), "unrelated registry value"));

    // A value in the middle cannot be written: those before it are put back.
    for (const Json& broken : {Json{{"type", 4}, {"value", -1}}, Json{{"type", 3}, {"value", "zz"}}, Json{{"type", 3}},
                               Json{{"value", 1}}}) {
        Json partial = after;
        partial["romOverride01"] = broken;
        partial["romOverride02"] = after["romOverride00"];
        CHECK(refusal([&] { replace_managed(key.key, before, partial); }) != "accepted");
        CHECK(key.all() == original);
    }
    // A read-only handle writes nothing.
    HKEY reader = nullptr;
    RegOpenKeyExW(HKEY_CURRENT_USER, key.path.c_str(), 0, KEY_READ, &reader);
    CHECK(refusal([&] { replace_managed(reader, before, after); }) != "accepted");
    CHECK(key.all() == original);
    RegCloseKey(reader);
    replace_managed(key.key, before, after);
    CHECK(read_managed(key.key) == after);
}

TEST(host_registry_undo_leaves_concurrent_changes_alone) {
    TestKey key;
    key.set(L"EnableGpuFirmware", REG_DWORD, {8, 0, 0, 0});
    const Json before = read_managed(key.key);
    Json after = before;
    after["EnableGpuFirmware"]["value"] = 9;
    for (int i = 10; i < 100; ++i)  // time for the other program
        after["romOverride" + std::to_string(i)] = {{"type", 3}, {"value", std::string(20000, '0')}};
    // Something else changes the first value as soon as it is written. One try can miss that moment.
    std::string message;
    for (int attempt = 0; attempt < 50 && !contains(message, "Concurrent registry change"); ++attempt) {
        replace_managed(key.key, read_managed(key.key), before);
        std::atomic<bool> watching = false, stop = false;
        std::thread other([&] {
            const auto value = [&] {
                DWORD number = 0, size = sizeof(number);
                RegQueryValueExW(key.key, L"EnableGpuFirmware", nullptr, nullptr, reinterpret_cast<BYTE*>(&number), &size);
                return number;
            };
            for (watching = true; value() != 9;)
                if (stop) return;
            key.set(L"EnableGpuFirmware", REG_DWORD, {77, 0, 0, 0});
        });
        while (!watching) Sleep(0);
        message = refusal([&] { replace_managed(key.key, before, after); });
        stop = true;
        other.join();
    }
    CHECK_EQ(message, "Concurrent registry change to EnableGpuFirmware; recovery is required");
    CHECK_EQ(read_managed(key.key), (Json{{"EnableGpuFirmware", {{"type", 4}, {"value", 77}}}}));
}

TEST(host_command_lines_survive_quoting) {
    Private machine;
    machine.child(L"record");
    const Json receipt = saved_receipt(machine, "prepared");
    const std::vector<std::wstring> odd{L"plain", L"", L" two words ", L"C:\\dir\\", L"C:\\my dir\\", L"a\"b", L"\\\"", L"\\\\\"\\\\",
                                        L"%PATH%", L"^&|<>", L"\x00E9\x4E2D", L"\""};
    launch_helper(receipt, true, odd);
    const Json arguments = machine.recorded();
    Json expected{"--registry-overrides", receipt["path"], "restore", kSlot, std::to_string(GetCurrentProcessId()),
                  "--relaunch"};
    for (const std::wstring& one : odd) expected.push_back(utf8(one));
    CHECK_EQ(arguments, expected);
    launch_helper(receipt, false, {});
    CHECK_EQ(machine.recorded().size(), 5u);
}

TEST(host_entry_points_refuse_what_they_do_not_understand) {
    Private machine;
    fake::Card card;
    const Json receipt = saved_receipt(machine, "prepared");
    const std::filesystem::path folder = machine.host.directory();
    const std::wstring path = path_of(receipt), slot = L"0000:01:00.0",
                       pid = dead_process(), id = std::filesystem::path(new_id());
    CHECK_EQ(run({}), -1);
    CHECK_EQ(run({L"--gpu", slot}), -1);

    // The child modes fail silently, and leave no file.
    const auto files = [&] {
        return std::distance(std::filesystem::directory_iterator(folder), std::filesystem::directory_iterator());
    };
    const auto before = files();
    const std::wstring probe = folder / (L"probe-" + id + L".json");
    for (const std::vector<std::wstring>& arguments : std::initializer_list<std::vector<std::wstring>>{
             {L"--registry-snapshot"},
             {L"--registry-snapshot", slot, probe, path},
             {L"--registry-snapshot", slot, folder / L"probe-1.json", path, L"vfe"},
             {L"--registry-snapshot", slot, folder / (id + L".json"), path, L"vfe"},
             {L"--registry-snapshot", slot, L"probe-" + id + L".json", path, L"vfe"},
             {L"--registry-snapshot", slot, machine.folder / (L"probe-" + id + L".json"), path, L"vfe"},
             {L"--registry-snapshot", slot, probe, folder / (id + L".json"), L"vfe"},
             {L"--registry-snapshot", L"0000:07:00.0", probe, path, L"vfe"},
             {L"--registry-replay", path},
             {L"--registry-replay", path, path},
             {L"--registry-replay", folder / (L"voltage-replay-" + id + L".request.json"),
              folder / (L"voltage-replay-" + id + L".result.json")}}) {
        CHECK_EQ(run(arguments), 1);
        CHECK_EQ(shown, "");
    }
    CHECK_EQ(files(), before);

    // The helper explains itself, opens nothing and changes nothing.
    const auto told = [&](const std::vector<std::wstring>& arguments, const char* message) {
        CHECK_EQ(run(arguments), 1);
        if (!CHECK(contains(shown, message))) std::printf("  shown: %s\n", shown.c_str());
    };
    machine.child(L"record");
    const std::wstring mode = L"--registry-overrides", own = std::to_wstring(GetCurrentProcessId());
    told({mode, path, L"apply", slot}, "Invalid registry helper arguments");
    told({mode, path, L"apply", slot, pid, L"--other"}, "Invalid registry helper arguments");
    told({mode, path, L"undo", slot, pid}, "Invalid registry helper action");
    for (const wchar_t* number : {L"", L"-1", L"5x", L"99999999999"})
        told({mode, path, L"apply", slot, number}, "Invalid registry helper process");
    told({mode, path, L"apply", slot, own}, "still running");
    told({mode, path, L"apply", slot, L"0"}, "still running");
    told({L"--registry-recover"}, "Usage");
    told({L"--registry-recover", slot}, "No saved registry transaction");
    std::ofstream(folder / "active-0.json") << "{\"receipt\": ";
    told({L"--registry-recover", slot}, "Registry overrides: ");

    // Without administrator rights it could only spoil the receipt that is to be restored.
    std::ofstream(folder / "active-0.json") << Json{{"receipt", receipt["path"]}}.dump();
    const auto present = files();
    CHECK_EQ(run({L"--registry-recover", slot}, false), 1);
    CHECK(contains(shown, "administrator rights") && contains(shown, "Nothing was changed"));
    CHECK_EQ(files(), present);
    CHECK(!std::filesystem::exists(machine.folder / "child.json"));
    CHECK(load_receipt(machine.host, path) == receipt);
}

TEST(host_helper_reopens_druta_with_the_result) {
    Private machine;
    machine.child(L"record");
    const std::wstring pid = dead_process(), mode = L"--registry-overrides", slot = L"0000:01:00.0";
    const auto helped = [&](const std::filesystem::path& path, const std::wstring& expected_slot, const std::string& uuid) {
        CHECK_EQ(run({mode, path, L"apply", expected_slot, pid, L"--relaunch", L"--keep", L"a b"}), 1);
        CHECK_EQ(shown, "");
        const Json arguments = machine.recorded();
        Json expected{"--keep", "a b", "--gpu", utf8(expected_slot), "--recovery-result", arguments.at(5)};
        if (!uuid.empty()) expected.insert(expected.end(), {"--expect-uuid", uuid});
        CHECK_EQ(arguments, expected);
        return read_device_recovery_receipt(std::filesystem::u8path(arguments.at(5).get<std::string>()),
                                            device_recovery_directory(), utf8(expected_slot), uuid);
    };
    // A used receipt is refused by the engine; its earlier outcome is not repeated.
    const Json receipt = saved_receipt(machine, "restored");
    const std::filesystem::path path = path_of(receipt);
    DeviceRecoveryReceipt result = helped(path, slot, "GPU-aaaa");
    CHECK(!result.ok && !result.uncertain);
    CHECK(contains(result.message, "already used") && contains(result.message, receipt["id"].get<std::string>().c_str()));

    // Another GPU's receipt, and one that is gone: the GPU the user had open comes back.
    machine.host.save(path, receipt);
    result = helped(path, L"0000:02:00.0", "");
    CHECK(!result.ok && !result.reboot_required && contains(result.message, "belongs to another GPU"));
    CHECK(load_receipt(machine.host, path) == receipt);
    std::filesystem::remove(path);
    CHECK(!helped(path, slot, "").ok);

    // Another helper owns the adapter.
    const Json busy = saved_receipt(machine, "prepared");
    const std::string instance = fold(kTarget["instance_id"]);
    const std::string name = "Local\\DrutaRegistry-" + sha256(Bytes(instance.begin(), instance.end()));
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr), done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::function<void()> own = [&] {
        const HANDLE mutex = CreateMutexA(nullptr, TRUE, name.c_str());
        SetEvent(ready);
        WaitForSingleObject(done, 10000);
        ReleaseMutex(mutex);
        CloseHandle(mutex);
    };
    const HANDLE owner = CreateThread(
        nullptr, 0, [](void* call) { return (*static_cast<std::function<void()>*>(call))(), DWORD{0}; }, &own, 0, nullptr);
    WaitForSingleObject(ready, 10000);
    result = helped(path_of(busy), slot, "GPU-aaaa");
    CHECK(contains(result.message, "Another registry transaction") && !result.reboot_required);
    CHECK(load_receipt(machine.host, path_of(busy)) == busy);
    SetEvent(done);
    WaitForSingleObject(owner, 10000);
    for (const HANDLE handle : {owner, ready, done}) CloseHandle(handle);
}

TEST(host_reopens_druta_only_with_arguments_it_accepts) {
    Private machine;
    machine.child(L"record");
    const std::wstring slot = L"0000:01:00.0";
    Json receipt = saved_receipt(machine, "restored");  // refused as used, which is a result like any other
    const auto reopened = [&](std::vector<std::wstring> relaunch) {
        std::vector<std::wstring> arguments{L"--registry-overrides", path_of(receipt), L"apply", slot, dead_process(), L"--relaunch"};
        arguments.insert(arguments.end(), relaunch.begin(), relaunch.end());
        CHECK_EQ(run(arguments), 1);
        std::vector<std::wstring> given{L"Druta.exe"};
        for (const Json& one : machine.recorded()) given.push_back(std::filesystem::u8path(one.get<std::string>()).wstring());
        LaunchOptions options;
        if (!CHECK(parse_launch_options(given, options))) std::printf("  %s\n", utf8(given.back()).c_str());
        CHECK_EQ(options.slot, kSlot);
        read_device_recovery_receipt(options.recovery_receipt, device_recovery_directory(), options.slot, options.expected_uuid);
        return options;
    };
    const std::vector<std::wstring> modes{L"--classic", L"--page", L"advanced", L"--restore-xoc", L"--restore-rail-limits",
                                          L"--restore-i2c-rail"};
    std::vector<std::wstring> identified = modes;
    identified.insert(identified.end(), {L"--expect-uuid", L"GPU-now"});

    LaunchOptions options = reopened(modes);  // the receipt knows its GPU
    CHECK(options.expected_uuid == "GPU-aaaa" && options.restore_modes.xoc && options.restore_modes.i2c_rail);
    options = reopened(identified);
    CHECK(options.expected_uuid == "GPU-now" && options.restore_modes.rail_limits);

    // Older receipts, and drivers that report no UUID.
    receipt.erase("uuid");
    receipt["state"] = "restored";
    machine.host.save(path_of(receipt), receipt);
    options = reopened(identified);
    CHECK(options.expected_uuid == "GPU-now" && options.restore_modes.xoc);
    options = reopened(modes);
    CHECK(options.expected_uuid.empty() && !options.restore_modes.any());
    CHECK(options.page == Page::advanced && options.presentation == Presentation::classic);
}

TEST(host_reads_answers_of_fresh_processes) {
    Private machine;
    const Json receipt = saved_receipt(machine, "prepared");
    const auto files = [&](const std::string& prefix) {
        std::size_t count = 0;
        for (const auto& file : std::filesystem::directory_iterator(machine.host.directory()))
            count += file.path().filename().u8string().rfind(prefix, 0) == 0;
        return count;
    };
    machine.child(L"snapshot");
    const Snapshot snapshot = machine.host.observe(receipt, {"image", "vfe"});
    CHECK(snapshot.target == target_of(receipt));
    CHECK(snapshot.image == (Bytes{0, 255, 16}));
    CHECK_EQ(snapshot.values, (Json{{"names", "image,vfe"}, {"vfe_error", "not ready"}}));
    CHECK_EQ(files("probe-"), 0u);
    machine.child(L"silent");
    CHECK(refusal([&] { machine.host.observe(receipt, {"vfe"}); }) != "accepted");

    const Target target = target_of(receipt);
    const auto replay = [&](const Json& result) {
        write_profile((machine.folder / "child.json").wstring(), result);
        machine.child(L"result");
        return machine.host.replay(target, {{"schema", 1}}, std::string(64, 'a'));
    };
    const Json good{{"attempted", true}, {"result", {{"verified", true}}}, {"error", nullptr}};
    CHECK_EQ(replay(good), good["result"]);
    Json other = good;
    other["job_id"] = new_id();
    CHECK(contains(refusal([&] { replay(other); }), "another request"));
    other = good;
    other["attempted"] = false;
    CHECK(refusal([&] { replay(other); }) != "accepted");
    other["error"] = "The rails refused";
    CHECK_EQ(refusal([&] { replay(other); }), "The rails refused");
    machine.child(L"silent");
    CHECK(refusal([&] { machine.host.replay(target, {{"schema", 1}}, std::string(64, 'a')); }) != "accepted");
    CHECK_EQ(files("voltage-replay-"), 9u);  // five requests and four results stay as evidence
}

TEST(host_replay_child_sends_once_and_only_to_the_expected_gpu) {
    struct FakeHost : Private, WindowsHost {
        Target found = target_of({{"target", kTarget}});
        Target resolve(dc_gpu*) override { return found; }
    } machine;
    VoltageRig rig;
    fake::RmDriver driver{rig.card, fake::policy_abi("modern"), {{2, {33, 0, 0, 100000, 360000, 450000}}}};
    share_transport(rig, driver);
    rig.boost = 15;
    Bytes image(64, 7);
    rig.card.nvapi[0xFC13EE11] = fake::bind<int(void*, void*)>([&](void*, void* data) {
        struct {
            fake::u32 version, size;
            std::uint8_t* buffer;
        } packet;
        std::memcpy(&packet, data, sizeof(packet));
        std::copy(image.begin(), image.end(), packet.buffer);
        packet.size = static_cast<fake::u32>(image.size());
        std::memcpy(data, &packet, sizeof(packet));
        return 0;
    });
    const Json capture = read_requests(rig.card.open());
    rig.card.close();
    const std::filesystem::path folder = machine.directory();
    struct Job {
        std::filesystem::path request, attempt, result;
    };
    const auto job = [&](const Json& saved = Json()) {
        const std::string id = new_id();
        const auto path = [&](const char* kind) { return folder / ("voltage-replay-" + id + kind); };
        write_profile(path(".request.json").wstring(), {{"job_id", id},
                                                        {"target", kTarget},
                                                        {"saved", saved.is_null() ? capture : saved},
                                                        {"expected_image_sha256", sha256(image)}});
        return Job{path(".request.json"), path(".attempt.json"), path(".result.json")};
    };
    const auto send = [&](const Job& one) { return replay_child(machine, one.request, one.result); };
    const auto result = [&](const Job& one) { return read_profile(one.result.wstring()); };

    const Job good = job();
    bool marked = false;
    rig.offsets = {};
    rig.boost = 0;
    rig.on_set = [&](const std::uint8_t* packet) {
        marked = std::filesystem::exists(good.attempt) && !std::filesystem::exists(good.result);
        return rig.accept(packet);
    };
    CHECK_EQ(send(good), 0);
    CHECK(marked);  // on disk before the only SET
    CHECK_EQ(rig.sets.size(), 1u);
    Json outcome = result(good);
    CHECK_EQ(outcome["attempted"], true);
    CHECK_EQ(outcome["result"]["verified"], true);
    CHECK_EQ(rig.boost, 15);
    CHECK(refusal([&] { send(good); }) != "accepted");
    std::filesystem::remove(good.result);  // the crash after the SET: uncertain, and never sent again
    CHECK(refusal([&] { send(good); }) != "accepted");
    CHECK_EQ(rig.sets.size(), 1u);

    const auto refused = [&](const Job& one) {
        CHECK_EQ(send(one), 1);
        const Json refusal = result(one);
        CHECK(refusal["attempted"] == false && refusal["error"].is_string());
        CHECK(!std::filesystem::exists(one.attempt));
        CHECK_EQ(rig.sets.size(), 1u);
    };
    Job one = job();
    image[0] = 8;
    refused(one);
    image[0] = 7;
    machine.found.driver_key += "2";
    refused(job());
    machine.found = target_of({{"target", kTarget}});

    // A SET that failed is reported with what is known, not hidden.
    rig.on_set = [](const std::uint8_t*) { return -5; };
    rig.boost = 0;
    one = job();
    CHECK_EQ(send(one), 1);
    outcome = result(one);
    CHECK_EQ(outcome["attempted"], true);
    CHECK_EQ(outcome["result"]["verified"], false);
    CHECK_EQ(rig.sets.size(), 2u);
}

TEST(host_snapshot_child_reads_each_observation_by_itself) {
    struct FakeHost : Private, WindowsHost {
        Target resolve(dc_gpu*) override { return target_of({{"target", kTarget}}); }
    } machine;
    fake::Card card;  // it has neither an image getter nor model inputs
    const Json receipt = saved_receipt(machine, "prepared");
    const std::filesystem::path output = machine.directory() / ("probe-" + new_id() + ".json");
    CHECK_EQ(snapshot_child(machine, kSlot, output, path_of(receipt),
                            "image,vfe,unknown"), 0);
    const Json document = read_profile(output.wstring());
    CHECK_EQ(document["target"], kTarget);
    CHECK_EQ(document["values"].size(), 3u);
    CHECK_EQ(document["values"]["unknown_error"], "Unknown driver observation unknown");
    CHECK(document["values"].contains("image_error") && document["values"].contains("vfe_error"));
    const std::string id = new_id();
    for (const auto& other : {machine.folder / ("probe-" + id + ".json"), machine.directory() / (id + ".json"),
                              machine.directory() / ("probe-" + id + ".txt"), std::filesystem::path("probe-" + id + ".json")}) {
        CHECK_EQ(refusal([&] { snapshot_child(machine, kSlot, other, path_of(receipt), "vfe"); }), "Invalid private file");
        CHECK(!std::filesystem::exists(other));
    }
}
