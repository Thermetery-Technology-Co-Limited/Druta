// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "crash_reporter.h"
#include "app_version.h"
#include <windows.h>
#include <dbghelp.h>
#include <shlobj.h>
#include <strsafe.h>
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iterator>
#include <string>
#include <utility>

namespace druta::ui {
namespace {

constexpr DWORD context_magic = 0x44525554;
constexpr int close_button = 101;
constexpr int restart_button = 102;
constexpr int dump_checkbox = 103;
constexpr int status_label = 104;
constexpr int continue_button = 105;
constexpr wchar_t crash_class[] = L"DrutaCrashReporter";

// The crashing thread only touches fixed storage and Win32 APIs. The helper
// reads this through the inherited handle while the crashing thread waits.
struct CrashContext {
    DWORD magic = context_magic;
    volatile LONG sequence = 0;
    char active_slot[32]{};
    char adapter[128]{};
    char driver[64]{};
    char selection_request[32]{};
};
CrashContext context;
volatile LONG handling = 0;
wchar_t executable[32768]{};
wchar_t command_line[33024]{};

void copy_field(char* out, size_t capacity, const std::string& value) noexcept {
    const size_t count = std::min(capacity - 1, value.size());
    memcpy(out, value.data(), count);
    out[count] = 0;
}

bool launch_reporter(EXCEPTION_POINTERS* pointers) noexcept {
    if (InterlockedCompareExchange(&handling, 1, 0) != 0) {
        Sleep(INFINITE); // Keep the first crash thread and its context alive.
    }
    if (!executable[0]) return false;
    HANDLE parent = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &parent,
                         PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_DUP_HANDLE |
                         PROCESS_TERMINATE | SYNCHRONIZE, TRUE, 0)) return false;
    const DWORD code = pointers && pointers->ExceptionRecord ? pointers->ExceptionRecord->ExceptionCode : 0;
    const auto address = pointers && pointers->ExceptionRecord ? pointers->ExceptionRecord->ExceptionAddress : nullptr;
    if (FAILED(StringCchPrintfW(command_line, std::size(command_line),
        L"\"%s\" --crash-reporter %I64x %lx %lx %I64x %lx %I64x %I64x",
        executable, static_cast<unsigned long long>(reinterpret_cast<UINT_PTR>(parent)),
        GetCurrentProcessId(), GetCurrentThreadId(),
        static_cast<unsigned long long>(reinterpret_cast<UINT_PTR>(pointers)), code,
        static_cast<unsigned long long>(reinterpret_cast<UINT_PTR>(&context)),
        static_cast<unsigned long long>(reinterpret_cast<UINT_PTR>(address))))) {
        CloseHandle(parent); return false;
    }
    STARTUPINFOW startup{}; startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    const BOOL launched = CreateProcessW(executable, command_line, nullptr, nullptr, TRUE,
        0, nullptr, nullptr, &startup, &child);
    CloseHandle(parent);
    if (!launched) return false;
    CloseHandle(child.hThread);
    const DWORD waited = WaitForSingleObject(child.hProcess, INFINITE);
    DWORD exit_code = 2;
    if (waited == WAIT_OBJECT_0) GetExitCodeProcess(child.hProcess, &exit_code);
    CloseHandle(child.hProcess);
    return waited == WAIT_OBJECT_0 && exit_code == 0;
}

LONG WINAPI unhandled_exception(EXCEPTION_POINTERS* pointers) {
    return launch_reporter(pointers) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
}

[[noreturn]] void terminated() noexcept {
    if (!launch_reporter(nullptr)) TerminateProcess(GetCurrentProcess(), 3);
    ExitProcess(3);
}

struct Incident {
    HANDLE parent = nullptr;
    DWORD pid = 0;
    DWORD thread = 0;
    UINT_PTR pointers = 0;
    DWORD code = 0;
    UINT_PTR context_address = 0;
    UINT_PTR handling_address = 0;
    UINT_PTR address = 0;
    bool unresponsive = false;
    CrashContext last_context{};
    HWND window = nullptr;
    HWND checkbox = nullptr;
    HWND status = nullptr;
    int choice = close_button;
    std::wstring saved_path;
};

