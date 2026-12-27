// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// Decoding and editing of a synthetic VBIOS capture. Its layout is not that of any real card.
#include "overrides/bios_fields.h"

#include <cmath>
#include <cstring>
#include <initializer_list>

#include "test.h"

using namespace druta::ui::overrides;

namespace {

void put16(Bytes& bytes, std::size_t at, unsigned value) {
    bytes[at] = static_cast<std::uint8_t>(value);
    bytes[at + 1] = static_cast<std::uint8_t>(value >> 8);
}
Bytes header(std::size_t size, std::initializer_list<std::uint8_t> first) {
    Bytes bytes(size);
    std::copy(first.begin(), first.end(), bytes.begin());
    return bytes;
}

// Legacy, EFI and metadata images and the start of an archive that is cut off.
constexpr std::size_t kBit = 0x100, kPointersP = 0x200, kPointersC = 0x380, kDirectory = 0x2200, kPower = 0x3800;
constexpr std::size_t kPolicies = 20;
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

Bytes applied(Bytes image, const Json& plan) {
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
Json field(const Bytes& image, const char* key) { return field_of(inspect_bios(image), key); }
Json field(const Bytes& image, const char* key, const char* name) { return member(field(image, key), name); }
bool editable(const Bytes& image, const char* key) { return field(image, key, "capability") == "editable"; }

std::string refusal(const Bytes& image, const Json& changes, Fault fault = Fault::invalid) {
    try {
        plan_bios_edit(image, changes);
    } catch (const Error& error) {
        CHECK(error.fault == fault);
        return error.what();
    }
    return "accepted";
}
bool rejected(const Bytes& image) {
    try {
        inspect_bios(image);
    } catch (const Error& error) {
        return error.fault == Fault::malformed;
    }
    return false;
}

// Two channels with their own curves, and one curve (policy 4) for both.
Rom fan_rom() {
    Bytes cooler = header(9 + 26 * 4, {0x10, 9, 26, 4, 0, 1, 0xFF, 0xFF});
    Bytes policy = header(4 + 51 * 11, {0x20, 4, 51, 11}), mapping = header(4 + 5 * 4, {0x10, 4, 5, 4});
    Bytes control = header(4 + 13 * 4, {0x10, 4, 13, 4}), speed = header(4 + 6 * 4, {0x10, 4, 6, 4});
    for (std::uint8_t i = 0; i < 2; ++i) {
        const std::size_t c = 9 + 26 * i, m = 4 + 5 * i, l = 4 + 13 * i, s = 4 + 6 * i;
        cooler[c] = mapping[m] = control[l] = speed[s] = 1;
        cooler[c + 2] = 30, cooler[c + 3] = 100;
        put16(cooler, c + 11, 27000);
        put16(cooler, c + 14, 1000);
        put16(cooler, c + 16, 3000);
        mapping[m + 1] = control[l + 2] = speed[s + 1] = i;
        control[l + 5] = static_cast<std::uint8_t>(0x30 | 1 << i);
        put16(speed, s + 2, 1500);
    }
    for (const std::size_t i : {0, 1, 4}) {
        const std::size_t p = 4 + 51 * i;
        policy[p] = 1, policy[p + 1] = i < 4;
        policy[p + 14] = 30, policy[p + 15] = 70, policy[p + 16] = 100;
        for (unsigned j = 0; j < 3; ++j) {
            put16(policy, p + 18 + 4 * j, (40 + 20 * j) * 32);
            put16(policy, p + 20 + 4 * j, 1000 + 1000 * j);
        }
        put16(policy, p + 30, 30 * 32);
        put16(policy, p + 32, 35 * 32);
        policy[p + 50] = i < 4 ? 0x16 : 0x06;
    }
    return Rom()
        .add(kPointersP + 0x58, 0x1D, 0x4400, cooler)
        .add(kPointersP + 0x5C, 0x1E, 0x4500, policy)
        .add(kPointersP + 0x64, 0x20, 0x4800, mapping)
        .add(kPointersP + 0xDC, 0x80, 0x4900, control)
        .add(kPointersP + 0xE0, 0x83, 0x4A00, speed);
}

// One rail: REL is a polynomial (equation 0), ALT adds a constant to it, OV,
// VMIN and an unclassified selector are constants of their own.
constexpr std::size_t kVfe = 0x5000, kEquations = kVfe + 14 + 29 * 255;
constexpr std::size_t equation_at(std::size_t index) { return kEquations + 25 * index; }
Rom voltage_rom() {
    Bytes rail(5 + 65, 0xFF);
    const Bytes fixed = header(7, {0x30, 5, 65, 1, 0, 1, 1});
    std::copy(fixed.begin(), fixed.end(), rail.begin());
    const std::pair<std::size_t, unsigned> selectors[] = {{13, 0}, {15, 1}, {17, 2}, {33, 3}, {19, 4}};
    for (const auto& [at, equation] : selectors) put16(rail, 5 + at, equation);
    constexpr std::size_t equations = 14 + 29 * 255, count = 5, terms = 8;
    Bytes vfe = header(equations + 25 * count + 5 * terms, {0x30, 14, 29, 255, 25, count});
    vfe[11] = 5;
    vfe[12] = terms;
    const float volts[] = {0, 20000, 1200000, 900000, 750000};
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t at = equations + 25 * i;
        vfe[at] = 1;
        vfe[at + 2] = vfe[at + 24] = 0xFF;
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

}  // namespace

TEST(bios_power_edit_and_restore) {
    const Bytes image = Rom().bytes();
    const Json report = inspect_bios(image);
    CHECK_EQ(report["identity"]["vbios_version_raw"], 0x12345678);
    CHECK_EQ(report["selector"]["hex"], "123456789a");
    CHECK_EQ(report["images"].back()["complete"], false);

    const Json plan = plan_bios_edit(image, {{"power.2.maximum", 999000}, {"power.2.default", 360001}});
    const Bytes edited = applied(image, plan);
    CHECK_EQ(plan["expected_sha256"], sha256(edited));
    CHECK_EQ(plan["patches"].size(), 2u);
    CHECK_EQ(plan["changed_byte_count"], 4);  // the unchanged bytes of both words are not patched
    CHECK_EQ(u32(edited, policy_at(2) + 21), 999000u);
    CHECK_EQ(u32(edited, policy_at(2) + 17), 360001u);
    const Json restore = plan_bios_edit(edited, {{"power.2.maximum", 450000}, {"power.2.default", 360000}});
    CHECK(applied(edited, restore) == image);
    CHECK(plan_bios_edit(image, {{"power.2.maximum", 450000}})["patches"].empty());

    Json reordered = plan;
    std::swap(reordered["fields"][0], reordered["fields"][1]);
    CHECK(same_bios_plan(plan, reordered));
    reordered["patches"][0]["after"] = "00";
    CHECK(!same_bios_plan(plan, reordered));
}

TEST(bios_refuses_invalid_requests) {
    const Bytes image = Rom().bytes();
    CHECK_EQ(refusal(image, Json::object()), "changes must be a nonempty field/value mapping");
    CHECK_EQ(refusal(image, nullptr), "changes must be a nonempty field/value mapping");
    CHECK_EQ(refusal(image, {{"power.99.maximum", 1}}), "unknown field power.99.maximum");
    CHECK_EQ(refusal(image, {{"power.2.maximum", 450000.5}}),
             "power.2.maximum cannot represent the requested precision");
    CHECK_EQ(refusal(image, {{"power.2.maximum", 200000}}), "power.2 requires minimum <= default <= maximum");
    const Json unusable[] = {-1,           2147483648u, UINT64_MAX,     1e300, HUGE_VAL, std::nan(""),
                             true,         "450000",    Json::array(), nullptr};
    for (const Json& value : unusable)
        CHECK_EQ(refusal(image, {{"power.2.maximum", value}}), "power.2.maximum is outside its encoding bounds");
    // One bad change refuses the good one beside it.
    CHECK(refusal(image, {{"power.2.maximum", 460000}, {"power.3.maximum", 1}}) != "accepted");
}

TEST(bios_unknown_images_and_tables) {
    const Bytes good = Rom().bytes();
    CHECK(rejected({}));
    CHECK(rejected(Bytes(0x1000)));
    Bytes image = good;
    image[kBit + 11] ^= 1;
    CHECK(rejected(image));  // checksum
    image = good;
    put16(image, 0x84, 0x1002);
    CHECK(rejected(image));  // not an NVIDIA image
    image = good;
    put16(image, kBit + 12 + 6 + 4, 0xFFFF);
    CHECK(rejected(image));  // a token outside the image

    // A policy of an unknown class stays visible but cannot be edited.
    image = good;
    image[policy_at(2)] = 40;
    CHECK(!editable(image, "power.2.maximum"));
    CHECK(editable(image, "power.3.maximum"));
    CHECK(refusal(image, {{"power.2.maximum", 460000}}).find("power.2.maximum is read-only: ") == 0);

    // A capture that ends inside one table loses that table only.
    const Rom fans = fan_rom();
    Bytes cut = fans.bytes();
    cut.resize(0x4A08);
    CHECK(editable(cut, "power.2.maximum"));
    CHECK(field(cut, "fan.0.rpm_maximum").is_null());

    // A table whose object is not the expected one is not decoded.
    image = Rom().add(kPointersP + 0x80, 0x3A, 0x4500, header(15, {0x10, 10, 5, 1})).bytes();
    CHECK(field(image, "lpwr.gr_pg.0.enabled").is_null());
    CHECK(editable(image, "power.2.maximum"));

    const BiosImage parsed(good);
    CHECK_EQ(parsed.pointer('P', 0x2C), kPower);
    CHECK_EQ(parsed.own(kPower, 8).value_or(0), 0x13u);
    for (const auto& read : std::initializer_list<void (*)(const BiosImage&)>{
             [](const BiosImage& b) { b.span(b.bytes().size() - 1, 2); },
             [](const BiosImage& b) { b.span(SIZE_MAX, 2); },
             [](const BiosImage& b) { b.byte(b.bytes().size()); },
             [](const BiosImage& b) { b.dword(SIZE_MAX - 1); },
             [](const BiosImage& b) { b.own(kPower, 8, 0x14); },
             [](const BiosImage& b) { b.pointer('P', 0x50); }}) {
        bool threw = false;
        try {
            read(parsed);
        } catch (const Error& error) {
            threw = error.fault == Fault::malformed;
        }
        CHECK(threw);
    }
}

TEST(bios_policy_class_translation) {
    CHECK_EQ(power_runtime_type(0x40, 11), 30);
    CHECK_EQ(power_runtime_type(0x30, 1), 0);
    CHECK(power_runtime_type(0x40, 0).is_null() && power_runtime_type(0x40, 17).is_null());
    CHECK(power_runtime_type(0x30, 2).is_null());
    CHECK_EQ(short_power_runtime_type(8), 9);
    CHECK(short_power_runtime_type(2).is_null());
    CHECK(is_v40_runtime_type(36) && !is_v40_runtime_type(1));
}

TEST(bios_idle_power_can_only_be_disabled) {
    Bytes difr = header(11 + 18 * 2, {0x10, 11, 18, 2});
    put32(difr, 11, 0xF00000FF);
    const std::size_t at = 0x4500 + 11;
    const Bytes image = Rom().add(kPointersP + 0xE8, 0x8E, 0x4500, difr).bytes();
    CHECK(editable(image, "lpwr.difr.0.enabled") && !editable(image, "lpwr.difr.1.enabled"));
    CHECK(refusal(image, {{"lpwr.difr.1.enabled", true}}).find("read-only") != std::string::npos);
    CHECK_EQ(refusal(image, {{"lpwr.difr.0.enabled", 0}}), "lpwr.difr.0.enabled requires a boolean");
    // Flags of one word combine and leave its other bits alone.
    const Json plan = plan_bios_edit(image, {{"lpwr.difr.0.dfpr_enabled", false},
                                             {"lpwr.difr.0.sw_asr_enabled", true},
                                             {"lpwr.difr.0.cg_enabled", false}});
    CHECK_EQ(u32(applied(image, plan), at), 0xF00000F5u);
    CHECK_EQ(plan["patches"][0]["field_keys"].size(), 3u);
}

TEST(bios_fan_relationships) {
    const Bytes image = fan_rom().bytes();
    const Json report = inspect_bios(image);
    CHECK_EQ(report["fan_policy_binding"]["policies"].size(), 3u);
    CHECK_EQ(report["fan_policy_binding"]["client_id_to_index"],
             (Json{{"1", 0}, {"2", 1}, {"3", nullptr}, {"4", nullptr}}));

    const Json changes = {{"fan.zero_rpm", false}, {"fan_curve.0.0.temperature", 45.5}};
    const Bytes edited = applied(image, plan_bios_edit(image, changes));
    CHECK_EQ(edited[0x4504 + 50], 0x10);  // each policy keeps its other flags
    CHECK_EQ(edited[0x4504 + 51 * 4 + 50], 0x00);
    CHECK_EQ(u16(edited, 0x4504 + 18), 45.5 * 32);

    CHECK_EQ(refusal(image, {{"fan.0.rpm_maximum", 2900}}, Fault::malformed),
             "fan curve must remain inside every associated channel's limits");
    CHECK_EQ(refusal(image, {{"fan.1.rpm_minimum", 1600}}, Fault::malformed),
             "fan RPM limits must retain the linked speed-table value");
    CHECK_EQ(refusal(image, {{"fan_curve.0.1.temperature", 80}}, Fault::malformed),
             "fan curve temperatures must rise strictly from 0 to 110 C");
    CHECK_EQ(refusal(image, {{"fan_curve.4.1.rpm", 900}}, Fault::malformed),
             "fan curve RPM and level values must not fall");
    CHECK_EQ(refusal(image, {{"fan_stop.0.low", 35}}, Fault::malformed),
             "fan-stop temperature pair must rise strictly from above 0 to at most 110 C");

    Bytes disagreeing = image;
    disagreeing[0x4804 + 5] = 0;  // channel 1 is off in one table only
    CHECK(!editable(disagreeing, "fan.0.rpm_maximum"));
    CHECK(inspect_bios(disagreeing)["fan_policy_binding"].is_null());
}

TEST(bios_factory_clock_records) {
    Bytes clocks = header(13 + 21 * 9, {0x50, 13, 15, 9, 3, 2});
    const unsigned domains[] = {0x43, 0x84, 0x182, 0xC5, 0x106, 0x147, 0x8, 0x200, 0x1C1};
    for (std::size_t i = 0; i < 9; ++i) {
        const std::size_t row = 13 + 21 * i;
        clocks[row] = 2;
        put16(clocks, row + 3, 0x10000 - 1000);
        put16(clocks, row + 5, 1000);
        put16(clocks, row + 9, domains[i]);
    }
    Bytes factory = header(27, {0x10, 7, 5, 2, 5, 2, 0, 1});
    put32(factory, 8, 75000);
    const Bytes image =
        Rom().add(kPointersP + 0x98, 0x26, 0x4500, factory).add(kPointersC + 8, 3, 0x4600, clocks).bytes();
    CHECK_EQ(field(image, "factory.0.offset", "current"), 75);
    CHECK_EQ(field(image, "factory.3.rated", "current"), 0);
    CHECK_EQ(field(image, "clock.0.minimum", "current"), -1000);

    const Json changes = {{"factory.0.offset", 0}, {"factory.1.offset", -250}, {"factory.3.rated", 2800}};
    const Bytes edited = applied(image, plan_bios_edit(image, changes));
    CHECK_EQ(edited[0x4507], 0);  // a zero offset disables the record
    CHECK_EQ(edited[0x450C], 1);
    CHECK_EQ(i32(edited, 0x450D), -250000);
    CHECK_EQ(edited[0x4516], 1);
    CHECK_EQ(u32(edited, 0x4517), 2800000u);
    CHECK_EQ(edited[0x4511], 0);  // the base clock record is untouched
    CHECK_EQ(refusal(image, {{"factory.0.offset", 1.5}}), "factory clocks must be whole MHz");
    CHECK_EQ(refusal(image, {{"factory.0.offset", UINT64_MAX}}), "factory.0.offset is outside its encoding bounds");
    CHECK(!editable(image, "factory.0.value"));
}

TEST(bios_voltage_constants_and_clamp) {
    const Bytes image = voltage_rom().bytes();
    const Json rel = field(image, "voltage.0.REL.value");
    CHECK_EQ(rel["current"], 1120000);
    CHECK_EQ(rel["upper_clamp_binding"]["variables"].size(), 2u);
    CHECK_EQ(rel["upper_clamp_binding"]["coefficients"].size(), 6u);

    const Bytes edited = applied(image, plan_bios_edit(image, {{"voltage.0.VMIN", 760000},
                                                               {"voltage.0.ALT.addend", 0},
                                                               {"voltage.0.REL.value", 1000000}}));
    for (const std::size_t delta : {3, 7, 11}) {
        CHECK_EQ(f32(edited, equation_at(4) + delta), 760000.0f);
        CHECK_EQ(f32(edited, equation_at(1) + delta), 0.0f);
    }
    CHECK_EQ(f32(edited, equation_at(0) + 3), 1000000.0f);
    CHECK_EQ(f32(edited, equation_at(0) + 7), 1000000.0f);
    CHECK_EQ(u32(edited, equation_at(0) + 11), 2u << 16);

    CHECK_EQ(refusal(image, {{"voltage.0.ALT.addend", 20000.5}}), "voltage constants must be whole microvolts");
    CHECK_EQ(refusal(image, {{"voltage.0.VMIN", 16777217}}),
             "voltage.0.VMIN cannot exactly represent the requested float32 value");
    CHECK_EQ(refusal(image, {{"voltage.0.REL.value", 1000000}, {"voltage.0.REL.maximum", 1100000}}),
             "conflicting overlapping selected fields");
    CHECK_EQ(refusal(image, {{"voltage.0.REL.value", 700000}}, Fault::malformed),
             "evaluated VMIN would cross the complete REL chain's lower bound");
    CHECK(!editable(image, "voltage.0.INFO_VMIN.maximum"));
}

TEST(bios_shared_voltage_equations_are_read_only) {
    const Rom rom = voltage_rom();
    const Bytes image = rom.bytes();
    CHECK(editable(image, "voltage.0.VMIN"));

    Bytes used = image;  // the unclassified equation now continues with VMIN
    put16(used, equation_at(3) + 2, 4);
    used[equation_at(3) + 24] = 0;
    put_f32(used, equation_at(3) + 3, 900000);
    CHECK(!editable(used, "voltage.0.VMIN"));
    CHECK_EQ(field(used, "voltage.0.VMIN", "referenced_by"), Json::array({3}));

    Bytes cyclic = image;
    cyclic[equation_at(0) + 2] = 1;  // REL and ALT now continue with each other
    cyclic[equation_at(0) + 24] = 0;
    CHECK(!editable(cyclic, "voltage.0.REL.value"));
    CHECK(!editable(cyclic, "voltage.0.VMIN"));
    CHECK(field(cyclic, "voltage.0.VMIN", "rel_lowest_uv").is_null());

    // A clock whose programming evaluates the equation is another user of it.
    Bytes clocks = header(8 + 23, {0x50, 8, 23, 1, 0, 0, 0, 0, 1});
    put16(clocks, 8 + 3, 4);
    const Bytes clocked = Rom(rom).add(kPointersC + 0x0C, 4, 0x7800, clocks).bytes();
    CHECK(!editable(clocked, "voltage.0.VMIN"));
    CHECK_EQ(field(clocked, "voltage.0.VMIN", "clock_referenced_by").size(), 1u);
    CHECK(editable(clocked, "voltage.0.OV.constant"));
    clocks[1] = 9;  // an unknown layout may use any equation
    CHECK(!editable(Rom(rom).add(kPointersC + 0x0C, 4, 0x7800, clocks).bytes(), "voltage.0.OV.constant"));

    const BiosImage parsed(image);
    CHECK_EQ(voltage_equation_users(parsed, kVfe, kEquations, 5), (EquationUsers{{0, {1}}}));
    CHECK(voltage_clock_roots(parsed, kEquations, 5).empty());
    check_voltage_tables(parsed);
}
