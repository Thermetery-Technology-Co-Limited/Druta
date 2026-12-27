// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "profile_io.h"
#include "../src/core/sha256.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <stdexcept>
#include <unordered_set>
#include <vector>

namespace druta::ui {
namespace {
std::string utf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.c_str(), -1,
        nullptr, 0, nullptr, nullptr);
    if (length <= 0) return "<unprintable path>";
    std::string result(static_cast<size_t>(length), '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.c_str(), -1,
        result.data(), length, nullptr, nullptr)) return "<unprintable path>";
    result.pop_back();
    return result;
}

[[noreturn]] void failure(const char* operation, const std::wstring& path, DWORD code) {
    wchar_t message[1024]{};
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, message, static_cast<DWORD>(std::size(message)), nullptr);
    std::wstring text(message);
    while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n' || text.back() == L' ')) text.pop_back();
    throw std::runtime_error(std::string(operation) + " '" + utf8(path) + "': Windows error "
        + std::to_string(code) + (text.empty() ? "" : " (" + utf8(text) + ")"));
}

std::wstring absolute_path(const std::wstring& path) {
    if (path.empty() || path.find(L'\0') != std::wstring::npos)
        throw std::runtime_error("Profile path must be nonempty and contain no NUL characters");
    DWORD needed = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (!needed) failure("Resolve profile path", path, GetLastError());
    std::wstring result(needed, L'\0');
    const DWORD length = GetFullPathNameW(path.c_str(), needed, result.data(), nullptr);
    if (!length) failure("Resolve profile path", path, GetLastError());
    if (length >= needed) throw std::runtime_error("Profile path changed while resolving '" + utf8(path) + "'");
    result.resize(length);
    return result;
}

