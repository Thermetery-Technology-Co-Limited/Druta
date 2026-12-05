// Druta - a monitor and tuner for NVIDIA GPUs.
// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// druta-probe: a read-only capability report for one Windows installation.
//
// It answers, for the machine it runs on, what the native core could do there:
// the Windows version and driver model, every Windows export Druta binds,
// every NVAPI interface id and NVML export Druta uses, and which GPUs the two
// driver libraries enumerate. It changes no setting, issues no driver
// escape and patches nothing: the D3DKMTEscape entry bytes are only read.
// It imports only kernel32 and the C runtime, so it starts on any Windows
// from XP up and names what is missing instead of failing to load.
//
// Output goes to the console and to druta-probe-report.txt beside the EXE
// (or in %TEMP%). The complete returned V/F getter buffers are written to
// the report file; inspect that file before sharing it.
#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "backend/structs.h"
#include "core/slot.h"
#include "win/d3dkmt.h"
#include "win/display_interfaces.h"
#include "win/dynlib.h"

namespace {

using druta::win::DynLib;

// ---- report -------------------------------------------------------------------------------------

class Report {
public:
    ~Report() {
        if (file_) std::fclose(file_);
    }
    void open(const std::wstring& path) {
#ifdef _MSC_VER
        _wfopen_s(&file_, path.c_str(), L"w");
#else
        file_ = _wfopen(path.c_str(), L"w");
#endif
        path_ = path;
    }
    bool is_open() const { return file_ != nullptr; }
    const std::wstring& path() const { return path_; }

    void line(const char* format, ...) {
        char buffer[4096];
        va_list args;
        va_start(args, format);
        std::vsnprintf(buffer, sizeof buffer, format, args);
        va_end(args);
        std::printf("%s\n", buffer);
        if (file_) {
            std::fprintf(file_, "%s\n", buffer);
            std::fflush(file_);
        }
    }
    void section(const char* title) {
        line("");
        line("== %s", title);
    }