bool hex_number(const wchar_t* text, unsigned long long& value) noexcept {
    if (!text || !*text || *text == L'-') return false;
    wchar_t* end = nullptr;
    errno = 0;
    value = _wcstoui64(text, &end, 16);
    return end && !*end && errno != ERANGE;
}

std::string printable(const char* data, size_t capacity) {
    size_t n = 0;
    while (n < capacity && data[n]) ++n;
    std::string result(data, n);
    for (char& c : result) if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) c = '?';
    return result.empty() ? "unavailable" : result;
}

void read_context(Incident& incident) noexcept {
    for (int attempt = 0; attempt < 3; ++attempt) {
        CrashContext copy{};
        SIZE_T size = 0;
        if (!ReadProcessMemory(incident.parent, reinterpret_cast<LPCVOID>(incident.context_address),
                               &copy, sizeof(copy), &size) || size != sizeof(copy)) return;
        if (copy.magic == context_magic && !(copy.sequence & 1)) {
            incident.last_context = copy;
            return;
        }
    }
}

std::wstring report_directory() {
#ifdef DRUTA_CRASH_REPORT_TEST
    wchar_t test_dir[1024]{};
    const DWORD test_length = GetEnvironmentVariableW(L"DRUTA_CRASH_TEST_DIR", test_dir,
                                                       static_cast<DWORD>(std::size(test_dir)));
    if (test_length && test_length < std::size(test_dir)) return test_dir;
#endif
    wchar_t base[MAX_PATH]{};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA | CSIDL_FLAG_CREATE, nullptr,
                                 SHGFP_TYPE_CURRENT, base))) return {};
    const std::wstring app = std::wstring(base) + L"\\Druta";
    if (!CreateDirectoryW(app.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return {};
    const std::wstring reports = app + L"\\CrashReports";
    if (!CreateDirectoryW(reports.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return {};
    return reports;
}

std::string report_text(const Incident& incident) {
    SYSTEMTIME at{}; GetSystemTime(&at);
    char prefix[256]{};
    sprintf_s(prefix, "Druta crash report\r\nVersion: %s\r\nUTC: %04u-%02u-%02u %02u:%02u:%02u\r\n"
        "Process: %lu\r\nThread: %lu\r\n",
        DRUTA_APP_VERSION, at.wYear, at.wMonth, at.wDay, at.wHour, at.wMinute, at.wSecond,
        incident.pid, incident.thread);
    std::string result(prefix);
    if (incident.pointers) {
        char exception[96]{};
        sprintf_s(exception, "Exception: 0x%08lX\r\nAddress: 0x%llX\r\n",
                  incident.code, static_cast<unsigned long long>(incident.address));
        result += exception;
    }
    OSVERSIONINFOW os{}; os.dwOSVersionInfoSize = sizeof(os);
    const auto ntdll = GetModuleHandleW(L"ntdll.dll");
    using VersionReader = LONG (WINAPI*)(OSVERSIONINFOW*);
    const auto read_version = ntdll ? reinterpret_cast<VersionReader>(
        GetProcAddress(ntdll, "RtlGetVersion")) : nullptr;
    if (read_version && read_version(&os) == 0)
        result += "Windows: " + std::to_string(os.dwMajorVersion) + "." +
                  std::to_string(os.dwMinorVersion) + "." +
                  std::to_string(os.dwBuildNumber) + "\r\n";
    result += std::string("Failure: ") + (incident.unresponsive ? "unresponsive application" :
              incident.pointers ? "unhandled exception" : "C++ termination") + "\r\n";
    result += "Active adapter: " + printable(incident.last_context.adapter,
        sizeof(incident.last_context.adapter)) + "\r\n";
    result += "Active PCI slot: " + printable(incident.last_context.active_slot,
        sizeof(incident.last_context.active_slot)) + "\r\n";
    result += "Driver: " + printable(incident.last_context.driver,
        sizeof(incident.last_context.driver)) + "\r\n";
    result += "Last selection request: " + printable(incident.last_context.selection_request,
        sizeof(incident.last_context.selection_request)) + "\r\n";
    result += "The last selection request is context, not proof of the cause. "
              "A dump may include private process data. Review files before sharing.\r\n";
    return result;
}

bool write_report(const std::wstring& path, const std::string& body) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const BOOL ok = WriteFile(file, body.data(), static_cast<DWORD>(body.size()), &written, nullptr);
    CloseHandle(file);
    if (!ok || written != body.size()) { DeleteFileW(path.c_str()); return false; }
    return true;
}

bool write_dump(Incident& incident, std::wstring& error) {
    const auto directory = report_directory();
    if (directory.empty()) { error = L"Could not open the local crash-report folder."; return false; }
    SYSTEMTIME at{}; GetSystemTime(&at);
    wchar_t name[128]{};
    StringCchPrintfW(name, std::size(name), L"Druta-crash-%04u%02u%02u-%02u%02u%02u-%lu-%lu",
                     at.wYear, at.wMonth, at.wDay, at.wHour, at.wMinute, at.wSecond,
                     incident.pid, GetTickCount());
    const auto stem = directory + L"\\" + name;
    const auto text_path = stem + L".txt";
    const auto dump_path = stem + L".dmp";
    if (!write_report(text_path, report_text(incident))) {
        error = L"Could not write the crash-report text file."; return false;
    }
    wchar_t system[MAX_PATH]{};
    const UINT length = GetSystemDirectoryW(system, MAX_PATH);
    if (!length || length >= MAX_PATH) { error = L"Could not find the Windows system directory."; return false; }
    const auto library_path = std::wstring(system) + L"\\dbghelp.dll";
    HMODULE library = LoadLibraryW(library_path.c_str());
    if (!library) { error = L"Windows DbgHelp is unavailable. The text report was saved to " + text_path; return false; }
    using DumpFunction = BOOL (WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
        PMINIDUMP_EXCEPTION_INFORMATION, PMINIDUMP_USER_STREAM_INFORMATION,
        PMINIDUMP_CALLBACK_INFORMATION);
    const auto write = reinterpret_cast<DumpFunction>(GetProcAddress(library, "MiniDumpWriteDump"));
    HANDLE file = CreateFileW(dump_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (!write || file == INVALID_HANDLE_VALUE) {
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        FreeLibrary(library);
        error = L"Could not create the dump. The text report was saved to " + text_path;
        return false;
    }
    MINIDUMP_EXCEPTION_INFORMATION exception{};
    exception.ThreadId = incident.thread;
    exception.ExceptionPointers = reinterpret_cast<EXCEPTION_POINTERS*>(incident.pointers);
    exception.ClientPointers = TRUE; // Pointers still refer to the waiting target process.
    const BOOL ok = write(incident.parent, incident.pid, file, MiniDumpNormal,
                          incident.pointers ? &exception : nullptr, nullptr, nullptr);
    const DWORD failure = ok ? 0 : GetLastError();
    CloseHandle(file);
    FreeLibrary(library);
    if (!ok) {
        DeleteFileW(dump_path.c_str());
        error = L"The dump failed (Windows error " + std::to_wstring(failure) +
                L"). The text report was saved to " + text_path;
        return false;
    }
    incident.saved_path = dump_path;
    return true;
}

void set_font(HWND window) {
    SendMessageW(window, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), TRUE);
}

LRESULT CALLBACK crash_window(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* incident = reinterpret_cast<Incident*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        incident = static_cast<Incident*>(create->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(incident));
        incident->window = window;
        return TRUE;
    }
    if (message == WM_CREATE) {
        const auto label = [window](const wchar_t* text, int x, int y, int width, int height) {
            HWND child = CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE,
                x, y, width, height, window, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (child) set_font(child);
            return child;
        };
        label(incident->unresponsive ? L"Oops! Druta is not responding." :
              L"Oops! Druta has crashed.", 20, 18, 460, 27);
        label(L"The main app cannot safely collect its normal GPU report now.", 20, 51, 470, 20);
        label(L"Restart opens a fresh session without reapplying tuning.", 20, 75, 470, 20);
        label(L"Driver-held settings may remain until the driver is reset.", 20, 99, 470, 20);
        incident->checkbox = CreateWindowExW(0, L"BUTTON",
            L"Create a dump and text report (may contain private data)",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
            20, 135, 475, 26, window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(dump_checkbox)),
            GetModuleHandleW(nullptr), nullptr);
        if (incident->checkbox) set_font(incident->checkbox);
        incident->status = label(L"Dump is off by default. Nothing is uploaded.", 20, 169, 480, 42);
        for (const auto item : {std::pair{close_button, L"Close Druta"},
                                std::pair{restart_button, L"Restart Druta"},
                                std::pair{continue_button, L"Keep waiting"}}) {
            if (item.first == continue_button && !incident->unresponsive) continue;
            const int x = incident->unresponsive ?
                (item.first == close_button ? 20 : item.first == restart_button ? 180 : 340) :
                (item.first == close_button ? 20 : 260);
            HWND button = CreateWindowExW(0, L"BUTTON", item.second,
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                x, 220, incident->unresponsive ? 150 : 220, 32,
                window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(item.first)), GetModuleHandleW(nullptr), nullptr);
            if (button) set_font(button);
        }
        if (incident->unresponsive) SetTimer(window, 1, 1000, nullptr);
        return 0;
    }
    if (message == WM_TIMER && incident && incident->unresponsive) {
        LONG parent_handling = 0;
        SIZE_T read = 0;
        const bool alive = WaitForSingleObject(incident->parent, 0) == WAIT_TIMEOUT;
        const bool readable = alive && ReadProcessMemory(incident->parent,
            reinterpret_cast<LPCVOID>(incident->handling_address), &parent_handling,
            sizeof(parent_handling), &read) && read == sizeof(parent_handling);
        if (!readable || parent_handling) {
            incident->choice = continue_button;
            DestroyWindow(window);
        }
        return 0;
    }
    if (message == WM_COMMAND && incident && HIWORD(wparam) == BN_CLICKED &&
        (LOWORD(wparam) == close_button || LOWORD(wparam) == restart_button ||
         (incident->unresponsive && LOWORD(wparam) == continue_button))) {
        if (incident->checkbox && SendMessageW(incident->checkbox, BM_GETCHECK, 0, 0) == BST_CHECKED) {
            if (incident->saved_path.empty()) {
                SetWindowTextW(incident->status, L"Creating diagnostic files...");
                UpdateWindow(window);
                std::wstring error;
                if (!write_dump(*incident, error)) {
                    SetWindowTextW(incident->status,
                        L"Dump failed. Uncheck to exit without it. A text report may exist.\n"
                        L"Folder: LocalAppData\\Druta\\CrashReports");
                    return 0;
                }
                SendMessageW(incident->checkbox, BM_SETCHECK, BST_UNCHECKED, 0);
                SetWindowTextW(incident->status,
                    L"Saved in LocalAppData\\Druta\\CrashReports. Review before sharing.\n"
                    L"Click Close or Restart again to finish.");
                return 0;
            }
        }
        incident->choice = LOWORD(wparam);
        DestroyWindow(window);
        return 0;
    }
    if (message == WM_CLOSE) {
        if (incident) incident->choice = close_button;
        DestroyWindow(window);
        return 0;
    }
    if (message == WM_DESTROY) { KillTimer(window, 1); PostQuitMessage(0); return 0; }
    return DefWindowProcW(window, message, wparam, lparam);
}

