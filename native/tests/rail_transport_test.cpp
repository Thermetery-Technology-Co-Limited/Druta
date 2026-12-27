// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// The voltage-rail RM packets, and the splice that turns the driver's own rail GET into one SET.
#include "fake_driver.h"
#include "test.h"

#include <algorithm>
#include <thread>

using namespace fake;

namespace {

using Words = std::vector<u32>;
using Bytes = std::vector<std::uint8_t>;

// The understood wire layouts. Word numbers count from the start of the escape packet; a rail's record is
// its type word, then the four signed requests in microvolts. valid -1: the layout has no such word.
struct Wire {
    u32 packet, params, get, set, mask, boost, record0, stride, type;
    int valid;
};
constexpr Wire kWires[] = {{1104, 1036, 0x2080B213, 0x2080F214, 18, 19, 20, 8, 5, 7},
                           {976, 908, 0x2080B213, 0x2080F214, 18, 19, 20, 7, 2, -1},
                           {716, 648, 0x20803213, 0x20803214, 17, 18, 19, 5, 1, -1}};
constexpr u32 kCommand = 14, kParams = 15, kStatus = 16;
constexpr const char* kForeign = "Another driver thread interrupted rail detection. Retry the write.";
const std::string kPreserve = "Could not preserve the current native rail record: ";

const Wire* wire_of(std::size_t bytes) {
    for (const Wire& one : kWires)
        if (one.packet == bytes) return &one;
    return nullptr;
}
// A rail GET request in which every word the layout does not define is a distinct opaque value.
Words get_packet(const Wire& wire, u32 mask = 1) {
    Words words(wire.packet / 4);
    for (u32 k = 0; k < words.size(); ++k) words[k] = 0x55660000 + k;
    words[kCommand] = wire.get;
    words[kParams] = wire.params;
    words[kStatus] = 0;
    words[wire.mask] = mask;
    return words;
}
Words unrelated_packet(u32 bytes = 1104, u32 command = 0x20800123) {
    Words words(bytes / 4);
    for (u32 k = 0; k < words.size(); ++k) words[k] = 0x77880000 + k;
    if (words.size() > kCommand) words[kCommand] = command;
    return words;
}
// `words` as a SET of these records: only the words the writer owns differ.
Words as_set(Words words, const Wire& wire, const std::vector<dc_rail_record>& records, u32 boost) {
    words[kCommand] = wire.set;
    words[wire.boost] = boost;
    for (const dc_rail_record& record : records) {
        const u32 base = wire.record0 + record.rail * wire.stride;
        words[base] = wire.type;
        for (u32 k = 0; k < 4; ++k) words[base + 1 + k] = static_cast<u32>(record.values[k]);
        if (wire.valid >= 0) words[base + wire.valid] = 1;
    }
    return words;
}
Bytes bytes_of(const Words& words) {
    Bytes out(words.size() * 4);
    std::memcpy(out.data(), words.data(), out.size());
    return out;
}
dc_status prepare(const Bytes& packet, u32 mask, const std::vector<dc_rail_record>& records, u32 boost, Bytes& out) {
    out.assign(packet.size(), 0);
    std::size_t needed = 0;
    return dc_rail_prepare_write(packet.data(), packet.size(), mask, records.data(), records.size(), boost, out.data(),
                                 out.size(), &needed);
}
dc_status recognize(const Bytes& packet, u32 mask) {
    u32 index = 0;
    return dc_rail_recognize(packet.data(), packet.size(), mask, &index);
}
std::string summary(const Bytes& packet) {
    char text[256] = {};
    std::size_t needed = 0;
    CHECK(dc_rail_packet_summary(packet.data(), packet.size(), text, sizeof text, &needed) == DC_OK);
    return text;
}

const dc_rail_record kRecord{0, {-12500, 0, 7, INT32_MIN}};

// A driver whose control getter issues the scripted escapes, each through gdi32's patched entry while it is
// patched and straight to the driver otherwise.
struct Splice {
    struct Step {
        Words packet;
        bool foreign = false;  // issued from another thread
        bool forced = false;   // enters the hook although the entry is not patched
    };
    Card card;
    Transport transport{card};
    std::vector<Step> steps;
    int getter_status = 0;
    long get_status = 0, set_status = 0;
    u32 get_rm = 0, set_rm = 0;
    std::optional<u32> reply_params, reply_size;

