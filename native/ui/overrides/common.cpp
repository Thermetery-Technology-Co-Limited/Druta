// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "common.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace druta::ui::overrides {
namespace {

constexpr std::size_t kGuardBytes = 64, kHeaderBytes = 68;
constexpr std::uint8_t kSentinel = 0xA5;

// A zeroed buffer between two guard regions.
class Guarded {
public:
    explicit Guarded(std::size_t size) : storage_((size + 2 * kGuardBytes + 7) / 8), size_(size) {
        std::memset(storage_.data(), kSentinel, storage_.size() * 8);
        std::memset(data(), 0, size);
    }
    std::uint8_t* data() { return reinterpret_cast<std::uint8_t*>(storage_.data()) + kGuardBytes; }
    bool intact() {
        const auto* first = reinterpret_cast<const std::uint8_t*>(storage_.data());
        const auto clean = [](const std::uint8_t* from, const std::uint8_t* to) {
            return std::all_of(from, to, [](std::uint8_t byte) { return byte == kSentinel; });
        };
        return clean(first, first + kGuardBytes) &&
               clean(first + kGuardBytes + size_, first + storage_.size() * 8);
    }

private:
    std::vector<std::uint64_t> storage_;
    std::size_t size_;
};

Fault fault_of(const dc_error& error) {
    switch (error.kind) {
        case DC_ERR_TRANSIENT: return Fault::transient;
        case DC_ERR_UNSUPPORTED: return Fault::unsupported;
        case DC_ERR_IDENTITY: return Fault::identity;
        case DC_ERR_MALFORMED: return Fault::malformed;
        case DC_ERR_UNSTABLE: return Fault::unstable;
        default: return Fault::invalid;
    }
}
dc_error new_error() {
    dc_error error{};
    error.size = sizeof(error);
    return error;
}
void check(const Bytes& bytes, std::size_t at, std::size_t size) {
    require(size <= bytes.size() && at <= bytes.size() - size, "A packet field is out of bounds", Fault::malformed);
}
template <typename T>
T load(const Bytes& bytes, std::size_t at) {
    check(bytes, at, sizeof(T));
    T value;
    std::memcpy(&value, bytes.data() + at, sizeof(T));
    return value;
}
template <typename T>
void store(Bytes& bytes, std::size_t at, T value) {
    check(bytes, at, sizeof(T));
    std::memcpy(bytes.data() + at, &value, sizeof(T));
}

}  // namespace

void fail(const std::string& message, Fault fault) { throw Error(message, fault); }

// ---- JSON values ------------------------------------------------------------------------------------

bool is_integer(const Json& value) { return value.is_number_integer(); }
bool integer_in(const Json& value, std::int64_t low, std::int64_t high) {
    if (value.is_number_unsigned() && value.get<std::uint64_t>() > static_cast<std::uint64_t>(INT64_MAX)) return false;
    return value.is_number_integer() && value.get<std::int64_t>() >= low && value.get<std::int64_t>() <= high;
}
bool is_number(const Json& value) {
    return value.is_number_integer() || (value.is_number_float() && std::isfinite(value.get<double>()));
}

bool same(const Json& a, const Json& b) {
    if (a.is_number_integer() && b.is_number_integer()) {
        // The library compares mixed signs by wrapping: -1 would equal 2^64 - 1.
        const auto wide = [](const Json& n) { return n.is_number_unsigned() && n.get<std::uint64_t>() > INT64_MAX; };
        return wide(a) == wide(b) && a == b;
    }
    if (a.type() != b.type()) return false;
    if (a.is_array())
        return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), same);
    if (a.is_object()) {
        if (a.size() != b.size()) return false;
        for (auto one = a.begin(), other = b.begin(); one != a.end(); ++one, ++other)
            if (one.key() != other.key() || !same(one.value(), other.value())) return false;
        return true;
    }
    return a == b;
}

const Json& member(const Json& value, const std::string& key) {
    static const Json null;
    if (!value.is_object()) return null;
    const auto found = value.find(key);
    return found == value.end() ? null : *found;
}
bool has_exactly(const Json& value, std::initializer_list<const char*> keys) {
    return value.is_object() && value.size() == keys.size() &&
           std::all_of(keys.begin(), keys.end(), [&](const char* key) { return value.contains(key); });
}
const Json& field_of(const Json& inspection, const std::string& key) {
    static const Json null;
    const Json& fields = member(inspection, "fields");
    if (fields.is_array())
        for (const Json& field : fields)
            if (member(field, "key") == key) return field;
    return null;
}

