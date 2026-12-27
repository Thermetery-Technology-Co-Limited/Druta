// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// Edits of the BIOS clock fields against a fake driver with three clock domains
// and three linked or separate VPstates. The numbers are not those of any card.
#include "overrides/clocks.h"

#include <array>
#include <functional>
#include <map>
#include <utility>

#include "fake_driver.h"
#include "test.h"

using namespace druta::ui::overrides;

namespace {

// The rows of the clock table and their API domain bits.
constexpr std::size_t kGpc = 0, kXbar = 2, kDram = 5;
constexpr std::int64_t kTable = 0x1000, kFactory = 0x2000;
constexpr std::size_t row_at(std::size_t row) { return kClockHeader + row * kClockRow; }

Json table_binding(std::size_t row) {
    return {{"schema", 1},           {"table_version", 0x50}, {"bios_row_type", 2}, {"bios_index", row},
            {"bios_hal_selector", 0}, {"table_offset", kTable}, {"header_size", 13},  {"entry_size", 15},
            {"entry_count", 6},      {"subentry_count", 3},   {"subentry_size", 7}};
}
Json field(const std::string& key, const char* domain, const char* encoding, int width, int scale, std::int64_t offset,
           int mhz) {
    return {{"key", key},     {"domain", domain}, {"units", "MHz"},      {"encoding", encoding},
            {"width", width}, {"scale", scale},   {"mask", nullptr},     {"offsets", {offset}},
            {"current", mhz}, {"capability", "editable"}, {"clock_table_version", 0x50}};
}
Json range(std::size_t row, const char* domain, bool maximum, int mhz) {
    const std::int64_t entry = kTable + 13 + static_cast<std::int64_t>(row) * (15 + 3 * 7);
    Json one = field("clock." + std::to_string(row) + (maximum ? ".maximum" : ".minimum"), domain, "h", 2, 1,
                     entry + (maximum ? 5 : 3), mhz);
    one["clock_binding"] = table_binding(row);
    return one;
}
Json factory(int record, int mhz) {
    const bool rated = record >= 2;
    const std::int64_t at = kFactory + 7 + 5 * record;
    const char* const domain = record == 1 ? "DRAM" : "GPC";
    Json one = field("factory." + std::to_string(record) + (rated ? ".rated" : ".offset"), domain, rated ? "I" : "i", 4,
                     1000, at + 1, mhz);
    one["factory_flag_offset"] = at;
    one[rated ? "factory_rated" : "factory_effective"] = true;
    if (rated) one["factory_enabled"] = mhz != 0;
    one["factory_binding"] = {{"schema", 1},       {"table_offset", kFactory}, {"header_hex", "10070502050201"},
                              {"record_index", record}, {"record_offset", at}, {"domain", domain},
                              {"clock_binding", table_binding(record == 1 ? kDram : kGpc)}};
    return one;
}
Image test_image() {
    return {{},
            {{"fields",
              {range(kGpc, "GPC", false, -500), range(kGpc, "GPC", true, 1000), range(kXbar, "XBAR", false, -200),
               range(kXbar, "XBAR", true, 400), range(kDram, "DRAM", false, -1000), range(kDram, "DRAM", true, 1500),
               factory(0, 30), factory(1, 0), factory(2, 1500), factory(3, 1700)}}}};
}
Json& image_field(Image& image, const std::string& key) {
    for (Json& one : image.inspection["fields"])
        if (one["key"] == key) return one;
    std::abort();
}

struct Rig {
    static constexpr std::uint32_t kInfoGet = 0x20809019, kVpInfoGet = 0x2080A0A4, kVpControlGet = 0x2080A0A6,
                                   kQueryGet = 0x2080A026;
    enum { kBase = 1, kPeer, kBoost };  // VPstates

    fake::Card card;
    fake::Transport transport{card};
    fake::Curve curve{card};
    fake::ClockDomains requests{card, true};
    Bytes info = Bytes(kClockInfo), vp_info = Bytes(0x10744), vp_control = Bytes(0x87A0);
    std::function<long(fake::u32* words)> fault;  // after the answer
    Image image = test_image();

