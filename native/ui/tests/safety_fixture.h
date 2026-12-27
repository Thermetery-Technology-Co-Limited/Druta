// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// Other processes and a private folder for the files that outlive a crash.
#pragma once
#include "process_owner.h"
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#define CHECK(x) do{if(!(x)){std::fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#x);std::abort();}}while(false)

namespace safety {
using namespace druta::ui;
struct Folder {
    std::filesystem::path path;
    Folder() {
        static int serial = 0;
        path = std::filesystem::temp_directory_path() / ("druta-safety-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(++serial));
        std::filesystem::create_directories(path);
    }
    ~Folder() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
};
inline void put(const std::filesystem::path& path, const std::string& text) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}
inline std::string text(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}
// A file another program keeps open: it can be neither read, replaced nor deleted.
struct Held {
    HANDLE file;
    explicit Held(const std::filesystem::path& path, DWORD share = 0)
        : file(CreateFileW(path.c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING, 0, nullptr)) { CHECK(file != INVALID_HANDLE_VALUE); }
    ~Held() { CloseHandle(file); }
};
using Start = ProcessStart::State;
struct Processes {
    std::map<std::uint32_t, ProcessStart> running;
    std::int64_t boot = 1000;
    ProcessQueries as(std::uint32_t self) {
        return {self, [this](std::uint32_t pid) { const auto it = running.find(pid); return it == running.end() ? ProcessStart{} : it->second; },
                [this] { return boot; }};
    }
    void run(std::uint32_t pid, std::int64_t created) { running[pid] = {Start::known, created}; }
    void deny(std::uint32_t pid) { running[pid] = {Start::unknown, 0}; }
    void end(std::uint32_t pid) { running.erase(pid); }
};
}
