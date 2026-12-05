// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "crash_reporter.h"
#include <windows.h>
#include <tlhelp32.h>
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <iterator>
#include <string>

namespace {
std::wstring own_path() {
    wchar_t path[32768]{};
    const DWORD n = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    assert(n && n < std::size(path));
    return path;
}

bool launch(const std::wstring& path, const wchar_t* mode, PROCESS_INFORMATION& process) {
    std::wstring command = L"\"" + path + L"\" " + mode;
    STARTUPINFOW startup{}; startup.cb = sizeof(startup);
    return CreateProcessW(path.c_str(), command.data(), nullptr, nullptr, FALSE, 0,
                          nullptr, nullptr, &startup, &process) != FALSE;
}

// The controller never switches the user's input desktop. Its descendants
// inherit a private desktop and a job that closes with this outer process.
int isolated_suite(const std::wstring& exe) {
    auto name = L"DrutaCrashTest-" + std::to_wstring(GetCurrentProcessId()) +
                L"-" + std::to_wstring(GetTickCount64());
    HDESK desktop = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!desktop) return 1;
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.lpDesktop = name.data();
    PROCESS_INFORMATION child{};
    std::wstring command = L"\"" + exe + L"\" --isolated";
    DWORD code = 1;
    if (job && SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) &&
        CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED,
                       nullptr, nullptr, &startup, &child)) {
        if (AssignProcessToJobObject(job, child.hProcess) &&
            ResumeThread(child.hThread) != static_cast<DWORD>(-1) &&
            WaitForSingleObject(child.hProcess, 55000) == WAIT_OBJECT_0) {
            GetExitCodeProcess(child.hProcess, &code);
        } else {
            TerminateProcess(child.hProcess, 3);
            WaitForSingleObject(child.hProcess, 1000);
        }
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
    }
    if (job) CloseHandle(job);
    CloseDesktop(desktop);
    return static_cast<int>(code);
}

struct DialogSearch {
    DWORD parent;
    HWND result = nullptr;
};

BOOL CALLBACK match_dialog(HWND window, LPARAM parameter) {
    auto& search = *reinterpret_cast<DialogSearch*>(parameter);
    wchar_t cls[64]{};
    if (!GetClassNameW(window, cls, static_cast<int>(std::size(cls))) ||
        wcscmp(cls, L"DrutaCrashReporter") != 0 || !GetDlgItem(window, 101)) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return TRUE;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry)) {
        if (entry.th32ProcessID == pid && entry.th32ParentProcessID == search.parent) {
            search.result = window;
            break;
        }
    }
    CloseHandle(snapshot);
    return !search.result;
}

HWND current_dialog(DWORD pid) {
    DialogSearch search{pid};
    EnumDesktopWindows(GetThreadDesktop(GetCurrentThreadId()), match_dialog,
                       reinterpret_cast<LPARAM>(&search));
    return search.result;
}

HWND dialog_for(const PROCESS_INFORMATION& child) {
    for (int i = 0; i < 300; ++i) {
        if (WaitForSingleObject(child.hProcess, 0) != WAIT_TIMEOUT) return nullptr;
        if (HWND dialog = current_dialog(child.dwProcessId)) return dialog;
        Sleep(50);
    }
    return nullptr;
}

bool has_suffix(const std::wstring& folder, const std::wstring& suffix, bool erase) {
    WIN32_FIND_DATAW file{};
    HANDLE cursor = FindFirstFileW((folder + L"\\*").c_str(), &file);
    bool found = false;
    if (cursor == INVALID_HANDLE_VALUE) return false;
    do {
        const std::wstring name(file.cFileName);
        if (name.size() >= suffix.size() &&
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) found = true;
        if (erase && !(file.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
            name != L"." && name != L"..") DeleteFileW((folder + L"\\" + name).c_str());
    } while (FindNextFileW(cursor, &file));
    FindClose(cursor);
    return found;
}

std::wstring find_suffix(const std::wstring& folder, const std::wstring& suffix) {
    WIN32_FIND_DATAW file{};
    HANDLE cursor = FindFirstFileW((folder + L"\\*").c_str(), &file);
    if (cursor == INVALID_HANDLE_VALUE) return {};
    std::wstring path;
    do {
        const std::wstring name(file.cFileName);
        if (name.size() >= suffix.size() &&
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
            path = folder + L"\\" + name;
            break;
        }
    } while (FindNextFileW(cursor, &file));
    FindClose(cursor);
    return path;
}

std::string read_file(const std::wstring& path) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    const DWORD size = std::min<DWORD>(GetFileSize(file, nullptr), 65536), read_limit = size;
    DWORD read = 0;
    std::string data(size, '\0');
    if (!ReadFile(file, data.data(), read_limit, &read, nullptr)) data.clear();
    else data.resize(read);
    CloseHandle(file);
    return data;
}