    void vf_packet(unsigned gpu, std::uint32_t id, unsigned width, int status,
                   const std::uint32_t request_masks[4], const void* reply,
                   std::size_t size) {
        // Keep the complete bounded reply, including unknown header fields and
        // the tail. A guessed row layout cannot explain a getter that returns
        // success with records in different positions on another GPU.
        FILE* dest = file_ ? file_ : stdout;
        std::fprintf(dest,
                     "BEGIN_VF_PACKET gpu=%u id=0x%08X width=%u status=%d bytes=%u "
                     "request_masks=%08X,%08X,%08X,%08X\n",
                     gpu, id, width, status, static_cast<unsigned>(size),
                     request_masks[0], request_masks[1], request_masks[2], request_masks[3]);
        const auto* data = static_cast<const unsigned char*>(reply);
        for (std::size_t offset = 0; offset < size; offset += 32) {
            std::fprintf(dest, "%04X:", static_cast<unsigned>(offset));
            for (std::size_t j = offset; j < std::min(size, offset + 32); ++j)
                std::fprintf(dest, "%02X", data[j]);
            std::fputc('\n', dest);
        }
        std::fputs("END_VF_PACKET\n", dest);
        std::fflush(dest);
    }

private:
    FILE* file_ = nullptr;
    std::wstring path_;
};

std::string narrow(const std::wstring& text) {
    if (text.empty()) return "";
    int size = ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(size > 0 ? size : 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, &out[0], size, nullptr, nullptr);
    out.resize(out.empty() ? 0 : out.size() - 1);
    return out;
}

std::wstring exe_directory() {
    wchar_t buffer[1024] = {};
    DWORD length = ::GetModuleFileNameW(nullptr, buffer, 1024);
    std::wstring path(buffer, length);
    std::size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : path.substr(0, slash);
}

std::wstring temp_directory() {
    wchar_t buffer[1024] = {};
    DWORD length = ::GetTempPathW(1024, buffer);
    return length ? std::wstring(buffer, length) : L".";
}

// ---- Windows version and process ---------------------------------------------------------------

void report_windows(Report& out) {
    out.section("Windows");
    // RtlGetVersion is not subject to manifest-based version lies and exists since XP.
    OSVERSIONINFOEXW info{};
    info.dwOSVersionInfoSize = sizeof info;
    bool have_version = false;
    if (HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll")) {
        using RtlGetVersionFn = LONG(NTAPI*)(OSVERSIONINFOEXW*);
        auto rtl_get_version = reinterpret_cast<RtlGetVersionFn>(
            reinterpret_cast<void*>(::GetProcAddress(ntdll, "RtlGetVersion")));
        if (rtl_get_version && rtl_get_version(&info) == 0) have_version = true;
    }
    if (!have_version) {
        // GetVersionExW is deprecated since Windows 8.1, but it is the only
        // fallback on an image whose ntdll lacks RtlGetVersion.
        using GetVersionExFn = BOOL(WINAPI*)(OSVERSIONINFOW*);
        if (HMODULE kernel = ::GetModuleHandleW(L"kernel32.dll")) {
            auto get_version = reinterpret_cast<GetVersionExFn>(
                reinterpret_cast<void*>(::GetProcAddress(kernel, "GetVersionExW")));
            have_version = get_version && get_version(reinterpret_cast<OSVERSIONINFOW*>(&info)) != 0;
        }
    }
    if (have_version) {
        out.line("version: %lu.%lu build %lu %s (product type %u)", info.dwMajorVersion, info.dwMinorVersion,
                 info.dwBuildNumber, narrow(info.szCSDVersion).c_str(), info.wProductType);
    } else {
        out.line("version: unavailable");
    }
    SYSTEM_INFO system{};
    ::GetNativeSystemInfo(&system);
    const char* machine = system.wProcessorArchitecture == 9 ? "x64" : system.wProcessorArchitecture == 0 ? "x86" : "other";
    // IsWow64Process does not exist on XP before SP2; its absence is reported, not assumed.
    const char* wow64 = "unknown (no IsWow64Process)";
    if (HMODULE kernel = ::GetModuleHandleW(L"kernel32.dll")) {
        using IsWow64Fn = BOOL(WINAPI*)(HANDLE, PBOOL);
        auto is_wow64 = reinterpret_cast<IsWow64Fn>(reinterpret_cast<void*>(::GetProcAddress(kernel, "IsWow64Process")));
        BOOL flag = FALSE;
        if (is_wow64)
            wow64 = is_wow64(::GetCurrentProcess(), &flag) ? (flag ? "yes" : "no") : "unknown (IsWow64Process failed)";
    }
    out.line("machine: %s; this probe: %u-bit process; WOW64: %s", machine, static_cast<unsigned>(sizeof(void*) * 8),
             wow64);
    DynLib shell(L"shell32.dll");
    using IsAdminFn = BOOL(WINAPI*)();
    auto is_admin = shell.get<IsAdminFn>("IsUserAnAdmin");
    out.line("administrator: %s", is_admin ? (is_admin() ? "yes" : "no") : "unknown (no IsUserAnAdmin)");
}

// ---- Windows exports Druta binds ----------------------------------------------------------------

struct Export {
    const wchar_t* dll;
    const char* name;
    const char* purpose;
};

// The graphics kernel exports decide the driver model and which escape path exists.
const Export kDriverModelExports[] = {
    {L"gdi32.dll", "D3DKMTOpenAdapterFromHdc", "WDDM (Vista+): adapter handle from a display DC"},
    {L"gdi32.dll", "D3DKMTOpenAdapterFromGdiDisplayName", "WDDM (Vista+): adapter handle from a display name"},
    {L"gdi32.dll", "D3DKMTOpenAdapterFromDeviceName", "WDDM (Vista+): adapter handle from a PnP interface"},
    {L"gdi32.dll", "D3DKMTEnumAdapters", "fixed-array enumeration (documented from Windows 8; probe only)"},
    {L"gdi32.dll", "D3DKMTEnumAdapters2", "primary adapter enumeration (Windows 8+)"},
    {L"gdi32.dll", "D3DKMTQueryAdapterInfo", "adapter identity for driver escapes"},
    {L"gdi32.dll", "D3DKMTEscape", "driver escapes"},
    {L"gdi32.dll", "D3DKMTCloseAdapter", "driver escapes"},
    {L"gdi32.dll", "D3DKMTOpenAdapterFromLuid", "adapter handle from a LUID (not used; listed as evidence)"},
};

const Export kWindowsExports[] = {
    {L"kernel32.dll", "GetTickCount64", "startup recovery (Vista+)"},
    {L"kernel32.dll", "GetSystemDirectoryW", "driver library lookup"},
    {L"kernel32.dll", "CreateMutexW", "single-instance checks"},
    {L"kernel32.dll", "GetProcessTimes", "startup recovery"},
    {L"kernel32.dll", "GetSystemTimeAsFileTime", "startup recovery"},
    {L"kernel32.dll", "AttachConsole", "command-line output"},
    {L"kernel32.dll", "VirtualProtect", "transport capture"},
    {L"kernel32.dll", "FlushInstructionCache", "transport capture"},
    {L"kernel32.dll", "AddDllDirectory", "LOAD_LIBRARY_SEARCH_* flags (KB2533623 on 7)"},
    {L"kernel32.dll", "IsWow64Process", "process architecture"},
    {L"user32.dll", "GetDpiForSystem", "Windows 10+ DPI; GetDeviceCaps fallback"},
    {L"user32.dll", "SetProcessDPIAware", "Vista+ DPI awareness"},
    {L"user32.dll", "GetDC", "DPI fallback"},
    {L"user32.dll", "EnumDisplayDevicesW", "display-name adapter fallback (D3DKMTOpenAdapterFromGdiDisplayName)"},
    {L"user32.dll", "SetWindowLongPtrW", "window handling"},
    {L"user32.dll", "SendMessageTimeoutW", "window handling"},
    {L"user32.dll", "CreateWindowExW", "shutdown notification window"},
    {L"user32.dll", "MessageBoxW", "error dialogs"},
    {L"shcore.dll", "SetProcessDpiAwareness", "Windows 8.1+ DPI awareness"},
    {L"gdi32.dll", "GetDeviceCaps", "DPI fallback"},
    {L"comdlg32.dll", "GetOpenFileNameW", "file dialogs"},
    {L"comdlg32.dll", "GetSaveFileNameW", "file dialogs"},
    {L"shell32.dll", "IsUserAnAdmin", "administrator detection"},
    {L"shell32.dll", "SHGetFolderPathW", "Program Files lookup"},
    {L"setupapi.dll", "SetupDiGetClassDevsW", "GPU device restart"},
    {L"setupapi.dll", "SetupDiGetDeviceRegistryPropertyW", "GPU device restart"},
    {L"setupapi.dll", "SetupDiOpenDeviceInfoW", "GPU device restart (SetupAPI path)"},
    {L"setupapi.dll", "SetupDiSetClassInstallParamsW", "GPU device restart (SetupAPI path)"},
    {L"setupapi.dll", "SetupDiCallClassInstaller", "GPU device restart (SetupAPI path)"},
    {L"cfgmgr32.dll", "CM_Locate_DevNodeW", "GPU device restart"},
    {L"cfgmgr32.dll", "CM_Get_DevNode_Status", "GPU device restart"},
    {L"cfgmgr32.dll", druta::win::kInterfaceSize, "PnP display adapter lookup"},
    {L"cfgmgr32.dll", druta::win::kInterfaceList, "PnP display adapter lookup"},
    {L"advapi32.dll", "OpenSCManagerW", "nvtune service status"},
    {L"advapi32.dll", "QueryServiceStatus", "nvtune service status"},
    {L"advapi32.dll", "RegOpenKeyExW", "registry overrides"},
    {L"dwmapi.dll", "DwmIsCompositionEnabled", "Vista+ compositor"},
    {L"d3d9.dll", "Direct3DCreate9", "Direct3D 9 renderer (XP+)"},
    {L"d3d11.dll", "D3D11CreateDevice", "Direct3D 11 renderer (Vista SP2 platform update+)"},
    {L"dxgi.dll", "CreateDXGIFactory", "Direct3D 11 renderer"},
    {L"dxgi.dll", "CreateDXGIFactory1", "Direct3D 11 renderer"},
};

void report_exports(Report& out, const char* title, const Export* table, std::size_t count) {
    out.section(title);
    std::vector<std::pair<std::wstring, DynLib>> loaded;
    std::size_t missing = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const Export& entry = table[i];
        DynLib* lib = nullptr;
        for (auto& item : loaded)
            if (item.first == entry.dll) lib = &item.second;
        if (!lib) {
            loaded.emplace_back(entry.dll, DynLib(entry.dll));
            lib = &loaded.back().second;
        }
        const char* state;
        char detail[64] = "";
        if (!lib->ok()) {
            state = "DLL not loadable";
            std::snprintf(detail, sizeof detail, " (error %lu)", lib->error());
        } else {
            state = lib->has(entry.name) ? "present" : "missing";
        }
        if (std::strcmp(state, "present") != 0) ++missing;
        out.line("%s!%s: %s%s - %s", narrow(entry.dll).c_str(), entry.name, state, detail, entry.purpose);
    }
    out.line("%u of %u unavailable", static_cast<unsigned>(missing), static_cast<unsigned>(count));
}

void report_driver_model(Report& out) {
    report_exports(out, "Graphics kernel exports (driver model)", kDriverModelExports,
                   sizeof kDriverModelExports / sizeof kDriverModelExports[0]);
    DynLib gdi(L"gdi32.dll");
    DynLib user(L"user32.dll");
    DynLib cfg(L"cfgmgr32.dll");
    const char* model;
    if (!gdi.ok() || !gdi.has("D3DKMTEscape"))
        model = "D3DKMT escape unavailable (expected on XPDM)";
    else if (!gdi.has("D3DKMTQueryAdapterInfo") || !gdi.has("D3DKMTCloseAdapter"))
        model = "WDDM escape present; adapter query or close API unavailable";
    else if (gdi.has("D3DKMTEnumAdapters2"))
        model = "WDDM escape present; Druta adapter lookup: D3DKMTEnumAdapters2";
    else if (gdi.has("D3DKMTOpenAdapterFromGdiDisplayName") && user.has("EnumDisplayDevicesW"))
        model = "WDDM escape present; Druta adapter lookup: GDI display name";
    else if (gdi.has("D3DKMTOpenAdapterFromDeviceName") && cfg.has(druta::win::kInterfaceSize) &&
             cfg.has(druta::win::kInterfaceList))
        model = "WDDM escape present; Druta adapter lookup: PnP device interface";
    else
        model = "WDDM escape present; Druta adapter lookup unavailable";
    out.line("-> %s", model);
}

