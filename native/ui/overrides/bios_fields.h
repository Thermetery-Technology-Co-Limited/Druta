// Copyright (C) 2026 Thermetery Technology Co Limited
// Table layouts adapted from the NVIDIA VBIOS Vix Editor, Copyright (C) 2026 panchovix.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Typed, bounded edits to the VBIOS image the driver returns. That image is a
// runtime capture: the archive at its end can be cut short, but every table and
// field offered for editing must be present and understood. Pure; nothing here
// touches the GPU or the registry.
//
// Error with Fault::malformed means the image (or the image after the edit) has
// no understood layout; Fault::invalid means the requested change is refused.
#pragma once

#include <map>
#include <optional>

#include "common.h"

namespace druta::ui::overrides {

// The decoded image: identity, tables, fields with their capability and exact
// byte offsets, and diagnostics for the groups that could not be decoded.
Json inspect_bios(const Bytes& image);
// The byte patches for {field key: value in displayed units}, all or nothing.
// "fields" and "changes" are ordered by key.
Json plan_bios_edit(const Bytes& image, const Json& changes);
// The same edit with the same result. A saved plan may list "fields" in the
// order the user selected them.
bool same_bios_plan(const Json& a, const Json& b);

// The driver's policy class for a class stored in the power table, or null when
// the translation of that table version is not established.
Json power_runtime_type(std::int64_t table_version, std::int64_t bios_type);
Json short_power_runtime_type(std::int64_t bios_type);  // for tables of the kShortPowerTable shape
bool is_v40_runtime_type(std::int64_t runtime_type);    // some version 0x40 class translates to it

struct TableShape {
    std::uint8_t version, header_size, stride;
    bool operator==(const TableShape& o) const {
        return version == o.version && header_size == o.header_size && stride == o.stride;
    }
};
inline constexpr TableShape kShortPowerTable{0x30, 0x2C, 0x42};

// ---- the image structure ------------------------------------------------------------------------------

struct PciImage {  // one PCI expansion ROM or NPDS image inside the capture
    std::size_t start, size, header;
    std::uint16_t vendor, device;
    std::uint8_t type;
    bool last, complete, npds;
    std::size_t end() const { return start + size; }
};
struct BitToken {
    char id;
    std::uint8_t version;
    std::uint16_t size, offset;
};
struct BiosObject {  // an entry of the signed object directory newer images carry
    std::uint32_t id;
    std::size_t offset, size;
};
struct BiosTable {
    std::size_t offset, size;
    TableShape shape;
    std::uint8_t count;
    std::optional<std::uint32_t> object_id;  // empty when images, not objects, own the bytes
    std::size_t row(std::size_t index) const { return offset + shape.header_size + shape.stride * index; }
};

// Bounds-checked access to one captured image. Every member function throws
// Error(malformed) instead of reading outside it.
class BiosImage {
public:
    explicit BiosImage(Bytes image);  // throws unless the image has one understood NVIDIA identity
    BiosImage(const BiosImage&) = delete;
    BiosImage& operator=(const BiosImage&) = delete;

    const Bytes& bytes() const { return bytes_; }
    const std::vector<PciImage>& images() const { return images_; }
    const std::vector<BitToken>& tokens() const { return tokens_; }
    const PciImage& legacy() const { return images_.front(); }
    std::uint32_t version() const { return version_; }
    std::uint8_t oem_revision() const { return oem_revision_; }
    // Newer images: the tables live in objects and must have the expected owner.
    bool has_objects() const { return !objects_.empty(); }

    Bytes span(std::size_t offset, std::size_t size) const;
    std::uint8_t byte(std::size_t at) const;
    std::uint16_t word(std::size_t at) const;
    std::int16_t signed_word(std::size_t at) const;
    std::uint32_t dword(std::size_t at) const;
    std::int32_t signed_dword(std::size_t at) const;
    float real(std::size_t at) const;

    const BitToken* token(char id) const;  // null when absent
    // The image offset stored at token + offset, at least 4 bytes and outside EFI code.
    std::size_t pointer(char token, std::size_t offset) const;
    // Requires one owner for the whole region: the object (which must be the
    // expected one when given) or, without an object directory, one PCI image.
    // Returns the object, or nothing for a PCI image.
    std::optional<std::uint32_t> own(std::size_t offset, std::size_t size,
                                     std::optional<std::uint32_t> expected = std::nullopt) const;
    // The non-empty table at pointer(token, offset) with one of these shapes and
    // that owner. name appears in messages.
    BiosTable table(const std::string& name, char token, std::size_t offset, const std::vector<TableShape>& shapes,
                    std::optional<std::uint32_t> owner = std::nullopt) const;

private:
    void check(std::uint64_t offset, std::size_t size) const;
    void find_images();
    void find_tokens();
    void find_objects();

    Bytes bytes_;
    std::vector<PciImage> images_;
    const PciImage* efi_ = nullptr;
    std::vector<BitToken> tokens_;
    std::vector<BiosObject> objects_;
    std::uint32_t version_ = 0;
    std::uint8_t oem_revision_ = 0;
};

// ---- voltage equations (table version 0x30 with 25-byte equations) ---------------------------------------
//
// base is the offset of equation 0 and count the number of equations.

// Offsets in a 65-byte rail row: words that select an equation, and bytes that
// may do so (their meaning is not established; treat a match as a dependency).
inline constexpr std::uint8_t kRailEquationWords[] = {13, 15, 17, 19, 33, 35};
inline constexpr std::uint8_t kRailPossibleEquationBytes[] = {21, 23};

// For each equation that others use, the sorted equations using it. Throws when
// any active equation, polynomial term or link is not understood, or on a cycle.
using EquationUsers = std::map<std::uint32_t, std::vector<std::uint32_t>>;
EquationUsers voltage_equation_users(const BiosImage& image, std::size_t vfe, std::size_t base, std::uint32_t count);

// The equations the clock programming table evaluates, in table order.
struct ClockRoot {
    struct Use {
        std::uint32_t entry, kind;
        std::size_t offset;
        bool operator==(const Use& o) const { return entry == o.entry && kind == o.kind && offset == o.offset; }
    };
    std::uint32_t equation;
    std::vector<Use> uses;
    bool operator==(const ClockRoot& o) const { return equation == o.equation && uses == o.uses; }
};
std::vector<ClockRoot> voltage_clock_roots(const BiosImage& image, std::size_t base, std::uint32_t count);

// Throws unless the voltage rail and equation tables decode completely.
void check_voltage_tables(const BiosImage& image);

}  // namespace druta::ui::overrides