    std::vector<std::pair<u32, u32>> getter_calls;  // version and mask word
    std::vector<bool> armed;                        // before each step, then after the last

    Splice() {
        card.nvapi[id::VoltRailsCtlGet] = bind<int(void*, void*)>([this](void*, void* data) {
            const auto* block = static_cast<const u32*>(data);
            getter_calls.push_back({block[0], block[1]});
            for (Step& step : steps) {
                armed.push_back(patched());
                if (step.foreign) std::thread([&] { issue(step); }).join();
                else issue(step);
            }
            armed.push_back(patched());
            return getter_status;
        });
        transport.escape = [this](u32* words, std::size_t count, const druta::win::D3DKMT_ESCAPE& request) -> long {
            const Wire* wire = wire_of(count * 4);
            if (!wire) return 0;
            if (words[kCommand] == wire->set) {
                words[kStatus] = set_rm;
                return set_status;
            }
            if (words[kCommand] != wire->get) return 0;
            words[kStatus] = get_rm;
            if (wire->mask == 18) words[17] = 0xFF;  // a header word only the reply carries
            for (std::size_t k = wire->record0; k < count; ++k) words[k] = 0x99000000u + static_cast<u32>(k);
            if (reply_params) words[kParams] = *reply_params;
            if (reply_size) const_cast<druta::win::D3DKMT_ESCAPE&>(request).PrivateDriverDataSize = *reply_size;
            return get_status;
        };
    }
    static bool patched() {
        std::int32_t installed = 0, is_patched = 0;
        u32 calls = 0;
        dc_hook_test_state(&installed, &is_patched, &calls);
        return is_patched != 0;
    }
    void issue(Step& step) {
        druta::win::D3DKMT_ESCAPE request{};
        request.hAdapter = 111;
        request.pPrivateDriverData = step.packet.data();
        request.PrivateDriverDataSize = static_cast<u32>(step.packet.size() * 4);
        if (step.forced || patched()) dc_hook_test_entry(&request);
        else reinterpret_cast<druta::win::KmtFn>(card.gdi.at("D3DKMTEscape"))(&request);
    }
    dc_rail_write_result write(const std::vector<dc_rail_record>& records = {kRecord}, u32 mask = 1, u32 boost = 25,
                               u32 version = Rails::kV2) {
        auto request = sized<dc_rail_write_request>();
        request.control_version = version;
        request.rail_mask = mask;
        request.record_count = static_cast<u32>(records.size());
        std::copy(records.begin(), records.end(), request.records);
        request.boost = boost;
        auto result = sized<dc_rail_write_result>();
        CHECK(dc_rail_write_locked(card.open(), &request, &result) == DC_OK);
        std::int32_t installed = 1, is_patched = 1;
        u32 calls = 0;
        CHECK(dc_hook_test_state(&installed, &is_patched, &calls) == DC_OK && !installed && !is_patched);
        return result;
    }
    std::size_t set_count() const {
        return std::count_if(transport.packets.begin(), transport.packets.end(), [](const Words& words) {
            const Wire* wire = wire_of(words.size() * 4);
            return wire && words[kCommand] == wire->set;
        });
    }
};

bool nothing_written(const Splice& splice, const dc_rail_write_result& result) {
    return !result.done && !result.has_status && !result.has_protocol && splice.set_count() == 0;
}
std::string no_packet(int status) {
    return "The driver did not emit a recognized rail-control packet. Nothing was written. Getter status: " +
           std::to_string(status) + ". Copy rail diagnostics for this driver.";
}

}  // namespace

TEST(rail_transport_known_layouts) {
    REQUIRE(dc_rail_layout_count() == 3);
    for (u32 k = 0; k < 3; ++k) {
        dc_rail_layout got{};
        CHECK(dc_rail_layout_at(k, &got) == DC_OK);
        const Wire& wire = kWires[k];
        CHECK(got.packet_size == wire.packet && got.params_size == wire.params && got.get_command == wire.get &&
              got.set_command == wire.set && got.mask_word == wire.mask && got.boost_word == wire.boost &&
              got.record0 == wire.record0 && got.record_stride == wire.stride && got.record_type == wire.type &&
              got.valid_word == wire.valid);
    }
    dc_rail_layout beyond{};
    CHECK(dc_rail_layout_at(3, &beyond) == DC_E_ARGUMENT);
}