    Rig() {
        put32(info, 4, 1u << kGpc | 1u << kXbar | 1u << kDram);
        info[8] = 0x50;
        clock(kGpc, 1, -500, 1000, 30000);
        clock(kXbar, 2, -200, 400, 30000);
        clock(kDram, 16, -1000, 1500, 0);
        info[row_at(kXbar) + 0x3C] = 1 << 2;  // its third subentry is enabled and of type 1
        info[row_at(kXbar) + 0x40 + 2 * 24] = 1;
        for (const std::size_t row : {kGpc, kXbar, kDram}) requests.entries[row].mode = 15;
        requests.entries[kGpc].freq_khz = 150000;

        vp_info[0] = vp_control[0] = 3;
        vp_info[4] = vp_control[4] = 1 << kBase | 1 << kPeer | 1 << kBoost;
        vp_info[36] = 0x30;
        put32(vp_info, 40, 6);
        for (const auto& [index, mhz] : {std::pair{kBase, 1500}, {kPeer, 1500}, {kBoost, 1700}}) {
            vp_info[44 + 15 + static_cast<std::size_t>(index)] = static_cast<std::uint8_t>(index);
            put16(vp_info, frequency(index) - 6, 0x0303);
            put16(vp_control, 0x28 + 0x88 * static_cast<std::size_t>(index), 0x0303);
            put16(vp_info, frequency(index) + 4, mhz);
            load(index, mhz);
        }

        card.nvapi[DC_CLOCK_BIOS_INFO_EXPORT] = fake::bind<int(void*, void*)>([](void*, void*) { return -1; });
        card.nvapi_struct<fake::nv::ClkFreqs>(fake::id::AllClocks, [this](fake::nv::ClkFreqs& shown) {
            if (shown.clockType > 2) return -1;
            shown.domain[0] = {1, shown.clockType ? khz(shown.clockType == 1 ? kBase : kBoost) : 1935000};
            return 0;
        });
        transport.escape = [this](fake::u32* words, std::size_t count, const auto&) -> long {
            Bytes query;
            if (words[14] == kQueryGet) {
                query.resize(0x214);
                std::memcpy(query.data(), words + 17, query.size());
                const auto selected = u32(query, 0);
                const int index = selected == 0x800   ? kBase
                                  : selected == 0x200 ? kPeer
                                  : selected == 0x400 ? kBoost
                                                      : 0;
                if (!index || u32(query, 16) != 3) return -1;
                query[4] = static_cast<std::uint8_t>(index);
                put32(query, 20 + 8, khz(index));
            }
            const std::map<fake::u32, const Bytes*> answers{
                {kInfoGet, &info}, {kVpInfoGet, &vp_info}, {kVpControlGet, &vp_control}, {kQueryGet, &query}};
            const auto answer = answers.find(words[14]);
            if (answer == answers.end() || answer->second->size() != 4 * (count - 17)) return -1;
            std::memcpy(words + 17, answer->second->data(), answer->second->size());
            words[11] = 1;
            return fault ? fault(words) : 0;
        };
        capture();
    }
    void capture() {
        dc_rm_transport captured{};
        captured.size = sizeof(captured);
        captured.captured = 1;
        captured.header_count = 17;
        const fake::u32 header[17] = {0x4E564441, 0x10002, 68 + 54352, 0x4E562A2A, 0x0500002B, 0, 0, 0, 0,
                                      0,          0,       0,          0,          0,          0x2080A612, 54352};
        std::copy(std::begin(header), std::end(header), captured.header);
        dc_rm_transport_set(card.gpu ? card.gpu : card.open(), DC_TRANSPORT_POWER, &captured);
    }
    void clock(std::size_t row, std::uint32_t domain, int minimum, int maximum, int offset_khz) {
        info[row_at(row)] = info[row_at(row) + 1] = 16;
        put32(info, row_at(row) + 4, domain);
        put16(info, row_at(row) + 0x26, minimum);
        put16(info, row_at(row) + 0x28, maximum);
        put32(info, row_at(row) + 0x30, static_cast<std::uint32_t>(offset_khz));
    }
    // The GPC frequency of a VPstate: current, -, reference and original MHz.
    static std::size_t frequency(int index) { return 0x4C + 0x108 * static_cast<std::size_t>(index) + 6; }
    void load(int index, int mhz) {
        put16(vp_info, frequency(index), mhz);
        put16(vp_info, frequency(index) + 6, mhz);
        put16(vp_control, 0x28 + 0x88 * static_cast<std::size_t>(index) + 6, mhz);
    }
    std::uint32_t khz(int index) const { return u16(vp_info, frequency(index)) * 1000u; }