struct File {
    HANDLE handle = INVALID_HANDLE_VALUE;
    explicit File(HANDLE value) : handle(value) {}
    ~File() { close(); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    void close() noexcept {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        handle = INVALID_HANDLE_VALUE;
    }
};

// Another window that reads or publishes the same file holds it only for a moment. Something
// that keeps it is still reported.
template <class Attempt> bool while_in_use(Attempt attempt, bool denied_too) {
    const auto start = GetTickCount64();
    while (!attempt()) {
        const DWORD code = GetLastError();
        if ((code != ERROR_SHARING_VIOLATION && !(denied_too && code == ERROR_ACCESS_DENIED)) ||
            GetTickCount64() - start >= 250) { SetLastError(code); return false; }
        Sleep(5);
    }
    return true;
}

struct TemporaryFile {
    std::wstring path;
    File file{INVALID_HANDLE_VALUE};
    bool owned = false;
    ~TemporaryFile() {
        file.close();
        if (owned) DeleteFileW(path.c_str());
    }
};

// Keep the destination's ordinary Win32 semantics. Only generated siblings
// need an extended path when their names push them beyond legacy MAX_PATH.
std::wstring sidecar_path(const std::wstring& destination, const std::wstring& suffix) {
    const auto leaf_start = destination.find_last_of(L"\\") + 1;
    auto leaf = destination.substr(leaf_start);
    if (leaf.size() + suffix.size() > 255) {
        // Per-component limits still apply to extended paths. Fold the complete
        // leaf so case aliases of a long filename share one publication lock.
        const int count = LCMapStringW(LOCALE_INVARIANT, LCMAP_UPPERCASE, leaf.c_str(), -1, nullptr, 0);
        if (!count) failure("Map profile sidecar name", destination, GetLastError());
        std::wstring folded(count, L'\0');
        if (!LCMapStringW(LOCALE_INVARIANT, LCMAP_UPPERCASE, leaf.c_str(), -1, folded.data(), count))
            failure("Map profile sidecar name", destination, GetLastError());
        const auto digest = sha256_hex(reinterpret_cast<const std::uint8_t*>(folded.data()),
                                       (folded.size() - 1) * sizeof(wchar_t));
        leaf.assign(digest.begin(), digest.end());
    }
    auto result = destination.substr(0, leaf_start) + leaf + suffix;
    if (result.size() < MAX_PATH || result.compare(0, 4, L"\\\\?\\") == 0 ||
        result.compare(0, 4, L"\\\\.\\") == 0) return result;
    if (result.compare(0, 2, L"\\\\") == 0) return L"\\\\?\\UNC\\" + result.substr(2);
    return L"\\\\?\\" + result;
}

void create_temporary(const std::wstring& destination, TemporaryFile& temporary) {
    static std::atomic<unsigned long> serial{0};
    for (unsigned int attempt = 0; attempt < 32; ++attempt) {
        temporary.path = sidecar_path(destination, L".druta-tmp-" + std::to_wstring(GetCurrentProcessId())
            + L"-" + std::to_wstring(serial.fetch_add(1, std::memory_order_relaxed)));
        temporary.file.handle = CreateFileW(temporary.path.c_str(), GENERIC_WRITE, 0, nullptr,
            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (temporary.file.handle != INVALID_HANDLE_VALUE) {
            temporary.owned = true;
            return;
        }
        const DWORD code = GetLastError();
        if (code != ERROR_FILE_EXISTS && code != ERROR_ALREADY_EXISTS)
            failure("Create profile temporary file", temporary.path, code);
    }
    throw std::runtime_error("Could not create a unique profile temporary file beside '" + utf8(destination) + "'");
}

void require_object(const ProfileJson& document) {
    if (!document.is_object()) throw std::runtime_error("Profile JSON root must be an object");
}

void require_finite(const ProfileJson& document) {
    // JSON does not represent NaN/infinity; the upstream dumper otherwise turns them into null.
    std::vector<const ProfileJson*> pending{&document};
    while (!pending.empty()) {
        const auto* value = pending.back();
        pending.pop_back();
        if (value->is_number_float() && !std::isfinite(value->get<double>()))
            throw std::runtime_error("Profile JSON contains a non-finite number");
        if (value->is_structured()) for (const auto& child : *value) pending.push_back(&child);
    }
}
} // namespace

ProfileJson read_profile(const std::wstring& path, std::size_t maximum_bytes) {
    const auto full_path = absolute_path(path);
    std::string bytes;
    {
        File file{INVALID_HANDLE_VALUE};
        if (!while_in_use([&] {
                file.handle = CreateFileW(full_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                return file.handle != INVALID_HANDLE_VALUE;
            }, false)) failure("Open profile", full_path, GetLastError());
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file.handle, &size)) failure("Read profile size", full_path, GetLastError());
        if (size.QuadPart < 0 || size.QuadPart > static_cast<LONGLONG>(maximum_bytes))
            throw std::runtime_error("Profile exceeds the " + (maximum_bytes==profile_max_bytes?std::string("1 MiB"):std::to_string(maximum_bytes)+" byte") + " limit: '" + utf8(full_path) + "'");
        bytes.resize(static_cast<size_t>(size.QuadPart));
        size_t offset = 0;
        while (offset < bytes.size()) {
            DWORD got = 0;
            const DWORD count = static_cast<DWORD>(bytes.size() - offset);
            if (!ReadFile(file.handle, bytes.data() + offset, count, &got, nullptr))
                failure("Read profile", full_path, GetLastError());
            if (!got) throw std::runtime_error("Profile was truncated while reading: '" + utf8(full_path) + "'");
            offset += got;
        }
        char extra = 0;
        DWORD got = 0;
        if (!ReadFile(file.handle, &extra, 1, &got, nullptr)) failure("Read profile", full_path, GetLastError());
        if (got) throw std::runtime_error("Profile changed size while reading: '" + utf8(full_path) + "'");
    }
    try {
        std::vector<std::unordered_set<std::string>> keys;
        const auto callback = [&keys](int depth, ProfileJson::parse_event_t event, ProfileJson& parsed) {
            // No profile nests this deep, and a document that does would exhaust the stack when it is copied.
            if (depth > 64) throw std::runtime_error("Too many nested values");
            if (event == ProfileJson::parse_event_t::object_start) keys.emplace_back();
            else if (event == ProfileJson::parse_event_t::object_end) keys.pop_back();
            else if (event == ProfileJson::parse_event_t::key && !keys.back().insert(parsed.get<std::string>()).second)
                throw std::runtime_error("Duplicate JSON key: " + parsed.get<std::string>().substr(0, 96));
            return true;
        };
        auto document = ProfileJson::parse(bytes, callback);
        require_object(document);
        return document;
    } catch (const std::exception& error) {
        throw std::runtime_error("Read profile '" + utf8(full_path) + "': " + error.what());
    }
}

