// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// Read-only port of the bounded field descriptions in src/druta/vbios_fields.py.
// Format research adapted there from NVIDIA VBIOS Vix Editor (panchovix, GPL-3.0-or-later).
#include "vbios_override_inventory.h"
#include "pascal_clock_table.h"
#include "vbios_rail_clamps.h"
#include "vbios_rom_reader.h"
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>

namespace druta::ui {
namespace {
struct Table {
    size_t at, header, stride, count;
    size_t row(size_t i) const { return at + header + stride * i; }
};

struct IdleTable {
    const char* name;
    uint32_t pointer, owner;
    uint8_t header, stride;
};
constexpr IdleTable archive_idle[] = {
    {"GR PG", 0x80, 0x39, 10, 5}, {"MS", 0x84, 0x3a, 7, 16},     {"GR RG", 0xd4, 0x7e, 12, 1},
    {"DIFR", 0xe8, 0x8e, 11, 18}, {"NVDEC", 0x11c, 0xb4, 10, 2}, {"NVENC", 0x120, 0xb5, 10, 2},
    {"OFA", 0x124, 0xb6, 10, 2},  {"NVJPG", 0x128, 0xb7, 10, 2},
};
constexpr IdleTable legacy_idle[] = {
    {"GR PG", 0x80, 0, 10, 5},
    {"MS", 0x84, 0, 7, 15},
    {"GR RG", 0xd4, 0, 9, 1},
    {"DIFR", 0xe8, 0, 11, 17},
};

class InventoryReader : public VbiosRomReader {
  public:
    explicit InventoryReader(const std::vector<uint8_t>& image) : VbiosRomReader(image) {}

    std::string read_ampere_voltage(uint32_t device, uint32_t architecture) {
        read_directory();
        require(device && image_regions.front().device == device, "ROM PCI device differs from the selected GPU");
        return ampere_voltage(architecture);
    }

    VbiosOverrideInventory read(uint32_t device, uint32_t architecture) {
        read_directory();
        require(device && image_regions.front().device == device, "ROM PCI device differs from the selected GPU");
        VbiosOverrideInventory inventory;
        auto add = [&](std::string name, auto inspect) {
            try {
                inventory.families.push_back({name, inspect(), true});
            } catch (const std::runtime_error& error) {
                inventory.families.push_back({name, error.what(), false});
            }
        };
        add("Clock offset ranges", [&] { return clocks(architecture); });
        add("P-state clock overrides", [&] {
            if (architecture == 7 && !archive()) {
                const auto at = pointer('P', 0);
                own(at, 6);
                if (byte(at) == 0x60)
                    return ampere_pstates(at);
            }
            require(clock_override_architecture(architecture), "No P-state clock override decoder for this architecture");
            const auto parsed = inspect_pascal_clocks(b, architecture);
            if (!parsed.ok) throw std::runtime_error(parsed.message);
            require(parsed.device_id == device, "Clock table belongs to a different device");
            std::set<int> states;
            std::ostringstream ratios;
            for (const auto& field : parsed.fields) {
                if (field.pstate >= 0) states.insert(field.pstate);
                else if (field.domain == PascalClockDomain::xbar || field.domain == PascalClockDomain::sys)
                    ratios << ". " << (field.domain == PascalClockDomain::xbar ? "XBAR" : "SYS / Video") << " ratio " << field.current << "%";
            }
            require(!parsed.fields.empty(), "No identified P-state clock fields");
            return std::to_string(parsed.fields.size()) + " clock fields across " + std::to_string(states.size()) +
                " P-states" + ratios.str();
        });
        add("Factory clocks", [&] { return factory(architecture); });
        add("Operating temperature", [&] { return thermal(architecture); });
        add("Fan channels and curves", [&] { return fans(architecture); });
        add("Performance controllers", [&] { return perf(architecture); });
        auto idle_family = [&](const IdleTable& table) {
            add(std::string("Idle power / ") + table.name, [&] { return idle(table); });
        };
        if (archive())
            for (const auto& table : archive_idle)
                idle_family(table);
        else if (architecture == 4) {
            // NVIDIA nvgpu lpwr.c and bios.h, 1x GR and MS tables.
            for (const auto& d : legacy_idle) {
                add(std::string("Idle power / ") + d.name, [&] {
                    if (d.pointer == 0x80 && byte(pointer('P', d.pointer)+2) == 4)
                        return idle({"GR PG", 0x80, 0, 8, 4});
                    if (d.pointer == 0x84 && byte(pointer('P', d.pointer)+2) == 8)
                        return idle({"MS", 0x84, 0, 7, 8});
                    return idle(d);
                });
            }
        } else
            for (const auto& table : legacy_idle)
                idle_family(table);
        add("Voltage rails", [&] { return voltage(device, architecture); });
        return inventory;
    }

