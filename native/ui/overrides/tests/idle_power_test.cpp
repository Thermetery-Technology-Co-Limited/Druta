// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "overrides/idle_power.h"

#include <cstring>
#include <tuple>

#include "fake_driver.h"
#include "test.h"

using namespace druta::ui::overrides;

namespace {

// ---- a BIOS image and the driver state it produces ------------------------------------------------------------

struct Table {
    std::size_t pointer, offset;  // in the BIT P token, and in the image
    Bytes bytes;
};
Bytes table(std::uint8_t header, const std::vector<Bytes>& rows) {
    Bytes bytes(header);
    bytes[0] = 0x10;
    bytes[1] = header;
    bytes[2] = static_cast<std::uint8_t>(rows[0].size());
    bytes[3] = static_cast<std::uint8_t>(rows.size());
    for (const Bytes& row : rows) bytes.insert(bytes.end(), row.begin(), row.end());
    return bytes;
}
Bytes row(std::size_t size, std::uint32_t flags, std::uint8_t selector = 0) {
    Bytes bytes(size);
    for (std::size_t i = 0; i < size && i < 4; ++i) bytes[i] = static_cast<std::uint8_t>(flags >> 8 * i);
    if (size > 8) bytes[8] = selector;
    return bytes;
}

constexpr std::size_t kIndex = 0x500, kDifr = 0x600, kGr = 0x700, kMs = 0x800, kNvdec = 0x900, kNvjpg = 0xA00;

// One complete legacy image. Index row 0 routes every feature to row 0 of its
// table and index row 1 to row 1.
Image make_image(std::uint32_t second_ms_row = 0x11) {
    Bytes bytes(0x1000);
    const auto put = [&](std::size_t at, const Bytes& part) {
        std::copy(part.begin(), part.end(), bytes.begin() + at);
    };
    put(0, {0x55, 0xAA});
    bytes[24] = 0x40;
    put(0x40, {'P', 'C', 'I', 'R', 0xDE, 0x10, 0x34, 0x12, 0, 0, 24, 0, 0, 0, 0, 0, 8, 0, 0, 0, 0, 0x80});
    put(0x100, {0xFF, 0xB8, 'B', 'I', 'T', 0, 0, 1, 12, 6, 2, 0});
    for (std::size_t i = 0; i < 11; ++i) bytes[0x10B] = static_cast<std::uint8_t>(bytes[0x10B] - bytes[0x100 + i]);
    put(0x10C, {'i', 2, 5, 0, 0x00, 0x02, 'P', 2, 0x2C, 1, 0x20, 0x02});
    for (const Table& one : std::initializer_list<Table>{
             {0, 0x400, {0x70, 14, 5, 1, 6, 2, 0, 0, 0, 0, 0, 0, 0, 0, 7}},
             {0x74, kIndex, table(6, {Bytes(18, 0), Bytes(18, 1)})},
             {0xE8, kDifr, table(11, {row(18, 0x27F), row(18, 0x3)})},
             {0x80, kGr, table(10, {row(5, 0x1B), row(5, 0x1B)})},
             {0x84, kMs, table(7, {row(9, 0x7D, 1), row(9, second_ms_row, 3)})},
             {0x11C, kNvdec, table(10, {row(2, 0xB), row(2, 0xB)})},
             {0x128, kNvjpg, table(10, {row(2, 6), row(2, 0)})}}) {
        put32(bytes, 0x220 + one.pointer, static_cast<std::uint32_t>(one.offset));
        put(one.offset, one.bytes);
    }
    return {bytes, {}};
}

using Cell = std::optional<std::uint32_t>;
using Key = std::tuple<int, int, int>;  // type, index, attribute
constexpr Key support(int controller) { return {3, controller, 0x39}; }
constexpr Key pstates(int controller) { return {3, controller, 0x36}; }
constexpr Key feature(int controller) { return {3, controller, 0x38}; }
constexpr Key role(int index) { return {4, index, 9}; }

// P-state masks: P0 uses index row 0 and P8 index row 1.
constexpr std::uint32_t kP0 = 0x1, kP8 = 0x100, kBoth = kP0 | kP8;

struct Rig {
    fake::Card card;
    fake::Transport transport{card};
    Image image = make_image();
    Bytes info = Bytes(0x450C);
    std::map<Key, Cell> cells;
    std::map<Key, int> rm_status;  // of requests that start with this row
    std::function<void(std::uint32_t* parameters)> tamper = [](std::uint32_t*) {};
    int requests = 0;