TEST(rail_transport_a_set_changes_only_the_owned_words) {
    const std::vector<dc_rail_record> both{{0, {-1, 2, -3, 4}}, {1, {5, -6, 7, INT32_MIN}}};
    for (const Wire& wire : kWires) {
        Bytes out;
        CHECK(prepare(bytes_of(get_packet(wire, 3)), 3, both, 42, out) == DC_OK);
        CHECK(out == bytes_of(as_set(get_packet(wire, 3), wire, both, 42)));
        // One rail: the other rail's record stays exactly as it was read.
        for (const dc_rail_record& one : both) {
            const u32 mask = 1u << one.rail;
            CHECK(prepare(bytes_of(get_packet(wire, mask)), mask, {one}, 100, out) == DC_OK);
            CHECK(out == bytes_of(as_set(get_packet(wire, mask), wire, {one}, 100)));
        }
    }
}

TEST(rail_transport_refuses_packets_it_does_not_understand) {
    for (const Wire& wire : kWires) {
        const Bytes good = bytes_of(get_packet(wire));
        CHECK(recognize(good, 1) == DC_OK);
        std::vector<Bytes> bad(2, good);
        bad[0].pop_back();
        bad[1].push_back(0);
        for (const auto& [word, value] : {std::pair<u32, u32>{kCommand, wire.set}, {kParams, wire.params - 4},
                                          {wire.mask, 2}, {wire.mask, 3}, {wire.mask, 0}}) {
            Words words = get_packet(wire);
            words[word] = value;
            bad.push_back(bytes_of(words));
        }
        for (const Bytes& packet : bad) {
            Bytes out;
            CHECK(recognize(packet, 1) == DC_E_UNRECOGNIZED);
            CHECK(prepare(packet, 1, {kRecord}, 20, out) == DC_E_UNRECOGNIZED);
            CHECK(std::all_of(out.begin(), out.end(), [](std::uint8_t byte) { return byte == 0; }));
        }
    }
}

TEST(rail_transport_validates_mask_records_and_boost) {
    const Bytes packet = bytes_of(get_packet(kWires[0]));
    const dc_rail_record other{1, {1, 2, 3, 4}}, beyond{2, {1, 2, 3, 4}};
    Bytes out;
    CHECK(prepare(packet, 0, {}, 20, out) == DC_E_MASK);
    CHECK(prepare(packet, 4, {beyond}, 20, out) == DC_E_MASK);
    CHECK(prepare(packet, 1, {}, 20, out) == DC_E_RECORDS);
    CHECK(prepare(packet, 1, {other}, 20, out) == DC_E_RECORDS);
    CHECK(prepare(packet, 1, {kRecord, other}, 20, out) == DC_E_RECORDS);
    CHECK(prepare(packet, 1, {kRecord, kRecord}, 20, out) == DC_E_RECORDS);
    CHECK(prepare(packet, 1, {kRecord}, 101, out) == DC_E_RANGE);
    CHECK(prepare(packet, 1, {kRecord}, 0, out) == DC_OK);
    std::size_t needed = 0;
    CHECK(dc_rail_prepare_write(packet.data(), packet.size(), 1, &kRecord, 1, 20, out.data(), 1103, &needed) ==
          DC_E_BUFFER);
    CHECK_EQ(needed, std::size_t{1104});
}

TEST(rail_transport_summary_names_only_understood_layouts) {
    Words words = get_packet(kWires[0]);
    words[kStatus] = 0x12345678;
    CHECK_EQ(summary(bytes_of(words)), "rail packet size=1104 command=0x2080B213 params=1036 status=0x12345678 "
                                       "layout=1104/1036 operation=get mask=0x1");
    words[kCommand] = 0x2080F214;
    CHECK(summary(bytes_of(words)).find("operation=set") != std::string::npos);
    CHECK_EQ(summary(bytes_of(unrelated_packet(68, 0x20800123))),
             "rail packet size=68 command=0x20800123 params=2005401615 status=0x77880010 layout=unknown");
    CHECK_EQ(summary(Bytes(5)), "rail packet size=5 layout=unknown");
}