int show_incident(Incident& incident) {
    incident.choice = close_button;
    WNDCLASSEXW cls{};
    cls.cbSize = sizeof(cls);
    cls.lpfnWndProc = crash_window;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    cls.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    cls.lpszClassName = crash_class;
    if (!RegisterClassExW(&cls)) return 2;
    const int width = 520, height = 305;
    HWND window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_DLGMODALFRAME, crash_class,
        L"Druta crash report", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        std::max(0, (GetSystemMetrics(SM_CXSCREEN) - width) / 2),
        std::max(0, (GetSystemMetrics(SM_CYSCREEN) - height) / 2), width, height,
        nullptr, nullptr, cls.hInstance, &incident);
    if (!window) return 2;
    ShowWindow(window, SW_SHOW); SetForegroundWindow(window);
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message); DispatchMessageW(&message);
    }
    UnregisterClassW(crash_class, cls.hInstance);
    return incident.choice;
}

int finish_incident(Incident& incident, int choice) {
    if (choice == 2) return 2;
    TerminateProcess(incident.parent, 3);
    const bool parent_exited = WaitForSingleObject(incident.parent, 10000) == WAIT_OBJECT_0;
    if (!parent_exited) {
        MessageBoxW(nullptr, choice == restart_button ?
                    L"The failed process has not exited. Restart was cancelled." :
                    L"Druta could not be closed. Use Task Manager to end the process.",
                    L"Druta crash report", MB_OK | MB_ICONERROR);
        return 2;
    }
    if (choice == restart_button) {
        wchar_t path[32768]{};
        const DWORD n = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
        if (n && n < std::size(path)) {
            std::wstring command = L"\"" + std::wstring(path) + L"\"";
            STARTUPINFOW startup{}; startup.cb = sizeof(startup);
            PROCESS_INFORMATION restarted{};
            if (CreateProcessW(path, command.data(), nullptr, nullptr, FALSE, 0,
                               nullptr, nullptr, &startup, &restarted)) {
                CloseHandle(restarted.hThread);
                CloseHandle(restarted.hProcess);
            } else MessageBoxW(nullptr, L"Could not restart Druta. Launch it manually.",
                               L"Druta crash report", MB_OK | MB_ICONERROR);
        }
    }
    return 0;
}

