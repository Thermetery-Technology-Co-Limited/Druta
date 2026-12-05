// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "vbios_override_inventory.h"
#include "pascal_clock_fixture.h"
#include <algorithm>
#include <iostream>
#include <stdexcept>

using namespace druta::ui;
namespace {
using Bytes = std::vector<uint8_t>;
void put(Bytes& b, size_t at, std::initializer_list<uint8_t> v) { std::copy(v.begin(), v.end(), b.begin() + at); }
void word(Bytes& b, size_t at, unsigned v) {
    b.at(at) = uint8_t(v);
    b.at(at + 1) = uint8_t(v >> 8);
}
void dword(Bytes& b, size_t at, uint32_t v) {
    word(b, at, v);
    word(b, at + 2, v >> 16);
}
void check(bool valid, const char* why) {
    if (!valid)
        throw std::runtime_error(why);
}
constexpr uint16_t device = 0x1bbc;
constexpr size_t p = 0x700, cooler = 0x1000, policy = 0x1100, mapping = 0x1300, control = 0x1400, speed = 0x1500;

Bytes sample() {
    Bytes b = test::pascal_rail_clamp_fixture();
    b.resize(0x3000);
    word(b, 80, 24);
    word(b, 148, 0xec);
    dword(b, p + 0x50, 0xa00);
    put(b, 0xa00, {0x10, 11, 40, 2});
    b[0xa09] = 1;
    b[0xa33] = 1;
    for (unsigned i = 0; i < 3; ++i)
        word(b, 0xa35 + 2 * i, 85 * 32);
    dword(b, 0xc8, 0xb00);
    put(b, 0xb00, {0x40, 13, 15, 10, 3, 1, 3, 0xe8, 3});
    for (unsigned i : {0u, 2u}) {
        const size_t r = 0xb00 + 13 + i * 18;
        b[r] = 1;
        word(b, r + 3, 0xff9c);
        word(b, r + 5, 500);
    }
    dword(b, p + 0x98, 0xc00);
    put(b, 0xc00, {0x10, 7, 5, 2, 5, 2, 0, 1});
    dword(b, 0xc08, 64000);
    b[0xc16] = 1;
    dword(b, 0xc17, 1911000);
    dword(b, p + 0xa8, 0xd00);
    put(b, 0xd00, {0x10, 6, 49, 3});
    for (unsigned i = 0; i < 3; ++i) {
        const size_t r = 0xd06 + i * 49;
        b[r] = 1;
        dword(b, r + 3, 1024);
        dword(b, r + 7, 2048);
        put(b, r + 19, {uint8_t(i == 2 ? 5 : 2 * i), 2, 3});
    }
    dword(b, p + 0xac, 0xe00);
    put(b, 0xe00, {0x10, 5, 10, 1, 0, 0x81});
    dword(b, 0xe0b, 7);
    dword(b, p + 0xe8, 0xe40);
    put(b, 0xe40, {0x10, 11, 17, 2});
    b[0xe4b] = 3;
    dword(b, p + 0x58, cooler);
    put(b, cooler, {0x10, 6, 26, 2});
    put(b, cooler + 6, {1, 0, 10, 90});
    word(b, cooler + 6 + 11, 25000);
    word(b, cooler + 6 + 14, 200);
    word(b, cooler + 6 + 16, 2000);
    dword(b, p + 0x5c, policy);
    put(b, policy, {0x20, 4, 51, 8, 1, 1});
    for (unsigned i = 0; i < 3; ++i) {
        b[policy + 4 + 14 + i] = uint8_t(15 + 20 * i);
        word(b, policy + 4 + 18 + i * 4, (40 + 20 * i) * 32);
        word(b, policy + 4 + 20 + i * 4, 300 + 350 * i);
    }
    dword(b, p + 0x64, mapping);
    put(b, mapping, {0x10, 4, 5, 2, 1});
    dword(b, p + 0xdc, control);
    put(b, control, {0x10, 4, 13, 2, 1});
    b[control + 9] = 0x31;
    dword(b, p + 0xe0, speed);
    put(b, speed, {0x10, 4, 6, 2, 1});
    word(b, speed + 6, 500);
    return b;
}
void insert_archive(Bytes& b) {
    b.resize(0x6000);
    for (const unsigned start : {0x3000u, 0x4000u}) {
        const unsigned header = start + 0x700;
        put(b, start, {0x55, 0xaa});
        word(b, start + 24, 0x700);
        put(b, header, {'P', 'C', 'I', 'R'});
        word(b, header + 4, 0x10de);
        word(b, header + 6, device);
        word(b, header + 10, 24);
        word(b, header + 16, start == 0x3000 ? 8 : 16);
        b[header + 20] = start == 0x3000 ? 3 : 0xe0;
    }
    constexpr size_t dir = 0x4200, base = dir + 16 + 60 * 3;
    dword(b, dir, 3);
    dword(b, dir + 4, 16);
    dword(b, dir + 8, 3);
    dword(b, dir + 12, device);
    dword(b, dir + 16, 0xfb);
    dword(b, dir + 24, 8);
    dword(b, dir + 76, 0xbe);
    dword(b, dir + 80, 0x4700 - base);
    dword(b, dir + 84, 24);
    dword(b, dir + 136, 0x8e);
    dword(b, dir + 140, 0x5000 - base);
    dword(b, dir + 144, 47);
    dword(b, p + 0xe8, 0x4000);
    put(b, 0x5000, {0x10, 11, 18, 2});
    b[0x500b] = 7;
    b[0x501d] = 8;
}
const VbiosOverrideFamily& find(const VbiosOverrideInventory& inv, const std::string& name) {
    for (const auto& family : inv.families)
        if (family.name == name)
            return family;
    throw std::runtime_error("Missing family " + name);
}
void expect(const VbiosOverrideInventory& inv, const char* family, const char* text) {
    const auto& row = find(inv, family);
    if (!row.identified || row.observation.find(text) == std::string::npos)
        throw std::runtime_error(row.name + " returned " + row.observation);
}
} // namespace