    Json plan(const Family& family, const Json& changes) { return family.plan(card.gpu, image, changes); }
    std::vector<std::string> verify(const Family& family, const Json& saved, bool restore) {
        return family.verify(family.read(card.gpu), saved, restore);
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

Fault fault_of(const std::function<void()>& run) {
    try {
        run();
    } catch (const Error& error) {
        return error.fault;
    }
    return Fault::invalid;  // not one a read answers with below
}

// The contract of an edit: it validates, and the driver counts as restored
// before apply changes it and as edited afterwards, never as both.
Json round_trip(Rig& rig, const Family& family, const Json& changes, const std::function<void()>& apply) {
    const Json saved = rig.plan(family, changes);
    CHECK_EQ(saved["selected"].size(), changes.size());
    family.validate(changes, saved);
    if (family.validate_image) family.validate_image(rig.image, changes, saved);
    CHECK_EQ(rig.verify(family, saved, true).size(), changes.size());
    CHECK(refusal([&] { rig.verify(family, saved, false); }) != "accepted");
    apply();
    CHECK_EQ(rig.verify(family, saved, false).size(), changes.size());
    CHECK(refusal([&] { rig.verify(family, saved, true); }) != "accepted");
    return saved;
}

}  // namespace

TEST(override_clock_range_edit_and_restore) {
    Rig rig;
    const Family& family = clock_table_family;
    CHECK(rig.plan(family, {{"power.0.maximum", 1}}).empty());
    const Json changes{{"clock.0.maximum", 1200}, {"clock.2.minimum", -250}};
    const Json saved = round_trip(rig, family, changes, [&] {
        rig.clock(kGpc, 1, -500, 1200, 30000);
        rig.clock(kXbar, 2, -250, 400, 30000);
    });
    // Neither another domain's range nor the user's own request may move with it.
    const char* const differs =
        "Clock range, full INFO peers or retained user requests differ from the exact expectation";
    rig.requests.entries[kGpc].freq_khz = 165000;
    CHECK_EQ(refusal([&] { rig.verify(family, saved, false); }), differs);
    rig.requests.entries[kGpc].freq_khz = 150000;
    rig.clock(kDram, 16, -1000, 1600, 0);
    CHECK_EQ(refusal([&] { rig.verify(family, saved, false); }), differs);

    Json tampered = saved;
    tampered["after"]["info_hex"] = saved["before"]["info_hex"];
    CHECK_EQ(refusal([&] { family.validate(changes, tampered); }),
             "Clock contract changes an unselected header, peer or user request");
    CHECK_EQ(refusal([&] { family.validate({{"clock.0.maximum", 1200}}, saved); }),
             "Clock changes and saved contracts disagree");
}

TEST(override_clock_range_keeps_the_retained_request_valid) {
    Rig rig;
    const auto plan = [&](const Json& changes) { return refusal([&] { rig.plan(clock_table_family, changes); }); };
    CHECK_EQ(plan({{"clock.0.maximum", 150}}), "accepted");
    CHECK_EQ(plan({{"clock.0.maximum", 149}}),
             "The selected retained user-clock request is outside the proposed range");
    CHECK_EQ(plan({{"clock.0.maximum", 100}, {"clock.0.minimum", 101}}), "Selected clock range would become inverted");
    CHECK_EQ(plan({{"clock.0.maximum", 1000.5}}), "Clock range requires a whole MHz value");
    CHECK_EQ(plan({{"clock.0.maximum", 32768}}), "Clock range exceeds signed 16-bit MHz");
    rig.requests.entries[kGpc].mode = 8;  // the request of this domain is of another kind
    CHECK_EQ(plan({{"clock.0.maximum", 900}}), "Tightening needs the selected type15 user-clock request");
    CHECK_EQ(plan({{"clock.0.maximum", 1100}}), "accepted");
}

TEST(override_clock_range_needs_the_image_the_driver_loaded) {
    const Json change{{"clock.0.maximum", 1200}};
    const auto plan = [&](const std::function<void(Rig&)>& alter) {
        Rig rig;
        alter(rig);
        return refusal([&] { rig.plan(clock_table_family, change); });
    };
    CHECK_EQ(plan([](Rig& r) { image_field(r.image, "clock.0.maximum")["current"] = 1001; }),
             "BIOS clock peer or raw field differs from the active bound");
    CHECK_EQ(plan([](Rig& r) { image_field(r.image, "clock.0.maximum")["capability"] = "read-only"; }),
             "Selected BIOS range is not editable");
    CHECK_EQ(plan([](Rig& r) { put32(r.info, row_at(kXbar) + 4, 1); }),
             "Selected runtime API domain is not unique and one-bit");
    CHECK_EQ(plan([](Rig& r) { r.info[row_at(kGpc)] = 17; }),
             "Selected runtime row does not match the v50 programmable builder");
    Rig rig;
    CHECK_EQ(refusal([&] { rig.plan(clock_table_family, {{"clock.0.maximum", 1200}, {"factory.0.offset", 1}}); }),
             "Apply BIOS ranges and factory clock deltas in separate transactions");
    // GPC and DRAM of the older table are covered by the public offset range; other domains are not.
    for (const char* key : {"clock.0.maximum", "clock.2.maximum"})
        image_field(rig.image, key)["clock_table_version"] = 0x40;
    CHECK(rig.plan(clock_table_family, change).empty());
    CHECK_EQ(rig.plan(clock_table_family, {{"clock.2.maximum", 500}})["selected"].size(), 1u);
}

TEST(override_clock_read_recovery_and_partial_capability) {
    Rig rig;
    int failures = 1;
    rig.fault = [&](fake::u32*) { return failures && failures-- ? -1L : 0L; };
    const auto read = [&] { clock_table_family.read(rig.card.gpu); };
    CHECK(fault_of(read) == Fault::transient);  // a failed transport is dropped, and here nothing captures another
    rig.capture();
    CHECK_EQ(clock_table_family.read(rig.card.gpu)["rows"]["2"].dump(),
             R"({"api_domain_mask":2,"base_type":16,"maximum_mhz":400,"minimum_mhz":-200,"type":16})");

    // Without the user's requests the ranges stay readable, but nothing can be promised about an edit.
    rig.requests.get_status = -1;
    rig.capture();
    const Json seen = clock_table_family.read(rig.card.gpu);
    CHECK(seen["user_control"].is_null() && seen["user_control_error"].is_string());
    rig.capture();
    CHECK_EQ(refusal([&] { rig.plan(clock_table_family, {{"clock.0.maximum", 1200}}); }),
             "Complete user-clock requests are unavailable");

    rig.card.nvapi.erase(DC_CLOCK_BIOS_INFO_EXPORT);
    CHECK(fault_of(read) == Fault::unsupported);
}

TEST(override_clock_receipt_scope) {
    Rig rig;
    const Json changes{{"clock.0.maximum", 1200}, {"power.0.maximum", 5}}, ranges{{"clock.0.maximum", 1200}};
    const ClockScope scope = clock_bios_scope(rig.image.inspection, changes);
    CHECK(scope.table_version == 0x50 && scope.changes == ranges);
    Json receipt{{"changes", changes},
                 {"clock_bios_contract_version", 1},
                 {"clock_bios_table_version", scope.table_version},
                 {"clock_bios_changes", scope.changes},
                 {"clock_bios_contracts", rig.plan(clock_table_family, changes)}};
    const std::string slot = fake::slot(1);
    CHECK_EQ(refusal([&] { validate_clock_bios_receipt(receipt, slot); }), "accepted");
    CHECK_EQ(refusal([&] { validate_clock_bios_receipt({{"changes", changes}}, slot); }), "accepted");  // older receipt
    CHECK_EQ(refusal([&] { validate_clock_bios_receipt(receipt, fake::slot(2)); }),
             "Saved BIOS clock contract does not match the selected GPU");
    Json one = receipt;
    one.erase("clock_bios_contracts");
    CHECK_EQ(refusal([&] { validate_clock_bios_receipt(one, slot); }), "Missing or unrecognized BIOS clock contracts");
    one = receipt;
    one["clock_bios_changes"] = one["clock_bios_contracts"] = Json::object();
    CHECK_EQ(refusal([&] { validate_clock_bios_receipt(one, slot); }),
             "Saved BIOS clock contracts omit or change selected fields");
    one["clock_bios_table_version"] = 0x40;  // verified through the public range instead
    CHECK_EQ(refusal([&] { validate_clock_bios_receipt(one, slot); }), "accepted");

    image_field(rig.image, "clock.2.maximum")["clock_table_version"] = 0x40;
    CHECK_EQ(refusal([&] { clock_bios_scope(rig.image.inspection, {{"clock.0.maximum", 1}, {"clock.2.maximum", 1}}); }),
             "Selected BIOS clock table is not understood; refresh the preview");
}

TEST(override_factory_offset_edit_and_restore) {
    Rig rig;
    const Family& family = factory_clock_family;
    // The GPC offset also reaches XBAR; the DRAM one does not.
    const Json saved = round_trip(rig, family, {{"factory.0.offset", 45}, {"factory.1.offset", -100}}, [&] {
        rig.clock(kGpc, 1, -500, 1000, 45000);
        rig.clock(kXbar, 2, -200, 400, 45000);
        rig.clock(kDram, 16, -1000, 1500, -100000);
    });
    const char* const differs = "Factory clock INFO or retained user tuning requests differ from expectation";
    rig.curve.deltas[3] = 15000;  // a V/F point the user tuned
    CHECK_EQ(refusal([&] { rig.verify(family, saved, false); }), differs);
    rig.curve.deltas[3] = 0;
    rig.clock(kXbar, 2, -200, 400, 30000);
    CHECK_EQ(refusal([&] { rig.verify(family, saved, false); }), differs);
    CHECK(rig.card.named("BoostTableSet").empty() && rig.card.named("ClkDomCtlSet").empty());
}

TEST(override_factory_offset_refusals) {
    Rig rig;
    const auto plan = [&](const Json& changes) { return refusal([&] { rig.plan(factory_clock_family, changes); }); };
    CHECK_EQ(plan({{"factory.0.offset", 0.5}}), "Factory offset requires whole MHz");
    CHECK_EQ(plan({{"factory.0.offset", 2147484}}), "Factory offset exceeds signed kHz encoding");
    CHECK_EQ(plan({{"factory.0.offset", 1}, {"power.0.maximum", 1}}),
             "Apply factory offsets separately from other BIOS fields");
    CHECK_EQ(plan({{"factory.4.offset", 1}}), "Only array-A effective factory offsets can be changed");
    CHECK(factory_clock_family.plan(rig.card.gpu, rig.image, {{"power.0.maximum", 1}}).empty());

    const Json change{{"factory.0.offset", 45}}, saved = rig.plan(factory_clock_family, change);
    image_field(rig.image, "factory.0.offset")["current"] = 15;
    CHECK_EQ(plan(change), "Loaded factory delta differs from the selected BIOS record");
    CHECK_EQ(refusal([&] { factory_clock_family.validate_image(rig.image, change, saved); }),
             "Factory BIOS binding changed since preview");
    // An XBAR that is not coupled to GPC keeps its own delta.
    rig.image = test_image();
    rig.info[row_at(kXbar) + 0x3C] = 0;
    CHECK_EQ(rig.plan(factory_clock_family, change)["selected"]["factory.0.offset"]["indices"].dump(), "[0]");
    // Applying one without the coupled row would leave a half-loaded offset.
    Json omitted = saved;
    omitted["selected"]["factory.0.offset"]["indices"] = {0};
    CHECK_EQ(refusal([&] { factory_clock_family.validate(change, omitted); }),
             "Saved factory targets omit, duplicate or change an affected domain");
    rig.card.nvapi.erase(fake::id::BoostTableGet);
    CHECK(fault_of([&] { rig.plan(factory_clock_family, change); }) == Fault::unsupported);
}

TEST(override_rated_clock_edit_and_restore) {
    {
        Rig rig;  // base and the linked VPstate share a reference frequency
        const Json saved = round_trip(rig, rated_clock_family, {{"factory.2.rated", 1530}}, [&] {
            rig.load(Rig::kBase, 1530);
            rig.load(Rig::kPeer, 1530);
        });
        rig.load(Rig::kBoost, 1715);
        CHECK_EQ(refusal([&] { rig.verify(rated_clock_family, saved, false); }),
                 "Rated metadata or retained clock requests differ from expectation");
        rig.load(Rig::kBoost, 1700);
        rig.requests.entries[kGpc].freq_khz = 0;
        CHECK_EQ(refusal([&] { rig.verify(rated_clock_family, saved, false); }),
                 "Rated metadata or retained clock requests differ from expectation");
    }
    Rig rig;
    round_trip(rig, rated_clock_family, {{"factory.3.rated", 1750}}, [&] { rig.load(Rig::kBoost, 1750); });
}

TEST(override_rated_clock_refusals) {
    Rig rig;
    const auto plan = [&](const Json& changes) { return refusal([&] { rig.plan(rated_clock_family, changes); }); };
    const char* const range = "Rated clock exceeds unsigned 16-bit MHz; use Restore to remove an override";
    CHECK_EQ(plan({{"factory.2.rated", 0}}), range);
    CHECK_EQ(plan({{"factory.2.rated", 65536}}), range);
    CHECK_EQ(plan({{"factory.2.rated", true}}), "Rated clock requires whole MHz");
    CHECK_EQ(plan({{"factory.2.rated", 1530}, {"factory.3.rated", 1750}}),
             "Apply one rated clock separately from other BIOS fields");
    CHECK_EQ(plan({{"factory.5.rated", 1530}}), "Unrecognized factory clock field");

    const Json change{{"factory.2.rated", 1530}};
    image_field(rig.image, "factory.2.rated")["current"] = 1485;
    CHECK_EQ(plan(change), "Loaded rated clock differs from the enabled BIOS record");
    // A record the image leaves disabled has no value to compare: the driver's own clock is the baseline.
    image_field(rig.image, "factory.2.rated")["current"] = 0;
    CHECK_EQ(plan(change), "Rated enable flag and stored frequency disagree");
    image_field(rig.image, "factory.2.rated")["factory_enabled"] = false;
    CHECK_EQ(plan(change), "accepted");

    rig.image = test_image();
    Json saved = rig.plan(rated_clock_family, change);
    saved["selected"]["factory.2.rated"]["indices"] = {1};
    CHECK_EQ(refusal([&] { rated_clock_family.validate(change, saved); }),
             "Rated contract changes an unselected field or omits a linked record");
    rig.vp_control[0x28 + 0x88 + 6] ^= 1;  // a user request on top of the rated clock
    CHECK_EQ(plan(change), "VPstate active/original frequency requests disagree");
}

TEST(override_rated_clock_read_is_bounded) {
    Rig rig;
    int queries = 0;
    rig.fault = [&](fake::u32* words) {
        if (words[14] == Rig::kQueryGet && ++queries == 3) put32(rig.info, row_at(kGpc) + 0x30, 31000);
        return 0L;
    };
    // The driver changed between the two samples; the second attempt sees one state.
    const Json seen = rated_clock_family.read(rig.card.gpu);
    CHECK_EQ(seen["stable_reads"], 2);
    CHECK_EQ(queries, 12);
    rig.card.nvapi.erase(fake::id::AllClocks);
    CHECK(fault_of([&] { rated_clock_family.read(rig.card.gpu); }) == Fault::unsupported);
}
