// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Shared pieces of the persistent registry / BIOS override editor.
//
// An edit is described by JSON throughout: the decoded image ("inspection"),
// the selected changes ({field key: value}), each family's driver observation
// and its contract. Contracts are saved in the receipt and checked again by a
// fresh process, so their shape is a file format (schema 1, also written by
// Druta's former Python frontend).
#pragma once

#include <drutacore/drutacore.h>
#include <drutacore/vbios_image.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

#include "vendor/json/json.hpp"

namespace druta::ui::overrides {

using Json = nlohmann::json;
using Bytes = std::vector<std::uint8_t>;

enum class Fault {
    invalid,      // the request, the contract or the observation is not acceptable
    transient,    // a failed read; a bounded fresh read may recover
    unsupported,  // the driver or this image does not provide it
    identity,     // the paired target changed
    malformed,    // a packet or structure that is not understood
    unstable,     // two fresh reads disagreed
};
struct Error : std::runtime_error {
    explicit Error(const std::string& message, Fault why = Fault::invalid) : std::runtime_error(message), fault(why) {}
    Fault fault;
};
[[noreturn]] void fail(const std::string& message, Fault fault = Fault::invalid);
inline void require(bool ok, const char* message, Fault fault = Fault::invalid) {
    if (!ok) fail(message, fault);
}

// ---- JSON values ------------------------------------------------------------------------------------

// Equality of saved values: integers, floats and booleans never stand in for each other.
bool same(const Json& a, const Json& b);
bool is_integer(const Json& value);                                     // an integer, not a boolean
bool integer_in(const Json& value, std::int64_t low, std::int64_t high);  // is_integer and in range
bool is_number(const Json& value);                                      // an integer or a finite float
// The member, or a shared null when value is not an object or lacks it. Never throws.
const Json& member(const Json& value, const std::string& key);
bool has_exactly(const Json& value, std::initializer_list<const char*> keys);  // an object with these keys only
// The inspection's field record for key, or null.
const Json& field_of(const Json& inspection, const std::string& key);

// ---- bytes --------------------------------------------------------------------------------------------

std::string hex(const Bytes& bytes);                    // lower case
Bytes unhex(const Json& text, std::size_t size);        // exact size, lower case only; throws malformed
std::string sha256(const Bytes& bytes);
std::uint16_t u16(const Bytes& bytes, std::size_t at);  // little endian; throws malformed out of bounds
std::uint32_t u32(const Bytes& bytes, std::size_t at);
std::int32_t i32(const Bytes& bytes, std::size_t at);
float f32(const Bytes& bytes, std::size_t at);
void put32(Bytes& bytes, std::size_t at, std::uint32_t value);
void put_f32(Bytes& bytes, std::size_t at, float value);

// ---- the selected GPU -----------------------------------------------------------------------------------

class GpuLock {
public:
    explicit GpuLock(dc_gpu* gpu);
    ~GpuLock();
    GpuLock(const GpuLock&) = delete;
    GpuLock& operator=(const GpuLock&) = delete;

private:
    dc_gpu* gpu_;
};

// Of Pascal and newer, the generations the RM readers understand:
// {"slot", "architecture", "device_id", "subsystem_id"} of the freshly bound NVAPI/NVML pair.
Json binding(dc_gpu* gpu);

// One read-only RM GET through the paired transport: guarded packet, binding
// checked before and after, exact echo of the envelope and geometry. request is
// the parameter block sent (size bytes) or null for zeros. The reply's
// parameter bytes are returned. what names the reader in messages.
Bytes rm_get(dc_gpu* gpu, const Json& identity, std::uint32_t command, std::size_t size, const char* what,
             const Bytes* request = nullptr);

// One NVAPI call status(handle, packet) on a guarded copy of packet, updated in
// place, for any generation. Throws unsupported when the interface is absent; returns its status.
int nvapi_call(dc_gpu* gpu, std::uint32_t interface_id, Bytes& packet);

// The running VBIOS image: two equal reads, tried three times. Throws Error.
Bytes read_image(dc_gpu* gpu);

// An NVML export of the loaded library, or null.
void* nvml_export(const char* name);

// Runs once() twice under the GPU lock and returns the second sample when
// canonical() of both agree. A transient failure drops the cached transport and
// allows one fresh attempt; anything else is final.
Json stable_read(dc_gpu* gpu, const std::function<Json()>& once, const char* changed,
                 const std::function<Json(const Json&)>& canonical = nullptr);

// ---- a family of related fields -------------------------------------------------------------------------

struct Image {
    Bytes bytes;
    Json inspection;  // inspect_bios(bytes)
};

struct Family {
    const char* contracts;    // receipt member holding the contract, {} when nothing is selected
    const char* observation;  // member of a fresh-process snapshot
    // Reads the driver state the contract is about. Throws Error.
    Json (*read)(dc_gpu* gpu);
    // The contract for the selected changes, or {} when none belongs to this family.
    Json (*plan)(dc_gpu* gpu, const Image& image, const Json& changes);
    // The saved contract is well formed and covers exactly the selected changes. Pure.
    void (*validate)(const Json& changes, const Json& saved);
    // The saved contract still follows from the image. Pure; null when validate suffices.
    void (*validate_image)(const Image& image, const Json& changes, const Json& saved);
    // observation is exactly the state after the edit (or, restoring, before it).
    // Returns the field keys this established.
    std::vector<std::string> (*verify)(const Json& observation, const Json& saved, bool restore);
    // Changes of this family must be applied alone.
    bool separate;
};

}  // namespace druta::ui::overrides
