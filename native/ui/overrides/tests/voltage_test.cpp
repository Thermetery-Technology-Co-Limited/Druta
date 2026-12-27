// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The voltage families against a fake card whose loaded equations, rail
// requests, boost and reported limits are plain state.
#include <array>
#include <cstring>

#include "../voltage_equations.h"
#include "../voltage_limits.h"
#include "../voltage_policy.h"
#include "../voltage_requests.h"
#include "fake_driver.h"
#include "test.h"

using namespace druta::ui::overrides;

namespace {

using fake::i32;
using fake::u32;

constexpr std::size_t kInfoBytes = 0xE0408, kControlBytes = 0x100408;
constexpr u32 kPowerInfoBytes = 54352;  // of the power GET the transport was captured from
std::size_t info_at(int row) { return 0x408 + static_cast<std::size_t>(row) * 0x70; }
std::size_t control_at(int row) { return 0x408 + static_cast<std::size_t>(row) * 0x80; }
int rel_row(int rail) { return 10 + 10 * rail; }  // then ALT, then OV
int alt_row(int rail) { return rel_row(rail) + 1; }
int ov_row(int rail) { return rel_row(rail) + 2; }
constexpr int kCurve = 30;  // the constant every REL polynomial refers to

struct Rig {
    fake::Card card;
    fake::Transport transport{card};
    Bytes info = Bytes(kInfoBytes), control = Bytes(kControlBytes), rail_info = Bytes(0x98C);
    std::array<std::array<i32, 6>, 2> offsets{{{-12000, 5000, 1000, 2000, -7, 9}, {0, 0, 3000, -4000, 5, 6}}};
    std::array<int, 2> public_type{0, 3}, native_type{2, 5}, rail_type{1, 3};
    int rails = 3, boost = 0, boost_status = 0, control_get_status = 0, vmin = 700000;
    std::uint8_t opaque = 0xD2;
    std::vector<Bytes> sets;
    std::function<int(const std::uint8_t*)> on_set = [this](const std::uint8_t* packet) { return accept(packet); };
    std::function<void()> on_control_get = [] {};