TEST(rail_transport_splice_sends_one_set_built_from_the_drivers_reply) {
    const std::vector<dc_rail_record> both{kRecord, {1, {-6250, -1, 7, 800000}}};
    for (const Wire& wire : kWires)
        for (u32 version : {Rails::kV2, Rails::kV1})  // the getter's version does not choose the wire layout
            for (u32 mask : {1u, 3u}) {
                const std::vector<dc_rail_record> records(both.begin(), both.begin() + (mask == 3 ? 2 : 1));
                Splice splice;
                splice.steps = {{get_packet(wire, mask)}};
                const dc_rail_write_result result = splice.write(records, mask, 25, version);
                CHECK(result.done && result.has_status && result.status == 0);
                CHECK_EQ(std::string(result.error), "");
                CHECK(result.has_protocol && result.get_command == wire.get && result.set_command == wire.set &&
                      result.packet_size == wire.packet && result.getter_version == version);
                CHECK((splice.getter_calls == std::vector<std::pair<u32, u32>>{{version, mask}}));
                REQUIRE(splice.transport.packets.size() == 2);
                CHECK(splice.transport.packets[0] == get_packet(wire, mask));
                // The request's own header, then the records as the driver returned them, unknown words included.
                Words current = get_packet(wire, mask);
                for (u32 k = wire.record0; k < current.size(); ++k) current[k] = 0x99000000u + k;
                CHECK(splice.transport.packets[1] == as_set(current, wire, records, 25));
            }
}

TEST(rail_transport_splice_forwards_unrelated_escapes_unchanged) {
    Splice splice;
    for (u32 bytes : {1104u, 64u, 8196u}) splice.steps.push_back({unrelated_packet(bytes)});
    splice.steps.push_back({get_packet(kWires[0])});
    const dc_rail_write_result result = splice.write();
    CHECK(result.done && result.status == 0);
    CHECK((splice.armed == std::vector<bool>{true, true, true, true, false}));  // off once the SET went out
    REQUIRE(splice.transport.packets.size() == 5);
    for (std::size_t k = 0; k < 3; ++k) CHECK(splice.transport.packets[k] == splice.steps[k].packet);
    CHECK_EQ(result.observed_count, 2u);  // packets outside 68 to 8192 bytes are not inspected
}

TEST(rail_transport_splice_stops_watching_after_sixteen_calls) {
    Splice splice;
    for (u32 k = 0; k < 17; ++k) splice.steps.push_back({unrelated_packet(1104, 0x20800123 + k)});
    splice.steps.push_back({get_packet(kWires[0])});
    const dc_rail_write_result result = splice.write();
    CHECK(nothing_written(splice, result));
    CHECK_EQ(std::string(result.error), no_packet(0));
    CHECK_EQ(result.observed_count, 8u);
    CHECK_EQ(std::count(splice.armed.begin(), splice.armed.end(), true), 16);
    CHECK_EQ(splice.transport.packets.size(), std::size_t{18});  // every escape still reached the driver
}

TEST(rail_transport_splice_refuses_when_another_thread_interferes) {
    for (const std::vector<Splice::Step>& steps :
         {std::vector<Splice::Step>{{get_packet(kWires[0]), true}},
          std::vector<Splice::Step>{{unrelated_packet(), true}, {get_packet(kWires[0])}},
          std::vector<Splice::Step>{{unrelated_packet(), true}, {get_packet(kWires[0]), false, true}}}) {
        Splice splice;
        splice.steps = steps;
        const dc_rail_write_result result = splice.write();
        CHECK(nothing_written(splice, result));
        CHECK_EQ(std::string(result.error), kForeign);
        CHECK_EQ(result.observed_count, 0u);  // another thread's packet is never inspected
        CHECK_EQ(splice.transport.packets.size(), steps.size());
    }
}

TEST(rail_transport_splice_never_sends_a_second_set) {
    Splice splice;
    splice.steps = {{get_packet(kWires[0])}, {get_packet(kWires[0])}, {get_packet(kWires[0]), false, true}};
    const dc_rail_write_result result = splice.write();
    CHECK(result.done && result.status == 0);
    CHECK_EQ(splice.set_count(), std::size_t{1});
    CHECK_EQ(splice.transport.packets.size(), std::size_t{4});
}