int run_watchdog(Incident& incident, HWND target, UINT_PTR handling_address) {
#ifdef DRUTA_CRASH_REPORT_TEST
    constexpr DWORD interval = 250, probe_timeout = 250;
    constexpr int threshold = 2;
#else
    constexpr DWORD interval = 2000, probe_timeout = 2500;
    constexpr int threshold = 8;
#endif
    int failures = 0;
    for (;;) {
        if (WaitForSingleObject(incident.parent, interval) != WAIT_TIMEOUT) return 0;
        LONG parent_handling = 0;
        SIZE_T read = 0;
        if (!ReadProcessMemory(incident.parent, reinterpret_cast<LPCVOID>(handling_address),
                               &parent_handling, sizeof(parent_handling), &read) ||
            read != sizeof(parent_handling)) return 2;
        if (parent_handling) return 0; // The crash handler owns this incident.
        DWORD owner = 0;
        const DWORD thread = GetWindowThreadProcessId(target, &owner);
        if (!thread || owner != incident.pid) return 0;
        DWORD_PTR answer = 0;
        if (SendMessageTimeoutW(target, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK,
                                probe_timeout, &answer)) { failures = 0; continue; }
        if (++failures < threshold) continue;
        incident.thread = thread;
        incident.unresponsive = true;
        incident.handling_address = handling_address;
        incident.saved_path.clear();
        read_context(incident);
        const int choice = show_incident(incident);
        if (choice == continue_button) { failures = 0; continue; }
        return finish_incident(incident, choice);
    }
}

} // namespace

