// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "host.h"

#include <windows.h>

#include <algorithm>
#include <cwctype>
#include <regex>

#include "device_recovery.h"
#include "device_restart.h"
#include "profile_io.h"
#include "registry.h"
#include "voltage_requests.h"
#include "voltage_scaffold_receipt.h"

namespace druta::ui::overrides {
namespace {

constexpr DWORD kSnapshotTimeout = 60000, kReplayTimeout = 55000, kParentTimeout = 45000;

std::string windows_error(const char* what, DWORD code) {
    return std::string(what) + " (Windows error " + std::to_string(code) + ")";
}
void check(LSTATUS status, const char* what) {
    if (status != ERROR_SUCCESS) fail(windows_error(what, static_cast<DWORD>(status)));
}
std::wstring wide(const std::string& text) { return std::filesystem::u8path(text).wstring(); }
std::string narrow(const std::wstring& text) { return std::filesystem::path(text).u8string(); }
Json target_json(const Target& target) {
    return {{"slot", target.slot}, {"instance_id", target.instance_id}, {"driver_key", target.driver_key}};
}

struct Handle {
    explicit Handle(HANDLE handle) : value(handle) {}
    ~Handle() {
        if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value);
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    HANDLE value;
};
struct Key {
    Key(const std::string& path, REGSAM access) {
        check(RegOpenKeyExW(HKEY_LOCAL_MACHINE, wide(path).c_str(), 0, access | KEY_WOW64_64KEY, &value),
              "The driver's registry key could not be opened");
    }
    ~Key() { RegCloseKey(value); }
    Key(const Key&) = delete;
    Key& operator=(const Key&) = delete;
    HKEY value = nullptr;
};

// ---- registry values --------------------------------------------------------------------------------------

struct Raw {
    DWORD type = 0;
    std::vector<BYTE> bytes;
};
std::vector<BYTE> text_bytes(const std::string& text) {
    const std::wstring value = wide(text);
    const BYTE* bytes = reinterpret_cast<const BYTE*>(value.c_str());
    return {bytes, bytes + (value.size() + 1) * sizeof(wchar_t)};
}
Json encode(const Raw& raw) {
    if (raw.type == REG_DWORD && raw.bytes.size() == 4) return {{"type", kDword}, {"value", u32(raw.bytes, 0)}};
    if (raw.type == REG_BINARY) return {{"type", kBinary}, {"value", hex(raw.bytes)}};
    if ((raw.type == REG_SZ || raw.type == REG_EXPAND_SZ) && raw.bytes.size() % 2 == 0) {
        std::string text;
        for (std::size_t at = 0; at + 2 < raw.bytes.size(); at += 2) text += static_cast<char>(raw.bytes[at]);
        const bool plain = std::all_of(text.begin(), text.end(), [](char c) { return c >= ' ' && c <= '~'; });
        if (plain && text_bytes(text) == raw.bytes) return {{"type", raw.type}, {"value", text}};
    }
    return {{"type", raw.type}, {"raw", hex(raw.bytes)}};  // unexpected, but restored exactly
}
Raw decode(const Json& entry) {
    Raw raw;
    require(integer_in(member(entry, "type"), 0, UINT32_MAX), "A saved registry value has no type");
    raw.type = entry["type"].get<DWORD>();
    const Json& value = member(entry, "value");
    if (raw.type == REG_DWORD && value.is_number_integer()) {
        require(integer_in(value, 0, UINT32_MAX), "A saved registry number is out of range");
        raw.bytes.resize(4);
        put32(raw.bytes, 0, value.get<std::uint32_t>());
        return raw;
    }
    if ((raw.type == REG_SZ || raw.type == REG_EXPAND_SZ) && value.is_string()) {
        raw.bytes = text_bytes(value.get<std::string>());
        return raw;
    }
    const Json& text = raw.type == REG_BINARY ? value : member(entry, "raw");
    require(text.is_string(), "A saved registry value is not understood");
    raw.bytes = unhex(text, text.get_ref<const std::string&>().size() / 2);
    return raw;
}
void set_value(HKEY key, const std::string& name, const Json& entry) {
    Raw raw = decode(entry);
    const DWORD size = static_cast<DWORD>(raw.bytes.size());
    raw.bytes.insert(raw.bytes.end(), 2, 0xFF);  // Windows appends a zero that follows an unterminated string
    check(RegSetValueExW(key, wide(name).c_str(), 0, raw.type, raw.bytes.data(), size),
          "A registry value could not be written");
}
void delete_value(HKEY key, const std::string& name) {
    check(RegDeleteValueW(key, wide(name).c_str()), "A registry value could not be deleted");
}

// ---- targets ---------------------------------------------------------------------------------------------

// Windows' current driver key of the device, readable even when the GPU did not start.
std::string driver_key(const std::string& instance_id) {
    static const std::regex instance(R"(PCI\\VEN_10DE&DEV_[0-9A-F]{4}&SUBSYS_[0-9A-F]{8}(&[A-Z0-9_]+)*\\[^\\]+)",
                                     std::regex::icase),
        mapping(R"(\{4d36e968-e325-11ce-bfc1-08002be10318\}\\[0-9]{4})", std::regex::icase);
    require(std::regex_match(instance_id, instance), "The saved target is not an NVIDIA PCI device");
    const Key key("SYSTEM\\CurrentControlSet\\Enum\\" + instance_id, KEY_QUERY_VALUE);
    wchar_t text[256]{};
    DWORD type = 0, size = sizeof(text) - sizeof(wchar_t);
    check(RegQueryValueExW(key.value, L"Driver", nullptr, &type, reinterpret_cast<BYTE*>(text), &size),
          "Windows has no driver for the saved GPU");
    require(type == REG_SZ && std::regex_match(narrow(text), mapping),
            "Windows returned an unexpected display-driver key");
    return "SYSTEM\\CurrentControlSet\\Control\\Class\\" + narrow(text);
}
void check_target(const Target& target) {
    require(fold(driver_key(target.instance_id)) == fold(target.driver_key),
            "Windows' driver registry mapping differs from the saved target", Fault::identity);
}
DeviceRestartTarget device(const Target& target) {
    DeviceRestartTarget found = resolve_restart_target(target.slot, enumerate_restart_targets());
    require(fold(narrow(found.instance_id)) == fold(target.instance_id), "The PCI device changed before the restart",
            Fault::identity);
    return found;
}

struct Gpu {
    explicit Gpu(const std::string& slot) {
        if (dc_gpu_open(slot.c_str(), &value) != DC_OK) fail("The selected GPU could not be opened", Fault::transient);
    }
    ~Gpu() { dc_gpu_close(value); }
    Gpu(const Gpu&) = delete;
    Gpu& operator=(const Gpu&) = delete;
    dc_gpu* value = nullptr;
};

// ---- processes -------------------------------------------------------------------------------------------

std::wstring executable() {
    std::wstring path(32768, L'\0');
    const DWORD size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    require(size && size < path.size(), "Druta's own path is unavailable");
    path.resize(size);
    return path;
}
std::wstring command_line(const std::vector<std::wstring>& arguments) {
    std::wstring line = L"\"" + executable() + L"\"";
    for (const std::wstring& argument : arguments) {
        line += L" \"";
        std::size_t slashes = 0;
        for (const wchar_t c : argument) {
            if (c == L'"') line.append(slashes + 1, L'\\');
            slashes = c == L'\\' ? slashes + 1 : 0;
            line += c;
        }
        line.append(slashes, L'\\');
        line += L'"';
    }
    return line;
}
PROCESS_INFORMATION start(const std::vector<std::wstring>& arguments) {
    std::wstring line = command_line(arguments);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable().c_str(), line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                        &startup, &process))
        fail(windows_error("Druta could not be started", GetLastError()));
    CloseHandle(process.hThread);
    return process;
}
// The exit code. A child that does not finish is stopped.
DWORD run(const std::vector<std::wstring>& arguments, DWORD timeout, const char* what) {
    const Handle child(start(arguments).hProcess);
    if (WaitForSingleObject(child.value, timeout) != WAIT_OBJECT_0) {
        TerminateProcess(child.value, 1);
        WaitForSingleObject(child.value, 5000);
        fail(std::string(what) + " did not finish");
    }
    DWORD code = 1;
    GetExitCodeProcess(child.value, &code);
    return code;
}