// ---- D3DKMTEscape entry bytes -------------------------------------------------------------------
//
// The native core will patch the first bytes of whatever address GetProcAddress returns for
// D3DKMTEscape (x64: 14-byte FF 25 absolute jump; x86: 5-byte E9 rel32). This section records, read
// only, which module that address lives in and what the first 16 bytes are, so a report from an image
// can show whether such an overwrite stays inside one stub (DESIGN-TRANSPORT.md section 5, 5 and 6).

// The module containing an address, or "" when it cannot be named. GetModuleHandleExW does not exist
// on XP RTM, so it is resolved at run time; the refcount is not changed.
std::string module_of(const void* address, std::string& why) {
    why.clear();
    HMODULE kernel = ::GetModuleHandleW(L"kernel32.dll");
    using GetModuleHandleExFn = BOOL(WINAPI*)(DWORD, LPCWSTR, HMODULE*);
    auto get_module = kernel ? reinterpret_cast<GetModuleHandleExFn>(
                                   reinterpret_cast<void*>(::GetProcAddress(kernel, "GetModuleHandleExW")))
                             : nullptr;
    if (!get_module) {
        why = "unknown (no GetModuleHandleExW)";
        return "";
    }
    HMODULE module = nullptr;
    const DWORD flags = 0x4 /* FROM_ADDRESS */ | 0x2 /* UNCHANGED_REFCOUNT */;
    if (!get_module(flags, static_cast<LPCWSTR>(address), &module) || !module) {
        char text[64];
        std::snprintf(text, sizeof text, "unknown (GetModuleHandleExW error %lu)", ::GetLastError());
        why = text;
        return "";
    }
    wchar_t buffer[1024] = {};
    DWORD length = ::GetModuleFileNameW(module, buffer, 1024);
    if (!length) {
        char text[64];
        std::snprintf(text, sizeof text, "unknown (GetModuleFileNameW error %lu)", ::GetLastError());
        why = text;
        return "";
    }
    return narrow(std::wstring(buffer, length));
}

std::string describe_module(const void* address) {
    std::string why;
    std::string name = module_of(address, why);
    return name.empty() ? why : name;
}

// Read up to `size` bytes of this process's memory without touching page protection. Returns how many
// leading bytes were readable (a read that would cross into an unreadable page stops short).
std::size_t read_own_memory(const void* address, unsigned char* buffer, std::size_t size) {
    SIZE_T done = 0;
    if (::ReadProcessMemory(::GetCurrentProcess(), address, buffer, size, &done) && done == size) return size;
    std::size_t count = 0;
    for (; count < size; ++count) {
        done = 0;
        if (!::ReadProcessMemory(::GetCurrentProcess(), static_cast<const unsigned char*>(address) + count,
                                 buffer + count, 1, &done) ||
            done != 1)
            break;
    }
    return count;
}

// A plain observation of the first instruction; no decision is taken from it.
const char* classify_entry(const unsigned char* bytes, std::size_t count) {
    if (count >= 1 && bytes[0] == 0xE9) return "jmp rel32 (E9)";
    if (count >= 1 && bytes[0] == 0xEB) return "short jmp rel8 (EB)";
    if (count >= 2 && bytes[0] == 0xFF && bytes[1] == 0x25)
        return sizeof(void*) == 8 ? "jmp [rip+disp32] (FF 25)" : "jmp [abs32] (FF 25)";
    if (count >= 3 && bytes[0] == 0x48 && bytes[1] == 0xFF && bytes[2] == 0x25) return "jmp [rip+disp32] (48 FF 25)";
    if (count >= 2 && bytes[0] == 0x8B && bytes[1] == 0xFF) return "mov edi,edi hot-patch prologue (8B FF)";
    if (count >= 1 && bytes[0] == 0x55) return "push ebp prologue (55)";
    if (count >= 3 && bytes[0] == 0x4C && bytes[1] == 0x8B && bytes[2] == 0xD1) return "mov r10,rcx syscall stub (4C 8B D1)";
    if (count >= 1 && bytes[0] == 0xB8) return "mov eax,imm32 (B8), as in an x86 syscall stub";
    if (count >= 1 && bytes[0] == 0xCC) return "int3 (CC)";
    return "other";
}

void report_escape_entry(Report& out) {
    out.section("D3DKMTEscape entry (read-only)");
    DynLib gdi(L"gdi32.dll");
    if (!gdi.ok()) {
        out.line("gdi32.dll: not loadable (error %lu)", gdi.error());
        return;
    }
    const void* address = gdi.get<void*>("D3DKMTEscape");
    if (!address) {
        out.line("gdi32.dll!D3DKMTEscape: missing; nothing to inspect");
        return;
    }
    out.line("address: %p", address);
    out.line("module: %s", describe_module(address).c_str());
    unsigned char bytes[16] = {};
    std::size_t count = read_own_memory(address, bytes, sizeof bytes);
    std::string hex;
    for (std::size_t i = 0; i < count; ++i) {
        char item[4];
        std::snprintf(item, sizeof item, i ? " %02X" : "%02X", bytes[i]);
        hex += item;
    }
    if (count == 0) {
        out.line("first 16 bytes: unreadable (error %lu)", ::GetLastError());
        return;
    }
    out.line("first %u bytes: %s", static_cast<unsigned>(count), hex.c_str());
    out.line("first instruction looks like: %s", classify_entry(bytes, count));
    // Where a leading jump goes, by address arithmetic and one more read-only read; observation only.
    const unsigned char* base = static_cast<const unsigned char*>(address);
    const void* target = nullptr;
    if (count >= 5 && bytes[0] == 0xE9) {
        std::int32_t rel = 0;
        std::memcpy(&rel, bytes + 1, sizeof rel);
        target = base + 5 + rel;
    } else {
        std::size_t prefix = (count >= 3 && bytes[0] == 0x48 && bytes[1] == 0xFF && bytes[2] == 0x25) ? 1 : 0;
        if (count >= prefix + 6 && bytes[prefix] == 0xFF && bytes[prefix + 1] == 0x25) {
            std::int32_t disp = 0;
            std::memcpy(&disp, bytes + prefix + 2, sizeof disp);
            const void* slot = sizeof(void*) == 8
                                   ? static_cast<const void*>(base + prefix + 6 + disp)
                                   : reinterpret_cast<const void*>(static_cast<std::uintptr_t>(static_cast<std::uint32_t>(disp)));
            void* pointer = nullptr;
            if (read_own_memory(slot, reinterpret_cast<unsigned char*>(&pointer), sizeof pointer) == sizeof pointer)
                target = pointer;
            else
                out.line("jump slot %p: unreadable", slot);
        }
    }
    if (target) out.line("jump target: %p in %s", target, describe_module(target).c_str());
}

// ---- D3DKMT adapter enumeration -----------------------------------------------------------------
//
namespace kmt = druta::win;

unsigned long ntstatus_bits(LONG status) { return static_cast<unsigned long>(status) & 0xFFFFFFFFul; }