bool wait_for_file(const std::wstring& path) {
    for (int i = 0; i < 200; ++i) {
        if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return true;
        Sleep(50);
    }
    return false;
}

struct TestChild : PROCESS_INFORMATION {
    TestChild() : PROCESS_INFORMATION{} {}
    ~TestChild() {
        if (hThread) CloseHandle(hThread);
        if (hProcess) {
            if (WaitForSingleObject(hProcess, 0) == WAIT_TIMEOUT) {
                TerminateProcess(hProcess, 3);
                WaitForSingleObject(hProcess, 1000);
            }
            CloseHandle(hProcess);
        }
    }
};

bool exercise(const std::wstring& exe, const wchar_t* mode, int button, bool dump) {
    TestChild child;
    if (!launch(exe, mode, child)) return false;
    fprintf(stderr, "crash-test: launched pid=%lu button=%d dump=%d\n", child.dwProcessId, button, dump);
    HWND dialog = dialog_for(child);
    if (!dialog) { fprintf(stderr, "crash-test: no dialog\n"); return false; }
    fprintf(stderr, "crash-test: dialog=%p\n", static_cast<void*>(dialog));
    if (dump) {
        HWND checkbox = GetDlgItem(dialog, 103);
        if (!checkbox) return false;
        if (!SendMessageTimeoutW(checkbox, BM_CLICK, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK,
                                 1000, nullptr)) return false;
    }
    HWND action = GetDlgItem(dialog, button);
    if (!action) return false;
    PostMessageW(action, BM_CLICK, 0, 0);
    const bool acknowledged = !dump || [&] {
        wchar_t folder[1024]{};
        if (!GetEnvironmentVariableW(L"DRUTA_CRASH_TEST_DIR", folder,
                                     static_cast<DWORD>(std::size(folder)))) return false;
        for (int i = 0; i < 300; ++i) {
            if (has_suffix(folder, L".dmp", false)) {
                PostMessageW(action, BM_CLICK, 0, 0);
                return true;
            }
            Sleep(50);
        }
        return false;
    }();
    fprintf(stderr, "crash-test: acknowledged=%d\n", acknowledged);
    const bool exited = WaitForSingleObject(child.hProcess, 10000) == WAIT_OBJECT_0;
    fprintf(stderr, "crash-test: exited=%d\n", exited);
    return acknowledged && exited;
}

bool exercise_keep_waiting(const std::wstring& exe) {
    TestChild child;
    if (!launch(exe, L"--hang", child)) return false;
    HWND first = dialog_for(child);
    bool continued = false;
    if (first) {
        HWND button = GetDlgItem(first, 105);
        if (button) PostMessageW(button, BM_CLICK, 0, 0);
        for (int i = 0; i < 100 && !continued; ++i) {
            continued = !IsWindow(first);
            if (!continued) Sleep(20);
        }
    }
    HWND second = continued ? dialog_for(child) : nullptr;
    if (second) {
        HWND button = GetDlgItem(second, 101);
        if (button) PostMessageW(button, BM_CLICK, 0, 0);
    }
    const bool exited = second && WaitForSingleObject(child.hProcess, 10000) == WAIT_OBJECT_0;
    return continued && exited;
}

bool exercise_responsive(const std::wstring& exe) {
    TestChild child;
    if (!launch(exe, L"--responsive", child)) return false;
    const bool exited = WaitForSingleObject(child.hProcess, 5000) == WAIT_OBJECT_0;
    DWORD code = 1;
    if (exited) GetExitCodeProcess(child.hProcess, &code);
    return exited && code == 0 && !current_dialog(child.dwProcessId);
}

LRESULT CALLBACK hanging_window(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_NULL) Sleep(INFINITE);
    return DefWindowProcW(window, message, wparam, lparam);
}
}

