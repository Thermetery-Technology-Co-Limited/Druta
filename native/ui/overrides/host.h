// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The override editor on this machine: the driver's registry key, the GPU
// restart, and Druta's own executable started in modes that show no window.
//
//   --registry-overrides RECEIPT apply|restore SLOT PARENT-PID [--relaunch ARGS...]
//        waits for the application to close, executes the receipt and reopens it
//   --registry-recover SLOT
//        restores the active receipt of a slot without opening the GPU first;
//        needs administrator rights
//   --registry-snapshot SLOT OUTPUT RECEIPT NAMES    one fresh read of the driver
//   --registry-replay REQUEST RESULT                   one send of the saved voltage requests
#pragma once

#include "transaction.h"

namespace druta::ui::overrides {

class WindowsHost : public Host {
public:
    std::filesystem::path directory() override;
    void save(const std::filesystem::path& path, const Json& document) override;
    Target resolve(dc_gpu* gpu) override;
    std::optional<Target> present(const std::string& slot) override;
    Json registry(const Target& target) override;
    void write_registry(const Target& target, const Json& expected, const Json& desired) override;
    Snapshot observe(const Json& receipt, const std::vector<std::string>& names) override;
    Restart restart(const Target& target) override;
    Json replay(const Target& target, const Json& capture, const std::string& image_sha256) override;
    void pause(unsigned milliseconds) override;
};

// The managed values of an open registry key, and their transactional replacement.
Json read_managed(void* key);
void replace_managed(void* key, const Json& expected, const Json& desired);

// The two child modes. Both answer through a file that belongs to one request.
int snapshot_child(Host& host, const std::string& slot, const std::wstring& output, const std::wstring& receipt_path,
                   const std::string& names);
int replay_child(Host& host, const std::wstring& request, const std::wstring& result);

// Starts the helper, which waits for this process to end. relaunch holds the
// arguments the application is reopened with, besides the result to show. An
// --expect-uuid among them is the identity of the GPU as it is now; without one the
// receipt's is used, and without any the --restore-... modes are left out, because
// the application takes them only for an identified GPU. Throws order_conflict().
void launch_helper(const Json& receipt, bool restore, const std::vector<std::wstring>& relaunch);

// Call early in main. True when the command line named one of the modes above.
bool dispatch(int argc, wchar_t** argv, int& exit_code, bool administrator);

}  // namespace druta::ui::overrides