void describe_pci(kmt::KmtFn query, std::uint32_t handle, char (&address)[96]) {
    if (!query) {
        std::snprintf(address, sizeof address, "? (no D3DKMTQueryAdapterInfo)");
        return;
    }
    kmt::D3DKMT_ADAPTERADDRESS pci{};
    kmt::D3DKMT_QUERYADAPTERINFO request{handle, kmt::KMTQAITYPE_ADAPTERADDRESS, &pci, sizeof pci};
    LONG status = query(&request);
    if (status == 0)
        std::snprintf(address, sizeof address, "%02X:%02X.%X", pci.BusNumber, pci.DeviceNumber, pci.FunctionNumber);
    else
        std::snprintf(address, sizeof address, "? (type 6 NTSTATUS 0x%08lX)", ntstatus_bits(status));
}

bool close_adapter(Report& out, kmt::KmtFn close, std::uint32_t handle) {
    kmt::D3DKMT_CLOSEADAPTER request{handle};
    LONG status = close(&request);
    if (status == 0) return true;
    out.line("D3DKMTCloseAdapter(0x%08X): NTSTATUS 0x%08lX", handle, ntstatus_bits(status));
    return false;
}

void report_kmt_adapters(Report& out) {
    out.section("D3DKMT adapters (read-only)");
    DynLib gdi(L"gdi32.dll");
    if (!gdi.ok()) {
        out.line("gdi32.dll: not loadable (error %lu)", gdi.error());
        return;
    }
    auto enum2 = gdi.get<kmt::KmtFn>("D3DKMTEnumAdapters2");
    auto enum1 = gdi.get<kmt::KmtFn>("D3DKMTEnumAdapters");
    auto query = gdi.get<kmt::KmtFn>("D3DKMTQueryAdapterInfo");
    auto close = gdi.get<kmt::KmtFn>("D3DKMTCloseAdapter");
    if (!enum2 && !enum1) {
        out.line("D3DKMTEnumAdapters2 and D3DKMTEnumAdapters unavailable; see the display-name lookup below");
        return;
    }
    if (!close) {
        // Enumeration opens handles; without a way to close them the probe does not open any.
        out.line("D3DKMTCloseAdapter: missing; not enumerating, because the opened handles could not be closed");
        return;
    }

    std::vector<kmt::D3DKMT_ADAPTERINFO> adapters;
    LONG status = 0;
    if (enum2) {
        kmt::D3DKMT_ENUMADAPTERS2 request{};
        request.NumAdapters = 0;
        request.pAdapters = nullptr;
        LONG count_status = enum2(&request);
        std::uint32_t capacity = 16;
        if (count_status == 0 && request.NumAdapters > 0 && request.NumAdapters <= 1024) {
            out.line("D3DKMTEnumAdapters2 count query: %u adapter(s)", request.NumAdapters);
            capacity = request.NumAdapters;
        } else if (count_status == 0) {
            out.line("D3DKMTEnumAdapters2 count query: status 0 with count %u; using a 16-entry array",
                     request.NumAdapters);
        } else {
            out.line("D3DKMTEnumAdapters2 count query: NTSTATUS 0x%08lX; using a 16-entry array",
                     ntstatus_bits(count_status));
        }
        adapters.assign(capacity, kmt::D3DKMT_ADAPTERINFO{});
        request.NumAdapters = capacity;
        request.pAdapters = adapters.data();
        status = enum2(&request);
        if (status != 0) {
            out.line("D3DKMTEnumAdapters2: NTSTATUS 0x%08lX (no handles returned)", ntstatus_bits(status));
            return;
        }
        adapters.resize(request.NumAdapters < capacity ? request.NumAdapters : capacity);
        out.line("D3DKMTEnumAdapters2: %u adapter(s)", request.NumAdapters);
    } else {
        kmt::D3DKMT_ENUMADAPTERS request{};
        request.NumAdapters = 16;
        status = enum1(&request);
        if (status != 0) {
            out.line("D3DKMTEnumAdapters (16 entries): NTSTATUS 0x%08lX (no handles returned)", ntstatus_bits(status));
            return;
        }
        std::uint32_t count = request.NumAdapters < 16 ? request.NumAdapters : 16;
        adapters.assign(request.Adapters, request.Adapters + count);
        out.line("D3DKMTEnumAdapters (16 entries): %u adapter(s)", request.NumAdapters);
    }

    for (std::size_t i = 0; i < adapters.size(); ++i) {
        const kmt::D3DKMT_ADAPTERINFO& item = adapters[i];
        char address[96];
        describe_pci(query, item.hAdapter, address);
        out.line("adapter %u: handle=0x%08X luid=%08lX:%08X sources=%u pci=%s", static_cast<unsigned>(i),
                 item.hAdapter, static_cast<unsigned long>(static_cast<std::uint32_t>(item.LuidHigh)), item.LuidLow,
                 item.NumOfSources, address);
    }
    // Every handle the successful enumeration returned is closed, whatever the queries did.
    std::size_t close_failures = 0;
    for (const auto& item : adapters)
        if (!close_adapter(out, close, item.hAdapter)) ++close_failures;
    out.line("closed %u of %u handle(s)", static_cast<unsigned>(adapters.size() - close_failures),
             static_cast<unsigned>(adapters.size()));
}

// Exercise the display-name lookup even when EnumAdapters2 exists so the
// two sets of PCI addresses and adapter LUIDs can be compared on one machine.
void report_display_adapters(Report& out) {
    out.section("GDI display-name adapter lookup (read-only)");
    DynLib user(L"user32.dll"), gdi(L"gdi32.dll");
    auto enumerate = user.get<kmt::EnumDisplayDevicesFn>("EnumDisplayDevicesW");
    auto open = gdi.get<kmt::KmtFn>("D3DKMTOpenAdapterFromGdiDisplayName");
    auto query = gdi.get<kmt::KmtFn>("D3DKMTQueryAdapterInfo");
    auto close = gdi.get<kmt::KmtFn>("D3DKMTCloseAdapter");
    if (!enumerate || !open || !query || !close) {
        if (!enumerate) out.line("user32!EnumDisplayDevicesW unavailable");
        if (!open) out.line("gdi32!D3DKMTOpenAdapterFromGdiDisplayName unavailable");
        if (!query) out.line("gdi32!D3DKMTQueryAdapterInfo unavailable");
        if (!close) out.line("gdi32!D3DKMTCloseAdapter unavailable");
        return;
    }

    unsigned int opened = 0, closed = 0;
    for (std::uint32_t index = 0;; ++index) {
        kmt::DisplayDeviceW display{};
        display.cb = sizeof display;
        if (!enumerate(nullptr, index, &display, 0)) break;
        auto end = std::find(std::begin(display.DeviceName), std::end(display.DeviceName), u'\0');
        if (end == std::begin(display.DeviceName) || end == std::end(display.DeviceName)) {
            out.line("display %u: empty or unterminated GDI name", index);
            continue;
        }
        std::string name = narrow(std::wstring(std::begin(display.DeviceName), end));
        kmt::D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME request{};
        std::copy(std::begin(display.DeviceName), end, request.DeviceName);
        LONG status = open(&request);
        if (status != 0 || !request.hAdapter) {
            out.line("display %u: %s open NTSTATUS 0x%08lX, no usable handle", index, name.c_str(), ntstatus_bits(status));
            continue;
        }
        ++opened;
        char address[96];
        describe_pci(query, request.hAdapter, address);
        out.line("display %u: %s handle=0x%08X luid=%08X:%08X source=%u pci=%s", index, name.c_str(),
                 request.hAdapter, static_cast<std::uint32_t>(request.LuidHigh), request.LuidLow, request.VidPnSourceId, address);
        if (close_adapter(out, close, request.hAdapter)) ++closed;
    }
    out.line("closed %u of %u display-name handle(s)", closed, opened);
}