// ---- bytes --------------------------------------------------------------------------------------------

std::string hex(const Bytes& bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string text;
    text.reserve(bytes.size() * 2);
    for (const std::uint8_t byte : bytes) {
        text += digits[byte >> 4];
        text += digits[byte & 15];
    }
    return text;
}
Bytes unhex(const Json& text, std::size_t size) {
    require(text.is_string(), "Saved packet bytes are missing", Fault::malformed);
    const auto& digits = text.get_ref<const std::string&>();
    require(digits.size() == size * 2, "Saved packet bytes have the wrong size", Fault::malformed);
    const auto digit = [](char c) {
        if (c >= '0' && c <= '9') return c - '0';
        require(c >= 'a' && c <= 'f', "Saved packet bytes are not lower-case hexadecimal", Fault::malformed);
        return c - 'a' + 10;
    };
    Bytes bytes(size);
    for (std::size_t i = 0; i < size; ++i)
        bytes[i] = static_cast<std::uint8_t>(digit(digits[2 * i]) << 4 | digit(digits[2 * i + 1]));
    return bytes;
}
std::string sha256(const Bytes& bytes) {
    char text[65]{};
    require(dc_sha256_hex(bytes.data(), bytes.size(), text) == DC_OK, "SHA-256 is unavailable");
    return text;
}
std::uint16_t u16(const Bytes& bytes, std::size_t at) { return load<std::uint16_t>(bytes, at); }
std::uint32_t u32(const Bytes& bytes, std::size_t at) { return load<std::uint32_t>(bytes, at); }
std::int32_t i32(const Bytes& bytes, std::size_t at) { return load<std::int32_t>(bytes, at); }
float f32(const Bytes& bytes, std::size_t at) { return load<float>(bytes, at); }
void put32(Bytes& bytes, std::size_t at, std::uint32_t value) { store(bytes, at, value); }
void put_f32(Bytes& bytes, std::size_t at, float value) { store(bytes, at, value); }

// ---- the selected GPU -----------------------------------------------------------------------------------

GpuLock::GpuLock(dc_gpu* gpu) : gpu_(gpu) {
    require(dc_gpu_lock(gpu) == DC_OK, "The selected GPU cannot be locked", Fault::transient);
}
GpuLock::~GpuLock() { dc_gpu_unlock(gpu_); }

Json binding(dc_gpu* gpu) {
    dc_target target{};
    target.size = sizeof(target);
    dc_error error = new_error();
    if (dc_gpu_target_bind(gpu, 1, &target, &error) != DC_OK) fail(error.message, fault_of(error));
    return {{"slot", target.slot},
            {"architecture", target.architecture},
            {"device_id", target.device_id},
            {"subsystem_id", target.subsystem_id}};
}