// One helper owns this adapter across staging, restart and verification.
class AdapterLock {
public:
    explicit AdapterLock(const Target& target)
        : mutex_(CreateMutexW(nullptr, FALSE, name(target).c_str())) {
        require(mutex_.value != nullptr, "The registry transaction lock is unavailable");
        const DWORD status = WaitForSingleObject(mutex_.value, 0);
        require(status == WAIT_OBJECT_0 || status == WAIT_ABANDONED,
                "Another registry transaction is operating on this GPU");
    }
    ~AdapterLock() { ReleaseMutex(mutex_.value); }

private:
    static std::wstring name(const Target& target) {
        const std::string id = fold(target.instance_id);
        return L"Local\\DrutaRegistry-" + wide(sha256(Bytes(id.begin(), id.end())));
    }
    Handle mutex_;
};

}  // namespace

// ---- the child modes -------------------------------------------------------------------------------------

static std::filesystem::path private_path(Host& host, const std::wstring& given, const std::wstring& prefix) {
    const std::filesystem::path path(given);
    const std::string stem = path.stem().u8string(), lead = narrow(prefix);
    std::error_code error;
    require(path.is_absolute() && path.extension() == L".json" && stem.rfind(lead, 0) == 0 &&
                is_id(stem.substr(lead.size(), 32)) &&
                std::filesystem::equivalent(path.parent_path(), host.directory(), error) && !error,
            "Invalid private file");
    return path;
}