void report_device_interfaces(Report& out) {
    out.section("PnP device-interface adapter lookup (read-only)");
    DynLib cfg(L"cfgmgr32.dll"), gdi(L"gdi32.dll");
    auto size = cfg.get<kmt::InterfaceSizeFn>(kmt::kInterfaceSize);
    auto list = cfg.get<kmt::InterfaceListFn>(kmt::kInterfaceList);
    auto open = gdi.get<kmt::KmtFn>("D3DKMTOpenAdapterFromDeviceName");
    auto query = gdi.get<kmt::KmtFn>("D3DKMTQueryAdapterInfo");
    auto close = gdi.get<kmt::KmtFn>("D3DKMTCloseAdapter");
    if (!size || !list || !open || !query || !close) {
        if (!size) out.line("cfgmgr32!%s unavailable", kmt::kInterfaceSize);
        if (!list) out.line("cfgmgr32!%s unavailable", kmt::kInterfaceList);
        if (!open) out.line("gdi32!D3DKMTOpenAdapterFromDeviceName unavailable");
        if (!query) out.line("gdi32!D3DKMTQueryAdapterInfo unavailable");
        if (!close) out.line("gdi32!D3DKMTCloseAdapter unavailable");
        return;
    }
    std::vector<std::u16string> paths;
    std::string error = kmt::display_interface_paths(size, list, paths);
    if (!error.empty()) {
        out.line("%s", error.c_str());
        return;
    }
    unsigned int opened = 0, closed = 0;
    for (const auto& path : paths) {
        std::string name = narrow(std::wstring(path.begin(), path.end()));
        kmt::D3DKMT_OPENADAPTERFROMDEVICENAME request{};
        request.pDeviceName = path.c_str();
        LONG status = open(&request);
        if (status != 0 || !request.hAdapter) {
            out.line("%s open NTSTATUS 0x%08lX, no usable handle", name.c_str(), ntstatus_bits(status));
            continue;
        }
        ++opened;
        char address[96];
        describe_pci(query, request.hAdapter, address);
        out.line("%s handle=0x%08X luid=%08X:%08X pci=%s", name.c_str(), request.hAdapter,
                 static_cast<std::uint32_t>(request.LuidHigh), request.LuidLow, address);
        if (close_adapter(out, close, request.hAdapter)) ++closed;
    }
    out.line("closed %u of %u device-interface handle(s)", closed, opened);
}

// ---- NVAPI --------------------------------------------------------------------------------------

struct Interface {
    std::uint32_t id;
    const char* name;
};

// Every QueryInterface id Druta binds (src/druta/nvbackend.py and registry_overrides.py).
const Interface kNvapiInterfaces[] = {
    {0x0150E828, "Initialize"},
    {0xE5AC921F, "EnumPhysicalGPUs"},
    {0x2DDFB66E, "GPU_GetPCIIdentifiers"},
    {0x6C2D048C, "GetErrorMessage"},
    {0x1BE0B8E5, "GPU_GetBusId"},
    {0x2A0A350F, "GPU_GetBusSlotId"},
    {0xD8265D24, "GPU_GetArchInfo"},
    {0xCEEE8E9F, "GPU_GetFullName"},
    {0xA561FD7D, "GPU_GetVbiosVersionString"},
    {0x2926AAAD, "SYS_GetDriverAndBranchVersion"},
    {0xE3640A56, "GPU_GetThermalSettings"},
    {0x65FE3AAD, "GPU_ThermalSensors (private)"},
    {0xDA141340, "GPU_GetCoolerSettings"},
    {0x891FA0AE, "GPU_SetCoolerLevels"},
    {0x8F6ED0FB, "GPU_RestoreCoolerSettings"},
    {0x5F608315, "GPU_GetTachReading"},
    {0x814B209F, "GPU_ClientFanCoolersGetControl"},
    {0x35AED5E8, "GPU_ClientFanCoolersGetStatus"},
    {0xA58971A5, "GPU_ClientFanCoolersSetControl"},
    {0x465F9BCF, "GPU_ClientVoltRailsGetStatus"},
    {0x0EDCF624E, "GPU_ClientPowerTopologyGetStatus"},
    {0x34206D86, "GPU_ClientPowerPoliciesGetInfo"},
    {0x70916171, "GPU_ClientPowerPoliciesGetStatus"},
    {0x60DED2ED, "GPU_GetDynamicPstatesInfoEx"},
    {0x927DA4F6, "GPU_GetCurrentPstate"},
    {0x025BFB10, "GPU_SetForcePstate (private)"},
    {0x7F7F4600, "GPU_PerfDecrease (private)"},
    {0x6FF81213, "GPU_GetPstates20"},
    {0x0F4DAE6B, "GPU_SetPstates20"},
    {0xDCB616C3, "GPU_GetAllClockFrequencies"},
    {0x1BD69F49, "GPU_GetAllClocks (private)"},
    {0x527FC458, "GPU_ClkMeasureFreq (private)"},
    {0x57F7CAAC, "GPU_GetRamType"},
    {0x21537AD4, "GPU_ClientVfpCurve (private)"},
    {0x23F1B133, "GPU_ClientBoostTableGet (private)"},
    {0x0733E009, "GPU_ClientBoostTableSet (private)"},
    {0xE440B867, "GPU_ClientBoostLock (private)"},
    {0x39442CFB, "GPU_ClientVfLockSet (private)"},
    {0x9DF23CA1, "GPU_ClientVoltCtrlGet (private)"},
    {0xB9306D9B, "GPU_ClientVoltCtrlSet (private)"},
    {0xA3070DB0, "GPU_ClientVoltRailsGetControl (private)"},
    {0x5D0634EE, "GPU_ClientVoltRailsAbs (private)"},
    {0xF58938F5, "GPU_ClientClkDomCtlGet (private)"},
    {0xD14B69CF, "GPU_ClientClkDomCtlSet (private)"},
    {0xFC13EE11, "GPU_VbiosImageGet (private, registry overrides)"},
};

struct GpuArchInfo {
    std::uint32_t version;
    std::uint32_t architecture;
    std::uint32_t implementation;
    std::uint32_t revision;
};