Bytes rm_get(dc_gpu* gpu, const Json& identity, std::uint32_t command, std::size_t size, const char* what,
             const Bytes* request) {
    const std::string name = what;
    if (!same(binding(gpu), identity)) fail(name + " target changed before GET", Fault::identity);
    dc_rm_transport transport{};
    transport.size = sizeof(transport);
    dc_error error = new_error();
    if (dc_perf_transport(gpu, &transport, &error) != DC_OK) fail(error.message, fault_of(error));
    const std::uint32_t* header = transport.header;
    if (!transport.captured || transport.header_count != 17 || header[2] != kHeaderBytes + header[15] ||
        header[0] != 0x4E564441 || header[1] != 0x10002 || header[3] != 0x4E562A2A || header[4] != 0x0500002B)
        fail(name + " requires the understood paired NVDA transport", Fault::malformed);
    require(size % 4 == 0 && (!request || request->size() == size), "An RM request has the wrong size");

    Guarded storage(kHeaderBytes + size);
    auto* words = reinterpret_cast<std::uint32_t*>(storage.data());
    std::copy(header, header + 17, words);
    words[2] = static_cast<std::uint32_t>(kHeaderBytes + size);
    words[5] = words[11] = words[16] = 0;
    words[14] = command;
    words[15] = static_cast<std::uint32_t>(size);
    if (request) std::copy(request->begin(), request->end(), storage.data() + kHeaderBytes);
    const std::vector<std::uint32_t> sent(words, words + 16);

    std::int32_t ntstatus = 0;
    const dc_status status =
        dc_rm_escape_raw(gpu, storage.data(), kHeaderBytes + size, &transport.fields, &ntstatus, &error);
    require(storage.intact(), "An RM GET exceeded its guarded allocation", Fault::malformed);
    if (!same(binding(gpu), identity)) fail(name + " target changed during GET", Fault::identity);
    if (status != DC_OK) fail(name + " GET transport failed: " + error.message, Fault::transient);
    for (std::size_t i = 0; i < sent.size(); ++i)
        if (i != 5 && i != 11 && words[i] != sent[i])
            fail(name + " GET changed its envelope or geometry", Fault::malformed);
    if (words[5] > 1) fail(name + " GET changed its envelope or geometry", Fault::malformed);
    if (ntstatus != 0 || words[11] != 1)
        fail(name + " transport failed: NT=" + std::to_string(ntstatus) + ", completion=" + std::to_string(words[11]),
             Fault::transient);
    if (words[16]) {
        char text[32];
        std::snprintf(text, sizeof(text), " RM status 0x%X", words[16]);
        fail(name + text, words[16] == 0x1F || words[16] == 0x56 ? Fault::unsupported : Fault::transient);
    }
    return {storage.data() + kHeaderBytes, storage.data() + kHeaderBytes + size};
}

int nvapi_call(dc_gpu* gpu, std::uint32_t interface_id, Bytes& packet) {
    void* address = nullptr;
    dc_target target{};
    target.size = sizeof(target);
    dc_error error = new_error();
    if (dc_gpu_vbios_target_bind(gpu, &target, &error) != DC_OK) fail(error.message, fault_of(error));
    if (dc_export_address("nvapi", "nvapi_QueryInterface", &address) == DC_OK && address)
        address = reinterpret_cast<void*(DC_CALL*)(unsigned)>(address)(interface_id);
    require(address != nullptr, "A required NVAPI interface is unavailable", Fault::unsupported);
    Guarded storage(packet.size());
    std::copy(packet.begin(), packet.end(), storage.data());
    const int status = reinterpret_cast<int(DC_CALL*)(void*, void*)>(address)(
        reinterpret_cast<void*>(static_cast<std::uintptr_t>(target.handle)), storage.data());
    require(storage.intact(), "An NVAPI call exceeded its guarded allocation", Fault::malformed);
    packet.assign(storage.data(), storage.data() + packet.size());
    return status;
}

Bytes read_image(dc_gpu* gpu) {
    GpuLock lock(gpu);
    const auto once = [gpu] {
        Bytes image(DC_VBIOS_IMAGE_CAPACITY);
        std::uint32_t size = 0;
        dc_error error = new_error();
        if (dc_gpu_vbios_image_get(gpu, image.data(), static_cast<std::uint32_t>(image.size()), &size, &error) != DC_OK)
            fail(error.message, fault_of(error));
        image.resize(size);
        return image;
    };
    for (int attempt = 0; attempt < 3; ++attempt) {
        Bytes image = once();
        if (image == once()) return image;
    }
    fail("The VBIOS image changed between reads; retry when the GPU is stable", Fault::unstable);
}

void* nvml_export(const char* name) {
    void* address = nullptr;
    return dc_export_address("nvml", name, &address) == DC_OK ? address : nullptr;
}

Json stable_read(dc_gpu* gpu, const std::function<Json()>& once, const char* changed,
                 const std::function<Json(const Json&)>& canonical) {
    GpuLock lock(gpu);
    for (int attempt = 0;; ++attempt) {
        try {
            const Json first = once();
            Json second = once();
            if (canonical ? !same(canonical(first), canonical(second)) : !same(first, second))
                fail(changed, Fault::unstable);
            return second;
        } catch (const Error& error) {
            if (error.fault != Fault::transient || attempt) throw;
            dc_rm_transport_reset(gpu, DC_TRANSPORT_POWER);
        }
    }
}

}  // namespace druta::ui::overrides
