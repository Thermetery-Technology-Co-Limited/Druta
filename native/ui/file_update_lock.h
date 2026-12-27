// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <windows.h>
#include <filesystem>
#include <stdexcept>
#include <string>

namespace druta::ui {
// Druta can have one window per adapter. Serialize the read-modify-write so
// a change here cannot discard what another window just saved.
class FileUpdateLock {
    HANDLE handle_;
public:
    explicit FileUpdateLock(const std::wstring& path) {
        const auto parent = std::filesystem::path(path).parent_path();
        if (!parent.empty()) std::filesystem::create_directories(parent);
        const auto filename = path + L".lock";
        for (unsigned attempt = 0; ; ++attempt) {
            handle_ = CreateFileW(filename.c_str(), GENERIC_WRITE | DELETE, 0, nullptr,
                                  OPEN_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
            if (handle_ != INVALID_HANDLE_VALUE) break;
            const auto error = GetLastError();
            if (error != ERROR_SHARING_VIOLATION)
                throw std::runtime_error("Cannot lock the settings file (Windows error " + std::to_string(error) + ")");
            if (attempt == 8) throw std::runtime_error("Another Druta window is saving the same settings. Try again.");
            Sleep(10);
        }
    }
    ~FileUpdateLock() { CloseHandle(handle_); }
    FileUpdateLock(const FileUpdateLock&) = delete;
    FileUpdateLock& operator=(const FileUpdateLock&) = delete;
};
}