void report_nvapi(Report& out) {
    out.section("NVAPI");
    const wchar_t* name = sizeof(void*) == 8 ? L"nvapi64.dll" : L"nvapi.dll";
    DynLib nvapi(name);
    if (!nvapi.ok()) {
        out.line("%s: not loadable (error %lu); no NVIDIA driver for this architecture, or none installed",
                 narrow(name).c_str(), nvapi.error());
        return;
    }
    out.line("library: %s", narrow(nvapi.path()).c_str());
    using QueryInterfaceFn = void*(__cdecl*)(unsigned int);
    auto query = nvapi.get<QueryInterfaceFn>("nvapi_QueryInterface");
    if (!query) {
        out.line("nvapi_QueryInterface: missing");
        return;
    }
    std::vector<void*> pointers;
    std::size_t missing = 0;
    for (const Interface& entry : kNvapiInterfaces) {
        void* pointer = query(entry.id);
        pointers.push_back(pointer);
        if (!pointer) {
            ++missing;
            out.line("0x%08X %s: missing", entry.id, entry.name);
        }
    }
    out.line("interfaces: %u of %u present", static_cast<unsigned>(pointers.size() - missing),
             static_cast<unsigned>(pointers.size()));

    using InitializeFn = int(__cdecl*)();
    using EnumGpusFn = int(__cdecl*)(void**, unsigned*);
    using PciIdsFn = int(__cdecl*)(void*, unsigned*, unsigned*, unsigned*, unsigned*);
    using BusFn = int(__cdecl*)(void*, unsigned*);
    using NameFn = int(__cdecl*)(void*, char*);
    using ArchFn = int(__cdecl*)(void*, GpuArchInfo*);
    using DriverFn = int(__cdecl*)(unsigned*, char*);
    using ErrorFn = int(__cdecl*)(int, char*);
    auto initialize = reinterpret_cast<InitializeFn>(query(0x0150E828));
    auto enum_gpus = reinterpret_cast<EnumGpusFn>(query(0xE5AC921F));
    auto pci_ids = reinterpret_cast<PciIdsFn>(query(0x2DDFB66E));
    auto bus_id = reinterpret_cast<BusFn>(query(0x1BE0B8E5));
    auto bus_slot = reinterpret_cast<BusFn>(query(0x2A0A350F));
    auto full_name = reinterpret_cast<NameFn>(query(0xCEEE8E9F));
    auto vbios = reinterpret_cast<NameFn>(query(0xA561FD7D));
    auto arch_info = reinterpret_cast<ArchFn>(query(0xD8265D24));
    auto driver = reinterpret_cast<DriverFn>(query(0x2926AAAD));
    auto error_message = reinterpret_cast<ErrorFn>(query(0x6C2D048C));
    auto describe = [&](int status) {
        char text[64] = "";
        if (error_message) error_message(status, text);
        return std::string(text);
    };
    if (!initialize) {
        out.line("NvAPI_Initialize: missing");
        return;
    }
    int status = initialize();
    out.line("NvAPI_Initialize: status %d %s", status, describe(status).c_str());
    if (status != 0) return;
    if (driver) {
        unsigned version = 0;
        char branch[64] = "";
        int st = driver(&version, branch);
        if (st == 0)
            out.line("driver: %u.%02u branch %s", version / 100, version % 100, branch);
        else
            out.line("driver: status %d %s", st, describe(st).c_str());
    }
    if (!enum_gpus) {
        out.line("NvAPI_EnumPhysicalGPUs: missing");
        return;
    }
    void* handles[64] = {};
    unsigned count = 0;
    status = enum_gpus(handles, &count);
    out.line("NvAPI_EnumPhysicalGPUs: status %d %s, %u GPU(s)", status, describe(status).c_str(), count);
    for (unsigned i = 0; i < count && i < 64; ++i) {
        char name_buffer[64] = "";
        if (full_name && full_name(handles[i], name_buffer) != 0) {
            name_buffer[0] = '?';
            name_buffer[1] = '\0';
        }
        unsigned device_id = 0, subsystem = 0, revision = 0, external = 0;
        bool have_ids = pci_ids && pci_ids(handles[i], &device_id, &subsystem, &revision, &external) == 0;
        unsigned bus = 0, slot = 0;
        bool have_bus = bus_id && bus_slot && bus_id(handles[i], &bus) == 0 && bus_slot(handles[i], &slot) == 0;
        std::string slot_text = have_bus ? druta::format_slot(0, bus, slot) : "?";
        out.line("GPU %u: %s slot=%s device=%04X vendor=%04X subsystem=%08X revision=%08X", i, name_buffer,
                 slot_text.c_str(), have_ids ? device_id >> 16 : 0, have_ids ? device_id & 0xFFFF : 0,
                 have_ids ? subsystem : 0, have_ids ? revision : 0);
        if (arch_info) {
            GpuArchInfo arch{};
            arch.version = static_cast<std::uint32_t>(sizeof arch) | (2u << 16);
            int st = arch_info(handles[i], &arch);
            if (st != 0) {
                arch.version = static_cast<std::uint32_t>(sizeof arch) | (1u << 16);
                st = arch_info(handles[i], &arch);
            }
            if (st == 0)
                out.line("  architecture=0x%X implementation=0x%X revision=0x%X", arch.architecture,
                         arch.implementation, arch.revision);
            else
                out.line("  architecture: status %d %s", st, describe(st).c_str());
        }
        if (vbios) {
            char version[64] = "";
            if (vbios(handles[i], version) == 0) out.line("  vbios=%s", version);
        }
        // Keep the wire values: the memory getter and setter may use different
        // units on a particular driver. Converted UI MHz would hide that.
        using PstatesFn = int(__cdecl*)(void*, void*);
        if (auto get_pstates = reinterpret_cast<PstatesFn>(query(0x6FF81213))) {
            using namespace druta::backend;
            int pstates_status = -9;
            for (std::uint32_t wire_version : {nvapi_ver<Pstates20V2>(3), nvapi_ver<Pstates20V2>(2),
                                                nvapi_ver<Pstates20V1>(1)}) {
                Pstates20V2 table{};  // V2 storage also covers the shorter V1 reply.
                table.version = wire_version;
                pstates_status = get_pstates(handles[i], &table);
                if (pstates_status == -9) continue;
                if (pstates_status == 0 && table.version == wire_version &&
                    table.num_pstates >= 1 && table.num_pstates <= 16 &&
                    table.num_clocks >= 1 && table.num_clocks <= 8) {
                    out.line("  Pstates20 version=0x%08X states=%u clocks=%u", wire_version,
                             table.num_pstates, table.num_clocks);
                    for (std::uint32_t state = 0; state < table.num_pstates; ++state) {
                        if (table.pstates[state].pstate != 0) continue;
                        for (std::uint32_t clock = 0; clock < table.num_clocks; ++clock) {
                            const auto& row = table.pstates[state].clocks[clock];
                            if (row.domain != 0 && row.domain != 4) continue;
                            out.line("    P0 domain=%u kind=%u flags=0x%X delta_kHz=%d min_kHz=%d max_kHz=%d",
                                     row.domain, row.kind, row.flags, row.delta.value,
                                     row.delta.minimum, row.delta.maximum);
                        }
                    }
                } else {
                    out.line("  Pstates20 version=0x%08X status=%d %s", wire_version,
                             pstates_status, describe(pstates_status).c_str());
                }
                break;
            }
            if (pstates_status == -9) out.line("  Pstates20: no accepted layout");
        }
        using RamTypeFn = int(__cdecl*)(void*, std::uint32_t*);
        if (auto get_ram_type = reinterpret_cast<RamTypeFn>(query(0x57F7CAAC))) {
            std::uint32_t type = 0;
            const int st = get_ram_type(handles[i], &type);
            out.line("  RAM type: status=%d id=%u", st, type);
        }
        // The main UI requires BOTH of these readers to return a complete
        // point set. Inspect bounded masks to distinguish a missing getter,
        // a different width, and the all-row placeholder response.
        using namespace druta::backend;
        constexpr std::uint32_t widths[]{1, 2, 4, 8, 16, 32, 64, 96, 128};
        if (auto get_curve = reinterpret_cast<PstatesFn>(query(0x21537AD4))) {
            for (std::uint32_t width : widths) {
                VfpCurve curve{};
                curve.version = nvapi_ver<VfpCurve>(1);
                for (std::uint32_t bit = 0; bit < width; ++bit) curve.masks[bit / 32] |= 1u << (bit % 32);
                const std::uint32_t requested_masks[4]{curve.masks[0], curve.masks[1],
                                                        curve.masks[2], curve.masks[3]};
                const int st = get_curve(handles[i], &curve);
                std::uint32_t valid = 0, markers = 0;
                if (!st) for (std::uint32_t row = 0; row < width; ++row) {
                    const auto& entry = curve.entries[row];
                    valid += entry.volt_uV > 0 && entry.freq_kHz >= 1000;
                    markers += entry.u0 == 1 && !entry.freq_kHz && !entry.volt_uV;
                }
                out.line("  VfpCurve mask=%u status=%d version=0x%08X mask0=0x%08X expected0=0x%08X valid=%u marker=%u first=(%u,%u,%u) last=(%u,%u,%u)",
                         width, st, curve.version, curve.masks[0], requested_masks[0], valid, markers,
                         curve.entries[0].u0, curve.entries[0].freq_kHz, curve.entries[0].volt_uV,
                         curve.entries[width - 1].u0, curve.entries[width - 1].freq_kHz,
                         curve.entries[width - 1].volt_uV);
                out.vf_packet(i, 0x21537AD4, width, st, requested_masks, &curve, sizeof curve);
            }
        }
        if (auto get_boost = reinterpret_cast<PstatesFn>(query(0x23F1B133))) {
            for (std::uint32_t width : widths) {
                BoostTable table{};
                table.version = nvapi_ver<BoostTable>(1);
                for (std::uint32_t bit = 0; bit < width; ++bit) table.masks[bit / 32] |= 1u << (bit % 32);
                const std::uint32_t requested_masks[4]{table.masks[0], table.masks[1],
                                                        table.masks[2], table.masks[3]};
                const int st = get_boost(handles[i], &table);
                std::uint32_t deltas = 0, markers = 0;
                if (!st) for (std::uint32_t row = 0; row < width; ++row) {
                    const auto& entry = table.rows[row];
                    deltas += entry.w[5] != 0;
                    markers += entry.w[0] == 1 &&
                        std::all_of(entry.w + 1, entry.w + 9, [](std::int32_t word) { return word == 0; });
                }
                out.line("  BoostTable mask=%u status=%d version=0x%08X mask0=0x%08X expected0=0x%08X nonzero_deltas=%u marker=%u first=(%d,%d) last=(%d,%d)",
                         width, st, table.version, table.masks[0], requested_masks[0], deltas, markers,
                         table.rows[0].w[0], table.rows[0].w[5],
                         table.rows[width - 1].w[0], table.rows[width - 1].w[5]);
                out.vf_packet(i, 0x23F1B133, width, st, requested_masks, &table, sizeof table);
            }
        }
    }
}

