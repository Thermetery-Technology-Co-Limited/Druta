// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A fake card whose loaded voltage equations, rail requests, boost and
// reported limits are plain state.
#pragma once

#include <array>
#include <cstring>

#include "overrides/common.h"
#include "rm_fixture.h"

namespace druta::ui::overrides::fixture {

inline constexpr std::size_t kInfoBytes = 0xE0408, kControlBytes = 0x100408;
inline constexpr fake::u32 kPowerInfoBytes = 54352;  // of the power GET the transport was captured from
inline std::size_t info_at(int row) { return 0x408 + static_cast<std::size_t>(row) * 0x70; }
inline std::size_t control_at(int row) { return 0x408 + static_cast<std::size_t>(row) * 0x80; }
inline int rel_row(int rail) { return 10 + 10 * rail; }  // then ALT, then OV
inline int alt_row(int rail) { return rel_row(rail) + 1; }
inline int ov_row(int rail) { return rel_row(rail) + 2; }
inline constexpr int kCurve = 30;  // the constant every REL polynomial refers to

struct VoltageRig {
    fake::Card card;
    fake::Transport transport{card};
    Bytes info = Bytes(kInfoBytes), control = Bytes(kControlBytes), rail_info = Bytes(0x98C), variables = Bytes(0xC364);
    std::array<std::array<fake::i32, 6>, 2> offsets{{{-12000, 5000, 1000, 2000, -7, 9}, {0, 0, 3000, -4000, 5, 6}}};
    std::array<int, 2> public_type{0, 3}, native_type{2, 5}, rail_type{1, 3};
    int rails = 3, boost = 0, boost_status = 0, control_get_status = 0, vmin = 700000;
    std::array<int, 2> limiting{ov_row(0), ov_row(1)};  // the equation each reported OV limit follows
    // REL, ALT, OV and VMIN of a rail before its offsets and the boost.
    std::function<std::array<fake::i32, 4>(int)> limits = [this](int rail) -> std::array<fake::i32, 4> {
        return {std::min(value(control_at(rel_row(rail)) + 8), 1060000), 1000000 + value(control_at(alt_row(rail)) + 4),
                value(control_at(limiting[static_cast<std::size_t>(rail)]) + 4), vmin};
    };
    std::uint8_t opaque = 0xD2;
    std::vector<Bytes> sets;
    std::function<int(const std::uint8_t*)> on_set = [this](const std::uint8_t* packet) { return accept(packet); };
    std::function<void()> on_control_get = [] {};

    VoltageRig() {
        control[0] = info[0] = 0xFF;
        variables[4] = 1;
        info[0x300] = control[0x300] = 0xE1;  // mask bit of a row no edit understands: it must survive untouched
        for (int rail = 0; rail < 2; ++rail) {
            polynomial(rel_row(rail), 600000, 1100000);
            constant(alt_row(rail), 25000, rel_row(rail));
            constant(ov_row(rail), 1150000, 0xFFFF);
        }
        constant(kCurve, 900000, 0xFFFF);
        transport.escape = [this](fake::u32* words, std::size_t, const druta::win::D3DKMT_ESCAPE&) {
            return answer(words);
        };
        card.nvapi[0x8D49471C] = card.nvapi[0x4C75C9FE] = fake::bind<int(void*, void*)>([](void*, void*) { return 0; });
        card.nvapi[fake::id::VoltRailsCtlGet] = fake::bind<int(void*, void*)>([this](void*, void* data) {
            auto* bytes = static_cast<std::uint8_t*>(data);
            fake::u32 words[2];
            std::memcpy(words, bytes, 8);
            if (control_get_status) return control_get_status;
            if (words[0] != 0x20AC8) return -9;
            const int rail = words[1] == 1 ? 0 : 1;
            if (!(rails >> rail & 1)) return -8;
            on_control_get();
            bytes[8] = static_cast<std::uint8_t>(boost);
            bytes[9] = opaque;
            const std::size_t row = 0x48 + static_cast<std::size_t>(rail) * 0x54;
            bytes[row] = static_cast<std::uint8_t>(public_type[static_cast<std::size_t>(rail)]);
            std::memcpy(bytes + row + 4, offsets[static_cast<std::size_t>(rail)].data(), 24);
            bytes[row + 41] = 0xF2;
            return 0;
        });
        card.nvapi[fake::id::VoltRailsAbs] = fake::bind<int(void*, void*)>([this](void*, void* data) {
            auto* words = static_cast<fake::u32*>(data);
            const int rail = words[1] == 1 ? 0 : 1;
            if (!(rails >> rail & 1)) return -8;
            words[2] = static_cast<fake::u32>(boost * 100);
            const auto& offset = offsets[static_cast<std::size_t>(rail)];
            const auto limit = limits(rail);
            const fake::i32 rel = limit[0] + offset[0] + boost * 100, alt = limit[1] + offset[1],
                            ov = limit[2] + offset[2];
            const fake::i32 row[]{rail_type[static_cast<std::size_t>(rail)],
                            850000,
                            rel,
                            alt,
                            ov,
                            std::min({rel, alt, ov}),
                            limit[3] + offset[3]};
            std::memcpy(words + (0x48 + rail * 0x54) / 4, row, sizeof(row));
            return 0;
        });
        card.nvapi[fake::id::VoltCtrlGet] = fake::bind<int(void*, void*)>([this](void*, void* data) {
            static_cast<std::uint8_t*>(data)[4] = static_cast<std::uint8_t>(boost);
            return boost_status;
        });
        card.nvapi[fake::id::VoltRailsCtlSet] = fake::bind<int(void*, void*)>([this](void*, void* data) {
            const auto* bytes = static_cast<const std::uint8_t*>(data);
            sets.emplace_back(bytes, bytes + 0xAC8);
            return on_set(bytes);
        });
    }

