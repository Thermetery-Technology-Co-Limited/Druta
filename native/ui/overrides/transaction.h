// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// One persistent edit from preview to verified result or exact undo.
//
//   prepare()  reads the running GPU, builds every contract and saves a receipt.
//              The registry is unchanged.
//   execute()  runs in a helper process while Druta is closed: writes the
//              registry, restarts the GPU once and lets fresh processes compare
//              the running image and driver state with the contracts. A failed
//              apply is undone the same way. Windows itself is never restarted.
//
// Writing the registry is staging only; nothing counts as active before a
// process started after the restart has read it back.
//
// A receipt is JSON, schema 1: the selected changes by group, the contract of
// each family, the managed registry values before and after, and a journal.
#pragma once

#include <filesystem>
#include <string>
#include <optional>
#include <vector>

#include "common.h"

namespace druta::ui::overrides {

struct Target {  // Windows' view of the selected GPU
    std::string slot, instance_id, driver_key;
    bool operator==(const Target& o) const {
        return slot == o.slot && instance_id == o.instance_id && driver_key == o.driver_key;
    }
};
Target target_of(const Json& receipt);

struct Restart {
    bool ok = false, reboot_required = false;
    std::string message;
};

// What a fresh process saw. values holds each requested observation by name, or
// "<name>_error" with the reason it could not be read.
struct Snapshot {
    Target target;
    Bytes image;  // empty when not requested
    Json values;
};
inline constexpr const char* kImage = "image";  // the name that requests the image

// The machine, replaceable in tests.
class Host {
public:
    virtual ~Host() = default;
    virtual std::filesystem::path directory() = 0;  // of the receipts
    virtual void save(const std::filesystem::path& path, const Json& document) = 0;  // atomic and flushed
    virtual void remove(const std::filesystem::path& path);                          // a saved file
    virtual Target resolve(dc_gpu* gpu) = 0;
    // The GPU Windows has in this slot now, without opening it; nothing when that cannot be told.
    virtual std::optional<Target> present(const std::string& slot);
    virtual Json registry(const Target& target) = 0;  // the managed values
    // Writes the difference after checking the whole managed set still equals
    // expected, and reads it back. A failure undoes its own writes.
    virtual void write_registry(const Target& target, const Json& expected, const Json& desired) = 0;
    virtual Snapshot observe(const Json& receipt, const std::vector<std::string>& names) = 0;
    virtual Restart restart(const Target& target) = 0;
    // One SET of the captured voltage requests in a fresh process, which first
    // checks the running image. Returns replay_requests()'s result. Never repeated.
    virtual Json replay(const Target& target, const Json& capture, const std::string& image_sha256) = 0;
    virtual void pause(unsigned milliseconds) = 0;
};

// The receipt members holding what the user selected: BIOS fields by key,
// model inputs by registry name, driver flags by key, the startup setting and
// the voltage policy offset definitions.
inline constexpr const char* kChangeGroups[] = {"changes",          "named_changes",   "flag_changes",    "pstate_changes",
                                                "clock_vf_changes", "startup_changes", "scaffold_changes"};

// edit holds the groups above; missing ones are empty. Its "scaffold_changes" is a list
// of keys, or "all" for every definition the GPU supports. Returns the saved receipt.
Json prepare(dc_gpu* gpu, const Json& edit, Host& host);

// Why the receipt cannot be applied or restored now because of BIOS override records that others
// wrote; empty when it can. The weight, power and clock overrides (power_weight_receipt.h) add such
// records too: a GPU has either those or these, and where both exist the last written goes first.
// execute() checks the same before its first write.
std::string order_conflict(const Json& receipt, bool restore, Host& host);
std::string writer_conflict(Host& host, const Target& target);  // the same for any new edit

// Applies or restores the receipt and returns it with its final "state" ("active",
// "restored", "rolled-back", "failed" or "recovery-required"), "ok" and "message".
// The caller holds the adapter's transaction lock. When the registry is original again but the image
// saved before the edit is not what runs, because another override is gone since, the result is
// "restored" or "rolled-back" too; the message says so.
Json execute(Json receipt, bool restore, Host& host);

// The message as valid UTF-8. Windows describes some errors in the ANSI code page, which JSON cannot hold.
std::string readable(const std::exception& error);

// The child's side of Host::observe.
Json read_observation(dc_gpu* gpu, const std::string& name, const Json& receipt);

// ---- receipts on disk ------------------------------------------------------------------------------------

inline constexpr std::size_t kReceiptBytes = 16 * 1024 * 1024;
std::string new_id();             // 32 hexadecimal digits
bool is_id(const std::string& text);
Json load_receipt(Host& host, const std::filesystem::path& path);
Json active_receipt(Host& host, const Target& target);        // null when none
// The active receipt of a PCI slot, found without a working driver; null when none.
Json recovery_receipt(Host& host, const std::string& slot);

}  // namespace druta::ui::overrides
