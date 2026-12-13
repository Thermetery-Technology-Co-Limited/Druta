// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "expert_download.h"
#include "profile_io.h"
#include "../src/win/dynlib.h"
#include <winhttp.h>
#include <algorithm>
#include <memory>
#include <stdexcept>

namespace druta::ui {
namespace {
using Clock = std::chrono::steady_clock;
constexpr wchar_t host[] = L"raw.githubusercontent.com";
constexpr wchar_t path[] = L"/Thermetery-Technology-Co-Limited/Druta/main/expert-profiles/catalog.json";

// Keep WinHTTP optional on legacy systems. Load only the Windows copy.
win::DynLib system_winhttp() {
    wchar_t directory[MAX_PATH]{};
    const auto size = GetSystemDirectoryW(directory, MAX_PATH);
    win::DynLib library;
    if (!size || size >= MAX_PATH ||
        !library.open_path((std::wstring(directory, size) + L"\\winhttp.dll").c_str()))
        throw std::runtime_error("Windows HTTPS service is unavailable.");
    return library;
}

template<class T> T resolve(const win::DynLib& library, const char* name) {
    auto fn = library.get<T>(name);
    if (!fn) throw std::runtime_error(std::string("Windows HTTPS service lacks ") + name);
    return fn;
}

[[noreturn]] void network_error(const char* operation) {
    const DWORD error = GetLastError();
    throw std::runtime_error(std::string(operation) + " failed (Windows error " + std::to_string(error) + ").");
}

void check_deadline(Clock::time_point deadline) {
    if (Clock::now() >= deadline) throw std::runtime_error("GitHub catalog download timed out.");
}
}

std::string detail::read_expert_response(unsigned status, std::optional<std::size_t> length,
    Clock::time_point deadline, const std::function<std::size_t(char*, std::size_t)>& read) {
    if (status != 200) throw std::runtime_error("GitHub returned HTTP " + std::to_string(status) + ".");
    if (length && *length > profile_max_bytes) throw std::runtime_error("GitHub catalog exceeds 1 MiB.");
    std::string body;
    char chunk[8192];
    for (;;) {
        // Also bound a chunked response, even when every read beats its own timeout.
        check_deadline(deadline);
        const auto capacity = std::min(sizeof(chunk), profile_max_bytes - body.size() + 1);
        const auto count = read(chunk, capacity);
        check_deadline(deadline);
        if (!count) break;
        if (count > capacity || count > profile_max_bytes - body.size())
            throw std::runtime_error("GitHub catalog exceeds 1 MiB.");
        body.append(chunk, count);
    }
    if (body.empty() || (length && body.size() != *length))
        throw std::runtime_error("GitHub returned an empty or incomplete catalog.");
    return body;
}

std::vector<ExpertProfile> download_expert_profiles() {
    static const auto library = system_winhttp();
    const auto open = resolve<decltype(&WinHttpOpen)>(library, "WinHttpOpen");
    const auto close = resolve<decltype(&WinHttpCloseHandle)>(library, "WinHttpCloseHandle");
    const auto set_timeouts = resolve<decltype(&WinHttpSetTimeouts)>(library, "WinHttpSetTimeouts");
    const auto connect = resolve<decltype(&WinHttpConnect)>(library, "WinHttpConnect");
    const auto open_request = resolve<decltype(&WinHttpOpenRequest)>(library, "WinHttpOpenRequest");
    const auto set_option = resolve<decltype(&WinHttpSetOption)>(library, "WinHttpSetOption");
    const auto send = resolve<decltype(&WinHttpSendRequest)>(library, "WinHttpSendRequest");
    const auto receive = resolve<decltype(&WinHttpReceiveResponse)>(library, "WinHttpReceiveResponse");
    const auto query = resolve<decltype(&WinHttpQueryHeaders)>(library, "WinHttpQueryHeaders");
    const auto read = resolve<decltype(&WinHttpReadData)>(library, "WinHttpReadData");

    using Handle = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>;
    const auto deadline = Clock::now() + std::chrono::seconds(15);
    Handle session(open(L"Druta", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0), close);
    if (!session) network_error("Open HTTPS session");
    if (!set_timeouts(session.get(), 3000, 4000, 4000, 4000)) network_error("Set HTTPS timeouts");
    Handle connection(connect(session.get(), host, INTERNET_DEFAULT_HTTPS_PORT, 0), close);
    if (!connection) network_error("Connect to GitHub");
    Handle request(open_request(connection.get(), L"GET", path, nullptr, nullptr, nullptr,
                                WINHTTP_FLAG_SECURE | WINHTTP_FLAG_REFRESH), close);
    if (!request) network_error("Open GitHub request");
    DWORD disabled = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    DWORD header_timeout = 5000;
    if (!set_option(request.get(), WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof(disabled)) ||
        !set_option(request.get(), WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT, &header_timeout, sizeof(header_timeout)))
        network_error("Configure GitHub request");
    if (!send(request.get(), nullptr, 0, nullptr, 0, 0, 0)) network_error("Send GitHub request");
    check_deadline(deadline);
    if (!receive(request.get(), nullptr)) network_error("Receive GitHub response");
    DWORD status = 0, size = sizeof(status);
    if (!query(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &size, nullptr))
        network_error("Read GitHub HTTP status");
    std::optional<std::size_t> length;
    DWORD declared = 0;
    size = sizeof(declared);
    if (query(request.get(), WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &declared, &size, nullptr))
        length = declared;
    else if (GetLastError() != ERROR_WINHTTP_HEADER_NOT_FOUND) network_error("Read GitHub response size");
    const auto body = detail::read_expert_response(status, length, deadline, [&](char* buffer, std::size_t capacity) {
        DWORD count = 0;
        if (!read(request.get(), buffer, static_cast<DWORD>(capacity), &count)) network_error("Read GitHub catalog");
        return count;
    });
    return parse_expert_catalog(body);
}
}