  private:
    std::set<std::string> clock_domains;
    bool archive() const { return !object_regions.empty(); }
    Table table(uint32_t ptr, uint32_t owner, uint8_t version, std::initializer_list<uint8_t> headers,
                uint8_t stride) const {
        const auto at = pointer('P', ptr);
        const uint8_t header = byte(at + 1), count = byte(at + 3);
        own(at, 4, owner);
        if (byte(at) != version || std::find(headers.begin(), headers.end(), header) == headers.end() ||
            byte(at + 2) != stride)
            throw std::runtime_error("Unsupported table header (hex): " + header_bytes(at, 4));
        require(count, "Recognized table header with zero entries");
        own(at, header + size_t(stride) * count, owner);
        return {at, header, stride, count};
    }
    std::string clocks(uint32_t architecture) {
        const size_t at = pointer('C', 8);
        own(at, 9, 3);
        if (architecture == 4 && !archive() && byte(at) == 0x10 && byte(at+1) == 7 &&
            byte(at+2) == 9 && byte(at+3) == 9 && byte(at+4) == 2) {
            const Table t{at,7,9,9};
            own(at, t.header + t.stride*t.count, 3);
            constexpr const char* names[] = {"GPC","XBAR","DRAM","SYS","HUB","VID","PWR","DISP","PCIEGEN"};
            std::ostringstream out;
            for (size_t i=0; i<t.count; ++i) {
                const auto row=t.row(i);
                if ((byte(row) & 31) != 1 || byte(row+1) > byte(row+2)) continue;
                const int low=static_cast<int16_t>(u16(row+3)), high=static_cast<int16_t>(u16(row+5));
                if (low > high) continue;
                if (!clock_domains.empty()) out << ", ";
                clock_domains.insert(names[i]);
                out << names[i] << ' ' << low << ".." << high << " MHz";
            }
            require(!clock_domains.empty(), "No Pascal master domain with ordered stored offset bounds");
            return out.str();
        }
        constexpr std::array<uint8_t, 9> v40 = {0x40, 13, 15, 10, 3, 1, 3, 0xe8, 3};
        const bool v50 = byte(at) == 0x50 && byte(at + 1) == 13 && byte(at + 2) == 15 && byte(at + 3) == 9 &&
                         byte(at + 4) == 3 && (byte(at + 5) == 1 || byte(at + 5) == 2);
        constexpr std::array<uint8_t, 9> ga102 = {0x40, 12, 13, 10, 3, 1, 3, 0xe8, 3};
        const bool ampere = architecture == 7 && !archive() && std::equal(ga102.begin(), ga102.end(), b.begin() + at);
        if (!ampere && !v50 && !std::equal(v40.begin(), v40.end(), b.begin() + at))
            throw std::runtime_error("Unsupported clock-range header (hex): " + header_bytes(at, 9));
        const Table t{at, byte(at + 1), byte(at + 2) + 3u * byte(at + 5), byte(at + 3)};
        own(at, t.header + t.stride * t.count, 3);
        constexpr const char* modern[] = {"GPC",      "XBAR",     "DRAM",     "SYS",     "VID",
                                          "domain 5", "domain 6", "domain 7", "domain 8"};
        constexpr const char* v40_names[] = {"GPC", "XBAR", "DRAM", "SYS",     "HUB",
                                          "VID", "PWR",  "DISP", "PCIEGEN", "HOST"};
        constexpr uint16_t descriptors[] = {0x43, 0x84, 0x182, 0xc5, 0x106, 0x147, 8, 0x200, 0x1c1};
        std::ostringstream out;
        for (size_t i = 0; i < t.count; ++i) {
            const size_t row = t.row(i);
            const auto descriptor = u16(row + 9);
            const bool recognized =
                v50 ? byte(row) == 2 && (descriptor == descriptors[i] || (i == 2 && descriptor == 0x1182))
                    : byte(row) == 1;
            const int low = static_cast<int16_t>(u16(row + 3)), high = static_cast<int16_t>(u16(row + 5));
            if (ampere) {
                // GV HAL domain order. Fixed PWR has no offset range.
                constexpr uint8_t ordering[] = {0x13,0x24,0x62,0x35,0x71,0x46,0xff,0x80,0x08,0x57};
                constexpr uint8_t rail[] = {1,1,1,2,2,2,0,1,2,2};
                if (byte(row) != 1 || !rail[i] || byte(row + 7) != ordering[i] ||
                    byte(row + 8) > (i == 2 ? 1 : 0) || descriptor != 0xffff ||
                    byte(row + 13) != rail[i] || (rail[i] == 1 && u16(row + 14) != u16(row + 1)))
                    continue;
            }
            if (!recognized || low > high)
                continue;
            const char* name = v50 ? modern[i] : v40_names[i];
            if (!clock_domains.empty())
                out << ", ";
            clock_domains.insert(name);
            out << name << ' ' << low << ".." << high << " MHz";
        }
        require(!clock_domains.empty(), "No identified domain with ordered offset bounds");
        return out.str();
    }
    std::string ampere_pstates(size_t at) const {
        // NVIDIA nvgpu parse_pstate_entry_6x: nominal u14 and packed min/max u14.
        const size_t count = byte(at+3);
        require(byte(at+1) == 10 && byte(at+2) == 5 && count && count <= 32 &&
                byte(at+4) == 6 && byte(at+5) == 10, "Unsupported Ampere performance table dimensions");
        const Table t{at, 10, 5 + 6*10, count};
        own(at, t.header + t.stride*t.count);
        // Domain indices come from the matching GV HAL clock-domain table.
        const auto domains = pointer('C',8);
        own(domains, 9);
        constexpr uint8_t layout[] = {0x40,12,13,10,3,1,3,0xe8,3};
        require(std::equal(std::begin(layout), std::end(layout), b.begin()+domains),
                "No matched GA102 clock-domain table for P-state tuples");
        constexpr const char* names[] = {"GPC","XBAR","DRAM","SYS","HUB","VID","PWR","DISP","PCIEGEN","HOST"};
        std::ostringstream out;
        std::set<unsigned> states;
        bool any=false;
        for (size_t i=0; i<t.count; ++i) {
            const auto row=t.row(i);
            const unsigned level=byte(row);
            if (level == 0xff) continue;
            require(level <= 15 && states.insert(15-level).second, "Invalid or duplicate Ampere P-state level");
            for (unsigned j=0; j<10; ++j) {
                if (j == 8 || !clock_domains.count(names[j])) continue;
                const auto field=row+5+6*j;
                const unsigned nominal=u16(field)&0x3fff, packed=u32(field+2);
                const unsigned minimum=packed&0x3fff, maximum=(packed>>14)&0x3fff;
                if (!nominal || minimum > nominal || nominal > maximum) continue;
                if (any) out << ", ";
                out << 'P' << 15-level << ' ' << names[j] << ' ' << minimum << '/' << nominal << '/' << maximum;
                any=true;
            }
        }
        require(any,"No bounded P-state clock tuples for identified domains");
        return "Stored minimum/nominal/maximum MHz: " + out.str();
    }
    std::string factory(uint32_t architecture) const {
        const size_t at = pointer('P', 0x98);
        if (architecture == 4 && !archive() && byte(at+1) == 6) {
            own(at, 26, 0x26);
            constexpr uint8_t pascal[] = {0x10,6,5,2,5,2};
            if (std::equal(std::begin(pascal), std::end(pascal), b.begin()+at) &&
                std::all_of(b.begin()+at+6, b.begin()+at+26, [](uint8_t v){return v == 0;}))
                throw std::runtime_error("Factory table present; all four 5-byte records are zero, domain meanings unverified");
        }
        own(at, 27, 0x26);
        constexpr uint8_t header[] = {0x10, 7, 5, 2, 5, 2};
        require(std::equal(std::begin(header), std::end(header), b.begin() + at) && byte(at + 6) <= 1,
                "Unrecognized factory clock layout");
        constexpr const char* names[] = {"GPC offset", "Memory offset", "Base clock", "Boost clock"};
        std::ostringstream out;
        require(!clock_domains.empty(), "Factory clock header recognized, clock-domain mapping unavailable");
        unsigned identified = 0;
        for (unsigned i = 0; i < 4; ++i) {
            const size_t row = at + 7 + i * 5;
            const uint8_t flag = byte(row);
            if (flag > 1 || !clock_domains.count(i == 1 ? "DRAM" : "GPC"))
                continue;
            const int64_t raw = u32(row + 1);
            const int64_t khz = !flag ? 0 : i < 2 ? static_cast<int32_t>(raw) : raw;
            if (khz % 1000 || (i >= 2 && flag && (khz < 1000 || khz > 65535000)))
                continue;
            if (identified++)
                out << ", ";
            out << names[i] << ' ';
            if (flag)
                out << khz / 1000 << " MHz";
            else
                out << "disabled";
        }
        require(identified, "No factory record with a known domain, enable flag and whole-MHz encoding");
        return out.str();
    }
    std::string thermal(uint32_t architecture) const {
        if (architecture == 4 && !archive() && byte(pointer('P', 0x50)+1) == 6) {
            const auto t=table(0x50, 0x1b, 0x10, {6}, 28);
            require(t.count <= 16, "Pascal thermal policy count exceeds the supported mask");
            std::ostringstream out;
            unsigned rows=0;
            for (size_t i=0; i<t.count; ++i) {
                const auto r=t.row(i);
                if (byte(r) != 1) continue;
                if (rows++) out << ", ";
                out << "policy " << i << " thresholds " << u16(r+2)/32.0 << "/" <<
                    u16(r+4)/32.0 << "/" << u16(r+6)/32.0 << " C";
            }
            require(rows, "Pascal thermal table contains no mode-1 policy");
            // The six-byte v0x10 header names the acoustic and primary GPU_MAX
            // rows. The secondary GPU_MAX index first appears in a longer header.
            auto describe_selector = [&](const char* role, uint8_t index) {
                out << ", " << role;
                if (index == 0xff) {
                    out << " not selected in firmware";
                } else {
                    out << " policy " << unsigned(index);
                    if (index >= t.count || byte(t.row(index)) != 1)
                        out << " (unresolved)";
                }
            };
            describe_selector("acoustic", byte(t.at + 4));
            describe_selector("maximum operating", byte(t.at + 5));
            return out.str();
        }
        const auto t = archive() ? table(0x50, 0x1b, 0x20, {12, 22}, 48) : table(0x50, 0x1b, 0x10, {11, uint8_t(architecture == 7 ? 10 : 11)}, 40);
        const size_t i = archive() ? 0 : byte(t.at + 9);
        if (!archive() && i == 0xff)
            throw std::runtime_error("Thermal table present, no maximum operating policy selected");
        require(i < t.count, "Operating policy index is outside the table");
        const size_t row = t.row(i);
        const int q5 = static_cast<int16_t>(u16(row + 2));
        require(byte(row) == 1 && (!archive() || byte(row + 1) == 1) && q5 > 0 && q5 == u16(row + 4) &&
                    q5 == u16(row + 6),
                "Operating policy type, channel or three thresholds disagree");
        std::ostringstream out;
        out << q5 / 32.0 << " C in policy " << i << " (three matching thresholds)";
        return out.str();
    }
    std::string fans(uint32_t architecture) const {
        if (architecture == 4 && !archive() && byte(pointer('P', 0x58)+1) == 4) {
            const auto c=table(0x58, 0x1d, 0x10, {4}, 26);
            const auto p=table(0x5c, 0x1e, 0x10, {5}, 53);
            require(c.count == 1 && p.count == 1, "Unsupported Pascal fan channel count");
            const auto cooler=c.row(0), curve=p.row(0);
            const unsigned min=byte(cooler+2), max=byte(cooler+3);
            require(min < max && max <= 100 && byte(curve) == 1, "Invalid Pascal fan duty bounds or policy type");
            std::ostringstream out;
            out << "Fan 0 duty " << min << ".." << max << "%; stored policy 0";
            for (unsigned j=0; j<3; ++j) {
                const unsigned duty=byte(curve+17+j), temp=u16(curve+21+j*4), rpm=u16(curve+23+j*4);
                require(duty >= min && duty <= max && temp <= 110*32 &&
                    (!j || (u16(curve+17+j*4) < temp && u16(curve+19+j*4) <= rpm &&
                            byte(curve+16+j) <= duty)), "Invalid Pascal fan curve");
                out << (j ? ", " : " ") << temp/32.0 << " C/" << duty << "%/" << rpm << " RPM";
            }
            return out.str();
        }
        const bool modern = archive();
        const auto c = table(0x58, 0x1d, 0x10, {uint8_t(modern ? 9 : 6)}, 26);
        const auto p = table(0x5c, 0x1e, 0x20, {4}, 51);
        const auto m = table(0x64, 0x20, 0x10, {4}, 5);
        const auto ctl = table(0xdc, 0x80, 0x10, {4}, 13);
        const auto s = table(0xe0, 0x83, 0x10, {4}, 6);
        require(c.count == (modern ? 4u : 2u) && p.count == (modern ? 11u : 8u) && m.count == c.count &&
                    ctl.count == c.count && s.count == c.count,
                "Fan table channel counts disagree");
        // The GA102 control table names policy rows in its first 32-bit mask.
        const bool ga102 = architecture == 7 && !modern && byte(c.at+4) == 0 && byte(c.at+5) == 1 &&
            u32(ctl.row(0)+5) == 0x0d && u32(ctl.row(1)+5) == 0x0e &&
            u32(ctl.row(0)+9) == 1 && u32(ctl.row(1)+9) == 1;
        std::vector<size_t> active;
        for (size_t i = 0; i < c.count; ++i) {
            const size_t cooler = c.row(i);
            const bool enabled = byte(cooler) != 0;
            for (size_t other : {p.row(i), m.row(i), ctl.row(i), s.row(i)})
                require((byte(other) != 0) == enabled, "Fan enable state differs across related tables");
            if (!enabled)
                continue;
            const unsigned mask = ga102 ? 0x0cu : 0x30u;
            require(byte(p.row(i) + 1) == (ga102 ? 0 : 1) && byte(m.row(i) + 1) == i && byte(ctl.row(i) + 2) == i &&
                        byte(ctl.row(i) + 5) == (mask | 1u << i) && byte(s.row(i) + 1) == i,
                    "Fan route differs across related tables");
            const auto min = u16(cooler + 14), max = u16(cooler + 16), speed = u16(s.row(i) + 2);
            require(min < max && max <= 32767 && min <= speed && speed <= max &&
                        byte(cooler + 2) < byte(cooler + 3) && byte(cooler + 3) <= 100,
                    "Fan speed or duty limits disagree with the linked channel");
            active.push_back(i);
        }
        require(!active.empty(), "No active GPU-driven fan channel");
        if (ga102)
            require(active.size() == 2, "GA102 fan channel list and enabled channels disagree");
        unsigned curves = 0;
        unsigned shared_curves = 0;
        std::ostringstream shared;
        Table thermal_channels{};
        if (ga102) {
            try {
                thermal_channels = table(0x48, 0, 0x10, {9}, 5);
            } catch (const std::runtime_error&) {
                // Fan control membership and direct curves are independent of thermal metadata.
            }
        }
        for (size_t i = 0; i < p.count; ++i) {
            const size_t row = p.row(i);
            const bool shared_input = ga102 && i >= c.count;
            if (shared_input) {
                std::ostringstream members;
                for (const size_t index : active)
                    if (u32(ctl.row(index) + 5) & (1u << i)) members << ' ' << index;
                if (members.str().empty()) {
                    if (byte(row)) shared << ". Policy " << i << " has no first-mask membership";
                    continue;
                }
                shared << ". Stored shared policy " << i << ", control rows" << members.str();
                if (byte(row) != 1) {
                    shared << ", unresolved policy class";
                    continue;
                }
                const unsigned selector = byte(row+1);
                shared << ", thermal channel " << selector;
                if (selector >= thermal_channels.count || byte(thermal_channels.row(selector)) != 1) {
                    shared << " (unresolved)";
                } else {
                    constexpr std::array<const char*,5> roles = {"GPU average primary","GPU maximum primary",
                        "board primary","memory primary","power supply primary"};
                    for (size_t role=0; role<roles.size(); ++role)
                        if (byte(thermal_channels.at+4+role) == selector) shared << " (" << roles[role] << ")";
                }
            }
            if (!byte(row))
                continue;
            std::ostringstream points;
            bool valid_points = true;
            for (size_t j = 0; j < 3; ++j) {
                const uint16_t temp = u16(row + 18 + j * 4), rpm = u16(row + 20 + j * 4);
                const uint8_t duty = byte(row + 14 + j);
                const bool ordered = temp <= 110 * 32 &&
                            (!j || (u16(row + 18 + (j - 1) * 4) < temp && u16(row + 20 + (j - 1) * 4) <= rpm &&
                                    byte(row + 14 + j - 1) <= duty));
                if (shared_input) {
                    valid_points = valid_points && ordered && duty <= 100 && rpm <= 32767;
                    points << (j ? ", " : ": ") << temp / 32.0 << " C/" << unsigned(duty) << "%/" << rpm << " RPM";
                    continue;
                }
                require(ordered, "Fan curve points violate their order or temperature bounds");
                for (auto index : active) {
                    if (i < c.count && i != index)
                        continue;
                    const auto cooler = c.row(index);
                    require(byte(cooler + 2) <= duty && duty <= byte(cooler + 3) && u16(cooler + 14) <= rpm &&
                                rpm <= u16(cooler + 16),
                            "Fan curve exceeds its linked channel limits");
                }
            }
            if (shared_input) {
                shared << (valid_points ? points.str() : ", unresolved curve points");
                if (valid_points) ++shared_curves;
            }
            if (valid_points) ++curves;
        }
        std::ostringstream out;
        out << active.size() << (active.size() == 1 ? " linked channel, " : " linked channels, ") << curves
            << (curves == 1 ? " fan curve" : " fan curves");
        if (ga102) out << " (" << active.size() << " direct, " << shared_curves << " shared policy inputs)";
        for (const size_t i : active) {
            const size_t cooler = c.row(i);
            out << ". Fan " << i << " duty " << unsigned(byte(cooler + 2)) << ".." << unsigned(byte(cooler + 3))
                << "%, " << u16(cooler + 14) << ".." << u16(cooler + 16) << " RPM";
            const auto pwm = u16(cooler + 11);
            if (!byte(cooler + 13) && pwm >= 21000 && pwm <= 28000) out << ", PWM " << pwm << " Hz";
        }
        return out.str() + shared.str();
    }
    std::string perf(uint32_t architecture) const {
        const bool compact = architecture == 7 && !archive() && byte(pointer('P', 0xa8) + 2) == 32;
        const auto t = archive() ? table(0xa8, 0x60, 0x10, {6, 14}, 57) : table(0xa8, 0x60, 0x10, {6}, compact ? 32 : 49);
        const auto policies = table(0xac, 0x61, 0x10, {5}, 10);
        const size_t p = policies.row(0);
        const uint32_t members = u32(p + 6);
        require(byte(policies.at + 4) == 0 && (byte(p) & 15) == 1 && (members & 7) == 7 &&
                    (t.count >= 32 || !(members >> t.count)),
                "Unrecognized policy flags or controller membership");
        unsigned qualified = 0;
        for (unsigned i = 0; i < 3; ++i) {
            const size_t row = t.row(i);
            const unsigned kind = byte(row) & 15, domain = i == 2 ? (archive() ? 4 : 5) : i * 2;
            const uint32_t target = u32(row + 3), jump = u32(row + 7);
            if ((kind == 1 || kind == 5) && byte(row + 19) == domain && target && target < jump && jump <= 4096 &&
                byte(row + 20) && byte(row + 21))
                ++qualified;
        }
        require(qualified, "No controller with matching domain, target, jump and hysteresis");
        return std::to_string(qualified) + " utilization controllers, policy 0 " +
               ((byte(p) & 128) ? "enabled" : "disabled");
    }
    std::string idle(const IdleTable& d) const {
        const Table t = table(d.pointer, d.owner, 0x10, {d.header}, d.stride);
        unsigned enabled = 0, dfpr = 0, sw_asr = 0, cg = 0;
        const bool difr = d.pointer == 0xe8 && archive();
        const unsigned mask = d.pointer == 0x128 ? 2 : 1;
        for (size_t i = 0; i < t.count; ++i) {
            const unsigned flags = byte(t.row(i));
            if (!(flags & mask))
                continue;
            ++enabled;
            if (difr) {
                dfpr += bool(flags & 2);
                sw_asr += bool(flags & 4);
                cg += bool(flags & 8);
            }
        }
        std::ostringstream out;
        out << enabled << " of " << t.count << " entries enabled";
        if (difr)
            out << " (DFPR " << dfpr << ", SW_ASR " << sw_asr << ", CG " << cg << ')';
        return out.str();
    }
    std::string ampere_constant_voltage(size_t eq) const {
        if (byte(eq) != 1 || byte(eq+1) >= 50 || byte(eq+2) != 0xff || (byte(eq+23) & 15) != 2)
            return "unevaluated";
        float fields[5];
        for (size_t i=0; i<5; ++i) {
            const auto bits=u32(eq+3+4*i);
            std::memcpy(&fields[i], &bits, sizeof(bits));
            if (!std::isfinite(fields[i])) return "unevaluated";
        }
        // The read-only display uses whole microvolts in the rail API's signed range.
        const double uv=fields[0];
        if (uv <= 0 || uv > std::numeric_limits<int32_t>::max() || std::trunc(uv) != uv ||
            fields[1] != uv || fields[2] != uv || fields[3] != 0 || fields[4] != 0)
            return "unevaluated";
        return std::to_string(static_cast<int32_t>(uv)) + " uV stored constant";
    }
    std::string ampere_voltage(uint32_t architecture) const {
        if (architecture == 7 && !archive()) {
            const auto rail = pointer('P', 0x68);
            const auto vfe = pointer('P', 0x20);
            constexpr std::array<uint8_t,5> single_rail = {0x20,5,17,1,0};
            constexpr std::array<uint8_t,5> equations = {0x30,9,25,50,24};
            own(rail, 5);
            own(vfe, 6);
            if (std::equal(single_rail.begin(), single_rail.end(), b.begin()+rail) &&
                std::equal(equations.begin(), equations.end(), b.begin()+vfe)) {
                own(rail, 22);
                const unsigned count = byte(vfe+5);
                require(count, "Empty Ampere voltage equation table");
                const size_t base=vfe+9+25*50, end=base+24*count;
                own(vfe, end-vfe);
                require(end <= rail || rail+22 <= vfe, "Ampere rail and VFE tables overlap");
                const unsigned rel = byte(rail+5+4), alt = byte(rail+5+5);
                require(rel < count && alt < count, "Ampere REL or ALT equation selector absent or outside table");
                std::string result = "NVVDD REL equation " + std::to_string(rel) + ", ALT equation " + std::to_string(alt) +
                    " in " + std::to_string(count) + " stored equations. REL " +
                    ampere_constant_voltage(base+24*rel) + ", ALT " + ampere_constant_voltage(base+24*alt);
                const unsigned ov = byte(rail+5+6);
                if (ov < count)
                    result += ". OV equation " + std::to_string(ov) + ", OV " + ampere_constant_voltage(base+24*ov);
                else
                    result += ov == 0xff ? ". OV selector absent" : ". OV selector outside equation table";
                return result;
            }
        }
        return {};
    }
    std::string voltage(uint32_t device, uint32_t architecture) const {
        const auto ampere = ampere_voltage(architecture);
        if (!ampere.empty()) return ampere;
        const auto old = inspect_vbios_rail_clamps(b, device);
        if (!old.empty()) {
            const auto count = std::count_if(old.begin(), old.end(), [](const auto& r) { return bool(r.rel_uv); }) +
                               std::count_if(old.begin(), old.end(), [](const auto& r) { return bool(r.alt_uv); });
            std::ostringstream out;
            out << count << " absolute REL/ALT bounds";
            for (const auto& r : old) {
                out << ". " << (r.sram ? "SRAM" : "Logic");
                if (r.rel_uv) out << " REL " << *r.rel_uv / 1000.0 << " mV";
                if (r.alt_uv) out << " ALT " << *r.alt_uv / 1000.0 << " mV";
            }
            return out.str();
        }
        const auto graph = parse_vbios_voltage_graph(b);
        if (!graph.ok) throw std::runtime_error(graph.message);
        require(!graph.roles.empty(), "The voltage graph contains no recognized rail roles");
        return std::to_string(graph.rail_roots.size()) + " rail selectors and " +
               std::to_string(graph.equations.size()) + " equations in the voltage graph" +
               (graph.graph_complete && graph.clock_roots_complete ? "" : " (incomplete dependency information)");
    }
};
} // namespace

std::string inspect_ampere_rom_voltage(const std::vector<uint8_t>& image, uint32_t device, uint32_t architecture) {
    return InventoryReader(image).read_ampere_voltage(device, architecture);
}

VbiosOverrideInventory inspect_vbios_override_inventory(const std::vector<uint8_t>& image, uint32_t device, uint32_t architecture) {
    try {
        return InventoryReader(image).read(device, architecture);
    } catch (const std::runtime_error& error) {
        return {error.what(), {}};
    }
}
} // namespace druta::ui