    Rig() {
        control[0] = info[0] = 0xFF;
        info[0x300] = 0xE1;  // mask bit of a row no edit understands: it must survive untouched
        for (int rail = 0; rail < 2; ++rail) {
            polynomial(rel_row(rail), 600000, 1100000);
            constant(alt_row(rail), 25000, rel_row(rail));
            constant(ov_row(rail), 1150000, 0xFFFF);
        }
        constant(kCurve, 900000, 0xFFFF);
        std::memcpy(&control[4], &info[4], 1024);
        transport.escape = [this](u32* words, std::size_t, const druta::win::D3DKMT_ESCAPE&) { return answer(words); };
        card.nvapi[0x8D49471C] = card.nvapi[0x4C75C9FE] = fake::bind<int(void*, void*)>([](void*, void*) { return 0; });
        card.nvapi[fake::id::VoltRailsCtlGet] = fake::bind<int(void*, void*)>([this](void*, void* data) {
            auto* bytes = static_cast<std::uint8_t*>(data);
            u32 words[2];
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
            auto* words = static_cast<u32*>(data);
            const int rail = words[1] == 1 ? 0 : 1;
            if (!(rails >> rail & 1)) return -8;
            words[2] = static_cast<u32>(boost * 100);
            const auto& offset = offsets[static_cast<std::size_t>(rail)];
            const i32 rel = std::min(value(control_at(rel_row(rail)) + 8), 1060000) + offset[0] + boost * 100;
            const i32 alt = 1000000 + value(control_at(alt_row(rail)) + 4) + offset[1];
            const i32 ov = value(control_at(ov_row(rail)) + 4) + offset[2];
            const i32 row[]{rail_type[static_cast<std::size_t>(rail)],
                            850000,
                            rel,
                            alt,
                            ov,
                            std::min({rel, alt, ov}),
                            vmin + offset[3]};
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

    dc_gpu* open() {
        rail_info[4] = static_cast<std::uint8_t>(rails);
        for (std::size_t rail = 0; rail < 2; ++rail) {
            rail_info[12 + rail * 76] = static_cast<std::uint8_t>(native_type[rail]);
            rail_info[12 + rail * 76 + 0x33] = static_cast<std::uint8_t>(rail_type[rail]);
        }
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

    void constant(int row, i32 uv, int next) {
        define(row, 3, next);
        for (const std::size_t at : {4, 8, 0x10}) put_f32(control, control_at(row) + at, static_cast<float>(uv));
    }
    void polynomial(int row, i32 low, i32 high) {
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
    i32 accept(const std::uint8_t* packet) {
        boost = packet[8];
        for (std::size_t rail = 0; rail < 2; ++rail)
            if (packet[4] >> rail & 1) std::memcpy(offsets[rail].data(), packet + 0x48 + rail * 0x54 + 4, 24);
        return 0;
    }
    // What a restart with the edited image loads.
    void load(const Json& equations) { control = unhex(equations["control_hex"], kControlBytes); }

private:
    void define(int row, std::uint8_t type, int next) {
        info[4 + static_cast<std::size_t>(row) / 8] |= static_cast<std::uint8_t>(1 << row % 8);
        info[info_at(row)] = info[info_at(row) + 0x6C] = type;
        info[info_at(row) + 2] = static_cast<std::uint8_t>(next);
        info[info_at(row) + 3] = static_cast<std::uint8_t>(next >> 8);
        info[info_at(row) + 0x6E] = 2;
        control[control_at(row)] = control[control_at(row) + 0x7C] = type;
    }
    i32 value(std::size_t at) const { return static_cast<i32>(f32(control, at)); }
    long answer(u32* words) {
        auto* data = reinterpret_cast<std::uint8_t*>(words + 17);
        words[11] = 1;
        switch (words[14]) {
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

const char* rail_name(int rail) { return rail ? "MSVDD" : "NVVDD"; }
Json constant_field(int rail, const char* role, int row, i32 uv, int next) {
    return {
        {"key", "voltage." + std::to_string(rail) + "." + role + (role == std::string("OV") ? ".constant" : ".addend")},
        {"rail", rail_name(rail)},
        {"role", role},
        {"equation", row},
        {"equation_type", 1},
        {"next_equation", next},
        {"variable_index", 0},
        {"output_type", 2},
        {"shared", false},
        {"sharing_graph_complete", true},
        {"offsets", {500, 504, 508}},
        {"current", uv},
        {"units", "uV"},
        {"capability", "editable"}};
}
// shared: the other rail's ALT graph also reaches this equation.
Json rel_field(int rail, const char* kind, bool shared = false) {
    const int row = rel_row(rail);
    const auto root = [&](int index, const char* role, int equation) {
        return Json{{"rail_index", index},
                    {"rail_identity", index + 1},
                    {"role", role},
                    {"selector_offset", 90},
                    {"equation", equation},
                    {"dependency_indices", equation == row ? Json{row, kCurve} : Json{row, equation, kCurve}}};
    };
    Json roots = Json::array({root(rail, "REL", row), root(rail, "ALT", alt_row(rail))});
    if (shared) roots.push_back(root(1 - rail, "ALT", alt_row(1 - rail)));
    const Json loaded{
        {"index", row},
        {"lower_uv", 600000},
        {"before_uv", 1100000},
        {"next_index", 0xFFFF},
        {"variable", 0},
        {"output_type", 2},
        {"variables", Json::array({{{"type", 2}, {"value", 5}}})},
        {"coefficients",
         {{{"type", 1}, {"value", 0x3F800000}}, {{"type", 1}, {"value", 0}}, {{"type", 3}, {"value", kCurve}}}}};
    return {{"key", "voltage." + std::to_string(rail) + ".REL." + kind},
            {"rail", rail_name(rail)},
            {"role", "REL"},
            {"equation", row},
            {"equation_type", 7},
            {"equation_offset", 700},
            {"sharing_graph_complete", true},
            {"offsets", kind == std::string("value") ? Json{703, 707} : Json::array({707})},
            {"current", 1100000},
            {"units", "uV"},
            {"capability", "editable"},
            {"upper_clamp_binding", loaded},
            {"affected_rail_roots", roots},
            {"affected_clock_roots", Json::array()}};
}
Json vmin_field(int rail, i32 uv) {
    return {{"key", "voltage." + std::to_string(rail) + ".VMIN"}, {"rail", rail_name(rail)}, {"role", "VMIN"},
            {"equation_type", 1}, {"shared", false}, {"units", "uV"}, {"capability", "editable"}, {"current", uv}};
}
Image image(std::initializer_list<Json> fields) { return {{}, {{"fields", Json(Json::array_t(fields))}}}; }

// The message of the Error call throws, "" when it returns.
template <typename Call>
std::string refusal(Call&& call) {
    try {
        call();
    } catch (const Error& error) {
        return error.what();
    }
    return "";
}
template <typename Call>
bool refuses(Call&& call) { return !refusal(call).empty(); }
bool contains(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

}  // namespace

TEST(voltage_floor_edit_reads_back_exactly_and_restores) {
    Rig rig;
    dc_gpu* gpu = rig.open();
    const Family& family = voltage_floor_family;
    const Image rom = image({vmin_field(0, 700000), vmin_field(1, 700000)});
    const Json changes{{"voltage.0.VMIN", 750000}, {"fan.0.minimum", 30}};
    const Json saved = family.plan(gpu, rom, changes);
    CHECK_EQ(saved["after"]["rails"]["0"]["policy_uv"]["vmin"], Json(752000));  // the retained +2000 uV offset stays
    CHECK(same(saved["after"]["rails"]["1"], saved["before"]["rails"]["1"]));
    family.validate(changes, saved);
    CHECK(refuses([&] { family.verify(family.read(gpu), saved, false); }));
    CHECK_EQ(family.verify(family.read(gpu), saved, true).size(), 1u);

    CHECK_EQ(family.plan(gpu, rom, {{"fan.0.minimum", 30}}), Json::object());
    CHECK(contains(refusal([&] { family.plan(gpu, rom, {{"voltage.0.VMIN", 1100000}}); }),
                   "exceed a currently reported"));
    CHECK(contains(refusal([&] { family.plan(gpu, rom, {{"voltage.0.VMIN", 750000.5}}); }), "whole microvolts"));
    CHECK(contains(refusal([&] { family.plan(gpu, rom, {{"voltage.0.VMIN", 750000}, {"voltage.0.OV.constant", 1}}); }),
                   "separate transactions"));
    CHECK(contains(refusal([&] { family.plan(gpu, image({vmin_field(0, 690000)}), {{"voltage.0.VMIN", 750000}}); }),
                   "differs from effective VMIN"));
    Json tampered = saved;
    tampered["after"]["rails"]["1"]["policy_uv"]["overvoltage"] = 1;
    CHECK(refuses([&] { family.validate(changes, tampered); }));
    CHECK(refuses([&] { family.validate(changes, Json::object()); }));
}

TEST(voltage_policy_keeps_an_understood_rail_without_its_peer) {
    Rig rig;
    rig.rails = 1;
    const Json policy = read_voltage_policy(rig.open());
    CHECK_EQ(policy["rails"].size(), 1u);
    CHECK_EQ(policy["rails"]["0"]["offsets_uv"]["reliability"], Json(-12000));
    check_rail_controls(read_rail_controls(rig.card.gpu, policy), policy);
    rig.control_get_status = -104;
    CHECK(refuses([&] { read_rail_controls(rig.card.gpu, policy); }));
}

TEST(voltage_limits_recover_from_one_unstable_read) {
    Rig rig;
    dc_gpu* gpu = rig.open();
    int gets = 0;
    rig.on_control_get = [&] {
        if (++gets == 3) rig.offsets[0][5] += 1;  // a request another program changed between the two samples
    };
    const Json observation = read_voltage_limits(gpu);
    check_voltage_limits(observation);
    rig.on_control_get = [&] { rig.offsets[0][5] += 1; };
    CHECK(refuses([&] { read_voltage_limits(gpu); }));
}

TEST(voltage_ceiling_edit_moves_only_its_constant) {
    Rig rig;
    dc_gpu* gpu = rig.open();
    const Family& family = voltage_ceiling_family;
    const Image rom = image({constant_field(0, "OV", ov_row(0), 1150000, 0xFFFF), rel_field(0, "maximum"),
                             constant_field(0, "ALT", alt_row(0), 25000, rel_row(0))});
    const Json changes{{"voltage.0.OV.constant", 1175000.0}};
    const Json saved = family.plan(gpu, rom, changes);
    family.validate(changes, saved);
    family.validate_image(rom, changes, saved);
    CHECK_EQ(saved["after"]["policy"]["rails"]["0"]["policy_uv"]["overvoltage"], Json(1176000));
    const Bytes before = rig.control;
    rig.load(saved["after"]["equations"]);
    std::size_t changed = 0;
    for (std::size_t i = 0; i < before.size(); ++i)
        if (before[i] != rig.control[i]) {
            const std::size_t at = i - control_at(ov_row(0));
            CHECK((at >= 4 && at < 12) || (at >= 0x10 && at < 0x14));
            ++changed;
        }
    CHECK(changed > 0);
    CHECK_EQ(family.verify(family.read(gpu), saved, false), std::vector<std::string>{"voltage.0.OV.constant"});
    CHECK(refuses([&] { family.verify(family.read(gpu), saved, true); }));

    rig.offsets[1][4] += 1;
    CHECK(contains(refusal([&] { family.verify(family.read(gpu), saved, false); }), "Retained rail control requests"));
    rig.offsets[1][4] -= 1;
    rig.boost = 10;
    CHECK(refuses([&] { family.verify(family.read(gpu), saved, false); }));
    rig.boost = 0;
    rig.control[control_at(500)] = 1;  // an unrelated row
    CHECK(refuses([&] { family.verify(family.read(gpu), saved, false); }));
    rig.control = before;
    CHECK_EQ(family.verify(family.read(gpu), saved, true).size(), 1u);
}

TEST(voltage_ceiling_refuses_what_it_cannot_bind) {
    Rig rig;
    dc_gpu* gpu = rig.open();
    const Family& family = voltage_ceiling_family;
    const Json ov = constant_field(0, "OV", ov_row(0), 1150000, 0xFFFF),
               alt = constant_field(0, "ALT", alt_row(0), 25000, rel_row(0));
    const Json change{{"voltage.0.OV.constant", 1175000}}, addend{{"voltage.0.ALT.addend", 0}};
    const auto with = [](Json field, const char* name, Json value) {
        field[name] = std::move(value);
        return image({field});
    };
    CHECK(refuses([&] { family.plan(gpu, with(ov, "shared", true), change); }));
    CHECK(refuses([&] { family.plan(gpu, with(ov, "sharing_graph_complete", false), change); }));
    CHECK(refuses([&] { family.plan(gpu, with(ov, "next_equation", 10), change); }));
    CHECK(refuses([&] { family.plan(gpu, with(ov, "offsets", {500, 504, 512}), change); }));
    CHECK(contains(refusal([&] { family.plan(gpu, with(ov, "current", 1140000), change); }),
                   "differs from the reported OV limit"));
    CHECK(contains(refusal([&] { family.plan(gpu, with(ov, "equation", kCurve), change); }), "ROM binding"));
    CHECK(refuses([&] { family.plan(gpu, image({ov}), {{"voltage.0.OV.constant", 16777217}}); }));  // not a float32
    CHECK(contains(refusal([&] { family.plan(gpu, image({ov}), {{"voltage.0.OV.constant", 1}, {"x", 1}}); }),
                   "separately"));
    CHECK(contains(refusal([&] { family.plan(gpu, image({alt}), addend); }), "not linked"));
    // Without the boost getter ALT is unavailable and OV is not.
    rig.boost_status = -104;
    CHECK(contains(refusal([&] { family.plan(gpu, image({alt, rel_field(0, "maximum")}), addend); }),
                   "boost request GET"));
    CHECK(!family.plan(gpu, image({ov}), change).empty());
    rig.boost_status = -1;
    CHECK(contains(refusal([&] { family.plan(gpu, image({ov}), change); }), "Voltage boost GET failed"));
}

TEST(voltage_rel_edit_tolerates_only_the_limits_it_reaches) {
    Rig rig;
    dc_gpu* gpu = rig.open();
    const Family& family = voltage_rel_family;
    for (const char* kind : {"maximum", "value"}) {
        const Image rom = image({rel_field(0, kind, true)});
        const std::string key = std::string("voltage.0.REL.") + kind;
        const Json changes{{key, 1000000}};
        const Bytes original = rig.control;
        const Json saved = family.plan(gpu, rom, changes);
        family.validate_image(rom, changes, saved);
        rig.load(saved["after"]["equations"]);
        CHECK_EQ(f32(rig.control, control_at(rel_row(0)) + 8), 1000000.0f);
        CHECK_EQ(f32(rig.control, control_at(rel_row(0)) + 4), kind == std::string("value") ? 1000000.0f : 600000.0f);
        CHECK_EQ(family.verify(family.read(gpu), saved, false), std::vector<std::string>{key});
        // MSVDD's ALT follows the shared equation, its OV limit does not.
        Json observation = family.read(gpu);
        Json& limits = observation["policy"]["rails"]["1"]["policy_uv"];
        limits["alt_reliability"] = 1010000;
        CHECK_EQ(family.verify(observation, saved, false).size(), 1u);
        limits["overvoltage"] = 1010000;
        CHECK(refuses([&] { family.verify(observation, saved, false); }));
        rig.control = original;
        CHECK_EQ(family.verify(family.read(gpu), saved, true).size(), 1u);
    }
}

TEST(voltage_rel_refuses_unknown_dependants_and_a_different_definition) {
    Rig rig;
    dc_gpu* gpu = rig.open();
    const Family& family = voltage_rel_family;
    const Json change{{"voltage.0.REL.maximum", 1000000}};
    Json clocked = rel_field(0, "maximum"), unowned = clocked, other = clocked;
    clocked["affected_clock_roots"] = {1};
    unowned["affected_rail_roots"].erase(0);
    other["upper_clamp_binding"]["coefficients"][0]["value"] = 0x40000000;
    CHECK(contains(refusal([&] { family.plan(gpu, image({clocked}), change); }), "clock root"));
    CHECK(contains(refusal([&] { family.plan(gpu, image({unowned}), change); }), "omits its own"));
    CHECK(contains(refusal([&] { family.plan(gpu, image({other}), change); }), "ROM binding"));
    CHECK(contains(
        refusal([&] { family.plan(gpu, image({rel_field(0, "maximum")}), {{"voltage.0.REL.maximum", 500000}}); }),
        "below its preserved lower bound"));
    CHECK(refuses([&] { family.plan(gpu, image({}), {{"voltage.0.REL.maximum", 1}, {"voltage.0.REL.value", 1}}); }));
    rig.rails = 1;
    dc_rails_refresh(gpu);
    CHECK(contains(refusal([&] { family.plan(gpu, image({rel_field(0, "maximum", true)}), change); }),
                   "affected REL rail"));
}

TEST(voltage_replay_sends_the_captured_requests_once) {
    Rig rig;
    rig.boost = 37;
    dc_gpu* gpu = rig.open();
    const Json capture = read_requests(gpu);
    CHECK_EQ(capture["complete"], Json(true));
    const auto wanted = rig.offsets;
    rig.offsets = {};  // the restart lost everything
    rig.boost = 0;
    const Json result = replay_requests(gpu, capture);
    CHECK_EQ(result["verified"], Json(true));
    CHECK_EQ(result["status"], Json(0));
    CHECK(rig.offsets == wanted && rig.boost == 37);
    REQUIRE(rig.sets.size() == 1);
    Bytes expected(0xAC8);
    put32(expected, 0, 0x20AC8);
    put32(expected, 4, 3);
    expected[8] = 37;
    for (std::size_t rail = 0; rail < 2; ++rail) {
        expected[0x48 + rail * 0x54] = static_cast<std::uint8_t>(rig.public_type[rail]);
        std::memcpy(&expected[0x48 + rail * 0x54 + 4], wanted[rail].data(), 24);
    }
    CHECK(rig.sets[0] == expected);  // in particular none of the opaque bytes the GETs returned
}

TEST(voltage_replay_reports_an_unverified_set_without_repeating_it) {
    Rig rig;
    dc_gpu* gpu = rig.open();
    const Json capture = read_requests(gpu);
    const auto attempt = [&](std::function<int(const std::uint8_t*)> on_set) {
        rig.offsets = {{{1, 2, 3, 4, 5, 6}, {0, 0, 3000, -4000, 5, 6}}};
        rig.sets.clear();
        rig.on_set = std::move(on_set);
        Json result;
        try {
            replay_requests(gpu, capture);
        } catch (const ReplayError& error) {
            result = error.result;
            result["message"] = error.what();
        }
        CHECK_EQ(rig.sets.size(), 1u);
        CHECK_EQ(member(result, "attempted"), Json(true));
        CHECK_EQ(member(result, "verified"), Json(false));
        return result;
    };
    Json result = attempt([](const std::uint8_t*) { return 0; });
    CHECK(contains(result["readback_error"],
                   "NVVDD reliability: requested -12000 uV, observed 1 uV (SET returned 0; unchanged from before)"));
    CHECK(result["write_error"].is_null() && !result["after"].is_null());
    result = attempt([&](const std::uint8_t* packet) {
        rig.accept(packet);
        return -5;
    });
    CHECK_EQ(result["write_error"], Json("Rail CONTROL SET returned -5; changes may be partial"));
    CHECK(result["readback_error"].is_null());  // applied in full, and still a failure
    result = attempt([&](const std::uint8_t* packet) {
        rig.accept(packet);
        rig.opaque ^= 1;
        return 0;
    });
    CHECK(contains(result["message"], "opaque metadata differs"));
}

TEST(voltage_replay_refuses_before_the_set) {
    Rig rig;
    dc_gpu* gpu = rig.open();
    const Json capture = read_requests(gpu);
    const auto refused = [&](const Json& saved) {
        try {
            replay_requests(gpu, saved);
        } catch (const ReplayError&) {
            return false;
        } catch (const Error&) {
            return rig.sets.empty();
        }
        return false;
    };
    Json other = capture;
    other["identity"]["device_id"] = other["policy"]["identity"]["device_id"] = 0x1234;
    CHECK(refused(other));
    Json edited = capture;
    edited["boost_percent"] = 50;  // without its bytes in the packets
    CHECK(refused(edited));
    rig.opaque ^= 1;
    CHECK(refused(capture));
    rig.opaque ^= 1;
    rig.rail_info[4] = 7;  // a third rail nothing can read
    const Json partial = read_requests(gpu);
    CHECK_EQ(partial["missing_indices"], Json::array({2}));
    CHECK(refused(capture));
    CHECK(refused(partial));
    rig.rail_info[4] = 3;
    rig.card.nvapi.erase(fake::id::VoltRailsCtlSet);
    rig.card.close();
    CHECK(refused((gpu = rig.open(), capture)));
}

TEST(voltage_replay_binds_to_its_voltage_contract) {
    Rig rig;
    dc_gpu* gpu = rig.open();
    const std::string slot = binding(gpu)["slot"];
    const Json contract{{"before", read_voltage_limits(gpu)}}, none = Json::object();
    CHECK_EQ(prepare_replay(gpu, slot, none, none), none);
    const Json saved = prepare_replay(gpu, slot, contract, none);
    Json receipt{{"voltage_replay_contract_version", 1}, {"voltage_replay_contracts", saved}};
    CHECK(same(validate_replay(receipt, slot, contract, none), saved));
    CHECK(refuses([&] { validate_replay(receipt, "0000:02:00.0", contract, none); }));
    CHECK(refuses([&] { validate_replay(receipt, slot, none, none); }));
    Json moved = contract;
    moved["before"]["boost_percent"] = 1;
    CHECK(refuses([&] { validate_replay(receipt, slot, none, moved); }));
    receipt.erase("voltage_replay_contract_version");
    CHECK(refuses([&] { validate_replay(receipt, slot, contract, none); }));

    // Without the setter the restart may only go ahead when there is no boost to lose.
    rig.card.nvapi.erase(fake::id::VoltRailsCtlSet);
    rig.card.close();
    gpu = rig.open();
    CHECK_EQ(prepare_replay(gpu, slot, contract, none), none);
    rig.boost = 20;
    const Json boosted{{"before", read_voltage_limits(gpu)}};
    CHECK(contains(refusal([&] { prepare_replay(gpu, slot, boosted, none); }), "set boost to 0%"));
}

TEST(voltage_startup_adjustment_is_explicit_and_verified_twice) {
    Rig rig;
    rig.boost = 10;
    dc_gpu* gpu = rig.open();
    const Json on{{kStartupField, true}};
    const Json registry{{"fixblackscreenissue", {{"type", 4}, {"value", 9}}},
                        {"other", {{"type", 1}, {"value", "kept"}}}};
    const Json dword_on{{"type", 4}, {"value", 1}}, dword_off{{"type", 4}, {"value", 2}};
    CHECK_EQ(compose_startup(registry, on), (Json{{"fixblackscreenissue", dword_on}, {"other", registry["other"]}}));
    CHECK_EQ(compose_startup(Json::object(), {{kStartupField, false}}), (Json{{"FixBlackScreenIssue", dword_off}}));
    CHECK(same(compose_startup(registry, Json::object()), registry));
    CHECK(refuses([&] { compose_startup(registry, {{kStartupField, 1}}); }));
    CHECK(refuses([&] { compose_startup(registry, {{"unknown", true}}); }));

    const Json saved = plan_startup(gpu, on);
    validate_startup(on, saved);
    CHECK_EQ(saved["affected_indices"], Json::array({"1"}));  // the rail whose INFO type is 3
    CHECK(refuses([&] { validate_startup({{kStartupField, false}}, saved); }));

    const auto before = rig.offsets;
    rig.offsets = {{{0, 0, 0, 0, 0, 0}, {0, 0, 0, 0, 0, 0}}};
    rig.boost = 0;
    CHECK(contains(refusal([&] { verify_startup_activation(read_startup(gpu), saved); }), "did not activate"));
    rig.offsets[1][0] = -50000;
    CHECK_EQ(verify_startup_activation(read_startup(gpu), saved).size(), 1u);
    CHECK(refuses([&] { verify_startup(read_startup(gpu), saved, false); }));  // the other requests are still lost
    const Json replayed = replay_requests(gpu, saved["after_requests"]);
    CHECK_EQ(replayed["verified"], Json(true));
    CHECK_EQ(verify_startup(read_startup(gpu), saved, false).size(), 1u);
    CHECK(refuses([&] { verify_startup(read_startup(gpu), saved, true); }));
    rig.offsets = before;
    CHECK_EQ(verify_startup(read_startup(gpu), saved, true).size(), 1u);

    const std::string slot = binding(gpu)["slot"];
    const Json receipt{{"startup_changes", on},
                       {"voltage_startup_contracts", saved},
                       {"voltage_startup_contract_version", 1},
                       {"changes", Json::object()},
                       {"verify_bios", true},
                       {"before_image_sha256", "aa"},
                       {"after_image_sha256", "aa"},
                       {"before", registry},
                       {"after", compose_startup(registry, on)}};
    CHECK(same(validate_startup_receipt(receipt, slot), saved));
    CHECK(refuses([&] { validate_startup_receipt(receipt, "0000:02:00.0"); }));
    const Json alterations{{"changes", {{"fan.0.minimum", 1}}}, {"verify_bios", false}, {"after", registry},
                           {"after_image_sha256", "bb"}, {"voltage_startup_contracts", Json::object()}};
    for (const auto& [name, value] : alterations.items()) {
        Json altered = receipt;
        altered[name] = value;
        CHECK(refuses([&] { validate_startup_receipt(altered, slot); }));
    }
}
