// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "maxwell_power_table.h"

#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <stdexcept>
#include <utility>

namespace druta::ui {
namespace {
using Bytes = std::vector<uint8_t>;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void span(const Bytes& b, size_t at, size_t length) {
    require(at <= b.size() && length <= b.size() - at, "ROM extent is missing");
}

uint16_t u16(const Bytes& b, size_t at) {
    span(b, at, 2);
    return uint16_t(uint16_t(b[at]) | (uint16_t(b[at + 1]) << 8));
}

uint32_t u32(const Bytes& b, size_t at) {
    span(b, at, 4);
    return uint32_t(b[at]) | (uint32_t(b[at + 1]) << 8) |
           (uint32_t(b[at + 2]) << 16) | (uint32_t(b[at + 3]) << 24);
}

bool magic(const Bytes& b, size_t at, const std::array<uint8_t, 4>& value) {
    return at <= b.size() && value.size() <= b.size() - at &&
           std::equal(value.begin(), value.end(), b.begin() + at);
}

struct Token {
    uint8_t version = 0;
    uint16_t size = 0, offset = 0;
};

struct Rom {
    const Bytes& image;
    size_t base = 0, legacy_size = 0;
    uint32_t selector_version = 0;
    uint8_t selector_oem = 0;
    std::map<uint8_t, Token> tokens;

    explicit Rom(const Bytes& bytes, uint32_t architecture, uint32_t device_id) : image(bytes) {
        require(architecture == 3, "Maxwell architecture 3 is required");
        require(device_id != 0 && device_id <= std::numeric_limits<uint16_t>::max(),
                "A paired PCI device ID is required");
        require(image.size() >= 0x200 && image.size() <= 16u * 1024u * 1024u,
                "ROM image size is outside the bounded parser");
        if (image[0] == 0x55 && image[1] == 0xaa) {
            base = 0;
        } else {
            require(magic(image, 0, {'N', 'V', 'G', 'I'}) && image.size() >= 0x800 + 0x200 &&
                        image[0x800] == 0x55 && image[0x801] == 0xaa,
                    "Expected an inner PCI ROM or a 0x800-byte NVGI wrapper");
            base = 0x800;
        }
        const size_t pci = base + u16(image, base + 24);
        require(pci >= base + 26 && magic(image, pci, {'P', 'C', 'I', 'R'}),
                "Expected a bounded PCI data structure");
        const size_t pci_header = u16(image, pci + 10);
        legacy_size = size_t(u16(image, pci + 16)) * 512u;
        require(pci_header >= 24 && legacy_size != 0 && legacy_size <= image.size() - base &&
                    pci <= base + legacy_size && pci_header <= base + legacy_size - pci &&
                    image[pci + 20] == 0,
                "Invalid or incomplete legacy PCI image");
        require(u16(image, pci + 6) == device_id,
                "Firmware PCI device does not match the paired adapter");

        // The legacy checksum is an immutable-source check. A projected maximum
        // normally invalidates it, so that projected image cannot become a new
        // source for another increase. No checksum or other ROM byte is repaired.
        unsigned checksum = 0;
        for (size_t at = base; at < base + legacy_size; ++at) checksum += image[at];
        require((checksum & 0xffu) == 0, "Legacy ROM checksum changed; use an original capture");
        read_bit();
    }

    void rel_span(size_t at, size_t length) const {
        require(at <= legacy_size && length <= legacy_size - at,
                "Selected table crosses the legacy image boundary");
    }

    uint8_t byte(size_t at) const {
        rel_span(at, 1);
        return image[base + at];
    }

    uint16_t word(size_t at) const {
        rel_span(at, 2);
        return u16(image, base + at);
    }

    uint32_t dword(size_t at) const {
        rel_span(at, 4);
        return u32(image, base + at);
    }

    void read_bit() {
        size_t bit = 0;
        unsigned found = 0;
        for (size_t at = 0; at + 12 <= legacy_size; ++at) {
            if (byte(at) != 0xff || byte(at + 1) != 0xb8 || byte(at + 2) != 'B' ||
                byte(at + 3) != 'I' || byte(at + 4) != 'T' || byte(at + 5) != 0)
                continue;
            const size_t header = byte(at + 8), stride = byte(at + 9), count = byte(at + 10);
            require(header >= 12 && stride >= 6 && count != 0,
                    "Invalid BIT dimensions");
            rel_span(at, header + stride * count);
            unsigned sum = 0;
            for (size_t i = 0; i < header; ++i) sum += byte(at + i);
            require((sum & 0xffu) == 0, "BIT header checksum mismatch");
            bit = at;
            ++found;
        }
        require(found == 1, "Expected one BIT directory");
        const size_t header = byte(bit + 8), stride = byte(bit + 9), count = byte(bit + 10);
        for (size_t i = 0; i < count; ++i) {
            const size_t at = bit + header + stride * i;
            const Token token{byte(at + 1), word(at + 2), word(at + 4)};
            rel_span(token.offset, token.size);
            require(tokens.emplace(byte(at), token).second, "Duplicate BIT token");
        }
        const auto selected = tokens.find('i');
        require(selected != tokens.end() && selected->second.version == 2 &&
                    selected->second.size >= 5,
                "No understood BIT i selector");
        selector_version = dword(selected->second.offset);
        selector_oem = byte(size_t(selected->second.offset) + 4);
        require(selector_version != 0, "Invalid ROM selector version");
    }