TEST(rail_transport_splice_does_not_write_over_a_failed_get) {
    struct Failure {
        void (*arrange)(Splice&);
        u32 boost;
        const char* why;
    };
    for (const Failure& one : {
             Failure{[](Splice& s) { s.get_status = static_cast<i32>(0xC0000001); }, 25,
                     "native GET failed (NTSTATUS 0xC0000001, RM 0x00000000)"},
             Failure{[](Splice& s) { s.get_rm = 0x57; }, 25, "native GET failed (NTSTATUS 0x00000000, RM 0x00000057)"},
             Failure{[](Splice& s) { s.reply_params = 904; }, 25,
                     "native GET response does not match its request layout and mask"},
             Failure{[](Splice& s) { s.reply_size = 1100; }, 25, "native GET changed the packet buffer or size"},
             Failure{[](Splice&) {}, 101, "boost must be an integer from 0 through 100"}}) {
        Splice splice;
        splice.steps = {{get_packet(kWires[0])}};
        one.arrange(splice);
        const dc_rail_write_result result = splice.write({kRecord}, 1, one.boost);
        CHECK(nothing_written(splice, result));
        CHECK_EQ(std::string(result.error), kPreserve + one.why);
        CHECK(!splice.armed.back());
    }
    Splice splice;
    splice.steps = {{get_packet(kWires[0])}};
    const dc_rail_write_result result = splice.write({{1, {0, 0, 0, 0}}}, 1);
    CHECK(nothing_written(splice, result));
    CHECK_EQ(std::string(result.error), kPreserve + "requested_mask must exactly match the record rails");
}

TEST(rail_transport_splice_reports_a_refused_set) {
    struct Refusal {
        long status;
        u32 rm, reported;
    };
    for (const Refusal& one : {Refusal{static_cast<i32>(0xC0000001), 0, 0xC0000001}, Refusal{-1, 0, 0xFFFFFFFF},
                               Refusal{0, 0x57, 0x57}}) {
        Splice splice;
        splice.steps = {{get_packet(kWires[0])}};
        splice.set_status = one.status;
        splice.set_rm = one.rm;
        const dc_rail_write_result result = splice.write();
        CHECK(result.done && result.has_status && result.has_protocol);
        CHECK_EQ(result.status, one.reported);
        CHECK_EQ(splice.set_count(), std::size_t{1});
    }
}

TEST(rail_transport_splice_without_a_rail_packet_reports_the_getter_status) {
    for (int status : {0, -1, 7}) {
        Splice splice;
        splice.steps = {{unrelated_packet()}, {get_packet(kWires[0], 3)}};  // and a GET for other rails
        splice.getter_status = status;
        const dc_rail_write_result result = splice.write();
        CHECK(nothing_written(splice, result));
        CHECK_EQ(std::string(result.error), no_packet(status));
        CHECK_EQ(result.observed_count, 2u);
    }
}

TEST(rail_transport_splice_needs_the_escape_export_and_the_patch) {
    for (const char* unused : {"D3DKMTEnumAdapters2", "D3DKMTQueryAdapterInfo", "D3DKMTCloseAdapter"}) {
        Splice splice;
        splice.steps = {{get_packet(kWires[0])}};
        splice.card.gdi.erase(unused);
        CHECK(splice.write().done);
    }
    const auto refused = [](Splice& splice) {
        splice.steps = {{get_packet(kWires[0])}};
        const dc_rail_write_result result = splice.write();
        CHECK(nothing_written(splice, result));
        CHECK(splice.getter_calls.empty() && splice.transport.packets.empty());
        return std::string(result.error);
    };
    {
        Splice splice;
        splice.card.gdi.erase("D3DKMTEscape");
        CHECK_EQ(refused(splice), "XPDM: no D3DKMT escape path; driver escapes are not possible on this image");
    }
    {
        Splice splice;
        splice.card.gdi.clear();
        CHECK_EQ(refused(splice).rfind("gdi32.dll not loadable: ", 0), std::size_t{0});
    }
    Splice splice;
    dc_hook_test_fail_protect(1);
    const std::string why = refused(splice);
    dc_hook_test_fail_protect(0);
    CHECK_EQ(why, "Could not inspect the driver rail request. Nothing was written.");
}