// ---- NVML ---------------------------------------------------------------------------------------

const char* const kNvmlExports[] = {
    "nvmlInit_v2", "nvmlInit", "nvmlErrorString", "nvmlSystemGetDriverVersion",
    "nvmlDeviceGetCount_v2", "nvmlDeviceGetCount", "nvmlDeviceGetHandleByIndex_v2", "nvmlDeviceGetHandleByIndex",
    "nvmlDeviceGetPciInfo_v3", "nvmlDeviceGetPciInfo_v2", "nvmlDeviceGetPciInfo", "nvmlDeviceGetName",
    "nvmlDeviceGetUUID", "nvmlDeviceGetVbiosVersion", "nvmlDeviceGetArchitecture",
    "nvmlDeviceGetClockInfo", "nvmlDeviceGetClockOffsets", "nvmlDeviceSetClockOffsets",
    "nvmlDeviceGetGpcClkVfOffset", "nvmlDeviceGetMemClkVfOffset",
    "nvmlDeviceGetGpcClkMinMaxVfOffset", "nvmlDeviceGetMemClkMinMaxVfOffset",
    "nvmlDeviceGetMinMaxClockOfPState", "nvmlDeviceGetSupportedGraphicsClocks",
    "nvmlDeviceGetSupportedMemoryClocks", "nvmlDeviceGetGpuLockedClocks", "nvmlDeviceSetGpuLockedClocks",
    "nvmlDeviceResetGpuLockedClocks", "nvmlDeviceSetMemoryLockedClocks",
    "nvmlDeviceGetCurrPcieLinkGeneration", "nvmlDeviceGetCurrPcieLinkWidth", "nvmlDeviceGetMaxPcieLinkGeneration",
    "nvmlDeviceGetCurrentClocksEventReasons", "nvmlDeviceGetCurrentClocksThrottleReasons",
    "nvmlDeviceGetPowerUsage", "nvmlDeviceGetEnforcedPowerLimit", "nvmlDeviceGetPowerManagementLimit",
    "nvmlDeviceGetPowerManagementDefaultLimit", "nvmlDeviceGetPowerManagementLimitConstraints",
    "nvmlDeviceSetPowerManagementLimit", "nvmlDeviceGetTotalEnergyConsumption",
    "nvmlDeviceGetTemperatureThreshold", "nvmlDeviceGetFieldValues",
    "nvmlDeviceGetFanSpeed", "nvmlDeviceGetFanSpeed_v2", "nvmlDeviceGetFanSpeedRPM", "nvmlDeviceGetNumFans",
    "nvmlDeviceGetMinMaxFanSpeed", "nvmlDeviceGetTargetFanSpeed", "nvmlDeviceGetFanControlPolicy_v2",
    "nvmlDeviceSetFanSpeed_v2", "nvmlDeviceSetDefaultFanSpeed_v2",
};

// Leading fields shared by nvmlPciInfo_t v2 and v3; the buffer covers the longer v3.
struct NvmlPciInfo {
    char bus_id_legacy[16];
    unsigned domain;
    unsigned bus;
    unsigned device;
    unsigned pci_device_id;
    unsigned pci_subsystem_id;
    char bus_id[32];
    unsigned reserved[8];
};

std::wstring system_directory() {
    wchar_t buffer[1024] = {};
    UINT length = ::GetSystemDirectoryW(buffer, 1024);
    return (length && length < 1024) ? std::wstring(buffer, length) : L"";
}

std::wstring program_files_directory() {
    DynLib shell(L"shell32.dll");
    using FolderFn = HRESULT(WINAPI*)(HWND, int, HANDLE, DWORD, LPWSTR);
    auto get_folder = shell.get<FolderFn>("SHGetFolderPathW");
    wchar_t buffer[MAX_PATH] = {};
    if (get_folder && get_folder(nullptr, 0x26 /* CSIDL_PROGRAM_FILES */, nullptr, 0, buffer) == 0) return buffer;
    return L"";
}