int snapshot_child(Host& host, const std::string& slot, const std::wstring& output, const std::wstring& receipt_path,
                   const std::string& names) {
    const auto path = private_path(host, output, L"probe-");
    const Json receipt = load_receipt(host, receipt_path);
    const Gpu gpu(slot);
    const Target target = host.resolve(gpu.value);
    Json document = {{"target", target_json(target)}, {"values", Json::object()}};
    std::string rest = names;
    while (!rest.empty()) {
        const std::size_t end = std::min(rest.find(','), rest.size());
        const std::string name = rest.substr(0, end);
        rest.erase(0, end + 1);
        try {
            document["values"][name] =
                name == kImage ? Json(hex(read_image(gpu.value))) : read_observation(gpu.value, name, receipt);
        } catch (const std::exception& error) {
            document["values"][name + "_error"] = readable(error);
        }
    }
    host.save(path, document);
    return 0;
}

// The request, the attempt marker and the result are separate files that are
// never overwritten. The marker is on disk before the SET, so a result that is
// missing after a crash is known to be uncertain and is never sent again.
int replay_child(Host& host, const std::wstring& input, const std::wstring& output) {
    const auto request_path = private_path(host, input, L"voltage-replay-");
    const Json request = read_profile(request_path.wstring());
    const std::string id = member(request, "job_id").get<std::string>();
    require(is_id(id), "Invalid voltage replay job");
    const auto job = [&](const char* kind) { return host.directory() / ("voltage-replay-" + id + kind); };
    const auto result_path = job(".result.json"), attempt_path = job(".attempt.json");
    require(request_path == job(".request.json") && std::filesystem::path(output) == result_path &&
                !std::filesystem::exists(result_path) && !std::filesystem::exists(attempt_path),
            "Invalid voltage replay job");
    Json outcome = {{"job_id", id}, {"attempted", false}, {"result", nullptr}, {"error", nullptr}};
    try {
        const Target target = target_of(request);
        const Gpu gpu(target.slot);
        require(host.resolve(gpu.value) == target, "Fresh replay process identifies another adapter", Fault::identity);
        require(sha256(read_image(gpu.value)) == request.at("expected_image_sha256"),
                "Fresh running image differs before voltage replay", Fault::identity);
        write_profile(attempt_path.wstring(), {{"job_id", id}, {"state", "attempted"}}, ProfileWriteMode::create_only);
        outcome["attempted"] = true;
        outcome["result"] = replay_requests(gpu.value, request.at("saved"));
        require(host.resolve(gpu.value) == target, "The replay target changed", Fault::identity);
    } catch (const ReplayError& error) {
        outcome["result"] = error.result;
        outcome["error"] = readable(error);
    } catch (const std::exception& error) {
        outcome["error"] = readable(error);
    }
    write_profile(result_path.wstring(), outcome, ProfileWriteMode::create_only);
    return outcome["error"].is_null() ? 0 : 1;
}

