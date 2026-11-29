// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "maxwell_power_table.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <vector>

using namespace druta::ui;
namespace {
int checks = 0, failures = 0;
void check(bool condition, const char* name) {
    ++checks;
    if (!condition) { ++failures; std::fprintf(stderr, "FAIL: %s\n", name); }
}
void word(std::vector<uint8_t>& b, size_t at, uint16_t value) {
    b.at(at) = uint8_t(value);
    b.at(at + 1) = uint8_t(value >> 8);
}
void dword(std::vector<uint8_t>& b, size_t at, uint32_t value) {
    for (unsigned i = 0; i != 4; ++i) b.at(at + i) = uint8_t(value >> (8 * i));
}
uint16_t read_word(const std::vector<uint8_t>& b, size_t at) {
    return uint16_t(b.at(at) | (uint16_t(b.at(at + 1)) << 8));
}
void checksum(std::vector<uint8_t>& b) {
    // Separate checksums cover the BIT header and complete legacy PCI image.
    b[0x10b] = 0;
    unsigned sum = 0;
    for (size_t i = 0x100; i != 0x10c; ++i) sum += b[i];
    b[0x10b] = uint8_t(0u - sum);
    b[0x2ff] = 0;
    sum = 0;
    for (uint8_t byte : b) sum += byte;
    b[0x2ff] = uint8_t(0u - sum);
}
constexpr size_t table = 0x600, header = 0x1f, stride = 0x2e, policy = 2;
constexpr size_t row = table + header + stride * policy;
constexpr uint32_t device = 0x3456, initial_max = 300001, ceiling = 330001;

std::vector<uint8_t> fixture() {
    std::vector<uint8_t> b(0x2000);
    b[0] = 0x55; b[1] = 0xaa; word(b, 24, 0x80);
    std::copy_n("PCIR", 4, b.begin() + 0x80);
    word(b, 0x84, 0x4321); // Arbitrary vendor: it is not a compatibility gate.
    word(b, 0x86, device);
    word(b, 0x8a, 24);
    word(b, 0x90, 0x10);
    const std::array<uint8_t, 6> bit_signature{0xff, 0xb8, 'B', 'I', 'T', 0};
    std::copy(bit_signature.begin(), bit_signature.end(), b.begin() + 0x100);
    b[0x108] = 12; b[0x109] = 6; b[0x10a] = 2;
    b[0x10c] = 'P'; b[0x10d] = 2; word(b, 0x10e, 0x30); word(b, 0x110, 0x200);
    b[0x112] = 'i'; b[0x113] = 2; word(b, 0x114, 5); word(b, 0x116, 0x280);
    dword(b, 0x22c, table);
    dword(b, 0x280, 0x12345678); b[0x284] = 0x9a;
    b[table] = 0x30; b[table + 1] = header; b[table + 2] = stride; b[table + 3] = 3;
    b[table + header] = 4;
    b[table + header + stride] = 0x11; // Class 1 in mA is not a board mW row.
    b[row] = 0x21; b[row + 1] = 3;
    dword(b, row + 2, 100000);
    dword(b, row + 6, 210000);
    dword(b, row + 10, initial_max);
    b[row + 20] = 0xa5; b.back() = 0x5a;
    checksum(b);
    return b;
}
std::vector<uint8_t> wrapped(const std::vector<uint8_t>& inner) {
    std::vector<uint8_t> b(0x800, 0x5c);
    std::copy_n("NVGI", 4, b.begin());
    b.insert(b.end(), inner.begin(), inner.end());
    return b;
}
void synthetic_tests() {
    const auto image = fixture();
    const auto inspected = inspect_maxwell_power_table(image, 3, device);
    check(inspected.ok && inspected.rows.size() == 1 && inspected.rows[0].policy == policy &&
              inspected.rows[0].row_offset == row && inspected.rows[0].min_mw == 100000 &&
              inspected.rows[0].rated_mw == 210000 && inspected.rows[0].max_mw == initial_max &&
              inspected.selector_version == 0x12345678 && inspected.selector_oem == 0x9a,
          "exact V30 inspection, units, and selector");
    const auto no_op = plan_maxwell_power_table(image, 3, device, {policy, initial_max, initial_max});
    check(no_op.ok && no_op.patches.empty() && no_op.expected_image == image &&
              verify_maxwell_power_table(no_op, image), "same-value discovery plan succeeds");
    const auto plan = plan_maxwell_power_table(image, 3, device, {policy, initial_max, ceiling});
    if (plan.ok && plan.patches.size() == 1) {
        const auto& patch = plan.patches[0];
        auto expected = image;
        dword(expected, row + 10, ceiling);
        check(plan.selector_version == 0x12345678 && plan.selector_oem == 0x9a &&
                  plan.policy == policy && plan.before_max_mw == initial_max &&
                  plan.after_max_mw == ceiling && plan.min_mw == 100000 &&
                  plan.rated_mw == 210000 && patch.offset == row + 10 &&
                  patch.before == std::vector<uint8_t>(image.begin() + row + 10, image.begin() + row + 14) &&
                  patch.after == std::vector<uint8_t>(expected.begin() + row + 10, expected.begin() + row + 14) &&
                  plan.expected_image == expected && verify_maxwell_power_table(plan, expected),
              "exact ceiling changes only selected maximum bytes");
        expected.back() ^= 1;
        check(!verify_maxwell_power_table(plan, expected), "full-image verification detects unrelated byte change");
        check(!verify_maxwell_power_table(plan, image), "full-image verification rejects unapplied image");
        check(!plan_maxwell_power_table(plan.expected_image, 3, device,
                                        {policy, ceiling, ceiling + 1}).ok,
              "projected image cannot be used as a fresh edit baseline");
    } else check(false, "ceiling plan exists with one patch");
    check(!plan_maxwell_power_table(image, 3, device, {policy, initial_max, ceiling + 1}).ok,
          "strict +10% integer-mW ceiling");
    check(!plan_maxwell_power_table(image, 3, device, {policy, initial_max, initial_max + 255}).ok,
          "checksum-neutral edits cannot become a second source baseline");
    check(!plan_maxwell_power_table(image, 3, device, {policy, initial_max - 1, ceiling}).ok,
          "stale raw maximum rejected");
    check(!plan_maxwell_power_table(image, 3, device, {policy + 1, initial_max, ceiling}).ok,
          "wrong policy rejected");
    check(!plan_maxwell_power_table(image, 3, device, {policy, initial_max, 209999}).ok,
          "maximum cannot fall below rated");
    check(!inspect_maxwell_power_table(image, 4, device).ok &&
              !inspect_maxwell_power_table(image, 3, device + 1).ok,
          "architecture and PCI device pairing required");
    auto b = image;
    b[table + 1] = 0x25; checksum(b);
    check(!inspect_maxwell_power_table(b, 3, device).ok, "unknown header geometry rejected");
    b = image; b[table + 2] = 0x42; checksum(b);
    check(!inspect_maxwell_power_table(b, 3, device).ok, "unknown row stride rejected");
    b = image; b[row] |= 0x10; checksum(b);
    check(inspect_maxwell_power_table(b, 3, device).rows.empty() &&
              !plan_maxwell_power_table(b, 3, device, {policy, initial_max, ceiling}).ok,
          "mA policy cannot become board mW maximum");
    b = image; b[table + header] = 0x21;
    dword(b, table + header + 2, 100000);
    dword(b, table + header + 6, 150000);
    dword(b, table + header + 10, 200000); checksum(b);
    check(!plan_maxwell_power_table(b, 3, device, {policy, initial_max, ceiling}).ok,
          "ambiguous class-1 mW board rows rejected");
    b = image; dword(b, row + 6, initial_max + 1); checksum(b);
    check(!inspect_maxwell_power_table(b, 3, device).ok,
          "unordered board limits rejected");
    b = image; dword(b, row + 2, 0); checksum(b);
    check(plan_maxwell_power_table(b, 3, device, {policy, initial_max, initial_max}).ok,
          "zero minimum remains eligible when all three limits are ordered");
    b = image; dword(b, 0x22c, 0x1fff); checksum(b);
    check(!inspect_maxwell_power_table(b, 3, device).ok,
          "table crossing legacy PCI image rejected");
    b = image; b[0x500] ^= 1;
    check(!plan_maxwell_power_table(b, 3, device, {policy, initial_max, ceiling}).ok,
          "changed source checksum rejected");
    b = wrapped(image);
    const auto wrapper_plan = plan_maxwell_power_table(b, 3, device, {policy, initial_max, ceiling});
    check(wrapper_plan.ok && wrapper_plan.patches.size() == 1 &&
              wrapper_plan.patches[0].offset == 0x800 + row + 10 &&
              wrapper_plan.expected_image.size() == b.size() &&
              std::equal(b.begin(), b.begin() + 0x800, wrapper_plan.expected_image.begin()),
          "NVGI wrapper retained and patch offset refers to supplied image");
}

void attached_rom_test(const char* path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) throw std::runtime_error("Cannot read attached ROM");
    const std::vector<uint8_t> image(std::istreambuf_iterator<char>{stream}, {});
    check(image.size() == 0x2c200 && std::equal(image.begin(), image.begin() + 4, "NVGI"),
          "attached ROM has expected wrapper");
    if (image.size() <= 0x8a0) return;
    const auto paired_device = read_word(image, 0x800 + 0x1a0 + 6);
    const auto inspected = inspect_maxwell_power_table(image, 3, paired_device);
    check(inspected.ok && inspected.rows.size() == 1 && inspected.rows[0].policy == 5 &&
              inspected.rows[0].row_offset == 0x800 + 0x8d25 &&
              inspected.rows[0].min_mw == 120000 && inspected.rows[0].rated_mw == 263200 &&
              inspected.rows[0].max_mw == 330000,
          "attached GM204 table locates its unique board mW policy");
    const auto no_op = plan_maxwell_power_table(image, 3, paired_device, {5, 330000, 330000});
    check(no_op.ok && no_op.patches.empty() && no_op.expected_image == image,
          "attached ROM supports same-value policy discovery");
    const auto plan = plan_maxwell_power_table(image, 3, paired_device, {5, 330000, 363000});
    if (plan.ok && plan.patches.size() == 1) {
        auto expected = image;
        dword(expected, 0x800 + 0x8d2f, 363000);
        check(plan.patches[0].offset == 0x800 + 0x8d2f && plan.expected_image == expected &&
                  verify_maxwell_power_table(plan, expected),
              "attached wrapped ROM matches exact complete-image projection");
        check(!plan_maxwell_power_table(expected, 3, paired_device, {5, 363000, 399300}).ok,
              "attached projected ROM cannot be edited again");
    } else check(false, "attached ROM +10% plan exists");
    check(!plan_maxwell_power_table(image, 3, paired_device + 1, {5, 330000, 363000}).ok,
          "attached ROM refuses a different paired PCI device");
}
} // namespace

int main(int argc, char** argv) {
    try {
        synthetic_tests();
        if (argc > 1) attached_rom_test(argv[1]);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        ++failures;
    }
    std::printf("Maxwell power table: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