    MaxwellPowerInspection inspect() const {
        MaxwellPowerInspection out;
        out.selector_version = selector_version;
        out.selector_oem = selector_oem;
        const auto power = tokens.find('P');
        require(power != tokens.end() && power->second.version == 2 &&
                    power->second.size >= 0x30,
                "No understood BIT P power pointer");
        const size_t table = dword(size_t(power->second.offset) + 0x2c);
        require(table != 0, "Power table pointer is empty");
        rel_span(table, 4);
        const uint8_t version = byte(table), header = byte(table + 1),
                      stride = byte(table + 2), count = byte(table + 3);
        require(version == 0x30 && header == 0x1f && stride == 0x2e && count != 0,
                "Unrecognized Maxwell V30 power table geometry");
        rel_span(table, size_t(header) + size_t(stride) * count);
        for (uint32_t index = 0; index < count; ++index) {
            const size_t row = table + header + size_t(stride) * index;
            const uint8_t flags = byte(row);
            if ((flags & 0x0f) != 1 || (flags & 0x10) != 0) continue;
            const uint32_t minimum = dword(row + 2), rated = dword(row + 6), maximum = dword(row + 10);
            require(minimum <= rated && rated <= maximum,
                    "Class-1 mW board policy has unordered limits");
            out.rows.push_back({index, static_cast<uint32_t>(base + row), minimum, rated, maximum});
        }
        out.ok = true;
        out.message = "Maxwell V30 power table inspected";
        return out;
    }
};

std::vector<uint8_t> le32(uint32_t value) {
    return {uint8_t(value), uint8_t(value >> 8), uint8_t(value >> 16), uint8_t(value >> 24)};
}
} // namespace

MaxwellPowerInspection inspect_maxwell_power_table(const Bytes& image,
                                                   uint32_t architecture, uint32_t device_id) {
    try {
        return Rom(image, architecture, device_id).inspect();
    } catch (const std::exception& error) {
        MaxwellPowerInspection out;
        out.message = error.what();
        return out;
    }
}

MaxwellPowerPlan plan_maxwell_power_table(const Bytes& image, uint32_t architecture,
                                         uint32_t device_id, const MaxwellPowerEdit& edit) {
    MaxwellPowerPlan plan;
    const auto inspection = inspect_maxwell_power_table(image, architecture, device_id);
    if (!inspection.ok) {
        plan.message = inspection.message;
        return plan;
    }
    plan.selector_version = inspection.selector_version;
    plan.selector_oem = inspection.selector_oem;
    if (inspection.rows.size() != 1) {
        plan.message = "Exactly one class-1 mW board policy is required";
        return plan;
    }
    const auto& row = inspection.rows.front();
    if (edit.policy != row.policy) {
        plan.message = "Requested policy is not the unique board policy";
        return plan;
    }
    if (edit.expected_max_mw != row.max_mw) {
        plan.message = "Expected maximum does not match the exact ROM raw value";
        return plan;
    }
    const uint64_t ceiling = uint64_t(row.max_mw) * 110u / 100u;
    if (edit.requested_max_mw < row.rated_mw || edit.requested_max_mw > ceiling) {
        plan.message = "Requested maximum is outside the ordered, original +10% range";
        return plan;
    }
    plan.policy = row.policy;
    plan.before_max_mw = row.max_mw;
    plan.after_max_mw = edit.requested_max_mw;
    plan.min_mw = row.min_mw;
    plan.rated_mw = row.rated_mw;
    plan.expected_image = image;
    if (edit.requested_max_mw != row.max_mw) {
        const size_t at = size_t(row.row_offset) + 10;
        PowerWeightRegistryPatch patch;
        patch.offset = static_cast<uint32_t>(at);
        patch.before.assign(image.begin() + at, image.begin() + at + 4);
        patch.after = le32(edit.requested_max_mw);
        int checksum_delta = 0;
        for (size_t i = 0; i < 4; ++i)
            checksum_delta += int(patch.after[i]) - int(patch.before[i]);
        if (checksum_delta % 256 == 0) {
            plan.expected_image.clear();
            plan.message = "Requested maximum would leave an editable source checksum; choose another mW value";
            return plan;
        }
        std::copy(patch.after.begin(), patch.after.end(), plan.expected_image.begin() + at);
        plan.patches.push_back(std::move(patch));
    }
    plan.ok = true;
    plan.message = plan.patches.empty() ? "Maximum already has the requested value" :
                                          "Board maximum planned";
    return plan;
}

bool verify_maxwell_power_table(const MaxwellPowerPlan& plan,
                                const Bytes& actual_image) noexcept {
    return plan.ok && actual_image == plan.expected_image;
}

} // namespace druta::ui