namespace {

void show(const std::string& message) {
    MessageBoxW(nullptr, wide(message).c_str(), L"Druta", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
}

// Reopens the application with the outcome, which its recovery-result page shows.
void reopen(const Json& receipt, std::vector<std::wstring> arguments) {
    const std::string slot = target_of(receipt).slot;
    const Json& uuid = member(receipt, "uuid");
    std::string expected = uuid.is_string() ? uuid.get<std::string>() : "";
    const auto given = std::find(arguments.begin(), arguments.end(), L"--expect-uuid");
    if (given != arguments.end() && given + 1 != arguments.end()) {
        expected = narrow(*(given + 1));
        arguments.erase(given, given + 2);
    }
    if (expected.empty())
        arguments.erase(std::remove_if(arguments.begin(), arguments.end(),
                                       [](const auto& one) { return one.rfind(L"--restore-", 0) == 0; }),
                        arguments.end());
    const std::wstring result = create_device_recovery_receipt(device_recovery_directory());
    write_profile(result, {{"format", "druta-device-recovery"},
                           {"version", 1},
                           {"slot", slot},
                           {"uuid", expected},
                           {"instance_id", target_of(receipt).instance_id},
                           {"ok", member(receipt, "ok") == true},
                           {"reboot_required", member(receipt, "reboot_required") == true},
                           {"uncertain", member(receipt, "state") == "recovery-required"},
                           {"message", member(receipt, "message").get<std::string>() + ". Details: " +
                                           member(receipt, "path").get<std::string>()}});
    arguments.insert(arguments.end(), {L"--gpu", wide(slot), L"--recovery-result", result});
    if (!expected.empty()) arguments.insert(arguments.end(), {L"--expect-uuid", wide(expected)});
    CloseHandle(start(arguments).hProcess);
}

// slot is the GPU the caller means; the receipt has to name the same one.
int helper(Host& host, const std::wstring& path, bool restore, const std::string& slot,
           const std::vector<std::wstring>& relaunch) {
    Json receipt = {{"path", narrow(path)}, {"target", target_json({slot, "unknown", "unknown"})}};
    try {
        Json loaded = load_receipt(host, path);
        require(target_of(loaded).slot == slot, "The receipt belongs to another GPU", Fault::identity);
        receipt = std::move(loaded);
        const AdapterLock lock(target_of(receipt));
        receipt = execute(receipt, restore, host);
    } catch (const std::exception& error) {
        receipt["ok"] = receipt["reboot_required"] = false;
        receipt["message"] = "Override helper failed: " + readable(error);
    }
    try {
        reopen(receipt, relaunch);
    } catch (const std::exception& error) {
        show(receipt["message"].get<std::string>() + "\nCould not reopen Druta: " + readable(error));
    }
    return receipt["ok"] == true ? 0 : 1;
}

bool wait_for_exit(const std::wstring& text) {
    require(!text.empty() && text.size() < 10 && text.find_first_not_of(L"0123456789") == std::wstring::npos,
            "Invalid registry helper process");
    const DWORD process_id = std::stoul(text);
    if (!process_id || process_id == GetCurrentProcessId()) return false;
    const Handle process(OpenProcess(SYNCHRONIZE, FALSE, process_id));
    if (!process.value) return GetLastError() == ERROR_INVALID_PARAMETER;  // already gone
    return WaitForSingleObject(process.value, kParentTimeout) == WAIT_OBJECT_0;
}

}  // namespace

// ---- WindowsHost ------------------------------------------------------------------------------------------

std::filesystem::path WindowsHost::directory() {
    std::wstring base(32768, L'\0');
    const DWORD size = GetEnvironmentVariableW(L"LOCALAPPDATA", base.data(), static_cast<DWORD>(base.size()));
    require(size && size < base.size(), "The local application data folder is unavailable");
    base.resize(size);
    const auto path = std::filesystem::path(base) / L"Druta" / L"registry-overrides";
    std::filesystem::create_directories(path);
    return path;
}
void WindowsHost::save(const std::filesystem::path& path, const Json& document) {
    write_profile(path.wstring(), document, ProfileWriteMode::replace_or_create, nullptr, kReceiptBytes);
}

Target WindowsHost::resolve(dc_gpu* gpu) {
    dc_gpu_identity identity{};
    identity.size = sizeof(identity);
    dc_target target{};
    target.size = sizeof(target);
    dc_error error{};
    error.size = sizeof(error);
    require(dc_gpu_identity_get(gpu, &identity) == DC_OK, "The selected GPU has no identity", Fault::identity);
    if (dc_gpu_vbios_target_bind(gpu, &target, &error) != DC_OK) fail(error.message, Fault::identity);
    const VoltageScaffoldWindowsTarget found = resolve_voltage_scaffold_windows_target(identity, target);
    return {found.slot, found.instance_id, found.driver_key};
}

std::optional<Target> WindowsHost::present(const std::string& slot) {
    try {
        const std::string instance = narrow(resolve_restart_target(slot, enumerate_restart_targets()).instance_id);
        return Target{slot, instance, driver_key(instance)};
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

Json read_managed(void* key) {
    Json state = Json::object();
    DWORD count = 0;
    check(RegQueryInfoKeyW(static_cast<HKEY>(key), nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &count, nullptr,
                           nullptr, nullptr, nullptr),
          "The driver's registry key could not be read");
    std::wstring name(16384, L'\0');
    for (DWORD index = 0; index < count; ++index) {
        DWORD length = static_cast<DWORD>(name.size()), size = 0;
        Raw raw;
        check(RegEnumValueW(static_cast<HKEY>(key), index, name.data(), &length, nullptr, &raw.type, nullptr, &size),
              "The driver's registry values could not be read");
        const std::wstring exact = name.substr(0, length);
        if (std::any_of(exact.begin(), exact.end(), [](wchar_t c) { return c > 126; }) || !is_managed(narrow(exact)))
            continue;
        raw.bytes.resize(size);
        check(RegQueryValueExW(static_cast<HKEY>(key), exact.c_str(), nullptr, &raw.type, raw.bytes.data(), &size),
              "A driver registry value could not be read");
        raw.bytes.resize(size);
        state[narrow(exact)] = encode(raw);
    }
    return state;
}

void replace_managed(void* handle, const Json& expected, const Json& desired) {
    const HKEY key = static_cast<HKEY>(handle);
    require(read_managed(key) == expected, "Registry settings changed since the preview; refresh before applying");
    std::vector<std::string> names;
    for (const Json* state : {&expected, &desired})
        for (const auto& value : state->items()) {
            require(is_managed(value.key()), "Transaction contains an unrelated registry value");
            if (member(expected, value.key()) != member(desired, value.key()) &&
                std::find(names.begin(), names.end(), value.key()) == names.end())
                names.push_back(value.key());
        }
    std::sort(names.begin(), names.end());
    const auto put = [&](const std::string& name, const Json& state) {
        state.contains(name) ? set_value(key, name, state[name]) : delete_value(key, name);
    };
    std::size_t written = 0;
    try {
        for (const std::string& name : names) {
            ++written;
            put(name, desired);
        }
        check(RegFlushKey(key), "The registry could not be flushed");
        require(read_managed(key) == desired, "Registry readback differs from the planned settings");
    } catch (const std::exception& error) {
        // Undo these writes only; never erase somebody else's concurrent edit.
        const Json actual = read_managed(key);
        while (written--) {
            const std::string& name = names[written];
            const Json& now = member(actual, name);
            if (now != member(expected, name) && now != member(desired, name))
                fail("Concurrent registry change to " + name + "; recovery is required");
            if (now != member(expected, name)) put(name, expected);
        }
        RegFlushKey(key);
        fail(error.what());
    }
}

Json WindowsHost::registry(const Target& target) {
    check_target(target);
    const Key key(target.driver_key, KEY_READ);
    return read_managed(key.value);
}
void WindowsHost::write_registry(const Target& target, const Json& expected, const Json& desired) {
    check_target(target);
    const Key key(target.driver_key, KEY_READ | KEY_SET_VALUE);
    replace_managed(key.value, expected, desired);
}

Snapshot WindowsHost::observe(const Json& receipt, const std::vector<std::string>& names) {
    const auto path = directory() / ("probe-" + new_id() + ".json");
    std::string list;
    for (const std::string& name : names) list += (list.empty() ? "" : ",") + name;
    const DWORD code = run({L"--registry-snapshot", wide(target_of(receipt).slot), path.wstring(),
                            wide(member(receipt, "path").get<std::string>()), wide(list)},
                           kSnapshotTimeout, "The fresh driver observation");
    if (code) fail("The fresh driver observation failed", Fault::transient);
    Json document = read_profile(path.wstring(), kReceiptBytes);
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    Snapshot snapshot{target_of(document), {}, std::move(document["values"])};
    const Json& image = member(snapshot.values, kImage);
    if (image.is_string()) {
        snapshot.image = unhex(image, image.get_ref<const std::string&>().size() / 2);
        snapshot.values.erase(kImage);
    }
    return snapshot;
}

Restart WindowsHost::restart(const Target& target) {
    DeviceRestartApi api;
    api.enumerate = enumerate_restart_targets;
    api.started = restart_target_started;
    api.launch_child = [](const DeviceRestartTarget& selected, std::uint32_t timeout) {
        return launch_clock_restart_child(executable(), selected, timeout);  // like the other BIOS overrides
    };
    const DeviceRestartResult result = restart_device(device(target), api);
    return {result.ok, result.reboot_required, result.message};
}

Json WindowsHost::replay(const Target& target, const Json& capture, const std::string& image_sha256) {
    const std::string id = new_id();
    const auto path = [&](const char* kind) { return directory() / ("voltage-replay-" + id + kind); };
    write_profile(path(".request.json").wstring(),
                  {{"job_id", id},
                   {"target", target_json(target)},
                   {"saved", capture},
                   {"expected_image_sha256", image_sha256}},
                  ProfileWriteMode::create_only);
    run({L"--registry-replay", path(".request.json").wstring(), path(".result.json").wstring()}, kReplayTimeout,
        "The voltage replay");
    const Json outcome = read_profile(path(".result.json").wstring());
    require(member(outcome, "job_id") == id, "The voltage replay result belongs to another request");
    const Json& error = member(outcome, "error");
    if (error.is_string()) fail(error.get<std::string>());
    require(member(outcome, "attempted") == true, "The voltage replay reported no attempt");
    return member(outcome, "result");
}

void WindowsHost::pause(unsigned milliseconds) { Sleep(milliseconds); }

// ---- entry points -------------------------------------------------------------------------------------------

void launch_helper(const Json& receipt, bool restore, const std::vector<std::wstring>& relaunch) {
    WindowsHost host;
    std::string conflict;
    try {
        conflict = order_conflict(receipt, restore, host);
    } catch (const std::exception&) {
        // The helper reads this again and reports what it cannot read.
    }
    if (!conflict.empty()) fail(conflict);
    std::vector<std::wstring> arguments{L"--registry-overrides", wide(member(receipt, "path").get<std::string>()),
                                        restore ? L"restore" : L"apply", wide(target_of(receipt).slot),
                                        std::to_wstring(GetCurrentProcessId())};
    if (!relaunch.empty()) {
        arguments.push_back(L"--relaunch");
        arguments.insert(arguments.end(), relaunch.begin(), relaunch.end());
    }
    CloseHandle(start(arguments).hProcess);
}

bool dispatch(int argc, wchar_t** argv, int& exit_code, bool administrator) {
    const std::vector<std::wstring> arguments(argv + std::min(argc, 1), argv + argc);
    if (arguments.empty()) return false;
    const std::wstring& mode = arguments[0];
    const bool transaction = mode == L"--registry-overrides", recovery = mode == L"--registry-recover";
    if (!transaction && !recovery && mode != L"--registry-snapshot" && mode != L"--registry-replay") return false;
    exit_code = 1;
    WindowsHost host;
    try {
        if (transaction) {
            require(arguments.size() == 5 || (arguments.size() > 5 && arguments[5] == L"--relaunch"),
                    "Invalid registry helper arguments");
            const bool restore = arguments[2] == L"restore";
            require(restore || arguments[2] == L"apply", "Invalid registry helper action");
            require(wait_for_exit(arguments[4]),
                    "The original Druta process is still running; no setting was changed");
            const std::size_t first = std::min<std::size_t>(arguments.size(), 6);
            exit_code = helper(host, arguments[1], restore, narrow(arguments[3]),
                               {arguments.begin() + static_cast<std::ptrdiff_t>(first), arguments.end()});
        } else if (recovery) {
            require(arguments.size() == 2, "Usage: --registry-recover PCI_SLOT");
            require(administrator, "Restoring the saved settings needs administrator rights. Nothing was changed. "
                                   "Run this again from an elevated command prompt.");
            const std::string slot = narrow(arguments[1]);
            const Json receipt = recovery_receipt(host, slot);
            require(!receipt.is_null(), "No saved registry transaction for this PCI slot");
            exit_code = helper(host, wide(receipt["path"].get<std::string>()), true, slot, {});
        } else if (mode == L"--registry-snapshot") {
            require(arguments.size() == 5, "Invalid snapshot arguments");
            exit_code = snapshot_child(host, narrow(arguments[1]), arguments[2], arguments[3], narrow(arguments[4]));
        } else {
            require(arguments.size() == 3, "Invalid replay arguments");
            exit_code = replay_child(host, arguments[1], arguments[2]);
        }
    } catch (const std::exception& error) {
        if (transaction || recovery) show("Registry overrides: " + readable(error));
    }
    return true;
}

}  // namespace druta::ui::overrides
