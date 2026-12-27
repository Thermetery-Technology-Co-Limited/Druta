// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// A synthetic VBIOS capture. Its layout is not that of any real card.
#pragma once

#include <cstring>
#include <initializer_list>

#include "overrides/bios_fields.h"
#include "test.h"

namespace druta::ui::overrides::fixture {

inline void put16(Bytes& bytes, std::size_t at, unsigned value) {
    bytes[at] = static_cast<std::uint8_t>(value);
    bytes[at + 1] = static_cast<std::uint8_t>(value >> 8);
}
inline Bytes header(std::size_t size, std::initializer_list<std::uint8_t> first) {
    Bytes bytes(size);
    std::copy(first.begin(), first.end(), bytes.begin());
    return bytes;
}

// Legacy, EFI and metadata images and the start of an archive that is cut off.
inline constexpr std::size_t kBit = 0x100, kPointersP = 0x200, kPointersC = 0x380, kDirectory = 0x2200, kPower = 0x3800;
inline constexpr std::size_t kPolicies = 20;
constexpr std::size_t policy_at(std::size_t index) { return kPower + 0x38 + 0x66 * index; }

class Rom {
public:
    Rom() : bytes_(0x4400) {
        image(0, 0x1000, 0, 0x80);
        image(0x1000, 0x1000, 3, 0x80);
        image(0x2000, 0x1000, 0xE0, 0x700);
        image(0x3000, 0x10000, 0xE0, 0x80);
        const Bytes bit = header(12, {0xFF, 0xB8, 'B', 'I', 'T', 0, 0, 0, 12, 6, 3});
        std::copy(bit.begin(), bit.end(), bytes_.begin() + kBit);
        std::uint8_t sum = 0;
        for (const std::uint8_t byte : bit) sum = static_cast<std::uint8_t>(sum + byte);
        bytes_[kBit + 11] = static_cast<std::uint8_t>(-sum);
        token(0, 'P', 0x130, kPointersP);
        token(1, 'i', 5, 0x360);
        token(2, 'C', 0x40, kPointersC);
        put32(bytes_, 0x360, 0x12345678);
        bytes_[0x364] = 0x9A;

        Bytes power = header(0x38 + 0x66 * kPolicies, {0x40, 0x38, 0x66, kPolicies});
        for (std::size_t i = 0; i < kPolicies; ++i) {
            const std::size_t row = 0x38 + 0x66 * i;
            power[row] = 12;
            power[row + 1] = 0xF0;  // policy flags beside the unit bit
            put32(power, row + 13, 100000);
            put32(power, row + 17, 360000);
            put32(power, row + 21, 450000);
        }
        add(kPointersP + 0x2C, 0x13, kPower, power);
    }
    Rom& add(std::size_t pointer, std::uint32_t owner, std::size_t at, const Bytes& table) {
        if (bytes_.size() < at + table.size()) bytes_.resize(at + table.size());
        std::copy(table.begin(), table.end(), bytes_.begin() + static_cast<std::ptrdiff_t>(at));
        put32(bytes_, pointer, static_cast<std::uint32_t>(at < 0x1000 ? at : at - 0x1000));
        if (at >= 0x1000) objects_.push_back({owner, at, table.size()});
        return *this;
    }
    Bytes bytes() const {
        Bytes result = bytes_;
        std::vector<BiosObject> all{{0xFB, 0x2700, 8}, {0xBE, 0x2700, 24}};
        all.insert(all.end(), objects_.begin(), objects_.end());
        const std::size_t base = kDirectory + 16 + 60 * all.size();
        put32(result, kDirectory, 3);
        put32(result, kDirectory + 4, 16);
        put32(result, kDirectory + 8, static_cast<std::uint32_t>(all.size()));
        put32(result, kDirectory + 12, 0x1234);
        for (std::size_t i = 0; i < all.size(); ++i) {
            const std::size_t at = kDirectory + 16 + 60 * i;
            put32(result, at, all[i].id);
            put32(result, at + 4, static_cast<std::uint32_t>(all[i].offset - base));
            put32(result, at + 8, static_cast<std::uint32_t>(all[i].size));
        }
        return result;
    }

private:
    void image(std::size_t start, std::size_t size, std::uint8_t type, std::size_t header_at) {
        put16(bytes_, start, 0xAA55);
        put16(bytes_, start + 24, static_cast<unsigned>(header_at));
        const std::size_t at = start + header_at;
        std::memcpy(&bytes_[at], "PCIR", 4);
        put16(bytes_, at + 4, 0x10DE);
        put16(bytes_, at + 6, 0x1234);
        put16(bytes_, at + 10, 24);
        put16(bytes_, at + 16, static_cast<unsigned>(size / 512));
        bytes_[at + 20] = type;
    }
    void token(std::size_t index, char id, unsigned size, std::size_t offset) {
        const std::size_t at = kBit + 12 + 6 * index;
        bytes_[at] = static_cast<std::uint8_t>(id);
        bytes_[at + 1] = 2;
        put16(bytes_, at + 2, size);
        put16(bytes_, at + 4, static_cast<unsigned>(offset));
    }
    Bytes bytes_;
    std::vector<BiosObject> objects_;
};

inline Bytes applied(Bytes image, const Json& plan) {
    for (const Json& patch : plan.at("patches")) {
        const std::string before = patch.at("before"), after = patch.at("after");
        const Bytes old = unhex(before, before.size() / 2), next = unhex(after, after.size() / 2);
        const std::size_t at = patch.at("offset");
        for (std::size_t i = 0; i < next.size(); ++i) {
            CHECK_EQ(image.at(at + i), old.at(i));
            image[at + i] = next[i];
        }
    }
    return image;
}
// One rail: REL is a polynomial (equation 0), ALT adds a constant to it, OV,
// VMIN and an unclassified selector are constants of their own. unused adds
// inactive equations behind them.
inline constexpr std::size_t kVfe = 0x5000, kEquations = kVfe + 14 + 29 * 255;
constexpr std::size_t equation_at(std::size_t index) { return kEquations + 25 * index; }
inline Rom voltage_rom(std::size_t unused = 0) {
    Bytes rail(5 + 65, 0xFF);
    const Bytes fixed = header(7, {0x30, 5, 65, 1, 0, 1, 1});
    std::copy(fixed.begin(), fixed.end(), rail.begin());
    const std::pair<std::size_t, unsigned> selectors[] = {{13, 0}, {15, 1}, {17, 2}, {33, 3}, {19, 4}};
    for (const auto& [at, equation] : selectors) put16(rail, 5 + at, equation);
    constexpr std::size_t equations = 14 + 29 * 255, active = 5, terms = 8;
    const std::size_t count = active + unused;
    Bytes vfe = header(equations + 25 * count + 5 * terms, {0x30, 14, 29, 255, 25, static_cast<std::uint8_t>(count)});
    vfe[11] = 5;
    vfe[12] = terms;
    const float volts[] = {0, 20000, 1200000, 900000, 750000};
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t at = equations + 25 * i;
        if (i >= active) vfe[at + 1] = 0xFF;
        vfe[at + 2] = vfe[at + 24] = 0xFF;
        if (i >= active) continue;
        vfe[at] = 1;
        for (const std::size_t delta : {3, 7, 11}) put_f32(vfe, at + delta, volts[i]);
        vfe[at + 23] = 2;
    }
    vfe[equations] = 7;
    put_f32(vfe, equations + 3, 900000);
    put_f32(vfe, equations + 7, 1120000);
    put32(vfe, equations + 11, 2 << 16);  // two variables from term 0, then six coefficients
    for (std::size_t i = 0; i < terms; ++i) vfe[equations + 25 * count + 5 * i] = i < 2 ? 2 : 1;
    vfe[equations + 25 + 2] = vfe[equations + 25 + 24] = 0;  // ALT continues with REL
    return Rom().add(kPointersP + 0x68, 0, 0x800, rail).add(kPointersP + 0x20, 0x14, kVfe, vfe);
}

}  // namespace druta::ui::overrides::fixture