int wmain(int argc, wchar_t** argv) {
    int dispatched = 2;
    if (druta::ui::dispatch_crash_reporter(argc, argv, dispatched)) return dispatched;
    if (argc == 2 && wcscmp(argv[1], L"--trigger") == 0) {
        druta::ui::install_crash_reporter();
        druta::ui::crash_reporter_adapter("0000:02:00.0", "Test adapter", "test driver");
        druta::ui::crash_reporter_selection("0000:03:00.0");
        RaiseException(0xE1234567, 0, 0, nullptr);
        return 3; // An unhandled exception must not resume this process.
    }
    if (argc == 2 && wcscmp(argv[1], L"--hang") == 0) {
        druta::ui::install_crash_reporter();
        druta::ui::crash_reporter_adapter("0000:02:00.0", "Test adapter", "test driver");
        WNDCLASSW cls{}; cls.lpfnWndProc = hanging_window;
        cls.hInstance = GetModuleHandleW(nullptr); cls.lpszClassName = L"DrutaCrashHangTest";
        if (!RegisterClassW(&cls)) return 8;
        HWND window = CreateWindowExW(0, cls.lpszClassName, L"Hang test", WS_OVERLAPPED,
                                      0, 0, 100, 100, nullptr, nullptr, cls.hInstance, nullptr);
        if (!window) return 9;
        druta::ui::start_crash_watchdog(window);
        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) DispatchMessageW(&message);
        return 10;
    }
    if (argc == 2 && wcscmp(argv[1], L"--responsive") == 0) {
        druta::ui::install_crash_reporter();
        WNDCLASSW cls{}; cls.lpfnWndProc = DefWindowProcW;
        cls.hInstance = GetModuleHandleW(nullptr); cls.lpszClassName = L"DrutaResponsiveTest";
        if (!RegisterClassW(&cls)) return 11;
        HWND window = CreateWindowExW(0, cls.lpszClassName, L"Responsive test", WS_OVERLAPPED,
                                      0, 0, 100, 100, nullptr, nullptr, cls.hInstance, nullptr);
        if (!window) return 12;
        druta::ui::start_crash_watchdog(window);
        const DWORD until = GetTickCount() + 1500;
        MSG message{};
        while (GetTickCount() < until) {
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
            Sleep(10);
        }
        DestroyWindow(window);
        return 0;
    }
    wchar_t marker[1024]{};
    if (GetEnvironmentVariableW(L"DRUTA_CRASH_TEST_RESTART", marker,
                                static_cast<DWORD>(std::size(marker)))) {
        HANDLE file = CreateFileW(marker, GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return 4;
        CloseHandle(file); return 0;
    }
    const auto exe = own_path();
    if (argc == 1) return isolated_suite(exe);
    if (argc != 2 || wcscmp(argv[1], L"--isolated") != 0) return 2;
    wchar_t desktop_name[128]{};
    DWORD required = 0;
    if (!GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME,
                                   desktop_name, sizeof(desktop_name), &required) ||
        wcsncmp(desktop_name, L"DrutaCrashTest-", 15) != 0) return 2;
    wchar_t temp[MAX_PATH]{};
    if (!GetTempPathW(MAX_PATH, temp)) return 5;
    const auto directory = std::wstring(temp) + L"DrutaCrashTest-" + std::to_wstring(GetCurrentProcessId());
    if (!CreateDirectoryW(directory.c_str(), nullptr)) return 6;
    SetEnvironmentVariableW(L"DRUTA_CRASH_TEST_DIR", directory.c_str());
    const auto restart_marker = directory + L"\\restarted.marker";
    bool ok = exercise(exe, L"--trigger", 101, false) && !has_suffix(directory, L".dmp", false) &&
              !has_suffix(directory, L".txt", false);
    ok = exercise(exe, L"--trigger", 101, true) && has_suffix(directory, L".dmp", false) &&
         has_suffix(directory, L".txt", false) && ok;
    const auto summary = read_file(find_suffix(directory, L".txt"));
    const auto dump_header = read_file(find_suffix(directory, L".dmp"));
    ok = summary.find("Test adapter") != std::string::npos &&
         summary.find("0000:03:00.0") != std::string::npos &&
         summary.find("0xE1234567") != std::string::npos &&
         dump_header.size() > 4 && dump_header.substr(0, 4) == "MDMP" &&
         dump_header.find(std::string("\x67\x45\x23\xE1", 4)) != std::string::npos && ok;
    has_suffix(directory, L"", true);
    ok = exercise(exe, L"--hang", 101, true) &&
         read_file(find_suffix(directory, L".txt")).find("unresponsive application") != std::string::npos && ok;
    has_suffix(directory, L"", true);
    ok = exercise_keep_waiting(exe) && ok;
    ok = exercise_responsive(exe) && ok;
    SetEnvironmentVariableW(L"DRUTA_CRASH_TEST_RESTART", restart_marker.c_str());
    ok = exercise(exe, L"--trigger", 102, false) && wait_for_file(restart_marker) && ok;
    SetEnvironmentVariableW(L"DRUTA_CRASH_TEST_RESTART", nullptr);
    has_suffix(directory, L"", true);
    RemoveDirectoryW(directory.c_str());
    return ok ? 0 : 7;
}