void install_crash_reporter() noexcept {
    const DWORD length = GetModuleFileNameW(nullptr, executable, static_cast<DWORD>(std::size(executable)));
    if (!length || length >= std::size(executable)) executable[0] = 0;
    SetUnhandledExceptionFilter(unhandled_exception);
    std::set_terminate(terminated);
}

void start_crash_watchdog(HWND window) noexcept {
    if (!executable[0] || !window) return;
    HANDLE parent = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &parent,
                         PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_DUP_HANDLE |
                         PROCESS_TERMINATE | SYNCHRONIZE, TRUE, 0)) return;
    wchar_t command[33024]{};
    const HRESULT formatted = StringCchPrintfW(command, std::size(command),
        L"\"%s\" --crash-watchdog %I64x %lx %I64x %I64x %I64x", executable,
        static_cast<unsigned long long>(reinterpret_cast<UINT_PTR>(parent)),
        GetCurrentProcessId(), static_cast<unsigned long long>(reinterpret_cast<UINT_PTR>(window)),
        static_cast<unsigned long long>(reinterpret_cast<UINT_PTR>(&context)),
        static_cast<unsigned long long>(reinterpret_cast<UINT_PTR>(&handling)));
    if (SUCCEEDED(formatted)) {
        STARTUPINFOW startup{}; startup.cb = sizeof(startup);
        PROCESS_INFORMATION child{};
        if (CreateProcessW(executable, command, nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                           nullptr, nullptr, &startup, &child)) {
            CloseHandle(child.hThread); CloseHandle(child.hProcess);
        }
    }
    CloseHandle(parent);
}

