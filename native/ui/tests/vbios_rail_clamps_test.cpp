// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#define main unused_voltage_graph_fixture_main
#include "vbios_voltage_graph_test.cpp"
#undef main
#include "pascal_clock_fixture.h"
#include "vbios_rail_clamps.h"
#include <cmath>
#include <iterator>
#include <limits>
#include <string>

namespace {
void test_clamps() {
    constexpr uint16_t device = 0x1bbc;
    const auto bytes = test::pascal_rail_clamp_fixture();
    auto read = [&](const std::vector<uint8_t>& b) { return inspect_vbios_rail_clamps(b, device); };
    const auto rows = read(bytes);
    check(rows.size() == 2 && !rows[0].sram && rows[0].rel_uv == 1012375 && rows[0].alt_uv == 1125125 &&
          rows[1].sram && !rows[1].rel_uv && rows[1].alt_uv == 821750,
          "use HAL rail domains and relocated role selectors, independently of PCI board model");
    check(!parse_vbios_voltage_graph(bytes).ok, "legacy inventory cannot qualify the modern writable graph");
    check(inspect_vbios_rail_clamps(bytes, 0x4321).empty(), "image for another PCI device omitted");

    constexpr size_t rel_eq = 0x920 + 24 * 3;
    auto b = bytes;
    std::swap(b[0x809], b[0x80a]);
    auto swapped = read(b);
    check(swapped.size() == 2 && swapped[0].rel_uv == 1125125 && swapped[0].alt_uv == 1012375,
          "selectors determine attribution when only role order changes");
    for (const auto& change : {std::pair<size_t, uint8_t>{rel_eq + 23, 4}, {rel_eq, 7}, {rel_eq + 1, 1},
                               {rel_eq + 2, 3}, {0x809, 0xfe}, {0x809, 0xff}}) {
        b = bytes;
        b[change.first] = change.second;
        const auto result = read(b);
        check(result.size() == 2 && !result[0].rel_uv && result[0].alt_uv == 1125125,
              "delta, unknown, chained, dangling, or absent equation leaves independent ALT available");
    }
    b = bytes;
    number(b, rel_eq + 11, std::numeric_limits<float>::infinity());
    auto nonfinite = read(b);
    check(nonfinite.size() == 2 && !nonfinite[0].rel_uv, "nonfinite coefficient cannot qualify an upper clamp");
    b = bytes; number(b, rel_eq + 3, 2000000);
    auto reversed = read(b);
    check(reversed.size() == 2 && !reversed[0].rel_uv, "reversed bounds omitted");
    b = bytes; b[0x804] = 2;
    check(read(b).empty(), "unknown HAL cannot label a rail");
    b = bytes; b[0x904] = 23;
    check(read(b).empty(), "unknown equation geometry omitted");
    b = bytes; dword(b, 0x720, 0xffb);
    check(read(b).empty(), "truncated VFE header omitted");

    b = fixture(true, device);
    std::copy_n(bytes.begin() + 0x800, 19, b.begin() + rail);
    std::copy_n(bytes.begin() + 0x900, 32 + 24 * 4, b.begin() + object_vfe);
    const auto archived = read(b);
    check(archived.size() == 2 && archived[0].alt_uv == 1125125,
          "same table layout in a relocated, owned VFE object");
    dword(b, 0x2210 + 120, 0x15);
    check(read(b).empty(), "a different object's bytes cannot qualify as VFE");
}

// GP10x tables with 11-byte rail rows. The fixture carries a VFE object of the
// archive; without `owned`, no archive is present and the pointer alone locates it.
struct Gp10x {
    static constexpr size_t vfe = object_vfe, equations = vfe + 7 + 25 * 2, selectors = rail + 5 + 4;
    static constexpr uint16_t device = 0xabcd;
    std::vector<uint8_t> bytes = fixture(true, device);
    explicit Gp10x(bool owned = false) {
        if (!owned) bytes[0x2000] = bytes[0x2001] = 0;
        const uint8_t rail_table[] = {0x10, 5, 11, 1, 0, 0, 0x35, 0x0c, 0, 0, 1, 3, 0, 2, 4, 0xff};
        const uint8_t vfe_header[] = {0x30, 7, 25, 2, 24, 5, 200, 4};
        std::copy(std::begin(rail_table), std::end(rail_table), bytes.begin() + rail);
        std::fill_n(bytes.begin() + vfe, 7 + 25 * 2, uint8_t{0});
        std::copy(std::begin(vfe_header), std::end(vfe_header), bytes.begin() + vfe);
        bytes[vfe + 7 + 25] = 3;
        const float rows[][4] = {{1025000, 1068750, 1100000, -781.25f}, {1075000, 1093750, 1182000, -781.25f},
                                 {950000, 950000, 950000, 0}, {1200000, 1200000, 1200000, 0},
                                 {650000, 650000, 650000, 0}};
        for (size_t i = 0; i < 5; ++i) {
            const size_t row = equations + 24 * i;
            bytes[row] = bytes[row + 1] = 1;
            bytes[row + 2] = 0xff;
            for (size_t j = 0; j < 4; ++j) number(bytes, row + 3 + 4 * j, rows[i][j]);
            number(bytes, row + 19, 0);
            bytes[row + 23] = 0xa2;
        }
    }
};
std::string bounds(const std::vector<uint8_t>& bytes, uint32_t device = Gp10x::device) {
    std::string out;
    const auto value = [](const std::optional<float>& uv) { return uv ? std::to_string(std::lround(*uv)) : "-"; };
    for (const auto& row : inspect_vbios_rail_clamps(bytes, device))
        out += (row.sram ? "sram " : "logic ") + value(row.rel_uv) + ' ' + value(row.alt_uv) + ';';
    return out;
}
void test_stored_bounds() {
    const auto expect = [](const char* name, const std::vector<uint8_t>& bytes, const char* expected) {
        const std::string actual = bounds(bytes);
        check(actual == expected, (std::string(name) + ": " + actual).c_str());
    };
    using G = Gp10x;
    expect("one rail", G().bytes, "logic 1068750 1093750;");
    expect("owned by the archive's VFE object", G(true).bytes, "logic 1068750 1093750;");
    check(bounds(G().bytes, 0xabce).empty(), "tables of another device omitted");

    G two;
    two.bytes[rail + 3] = 2;
    two.bytes[rail + 4] = 1;
    std::copy_n(two.bytes.begin() + rail + 5, 11, two.bytes.begin() + rail + 16);
    two.bytes[G::selectors + 11] = 1;
    two.bytes[G::selectors + 12] = 0;
    expect("two rails with opposite selectors", two.bytes, "logic 1068750 1093750;sram 1093750 1068750;");

    G relocated;
    relocated.bytes[G::selectors] = 4;
    relocated.bytes[G::selectors + 1] = 3;
    number(relocated.bytes, G::equations + 24 * 4 + 3, 950000);
    number(relocated.bytes, G::equations + 24 * 4 + 7, 1056250);
    number(relocated.bytes, G::equations + 24 * 3 + 3, 950000);
    number(relocated.bytes, G::equations + 24 * 3 + 7, 1118750);
    expect("selectors of later equations", relocated.bytes, "logic 1056250 1118750;");

    const struct {
        const char* name;
        size_t at;
        uint8_t value;
        const char* expected;
    } edits[] = {
        {"REL output is a voltage delta", G::equations + 23, 4, "logic - 1093750;"},
        {"REL input variable unknown", G::equations + 1, 250, "logic - 1093750;"},
        {"ALT is chained to another equation", G::equations + 24 + 2, 0, "logic 1068750 -;"},
        {"no ALT selector", G::selectors + 1, 0xff, "logic 1068750 -;"},
    };
    for (const auto& edit : edits) {
        G one;
        one.bytes[edit.at] = edit.value;
        expect(edit.name, one.bytes, edit.expected);
    }
    G infinite;
    number(infinite.bytes, G::equations + 24 + 15, std::numeric_limits<float>::infinity());
    expect("ALT coefficient is not finite", infinite.bytes, "logic 1068750 -;");
    G absent;
    absent.bytes[G::selectors] = absent.bytes[G::selectors + 1] = 0xff;
    expect("no selectors", absent.bytes, "");
    G foreign(true);
    dword(foreign.bytes, 0x2210 + 120, 0x15);
    expect("table inside another object", foreign.bytes, "");
    G truncated;
    truncated.bytes.resize(G::equations + 24 * 5 - 1);
    expect("equation table one byte short", truncated.bytes, "");
    expect("the modern writable layout is not this one", fixture(true, G::device), "");
}
}

int main() {
    test_clamps();
    test_stored_bounds();
    std::printf("VBIOS rail clamps: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