int main() {
    try {
        const auto pascal = test::pascal_rail_clamp_fixture();
        expect(inspect_vbios_override_inventory(pascal, device, 4), "P-state clock overrides", "XBAR ratio 95%");
        check(!find(inspect_vbios_override_inventory(pascal, device, 7), "P-state clock overrides").identified,
              "A ROM from a different architecture cannot qualify a P-state layout");
        auto b = sample();
        const auto original = b;
        auto r = inspect_vbios_override_inventory(b, device);
        check(r.error.empty() && b == original, "Valid inventory must preserve the entire ROM");
        expect(r, "Operating temperature", "85 C in policy 1");
        expect(r, "Clock offset ranges", "GPC -100..500 MHz");
        expect(r, "Factory clocks", "Boost clock 1911 MHz");
        expect(r, "Performance controllers", "3 utilization controllers");
        expect(r, "Fan channels and curves", "10..90%, 200..2000 RPM, PWM 25000 Hz");
        expect(r, "Idle power / DIFR", "1 of 2");
        expect(r, "Voltage rails", "3 absolute REL/ALT bounds");
        check(!find(r, "Idle power / MS").identified && !find(r, "Idle power / MS").observation.empty(),
              "A missing low-power table has its own reason");
        put(b, 0xb00, {0x10,7,9,9,2,0xe8,3});
        std::fill_n(b.begin()+0xb07, 81, uint8_t{0});
        put(b, 0xb07, {1,12,12,0x70,0xfe,0x60,9,0x11,0});
        put(b, 0xb10, {2,25,25,0,0,0,0,0x22,0});
        dword(b, p+0x80, 0x1600);
        put(b, 0x1600, {0x10,8,4,2,0,0,0,0,0xf1,0xff,0xff,0xff,0xe0});
        dword(b, p+0x84, 0x1620);
        put(b, 0x1620, {0x10,7,8,1,0,0,0,0xed});
        put(b, 0xa00,{0x10,6,28,3,2,0xff,1,0,0xc0,11,0xc0,11,0xc0,11});
        b[0xa06+28]=0;
        put(b,0xa06+2*28,{1,0,0x80,10,0x20,8,0xa0,11});
        put(b,cooler,{0x10,4,26,1,2,0,20,100});
        put(b,policy,{0x10,5,53,1,0,1});
        put(b,policy+5+17,{30,61,96});
        put(b,policy+5+21,{0x40,5,0x4c,4,0x80,10,0x14,10,0x80,11,0xc0,0x12});
        const auto gp = inspect_vbios_override_inventory(b,device,4);
        expect(gp,"Clock offset ranges","GPC -400..2400 MHz");
        check(find(gp,"Clock offset ranges").observation.find("XBAR")==std::string::npos,
              "Slave clock rows do not contain master offset bounds");
        expect(gp,"Idle power / GR PG","1 of 2");
        expect(gp,"Idle power / MS","1 of 1");
        expect(gp,"Operating temperature","94/94/94 C");
        expect(gp,"Operating temperature","policy 2 thresholds 84/65/93 C");
        expect(gp,"Operating temperature","acoustic policy 2, maximum operating not selected in firmware");
        put(b,0xa04,{0xff,2});
        expect(inspect_vbios_override_inventory(b,device,4),"Operating temperature",
               "acoustic not selected in firmware, maximum operating policy 2");
        put(b,0xa04,{1,3});
        expect(inspect_vbios_override_inventory(b,device,4),"Operating temperature",
               "acoustic policy 1 (unresolved), maximum operating policy 3 (unresolved)");
        expect(gp,"Fan channels and curves","42 C/30%/1100 RPM");
        b=original;
        b[cooler+5]=1;
        std::copy_n(b.begin()+cooler+6,26,b.begin()+cooler+32);
        b[policy+5]=0;
        std::copy_n(b.begin()+policy+4,51,b.begin()+policy+55);
        put(b, mapping+9,{1,1});
        put(b, control+4+5,{13,0,0,0,1,0,0,0});
        put(b, control+17,{1,0,1,0,0,14,0,0,0,1,0,0,0});
        put(b, speed+10,{1,1,0xf4,1});
        constexpr size_t thermal_channels = 0x2300;
        dword(b, p+0x48, thermal_channels);
        put(b, thermal_channels, {0x10,9,5,32,0,1,0xff,9,0xff});
        for (const size_t index : {0,1,9}) b[thermal_channels+9+5*index] = 1;
        for (const size_t i : {2,3}) {
            const size_t row = policy+4+i*51;
            std::copy_n(b.begin()+policy+4,51,b.begin()+row);
            b[row+1] = i == 2 ? 1 : 9;
            word(b,row+20,0);
            word(b,row+28,3000);
        }
        const auto ampere_fans = inspect_vbios_override_inventory(b,device,7);
        expect(ampere_fans,"Fan channels and curves","4 fan curves (2 direct, 2 shared policy inputs)");
        expect(ampere_fans,"Fan channels and curves","policy 2, control rows 0 1, thermal channel 1 (GPU maximum primary)");
        expect(ampere_fans,"Fan channels and curves","policy 3, control rows 0 1, thermal channel 9 (memory primary): 40 C/15%/0 RPM");
        const auto valid_fans = b;
        auto partial_fan = [&](size_t offset, uint8_t value, const char* evidence) {
            b[offset] = value;
            const auto partial = inspect_vbios_override_inventory(b,device,7);
            expect(partial,"Fan channels and curves","2 direct");
            expect(partial,"Fan channels and curves",evidence);
            b=valid_fans;
        };
        partial_fan(policy+4+2*51,0,"control rows 0 1, unresolved policy class");
        partial_fan(policy+4+2*51+1,255,"thermal channel 255 (unresolved)");
        partial_fan(thermal_channels+9+5*9,0,"thermal channel 9 (unresolved)");
        partial_fan(policy+4+2*51+16,101,"unresolved curve points");
        partial_fan(policy+4+2*51+29,255,"unresolved curve points");
        dword(b,p+0x48,0);
        expect(inspect_vbios_override_inventory(b,device,7),"Fan channels and curves","thermal channel 1 (unresolved)");
        b=valid_fans;
        b[thermal_channels+7]=6;
        b[thermal_channels+9+5*6]=1;
        b[policy+4+3*51+1]=6;
        expect(inspect_vbios_override_inventory(b,device,7),"Fan channels and curves","thermal channel 6 (memory primary)");
        b=valid_fans;
        b[control+4+6]=1;
        check(!find(inspect_vbios_override_inventory(b,device,7),"Fan channels and curves").identified,
              "GA102 rejects masks referencing nonexistent policy rows");
        b=valid_fans;
        b[control+17+5]=12;
        check(!find(inspect_vbios_override_inventory(b,device,7),"Fan channels and curves").identified,
              "GA102 rejects mismatched direct fan routing");
        b=original;
        // GA102 layout and first domain from the matched 94.02.a0.00.a7 capture.
        put(b, 0xb00, {0x40,12,13,10,3,1,3,0xe8,3});
        put(b, 0xb0c, {1,12,12,0x18,0xfc,0x40,0x1f,0x13,0,0xff,0xff,15,0,1,12,12});
        b[0xa01] = 10;
        b[0xa09] = 0xff;
        dword(b,p,0x2000);
        put(b,0x2000,{0x60,10,5,2,6,10,0,7,0,1});
        b[0x200a]=0xff;
        const size_t state=0x200a+65;
        b[state]=15;
        word(b,state+5,420);
        dword(b,state+7,210u|(2100u<<14));
        auto ga = inspect_vbios_override_inventory(b, device, 7);
        expect(ga,"P-state clock overrides","P0 GPC 210/420/2100");
        b[0x200a]=15;
        check(!find(inspect_vbios_override_inventory(b,device,7),"P-state clock overrides").identified,
              "Duplicate P-state levels cannot identify the table");
        b[0x200a]=0xff;
        expect(ga, "Clock offset ranges", "GPC -1000..8000 MHz");
        check(!find(ga, "Operating temperature").identified &&
              find(ga, "Operating temperature").observation.find("no maximum operating policy") != std::string::npos,
              "GA102 thermal table explicitly omits the maximum operating policy");
        dword(b, p + 0x68, 0x1600);
        dword(b, p + 0x20, 0x1700);
        put(b, 0x1600, {0x20,5,17,1,0});
        b[0x1609] = 2;
        b[0x160a] = 3;
        put(b, 0x1700, {0x30,9,25,50,24,4});
        ga = inspect_vbios_override_inventory(b, device, 7);
        expect(ga, "Voltage rails", "REL equation 2, ALT equation 3 in 4 stored equations");
        constexpr size_t rel=0x1700+9+25*50+24*2, alt=rel+24;
        for (size_t eq : {rel,alt}) {
            put(b,eq,{1,11,0xff});
            b[eq+23]=2;
            for (unsigned off : {3u,7u,11u}) dword(b,eq+off,eq==rel ? 0x4983fd10 : 0x49864700);
        }
        auto rails = [&]{ return find(inspect_vbios_override_inventory(b,device,7),"Voltage rails").observation; };
        check(rails().find("REL 1081250 uV stored constant, ALT 1100000 uV stored constant")!=std::string::npos,
              "Terminal absolute equations recover the two stored microvolt constants");
        const auto constants=b;
        b[0x160b]=1;
        constexpr size_t ov=rel-24;
        std::copy_n(b.begin()+alt,24,b.begin()+ov);
        b[ov+1]=10;
        check(rails().find("OV equation 1, OV 1100000 uV stored constant")!=std::string::npos,
              "GA102 rail +6 resolves its independent terminal absolute OV equation");
        b[ov+2]=2;
        check(rails().find("OV equation 1, OV unevaluated")!=std::string::npos,"Nonterminal OV stays unevaluated");
        b[0x160b]=0xff;
        check(rails().find("OV selector absent")!=std::string::npos,"Absent OV keeps independent roles");
        b[0x160b]=4;
        check(rails().find("OV selector outside equation table")!=std::string::npos,"Invalid OV keeps independent roles");
        b=constants;
        for (auto change : std::vector<std::pair<unsigned,uint32_t>>{
                 {3,0x7fc00000}, {7,0x49864700}, {11,0x7f800000}, {15,0x3f800000}, {19,0x7fc00000}}) {
            dword(b,rel+change.first,change.second);
            check(rails().find("REL unevaluated, ALT 1100000")!=std::string::npos,
                  "Nonfinite, conflicting or nonconstant REL keeps the independent ALT");
            b=constants;
        }
        for (uint32_t value : {0x4f000000u,0xbf800000u}) {
            for (unsigned off : {3u,7u,11u}) dword(b,rel+off,value);
            check(rails().find("REL unevaluated")!=std::string::npos,"Out-of-range constant omitted");
            b=constants;
        }
        for (auto change : std::vector<std::pair<unsigned,uint8_t>>{{0,2},{1,50},{2,3},{23,4}}) {
            b[rel+change.first]=change.second;
            check(rails().find("REL unevaluated")!=std::string::npos,"Unknown unit, type, variable or link omitted");
            b=constants;
        }
        b[0x160a] = 4;
        check(!find(inspect_vbios_override_inventory(b, device, 7), "Voltage rails").identified,
              "Ampere requires both selectors to reference bounded equation rows");
        b[0xb0c + 14] = 0;
        ga = inspect_vbios_override_inventory(b, device, 7);
        check(find(ga, "Clock offset ranges").observation.find("GPC ") == std::string::npos,
              "An unpaired rail subentry cannot qualify a domain");
        b = original;
        b[0xa00] = 0x21;
        const auto unsupported = inspect_vbios_override_inventory(b, device);
        check(!find(unsupported, "Operating temperature").identified &&
              find(unsupported, "Operating temperature").observation.find("21 0b 28 02") != std::string::npos,
              "Unsupported table reports bounded raw header");
        b[0xa00] = 0x10;
        b[0xa03] = 0;
        const auto empty = inspect_vbios_override_inventory(b, device);
        check(!find(empty, "Operating temperature").identified &&
              find(empty, "Operating temperature").observation.find("zero entries") != std::string::npos,
              "Empty recognized table has a distinct diagnostic");
        b = original;
        b[mapping + 5] = 1;
        b[0xa35] = 3;
        b[0xb00] = 0;
        r = inspect_vbios_override_inventory(b, device);
        for (const auto* key :
             {"Fan channels and curves", "Operating temperature", "Clock offset ranges", "Factory clocks"})
            check(!find(r, key).identified, "Corrupt range, fan route or thermal triplet cannot qualify a field");
        expect(r, "Performance controllers", "3 utilization");
        expect(r, "Voltage rails", "3 absolute");
        check(!inspect_vbios_override_inventory(original, 0xaabb).error.empty(),
              "ROM from another adapter rejected");
        check(!inspect_vbios_override_inventory(original, 0x12340000u | device).error.empty(),
              "An unnormalized device ID must not be truncated into a match");
        b = original; b[cooler + 9] = 101;
        check(!find(inspect_vbios_override_inventory(b,device), "Fan channels and curves").identified,
              "Fan duty outside 0..100 cannot identify the fan limits");
        b = original; word(b, cooler + 22, 60000);
        check(!find(inspect_vbios_override_inventory(b,device), "Fan channels and curves").identified,
              "Unsupported RPM encoding cannot qualify a fan channel");
        b = original;
        dword(b, p + 0xdc, 0x2ffb);
        dword(b, 0xe0b, 0x17);
        r = inspect_vbios_override_inventory(b, device);
        check(!find(r, "Fan channels and curves").identified && !find(r, "Performance controllers").identified,
              "Truncated fan table and out-of-bounds policy members stay unavailable");
        expect(r, "Operating temperature", "85 C");
        b = original;
        insert_archive(b);
        r = inspect_vbios_override_inventory(b, device);
        expect(r, "Idle power / DIFR", "DFPR 1, SW_ASR 1, CG 0");
        dword(b, 0x4200 + 136, 0x8f);
        r = inspect_vbios_override_inventory(b, device);
        check(!find(r, "Idle power / DIFR").identified, "Wrong object ID cannot identify DIFR flags");
        std::cout << "VBIOS inventory fixtures passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