void crash_reporter_adapter(const std::string& slot, const std::string& name,
                            const std::string& driver) noexcept {
    InterlockedIncrement(&context.sequence);
    copy_field(context.active_slot, sizeof(context.active_slot), slot);
    copy_field(context.adapter, sizeof(context.adapter), name);
    copy_field(context.driver, sizeof(context.driver), driver);
    InterlockedIncrement(&context.sequence);
}

void crash_reporter_selection(const std::string& slot) noexcept {
    InterlockedIncrement(&context.sequence);
    copy_field(context.selection_request, sizeof(context.selection_request), slot);
    InterlockedIncrement(&context.sequence);
}

bool dispatch_crash_reporter(int argc, wchar_t** argv, int& exit_code) noexcept {
    if (argc < 2) return false;
    const bool watchdog = wcscmp(argv[1], L"--crash-watchdog") == 0;
    if (!watchdog && wcscmp(argv[1], L"--crash-reporter") != 0) return false;
    exit_code = 2;
    if (argc != (watchdog ? 7 : 9)) return true;
    unsigned long long fields[7]{};
    for (int i = 0; i < (watchdog ? 5 : 7); ++i)
        if (!hex_number(argv[i + 2], fields[i])) return true;
    if (!fields[0] || !fields[1] || !fields[2] || !fields[watchdog ? 3 : 5] ||
        (watchdog && !fields[4]) || fields[1] > MAXDWORD ||
        (!watchdog && (fields[2] > MAXDWORD || fields[4] > MAXDWORD))) return true;
    Incident incident;
    incident.parent = reinterpret_cast<HANDLE>(static_cast<UINT_PTR>(fields[0]));
    incident.pid = static_cast<DWORD>(fields[1]);
    incident.thread = watchdog ? 0 : static_cast<DWORD>(fields[2]);
    incident.pointers = watchdog ? 0 : static_cast<UINT_PTR>(fields[3]);
    incident.code = watchdog ? 0 : static_cast<DWORD>(fields[4]);
    incident.context_address = static_cast<UINT_PTR>(fields[watchdog ? 3 : 5]);
    incident.address = watchdog ? 0 : static_cast<UINT_PTR>(fields[6]);
    if (incident.pid == GetCurrentProcessId() || GetProcessId(incident.parent) != incident.pid) return true;
    SetHandleInformation(incident.parent, HANDLE_FLAG_INHERIT, 0);
    if (watchdog) {
        const auto target = reinterpret_cast<HWND>(static_cast<UINT_PTR>(fields[2]));
        exit_code = run_watchdog(incident, target, static_cast<UINT_PTR>(fields[4]));
        CloseHandle(incident.parent);
        return true;
    }
    read_context(incident);
    const int choice = show_incident(incident);
    if (choice == 2) return true;
    exit_code = finish_incident(incident, choice);
    CloseHandle(incident.parent);
    return true;
}

}
