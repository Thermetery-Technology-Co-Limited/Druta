// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "process_owner.h"
#include <windows.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <atomic>
#include <cwchar>
#include <memory>
#include <set>
#include <stdexcept>

namespace druta::ui {
namespace {
struct CloseFile { void operator()(void* handle) const { CloseHandle(handle); } };
using Handle = std::unique_ptr<void, CloseFile>;
Handle open_file(const std::filesystem::path& path, DWORD access, DWORD share, DWORD mode) {
    const HANDLE raw = CreateFileW(path.c_str(), access, share, nullptr, mode, FILE_ATTRIBUTE_NORMAL, nullptr);
    return Handle(raw == INVALID_HANDLE_VALUE ? nullptr : raw);
}
std::int64_t ticks(FILETIME t) { return static_cast<std::int64_t>((std::uint64_t{t.dwHighDateTime} << 32) | t.dwLowDateTime); }
[[noreturn]] void fail(const char* operation, DWORD error) {
    throw std::runtime_error(std::string(operation) + " (Windows error " + std::to_string(error) + ")");
}
ProcessStart process_start(std::uint32_t pid) {
    using State = ProcessStart::State;
    if (!pid) return {};
    const Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process) return {GetLastError() == ERROR_ACCESS_DENIED ? State::unknown : State::gone, 0};
    DWORD code = 0;
    if (!GetExitCodeProcess(process.get(), &code)) return {State::unknown, 0};
    if (code != STILL_ACTIVE) return {};
    FILETIME created{}, ended{}, kernel{}, user{};
    if (!GetProcessTimes(process.get(), &created, &ended, &kernel, &user)) return {State::unknown, 0};
    return {State::known, ticks(created)};
}
}
ProcessQueries windows_processes() {
    return {GetCurrentProcessId(), process_start, [] {
        FILETIME now{};
        GetSystemTimeAsFileTime(&now);
        return ticks(now) - static_cast<std::int64_t>(GetTickCount64()) * 10000;
    }};
}
std::optional<unsigned> other_druta_windows() {
    std::set<DWORD> found;
    const auto note = [](HWND window, LPARAM into) -> BOOL {
        wchar_t name[64]{};
        DWORD pid = 0;
        if (GetClassNameW(window, name, 64) && !std::wcscmp(name, druta_window_class) &&
            GetWindowThreadProcessId(window, &pid) && pid != GetCurrentProcessId())
            reinterpret_cast<std::set<DWORD>*>(into)->insert(pid);
        return TRUE;
    };
    if (!EnumWindows(note, reinterpret_cast<LPARAM>(&found))) return {};
    std::vector<wchar_t> path(32768);
    const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size()) return {};
    if (!_wcsicmp(std::filesystem::path(path.data()).filename().c_str(), L"Druta.exe")) return static_cast<unsigned>(found.size());
    const HANDLE raw = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (raw == INVALID_HANDLE_VALUE) return {};
    const Handle snapshot(raw);
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Process32FirstW(raw, &entry); more; more = Process32NextW(raw, &entry))
        if (!_wcsicmp(entry.szExeFile, L"Druta.exe")) found.insert(entry.th32ProcessID);
    if (GetLastError() != ERROR_NO_MORE_FILES) return {};
    return static_cast<unsigned>(found.size());
}
ProfileJson current_owner(const ProcessQueries& processes) {
    const auto start = processes.start(processes.self);
    ProfileJson created;
    if (start.state == ProcessStart::State::known) created = start.ticks;
    else if (start.state == ProcessStart::State::unknown) created = "unknown";
    return {{"pid", processes.self}, {"created", std::move(created)}};
}
OwnerState owner_state(const ProfileJson& owner, const ProcessQueries& processes) {
    if (!owner.is_object() || !owner.contains("pid") || !owner["pid"].is_number_integer()) return OwnerState::dead;
    const auto stored = owner.value("created", ProfileJson{});
    const auto me = current_owner(processes);
    if (owner["pid"] == me["pid"] && stored == me["created"]) return OwnerState::self;
    if (owner["pid"] <= 0 || owner["pid"] > UINT32_MAX) return OwnerState::dead;
    const auto start = processes.start(owner["pid"].get<std::uint32_t>());
    if (start.state == ProcessStart::State::gone) return OwnerState::dead;
    if (!stored.is_number_integer()) return OwnerState::alive;
    if (start.state == ProcessStart::State::known) return stored == start.ticks ? OwnerState::alive : OwnerState::dead;
    return stored < processes.boot_ticks() ? OwnerState::dead : OwnerState::alive;
}
std::filesystem::path local_state_directory() {
    wchar_t local[MAX_PATH]{};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, local))) return {};
    return std::filesystem::path(local) / L"Druta";
}
void write_state_file(const std::filesystem::path& path, const std::string& text, bool exclusive, bool* exists) {
    static std::atomic<unsigned> serial{0};
    if (exists) *exists = false;
    std::error_code ignored;
    std::filesystem::create_directories(path.parent_path(), ignored);
    auto temporary = path;
    temporary += L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(++serial) + L".new";
    DWORD error = 0, written = 0;
    {
        const auto file = open_file(temporary, GENERIC_WRITE, 0, CREATE_ALWAYS);
        if (!file) fail("cannot create the file", GetLastError());
        if (!WriteFile(file.get(), text.data(), static_cast<DWORD>(text.size()), &written, nullptr) ||
            written != text.size() || !FlushFileBuffers(file.get())) error = GetLastError() ? GetLastError() : ERROR_WRITE_FAULT;
    }
    if (!error && !MoveFileExW(temporary.c_str(), path.c_str(),
                               MOVEFILE_WRITE_THROUGH | (exclusive ? 0 : MOVEFILE_REPLACE_EXISTING))) error = GetLastError();
    if (!error) return;
    DeleteFileW(temporary.c_str());
    if (exclusive && exists) *exists = error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS;
    fail("cannot save the file", error);
}
std::optional<ProfileJson> read_state_file(const std::filesystem::path& path) {
    const auto file = open_file(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING);
    if (!file) {
        const auto error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return {};
        fail("cannot open the file", error);
    }
    std::string text(profile_max_bytes + 1, '\0');
    DWORD size = 0;
    if (!ReadFile(file.get(), text.data(), static_cast<DWORD>(text.size()), &size, nullptr)) fail("cannot read the file", GetLastError());
    if (size > profile_max_bytes) throw InvalidStateFile("the file is too large");
    text.resize(size);
    if (text.compare(0, 3, "\xEF\xBB\xBF") == 0) throw InvalidStateFile("the file is not plain JSON");
    ProfileJson document;
    try { document = ProfileJson::parse(text); }
    catch (const ProfileJson::exception&) { throw InvalidStateFile("the file is not valid JSON"); }
    if (!document.is_object()) throw InvalidStateFile("the file is not a JSON object");
    return document;
}
}