    void describe_rails() {
        rail_info[4] = static_cast<std::uint8_t>(rails);
        for (std::size_t rail = 0; rail < 2; ++rail) {
            rail_info[12 + rail * 76] = static_cast<std::uint8_t>(native_type[rail]);
            rail_info[12 + rail * 76 + 0x33] = static_cast<std::uint8_t>(rail_type[rail]);
        }
    }
    dc_gpu* open() {
        describe_rails();
        dc_gpu* gpu = card.open();
        auto captured = fake::sized<dc_rm_transport>();
        captured.captured = 1;
        captured.header_count = 17;
        captured.header[0] = 0x4E564441;
        captured.header[1] = 0x10002;
        captured.header[2] = 68 + kPowerInfoBytes;
        captured.header[3] = 0x4E562A2A;
        captured.header[4] = 0x0500002B;
        captured.header[14] = 0x2080A612;
        captured.header[15] = kPowerInfoBytes;
        captured.fields.hAdapter = 111;
        dc_rm_transport_set(gpu, DC_TRANSPORT_POWER, &captured);
        return gpu;
    }

    void constant(int row, fake::i32 uv, int next) {
        define(row, 3, next);
        for (const std::size_t at : {4, 8, 0x10}) put_f32(control, control_at(row) + at, static_cast<float>(uv));
    }
    void polynomial(int row, fake::i32 low, fake::i32 high) {
        define(row, 6, 0xFFFF);
        const std::size_t at = control_at(row);
        put_f32(control, at + 4, static_cast<float>(low));
        put_f32(control, at + 8, static_cast<float>(high));
        control[at + 0x10] = 2;  // variable 5
        control[at + 0x14] = 5;
        control[at + 0x28] = 1;  // literal 1.0, literal 0.0, equation kCurve
        put_f32(control, at + 0x2C, 1.0f);
        control[at + 0x30] = 1;
        control[at + 0x38] = 3;
        control[at + 0x3C] = kCurve;
        control[at + 0x78] = 1;
        control[at + 0x79] = 3;
    }
    fake::i32 accept(const std::uint8_t* packet) {
        boost = packet[8];
        for (std::size_t rail = 0; rail < 2; ++rail)
            if (packet[4] >> rail & 1) std::memcpy(offsets[rail].data(), packet + 0x48 + rail * 0x54 + 4, 24);
        return 0;
    }
    // What a restart with the edited image loads.
    void load(const Json& equations) { control = unhex(equations["control_hex"], kControlBytes); }
    void forget_equations() {
        for (Bytes* packet : {&info, &control}) std::fill(packet->begin() + 4, packet->end(), std::uint8_t{0});
    }
    fake::i32 value(std::size_t at) const { return static_cast<fake::i32>(f32(control, at)); }

private:
    void define(int row, std::uint8_t type, int next) {
        for (Bytes* packet : {&info, &control})
            (*packet)[4 + static_cast<std::size_t>(row) / 8] |= static_cast<std::uint8_t>(1 << row % 8);
        info[info_at(row)] = info[info_at(row) + 0x6C] = type;
        info[info_at(row) + 2] = static_cast<std::uint8_t>(next);
        info[info_at(row) + 3] = static_cast<std::uint8_t>(next >> 8);
        info[info_at(row) + 0x6E] = 2;
        control[control_at(row)] = control[control_at(row) + 0x7C] = type;
    }
    long answer(fake::u32* words) {
        auto* data = reinterpret_cast<std::uint8_t*>(words + 17);
        words[11] = 1;
        switch (words[14]) {
            case 0x2080A0B1: std::memcpy(data, variables.data(), variables.size()); return 0;
            case 0x2080A0B5: std::memcpy(data, info.data(), info.size()); return 0;
            case 0x2080A0B6: {
                const bool all_rows = std::memcmp(data + 4, &info[4], 1024) == 0;
                std::memcpy(data, control.data(), control.size());
                return all_rows ? 0 : -1;
            }
            case 0x2080B201: std::memcpy(data, rail_info.data(), rail_info.size()); return 0;
            case 0x2080B213:
                data[8] = static_cast<std::uint8_t>(boost);
                for (std::size_t rail = 0; rail < 2; ++rail) {
                    if (!(data[4] >> rail & 1)) continue;
                    data[12 + rail * 32] = static_cast<std::uint8_t>(native_type[rail]);
                    std::memcpy(data + 12 + rail * 32 + 4, offsets[rail].data(), 24);
                }
                return 0;
            default: return -1;
        }
    }
};

// One transport for both: the driver's own power getter is captured, and the rails answer their commands.
inline void share_transport(VoltageRig& rails, fake::RmDriver& driver) {
    rails.describe_rails();
    driver.wire.escape = [&rails, policies = driver.wire.escape](fake::u32* words, std::size_t count,
                                                                 const druta::win::D3DKMT_ESCAPE& request) {
        const bool voltage = words[14] >> 8 == 0x2080B2 || (words[14] & ~7u) == 0x2080A0B0;
        return voltage ? rails.transport.escape(words, count, request) : policies(words, count, request);
    };
}

}  // namespace druta::ui::overrides::fixture