    Rig() {
        info[0] = 9;
        info[8] = 80;
        put32(info, 4, 1 << 0 | 1 << 8);
        for (const int index : {0, 8}) {
            const std::size_t at = 12 + 552 * index;
            info[at] = info[at + 14] = 8;
            put32(info, at + 4, 1u << index);
            info[at + 13] = index ? 1 : 0;
        }
        for (int controller = 0; controller < 22; ++controller) cells[support(controller)] = 0;
        using Running = std::tuple<int, std::uint32_t, std::uint32_t>;
        for (const auto& [controller, mask, word] : std::initializer_list<Running>{
                 {0, kBoth, 0x18}, {1, kBoth, 0x200000}, {4, kBoth, 0x302127}, {9, kBoth, 0xF},
                 {10, kP0, 0x72B40FE}, {11, kP0, 0x0E0B10D}, {12, kBoth, 1}, {15, kP0, 1}})
            set({{support(controller), 1}, {pstates(controller), mask}, {feature(controller), word}});
        set({{{1, 0, 1}, 1}, {{1, 0, 0x800}, 1}, {{1, 1, 0x800}, 1}, {{1, 2, 0x800}, 0}, {{1, 3, 0x800}, 0},
             {{1, 0, 0x806}, kBoth}, {{1, 1, 0x806}, kBoth}, {{1, 1, 0x808}, 5},
             {{7, 0, 1}, 1}, {{7, 0, 0x801}, 1}, {{7, 1, 0x801}, 1}, {{7, 2, 0x801}, 0},
             {{7, 0, 0x805}, kBoth}, {{7, 1, 0x805}, kP0},
             {role(0), 1}, {role(2), 1}, {role(4), 1}, {role(6), 1}});

        transport.escape = [this](fake::u32* words, std::size_t count, const auto&) -> long {
            ++requests;
            words[11] = 1;
            std::uint32_t* parameters = words + 17;
            if (words[14] == 0x2080A0A7 && (count - 17) * 4 == info.size()) {
                std::memcpy(parameters, info.data(), info.size());
            } else if (words[14] == 0x2080A801 && count - 17 == 0x101) {
                for (std::uint32_t i = 0; i < parameters[0]; ++i) {
                    std::uint32_t* one = parameters + 1 + 4 * i;
                    const Key key{one[0] & 0xFFFF, one[0] >> 16, one[1] & 0xFFFF};
                    if (!i && rm_status.count(key)) words[16] = rm_status[key];
                    const Cell& cell = cells[key];
                    one[1] |= cell ? 0x10000 : 0;
                    one[2] = cell.value_or(0xA5A5A5A5);
                }
                tamper(parameters);
            } else {
                return -1;
            }
            return 0;
        };
        dc_rm_transport captured{};
        captured.size = sizeof(captured);
        captured.captured = 1;
        captured.header_count = 17;
        const fake::u32 header[17] = {0x4E564441, 0x10002, 68 + 54352, 0x4E562A2A, 0x0500002B, 0, 0, 0, 0,
                                      0,          0,       0,          0,          0,          0x2080A612, 54352};
        std::copy(std::begin(header), std::end(header), captured.header);
        dc_rm_transport_set(card.open(), DC_TRANSPORT_POWER, &captured);
    }
    void set(std::initializer_list<std::pair<const Key, Cell>> values) {
        for (const auto& [key, value] : values) cells[key] = value;
    }
    void switch_off(int controller) {
        set({{support(controller), 0}, {pstates(controller), {}}, {feature(controller), {}}});
    }
    Json plan(const Family& family, const Json& changes) { return family.plan(card.gpu, image, changes); }
    std::vector<std::string> verify(const Family& family, const Json& saved, bool restore = false) {
        return family.verify(read_idle_observation(card.gpu, saved), saved, restore);
    }
};

std::string refusal(const std::function<void()>& run) {
    try {
        run();
    } catch (const Error& error) {
        return error.what();
    }
    return "accepted";
}
bool contains(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

// The contract of an edit: it validates, the untouched driver counts as
// restored and not as edited, and the driver in the state left by apply counts
// as edited and not as restored.
Json round_trip(const Family& family, const Json& changes, const std::function<void(Rig&)>& apply) {
    Rig rig;
    const Json saved = rig.plan(family, changes);
    CHECK_EQ(refusal([&] { family.validate(changes, saved); }), "accepted");
    CHECK_EQ(rig.verify(family, saved, true).size(), changes.size());
    CHECK(refusal([&] { rig.verify(family, saved); }) != "accepted");
    apply(rig);
    CHECK_EQ(rig.verify(family, saved).size(), changes.size());
    CHECK(refusal([&] { rig.verify(family, saved, true); }) != "accepted");
    // Anything else that changed at the same time is not this edit.
    rig.cells[pstates(9)] = kP0;
    CHECK(refusal([&] { rig.verify(family, saved); }) != "accepted");
    return saved;
}

}  // namespace

// ---- DIFR -------------------------------------------------------------------------------------------------------

TEST(idle_difr_row_edit_and_restore) {
    const Json saved = round_trip(difr_family, {{"lpwr.difr.0.enabled", false}}, [](Rig& rig) {
        rig.cells[pstates(9)] = kP8;
        rig.switch_off(10);
        rig.switch_off(11);
        // Not observed by this contract, so it may differ.
        rig.cells[feature(9)] = 3;
    });
    CHECK_EQ(saved["schema"], 1);
    CHECK_EQ(saved["selected"]["lpwr.difr.0.enabled"],
             (Json{{"index", 0}, {"offset", kDifr + 11}, {"before_byte", 0x7F}, {"after_byte", 0x7E}}));
}

TEST(idle_difr_subfeature_may_take_its_dependents_along) {
    const Json saved = round_trip(difr_family, {{"lpwr.difr.0.sw_asr_enabled", false}}, [](Rig& rig) {
        rig.switch_off(10);
        rig.switch_off(11);
    });
    CHECK_EQ(saved["schema"], 2);
    Rig rig;
    rig.switch_off(10);  // clock gating cannot outlive self-refresh
    CHECK(contains(refusal([&] { rig.verify(difr_family, saved); }), "differ from the expected state"));
}

// ---- GR ---------------------------------------------------------------------------------------------------------

TEST(idle_gr_row_edit_and_restore) {
    const Json saved = round_trip(gr_family, {{"lpwr.gr_pg.1.enabled", false}},
                                  [](Rig& rig) { rig.cells[pstates(0)] = kP0; });
    CHECK_EQ(saved["schema"], 1);
    CHECK_EQ(saved["selected"]["lpwr.gr_pg.1.enabled"]["offset"], kGr + 10 + 5);
    CHECK(!saved["before"].contains("main"));
}

TEST(idle_gr_losing_the_controller_accepts_only_the_known_outcomes) {
    const Json changes = {{"lpwr.gr_pg.0.enabled", false}, {"lpwr.gr_pg.1.enabled", false}};
    const auto lose = [](Rig& rig) {
        rig.switch_off(0);
        rig.set({{role(0), {}}, {{1, 0, 0x800}, 0}, {{1, 0, 0x806}, 0}, {{7, 0, 0x801}, 0}, {{7, 0, 0x805}, 0}});
    };
    const Json saved = round_trip(gr_family, changes, lose);
    CHECK_EQ(saved["schema"], 10);
    CHECK_EQ(saved["after_profiles"].size(), 2u);  // controller 4 stays or follows
    CHECK_EQ(saved["after_profiles"][1]["cleared"], (Json{0, 4}));

    Rig rig;
    lose(rig);
    rig.switch_off(4);  // without the roles that go with it
    CHECK(refusal([&] { rig.verify(gr_family, saved); }) != "accepted");
    for (const int type7 : {0, 1, 2}) rig.cells[{7, type7, 0x801}].reset();
    rig.set({{role(2), {}}, {{1, 0, 1}, 0}, {{1, 1, 0x800}, 0}, {{1, 1, 0x806}, 0},
             {{7, 0, 1}, {}}, {{7, 0, 0x805}, {}}, {{7, 1, 0x805}, {}}});
    CHECK_EQ(rig.verify(gr_family, saved).size(), 2u);
}

// ---- MS ---------------------------------------------------------------------------------------------------------

TEST(idle_ms_row_edit_and_restore) {
    const Json saved = round_trip(ms_family, {{"lpwr.ms.0.enabled", false}}, [](Rig& rig) {
        // The features only the edited row asked for, and those that need them.
        rig.set({{pstates(1), kP8}, {pstates(4), kP8}, {feature(4), 0x4}, {{1, 1, 0x806}, kP8}, {{7, 1, 0x805}, 0}});
    });
    CHECK_EQ(saved["schema"], 4);
    CHECK(saved["before"].contains("mapping_hex"));

    Rig rig;
    rig.cells[{1, 1, 0x808}] = 6;
    CHECK(contains(refusal([&] { rig.verify(ms_family, saved, true); }), "mapping"));
}

TEST(idle_ms_shutdown_and_restore) {
    const Json changes = {{"lpwr.ms.0.enabled", false}, {"lpwr.ms.1.enabled", false}};
    const Json saved = round_trip(ms_family, changes, [](Rig& rig) {
        rig.switch_off(4);
        rig.set({{pstates(1), 0}, {role(2), {}}, {{1, 1, 0x800}, 0}, {{1, 1, 0x806}, 0}, {{7, 1, 0x801}, 0},
                 {{7, 1, 0x805}, 0}});
    });
    CHECK_EQ(saved["schema"], 1);
}

TEST(idle_ms_refuses_losses_it_does_not_understand) {
    const auto plan = [](const std::function<void(Bytes&)>& edit) {
        Rig rig;
        rig.image = make_image(0x1);  // only row 0 has any role
        rig.set({{{1, 1, 0x806}, kP0}});
        edit(rig.image.bytes);
        return refusal([&] { rig.plan(ms_family, {{"lpwr.ms.0.enabled", false}}); });
    };
    CHECK_EQ(plan([](Bytes&) {}), "accepted");  // with the independent DIFR row as a witness
    CHECK_EQ(plan([](Bytes& bytes) { bytes[kDifr + 11] &= 0xEE; }), "Independent DIFR witness is unavailable");
    CHECK_EQ(plan([](Bytes& bytes) { bytes[kMs + 7 + 1] = 0x80; }),
             "Partial MS aggregate flags are not understood");
}

// ---- media engines ----------------------------------------------------------------------------------------------

TEST(idle_nvdec_rows_edit_and_restore) {
    const Json saved = round_trip(nvdec_family, {{"lpwr.nvdec.0.enabled", false}},
                                  [](Rig& rig) { rig.cells[pstates(12)] = kP8; });
    CHECK_EQ(saved["selected"]["lpwr.nvdec.0.enabled"],
             (Json{{"index", 0}, {"offset", kNvdec + 10}, {"before", 0xB}, {"after", 0xA}}));
    round_trip(nvdec_family, {{"lpwr.nvdec.0.enabled", false}, {"lpwr.nvdec.1.enabled", false}}, [](Rig& rig) {
        rig.switch_off(12);
        rig.cells[role(4)].reset();
    });
}

TEST(idle_nvjpg_uses_its_own_enable_bit) {
    const Json saved = round_trip(media_family, {{"lpwr.nvjpg.0.enabled", false}}, [](Rig& rig) {
        rig.switch_off(15);
        rig.cells[role(6)].reset();
    });
    CHECK_EQ(saved["family"], "nvjpg");
    CHECK_EQ(saved["selected"]["lpwr.nvjpg.0.enabled"]["after"], 4);
}

// ---- refusals ---------------------------------------------------------------------------------------------------

TEST(idle_selection_only_disables_rows_of_one_kind) {
    Rig rig;
    const auto plan = [&](const Family& family, const Json& changes) {
        return refusal([&] { rig.plan(family, changes); });
    };
    CHECK_EQ(plan(gr_family, {{"lpwr.gr_pg.0.enabled", true}}), "GRPG edits may only disable a captured enabled entry");
    CHECK_EQ(plan(gr_family, {{"lpwr.gr_pg.0.enabled", 0}}), "GRPG edits may only disable a captured enabled entry");
    for (const char* key : {"lpwr.gr_pg.5.enabled", "lpwr.gr_pg.00.enabled", "lpwr.gr_pg..enabled", "lpwr.gr_pg.0.x"})
        CHECK_EQ(plan(gr_family, {{key, false}}), "GRPG field index is outside the understood loaded rows");
    CHECK_EQ(plan(ms_family, {{"lpwr.ms.0.enabled", false}, {"power.0.maximum", 1}}),
             "Apply MS disables separately from other BIOS controls");
    CHECK_EQ(plan(difr_family, {{"lpwr.difr.0.enabled", false}, {"lpwr.difr.1.dfpr_enabled", false}}),
             "Apply DIFR row and subfeature disables in separate transactions");
    CHECK_EQ(plan(media_family, {{"lpwr.nvenc.0.enabled", false}, {"lpwr.ofa.0.enabled", false}}),
             "Apply Media LPWR disables separately");
    CHECK_EQ(rig.requests, 0);
    CHECK_EQ(plan(difr_family, {{"lpwr.difr.1.cg_enabled", false}}), "Selected DIFR subfeature is already disabled");
    CHECK_EQ(plan(gr_family, {{"lpwr.gr_pg.2.enabled", false}}), "Selected GRPG entry is absent or already disabled");
}

TEST(idle_other_changes_need_no_driver_read) {
    Rig rig;
    for (const Family* family : {&difr_family, &gr_family, &ms_family, &nvdec_family, &media_family}) {
        CHECK(family->separate);
        CHECK_EQ(rig.plan(*family, {{"power.0.maximum", 1}}), Json::object());
        CHECK_EQ(refusal([&] { family->validate({{"power.0.maximum", 1}}, Json::object()); }), "accepted");
        CHECK(family->verify(nullptr, Json::object(), false).empty());
    }
    CHECK_EQ(rig.requests, 0);
}

TEST(idle_driver_state_must_follow_from_the_image) {
    const auto plan = [](const Family& family, const char* key, const std::function<void(Rig&)>& differ) {
        Rig rig;
        differ(rig);
        return refusal([&] { rig.plan(family, {{key, false}}); });
    };
    CHECK_EQ(plan(difr_family, "lpwr.difr.0.enabled", [](Rig& rig) { rig.cells[pstates(10)] = kBoth; }),
             "Loaded DIFR support or configured masks do not match the bounded BIOS model");
    CHECK_EQ(plan(gr_family, "lpwr.gr_pg.1.enabled", [](Rig& rig) { rig.cells[pstates(0)] = kP0; }),
             "Loaded GRPG membership differs from a consumed BIOS entry");
    CHECK_EQ(plan(ms_family, "lpwr.ms.0.enabled", [](Rig& rig) { rig.cells[support(16)] = 1; }),
             "MS requires independently unsupported controllers 6 and 16");
    CHECK_EQ(plan(ms_family, "lpwr.ms.0.enabled", [](Rig& rig) { rig.cells[feature(4)] = 0xF02127; }),
             "MS before feature disagrees with enabled row flags");
    CHECK_EQ(plan(nvdec_family, "lpwr.nvdec.0.enabled", [](Rig& rig) { rig.cells[role(4)].reset(); }),
             "NVDEC role support disagrees with the loaded row flags");
    // An index row that ends before the route byte of NVDEC still routes GR.
    const auto shorten = [](Rig& rig) {
        const Bytes rows = table(6, {Bytes(12, 0), Bytes(12, 1)});
        std::copy(rows.begin(), rows.end(), rig.image.bytes.begin() + kIndex);
    };
    CHECK_EQ(plan(nvdec_family, "lpwr.nvdec.0.enabled", shorten), "The LPWR index rows carry no NVDEC route");
    CHECK_EQ(plan(gr_family, "lpwr.gr_pg.1.enabled", shorten), "accepted");
    CHECK(contains(plan(gr_family, "lpwr.gr_pg.1.enabled", [](Rig& rig) { rig.image.bytes[kGr + 2] = 6; }),
                   "geometry"));
}

TEST(idle_altered_saved_contracts_are_refused) {
    Rig rig;
    const Json changes = {{"lpwr.ms.0.enabled", false}};
    const Json saved = rig.plan(ms_family, changes);
    const auto altered = [&](const char* path, const Json& value) {
        Json other = saved;
        other[Json::json_pointer(path)] = value;
        return refusal([&] { ms_family.validate(changes, other); }) != "accepted";
    };
    CHECK(altered("/schema", 2));
    CHECK(altered("/schema", 4.0));
    CHECK(altered("/kind", "lpwr_grpg_disable"));
    CHECK(altered("/extra", 1));
    CHECK(altered("/before_image_sha256", std::string(64, 'A')));
    CHECK(altered("/after/controllers/4/configured_pstate_mask", kBoth));
    CHECK(altered("/selected/lpwr.ms.0.enabled/offset", kMs));
    CHECK(altered("/tables/ms/offset", kIndex));      // overlaps the index
    CHECK(altered("/tables/ms/owner", 0x24));
    CHECK(altered("/tables/ms/raw_hex", "1007"));
    CHECK(altered("/tables/perf/row_first_hex", "ff"));
    CHECK(altered("/before/core/controllers/1/available", 1));
    CHECK(altered("/before/core/identity/slot", "0000:00:20.0"));
    CHECK(altered("/before/core/support_hex", nullptr));
    CHECK(altered("/before/mapping_hex", std::string(0x808, '0')));
    CHECK(altered("/before", nullptr));
    CHECK(refusal([&] { ms_family.validate({{"lpwr.ms.1.enabled", false}}, saved); }) != "accepted");
    CHECK(refusal([&] { ms_family.validate(changes, Json::object()); }) != "accepted");
    CHECK(refusal([&] { ms_family.verify(saved["before"], Json::array(), false); }) != "accepted");
}

// ---- the driver read path ---------------------------------------------------------------------------------------

TEST(idle_reads_refuse_unstable_or_altered_replies) {
    Rig rig;
    const auto read = [&] { return refusal([&] { gr_family.read(rig.card.gpu); }); };
    CHECK_EQ(read(), "accepted");

    rig.tamper = [&](std::uint32_t*) { rig.cells[pstates(0)] = rig.requests % 6 < 3 ? kP0 : kBoth; };
    CHECK_EQ(read(), "GRPG routes or controller configuration changed between reads");
    rig.tamper = [](std::uint32_t* parameters) { parameters[4] ^= 1; };  // a reserved word of row 0
    CHECK_EQ(read(), "A low-power reply changed routing or opaque bytes");
    rig.tamper = [](std::uint32_t*) {};
    rig.cells[support(3)] = 2;
    CHECK_EQ(read(), "A low-power availability or support reply is malformed");
}

TEST(idle_ms_mapping_may_settle_once) {
    constexpr Key kMapping{1, 1, 0x808};
    for (const bool settles : {true, false}) {
        Rig rig;
        rig.tamper = [&](std::uint32_t*) { rig.cells[kMapping] = settles && rig.requests > 9 ? 5 : rig.requests; };
        const std::string result = refusal([&] { rig.plan(ms_family, {{"lpwr.ms.0.enabled", false}}); });
        CHECK_EQ(result, settles ? "accepted" : "MS configuration is unavailable: MS mapping or configuration "
                                                "changed between reads");
        CHECK_EQ(rig.requests, 4 * 9);
    }
}

TEST(idle_readback_covers_what_the_saved_contract_needs) {
    Rig rig;
    const auto read = [&](const Family& family, const Json& changes) {
        return read_idle_observation(rig.card.gpu, rig.plan(family, changes));
    };
    CHECK(!read(difr_family, {{"lpwr.difr.0.enabled", false}}).contains("features"));
    CHECK(read(difr_family, {{"lpwr.difr.0.cg_enabled", false}}).contains("features"));
    CHECK(!read(gr_family, {{"lpwr.gr_pg.1.enabled", false}}).contains("main"));
    CHECK(read(gr_family, {{"lpwr.gr_pg.0.enabled", false}, {"lpwr.gr_pg.1.enabled", false}}).contains("main"));
    CHECK(read(ms_family, {{"lpwr.ms.0.enabled", false}}).contains("mapping_hex"));
    for (const Json& unknown : {Json(), Json::object(), Json{{"kind", "lpwr_disable"}, {"schema", 1}},
                                Json{{"kind", "lpwr_ms_disable"}, {"schema", 11}}})
        CHECK_EQ(refusal([&] { read_idle_observation(rig.card.gpu, unknown); }), "Unknown idle power contract");
}

TEST(idle_unavailable_rows_do_not_hide_the_rest) {
    Rig rig;
    rig.cells[support(20)].reset();
    rig.rm_status[pstates(0)] = 0x56;  // this driver cannot report configured masks
    const Json seen = gr_family.read(rig.card.gpu);
    CHECK(seen["states_hex"].is_null());
    CHECK(seen["controllers"]["20"]["supported"].is_null());
    CHECK_EQ(seen["controllers"]["0"]["supported"], true);
    CHECK_EQ(refusal([&] { rig.plan(gr_family, {{"lpwr.gr_pg.1.enabled", false}}); }),
             "GRPG needs available support and a configured Pstate mask");
    rig.rm_status[pstates(0)] = 0x40;
    CHECK(contains(refusal([&] { rig.plan(gr_family, {{"lpwr.gr_pg.1.enabled", false}}); }),
                   "GRPG configuration is unavailable: "));
}