void write_profile(const std::wstring& path, const ProfileJson& document, ProfileWriteMode mode,
                   const ProfileJson* expected_document, std::size_t maximum_bytes) {
    const auto full_path = absolute_path(path);
    std::string bytes;
    try {
        require_object(document);
        require_finite(document);
        bytes = document.dump(2);
        bytes += '\n';
        if (bytes.size() > maximum_bytes)
            throw std::runtime_error("Profile exceeds the " + std::to_string(maximum_bytes / (1024 * 1024)) + " MiB limit");
    } catch (const std::exception& error) {
        throw std::runtime_error("Serialize profile '" + utf8(full_path) + "': " + error.what());
    }
    TemporaryFile temporary;
    create_temporary(full_path, temporary);
    size_t offset = 0;
    while (offset < bytes.size()) {
        DWORD written = 0;
        const DWORD count = static_cast<DWORD>(bytes.size() - offset);
        if (!WriteFile(temporary.file.handle, bytes.data() + offset, count, &written, nullptr))
            failure("Write profile temporary file", temporary.path, GetLastError());
        if (!written) throw std::runtime_error("Profile temporary write made no progress: '" + utf8(temporary.path) + "'");
        offset += written;
    }
    if (!FlushFileBuffers(temporary.file.handle)) failure("Flush profile temporary file", temporary.path, GetLastError());
    if (!CloseHandle(temporary.file.handle)) failure("Close profile temporary file", temporary.path, GetLastError());
    temporary.file.handle = INVALID_HANDLE_VALUE;
    // Serialize Druta writers across windows. Validate the reviewed document after staging
    // the new bytes so a stale capture cannot overwrite a newer named profile.
    const auto lock_path = sidecar_path(full_path, L".druta-write-lock");
    File publication{INVALID_HANDLE_VALUE};
    if (!while_in_use([&] {  // a lock left by a power loss is reused; one being deleted denies access
            publication.handle = CreateFileW(lock_path.c_str(), GENERIC_WRITE | DELETE, 0,
                nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
            return publication.handle != INVALID_HANDLE_VALUE;
        }, true)) failure("Lock profile for saving", full_path, GetLastError());
    if (mode == ProfileWriteMode::update_only) {
        if (!expected_document || read_profile(full_path) != *expected_document)
            throw std::runtime_error("The named profile changed. Refresh the library and review the update again.");
        if (!while_in_use([&] { return ReplaceFileW(full_path.c_str(), temporary.path.c_str(), nullptr, 0, nullptr, nullptr) != FALSE; }, true))
            failure("Update existing profile", full_path, GetLastError());
    } else {
        DWORD flags = MOVEFILE_WRITE_THROUGH;
        if (mode == ProfileWriteMode::replace_or_create) flags |= MOVEFILE_REPLACE_EXISTING;
        // A read-only file or a folder stays denied; one that another window reads does not.
        const DWORD attributes = GetFileAttributesW(full_path.c_str());
        const bool held = attributes == INVALID_FILE_ATTRIBUTES || !(attributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_DIRECTORY));
        if (!while_in_use([&] { return MoveFileExW(temporary.path.c_str(), full_path.c_str(), flags) != FALSE; }, held))
            failure(mode == ProfileWriteMode::create_only ? "Create new profile" : "Replace profile", full_path, GetLastError());
    }
    temporary.owned = false;
}
}