void report_nvml(Report& out) {
    out.section("NVML");
    std::vector<std::wstring> candidates;
    std::wstring system = system_directory();
    if (!system.empty()) candidates.push_back(system + L"\\nvml.dll");
    std::wstring programs = program_files_directory();
    if (!programs.empty()) candidates.push_back(programs + L"\\NVIDIA Corporation\\NVSMI\\nvml.dll");
    DynLib nvml;
    for (const std::wstring& path : candidates) {
        DWORD attributes = ::GetFileAttributesW(path.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            out.line("%s: not present", narrow(path).c_str());
            continue;
        }
        if (!nvml.open_path(path.c_str())) {
            out.line("%s: present but not loadable (error %lu)", narrow(path).c_str(), nvml.error());
            continue;
        }
        const char* init_name = nvml.has("nvmlInit_v2") ? "nvmlInit_v2" : "nvmlInit";
        auto init = nvml.get<int (*)()>(init_name);
        if (init) {
            const int status = init();
            out.line("%s: %s status %d", narrow(path).c_str(), init_name, status);
            if (!status) break;
        } else {
            out.line("%s: no initialization export", narrow(path).c_str());
        }
        nvml.close();
    }
    if (!nvml.ok()) {
        out.line("NVML: unavailable");
        return;
    }
    std::size_t missing = 0;
    for (const char* name : kNvmlExports) {
        if (!nvml.has(name)) {
            ++missing;
            out.line("%s: missing", name);
        }
    }
    out.line("exports: %u of %u present", static_cast<unsigned>(sizeof kNvmlExports / sizeof kNvmlExports[0] - missing),
             static_cast<unsigned>(sizeof kNvmlExports / sizeof kNvmlExports[0]));

    using CountFn = int (*)(unsigned*);
    using HandleFn = int (*)(unsigned, void**);
    using StringFn = int (*)(void*, char*, unsigned);
    using PciFn = int (*)(void*, NvmlPciInfo*);
    using DriverFn = int (*)(char*, unsigned);
    using ErrorFn = const char* (*)(int);
    auto error_string = nvml.get<ErrorFn>("nvmlErrorString");
    auto describe = [&](int status) { return error_string ? error_string(status) : ""; };
    if (auto driver = nvml.get<DriverFn>("nvmlSystemGetDriverVersion")) {
        char version[80] = "";
        if (driver(version, sizeof version) == 0) out.line("driver: %s", version);
    }
    // Never mix a v1 count with a v2 index lookup; the index spaces differ.
    CountFn count_fn = nullptr;
    HandleFn handle_fn = nullptr;
    const char* pair = "";
    if (nvml.has("nvmlDeviceGetCount_v2") && nvml.has("nvmlDeviceGetHandleByIndex_v2")) {
        count_fn = nvml.get<CountFn>("nvmlDeviceGetCount_v2");
        handle_fn = nvml.get<HandleFn>("nvmlDeviceGetHandleByIndex_v2");
        pair = "v2";
    } else if (nvml.has("nvmlDeviceGetCount") && nvml.has("nvmlDeviceGetHandleByIndex")) {
        count_fn = nvml.get<CountFn>("nvmlDeviceGetCount");
        handle_fn = nvml.get<HandleFn>("nvmlDeviceGetHandleByIndex");
        pair = "v1";
    }
    if (!count_fn) {
        out.line("no matching device-count/index exports");
        return;
    }
    unsigned count = 0;
    int status = count_fn(&count);
    out.line("device count (%s): status %d %s, %u device(s)", pair, status, describe(status), count);
    if (status != 0) return;
    auto name_fn = nvml.get<StringFn>("nvmlDeviceGetName");
    auto uuid_fn = nvml.get<StringFn>("nvmlDeviceGetUUID");
    auto pci_v3 = nvml.get<PciFn>("nvmlDeviceGetPciInfo_v3");
    auto pci_v2 = nvml.get<PciFn>("nvmlDeviceGetPciInfo_v2");
    for (unsigned i = 0; i < count; ++i) {
        void* device = nullptr;
        status = handle_fn(i, &device);
        if (status != 0) {
            out.line("device %u: handle status %d %s", i, status, describe(status));
            continue;
        }
        char name[96] = "?";
        if (name_fn) name_fn(device, name, sizeof name);
        char uuid[96] = "";
        if (uuid_fn) uuid_fn(device, uuid, sizeof uuid);
        NvmlPciInfo pci{};
        const char* reader = "none";
        int pci_status = -1;
        if (pci_v3) {
            pci_status = pci_v3(device, &pci);
            reader = "v3";
        }
        if ((pci_status == 3 || pci_status == 13) && pci_v2) {
            pci = {};
            pci_status = pci_v2(device, &pci);
            reader = "v2 (v3 unavailable)";
        } else if (pci_status == -1 && pci_v2) {
            pci_status = pci_v2(device, &pci);
            reader = "v2";
        }
        if (pci_status == 0)
            out.line("device %u: %s slot=%s device=%04X subsystem=%08X pci reader=%s", i, name,
                     druta::format_slot(pci.domain, pci.bus, pci.device).c_str(), pci.pci_device_id >> 16,
                     pci.pci_subsystem_id, reader);
        else
            out.line("device %u: %s slot=? (pci status %d %s, reader %s)", i, name, pci_status, describe(pci_status),
                     reader);
        if (uuid[0]) out.line("  uuid=%s", uuid);
        using namespace druta::backend;
        using OffsetFn = int (*)(void*, ClockOffset*);
        if (auto get_offset = nvml.get<OffsetFn>("nvmlDeviceGetClockOffsets")) {
            for (std::uint32_t type : {0u, 2u}) {
                ClockOffset offset{};
                offset.version = nvml_ver<ClockOffset>(1);
                offset.type = type;
                offset.pstate = 0;
                const int st = get_offset(device, &offset);
                out.line("  NVML P0 offset type=%u status=%d version=0x%08X off=%d min=%d max=%d",
                         type, st, offset.version, offset.off, offset.mn, offset.mx);
            }
        }
        using LegacyOffsetFn = int (*)(void*, int*);
        for (const auto& entry : {std::pair<const char*, const char*>{"nvmlDeviceGetGpcClkVfOffset", "core"},
                                   {"nvmlDeviceGetMemClkVfOffset", "memory"}}) {
            if (auto get_legacy = nvml.get<LegacyOffsetFn>(entry.first)) {
                int mhz = 0;
                const int st = get_legacy(device, &mhz);
                out.line("  NVML legacy %s VF offset: status=%d MHz=%d", entry.second, st, mhz);
            }
        }
        using ClockFn = int (*)(void*, std::uint32_t, std::uint32_t*);
        if (auto get_clock = nvml.get<ClockFn>("nvmlDeviceGetClockInfo")) {
            std::uint32_t mhz = 0;
            const int st = get_clock(device, 2, &mhz);
            out.line("  NVML memory clock: status=%d MHz=%u", st, mhz);
        }
        using MinMaxFn = int (*)(void*, std::uint32_t, std::uint32_t, std::uint32_t*, std::uint32_t*);
        if (auto get_minmax = nvml.get<MinMaxFn>("nvmlDeviceGetMinMaxClockOfPState")) {
            std::uint32_t low = 0, high = 0;
            const int st = get_minmax(device, 2, 0, &low, &high);
            out.line("  NVML memory P0 range: status=%d min_MHz=%u max_MHz=%u", st, low, high);
        }
    }
}

}  // namespace

int main() {
    Report out;
    std::wstring path = exe_directory() + L"\\druta-probe-report.txt";
    out.open(path);
    if (!out.is_open()) {
        path = temp_directory() + L"druta-probe-report.txt";
        out.open(path);
    }
    out.line("Druta native probe (read-only; changes no setting), built %s", __DATE__);
    report_windows(out);
    report_driver_model(out);
    report_escape_entry(out);
    report_kmt_adapters(out);
    report_display_adapters(out);
    report_device_interfaces(out);
    report_exports(out, "Windows exports Druta binds", kWindowsExports, sizeof kWindowsExports / sizeof kWindowsExports[0]);
    report_nvapi(out);
    report_nvml(out);
    out.line("");
    out.line("report written to %s", out.is_open() ? narrow(path).c_str() : "(no writable location)");
    return 0;
}
