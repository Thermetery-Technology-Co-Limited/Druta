// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "console_commands.h"
#include "app_version.h"
#include "device_recovery.h"
#include <drutacore/drutacore.h>
#include <windows.h>
#include <algorithm>
#include <stdexcept>
namespace druta::ui {
namespace {
std::wstring wide(const std::string& text) {
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}
// To a redirected output, else the console this was typed in, else a message box:
// a window program has no console of its own.
void tell(const std::string& text) {
    const std::string line = text + "\n";
    const HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD written = 0;
    if (output && output != INVALID_HANDLE_VALUE && GetFileType(output) != FILE_TYPE_UNKNOWN &&
        WriteFile(output, line.data(), static_cast<DWORD>(line.size()), &written, nullptr)) return;
    const std::wstring message = wide(line);
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        const HANDLE console = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                           nullptr, OPEN_EXISTING, 0, nullptr);
        const bool shown = console != INVALID_HANDLE_VALUE && WriteConsoleW(console, L"\n", 1, &written, nullptr) &&
            WriteConsoleW(console, message.data(), static_cast<DWORD>(message.size()), &written, nullptr);
        if (console != INVALID_HANDLE_VALUE) CloseHandle(console);
        FreeConsole();
        if (shown) return;
    }
    MessageBoxW(nullptr, message.c_str(), L"Druta", MB_OK | MB_SETFOREGROUND);
}
void list_gpus() {
    std::vector<dc_gpu_entry> found(64);
    for (auto& gpu : found) gpu.size = sizeof(gpu);
    size_t count = 0;
    if (dc_enumerate_gpus(found.data(), found.size(), &count) != DC_OK)
        throw std::runtime_error("The NVIDIA driver did not list any GPU.");
    found.resize(std::min(count, found.size()));
    std::string text;
    for (const auto& gpu : found) text += (text.empty() ? "" : "\n") + (gpu.slot[0] ? std::string(gpu.slot) : "unknown slot") + "  " + gpu.name;
    tell(text.empty() ? "No NVIDIA GPU found." : text);
}
void restart_gpu(const std::wstring& slot, bool administrator) {
    if (!administrator) throw std::runtime_error("Restarting a GPU needs administrator rights. Use an elevated command prompt.");
    std::string text;
    for (const wchar_t c : slot) {
        if (c < 0x20 || c > 0x7e) throw std::runtime_error("The PCI slot is not valid. --list-gpus shows the slots.");
        text += static_cast<char>(c);
    }
    std::wstring path(32768, L'\0');
    const DWORD size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!size || size >= path.size()) throw std::runtime_error("Druta's own path is unavailable.");
    path.resize(size);
    DeviceRecoveryRequest request;
    request.target = resolve_restart_target(text, enumerate_restart_targets());
    request.parent_pid = GetCurrentProcessId();
    request.executable = path;
    request.receipt = create_device_recovery_receipt(device_recovery_directory());
    std::string why;
    // The helper restarts the device once this process has ended, then opens Druta with the result.
    if (!launch_device_recovery_helper(request, why)) throw std::runtime_error(why);
    tell("Restarting the GPU in " + text + ". The screen may go black for some seconds; Druta opens when it is done.");
}
}
std::string usage_text() {
    return "druta-ui [options]\n\n"
        "  --gpu SLOT                 open this card; add --expect-uuid UUID to insist on it\n"
        "  --classic | --focused      presentation\n"
        "  --page PAGE                daily, curve, advanced, monitor, timings, rails or i2c\n"
        "  --width N --height N       window size; --scale 1..3 sets the text scale\n"
        "  --preview                  sample data, no GPU\n"
        "  --capture FILE.bmp         save a picture of the window and exit\n\n"
        "Without a window:\n"
        "  --list-gpus                the PCI slot and name of every card\n"
        "  --restart-gpu SLOT         restart that GPU through Windows, then open Druta\n"
        "  --registry-recover SLOT    undo the last registry or BIOS override of that GPU\n"
        "  --recover-clock-overrides  list firmware clock overrides; add a slot to remove them\n"
        "  --version";
}
bool dispatch_console_command(const std::vector<std::wstring>& arguments, bool administrator, int& exit_code) {
    if (arguments.size() < 2) return false;
    const std::wstring& name = arguments[1];
    const bool restart = name == L"--restart-gpu", list = name == L"--list-gpus" || name == L"-l",
               version = name == L"--version", help = name == L"--help" || name == L"-h" || name == L"/?";
    if (!restart && !list && !version && !help) return false;
    exit_code = 2;
    try {
        if (arguments.size() != (restart ? 3u : 2u)) throw std::runtime_error(restart ? "Usage: --restart-gpu PCI_SLOT" : usage_text());
        if (list) list_gpus();
        else if (restart) restart_gpu(arguments[2], administrator);
        else tell(version ? "Druta " DRUTA_APP_VERSION : usage_text());
        exit_code = 0;
    } catch (const std::exception& error) { tell(error.what()); }
    return true;
}
}
