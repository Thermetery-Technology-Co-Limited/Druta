// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// The route to the kernel driver: adapter selection by PCI address, the escape,
// and the capture of a vendor getter's own packet.
#include "rm_fixture.h"

#include <thread>

using namespace fake;
using druta::win::D3DKMT_ESCAPE;

namespace {

constexpr u32 kGetA612 = 0x2080A612, kPowerInfo = RmDriver::kPowerPolInfo;

struct Reply {
    dc_status status;
    int32_t ntstatus;
    dc_error error;
    std::vector<u32> packet;
    std::string text() const { return error.message; }
};
Reply raw(dc_gpu* gpu, dc_escape_fields fields = {987, 0, 0, 8, 0}) {
    Reply out{DC_OK, 0x7777, sized<dc_error>(), std::vector<u32>(40, 0x5A5A5A5A)};
    out.status = dc_rm_escape_raw(gpu, reinterpret_cast<uint8_t*>(out.packet.data()), out.packet.size() * 4, &fields,
                                  &out.ntstatus, &out.error);
    return out;
}

// A two-card machine. The escape records the adapter it was sent through.
struct Bus {
    Card card;
    Transport wire{card};
    std::vector<D3DKMT_ESCAPE> sent;
    long status = 0;
    explicit Bus(std::vector<Identity> cards = {titan_rtx(), titan_xp()}) : card(std::move(cards)) {
        wire.escape = [this](u32* words, std::size_t, const D3DKMT_ESCAPE& request) {
            sent.push_back(request);
            words[17] = 2;
            return status;
        };
    }
};

dc_rm_transport capture(dc_gpu* gpu, int32_t kind = DC_TRANSPORT_POWER) {
    auto out = sized<dc_rm_transport>();
    CHECK(dc_rm_capture(gpu, kind, &out) == DC_OK);
    int32_t installed = 1, patched = 1;
    uint32_t calls = 0;
    CHECK(dc_hook_test_state(&installed, &patched, &calls) == DC_OK && !installed && !patched);
    return out;
}
dc_rm_observed observed(dc_gpu* gpu) {
    auto out = sized<dc_rm_observed>();
    CHECK(dc_rm_observed_get(gpu, &out) == DC_OK);
    return out;
}
std::vector<u32> packet(u32 command, u32 packet_bytes, u32 params, u32 mark = 0x404) {
    std::vector<u32> words(packet_bytes / 4);
    const u32 header[] = {0x4E564441, 0x10002, packet_bytes, 0x4E562A2A, 0x0500002B};
    std::copy(std::begin(header), std::end(header), words.begin());
    words[13] = mark;
    words[14] = command;
    words[15] = params;
    return words;
}
std::vector<u32> power_packet(u32 mark = 0x404) { return packet(kGetA612, 54420, 54352, mark); }

// Vendor getters that issue scripted escapes, and the driver behind them.
struct Getters {
    Card card;
    Transport wire{card};
    using Step = std::function<void(Getters&)>;
    std::vector<Step> steps;
    int getter_status = 0;
    std::size_t runs = 0;
    nv::PwrPolInfo board{};  // the public board range the power getter reports
    std::vector<bool> patched;  // whether the entry was patched while each escape was forwarded
    std::vector<u32> commands;
    std::function<void(u32*)> reply;
    Getters() {
        wire.escape = [this](u32* words, std::size_t, const D3DKMT_ESCAPE&) -> long {
            patched.push_back(hooked());
            commands.push_back(words[14]);
            if (reply) reply(words);
            return 0;
        };
        card.nvapi[kPowerInfo] = bind<int(void*, void*)>([this](void*, void* data) {
            ++runs;
            for (const Step& step : steps) step(*this);
            if (board.count) {
                board.version = *static_cast<u32*>(data);
                std::memcpy(data, &board, sizeof(board));
            }
            return getter_status;
        });
    }
    void public_range(u32 low, u32 standard, u32 high) {
        board.valid = board.count = 1;
        board.entries[0].min_pcm = low;
        board.entries[0].def_pcm = standard;
        board.entries[0].max_pcm = high;
    }
    static bool hooked() {
        int32_t installed = 0, armed = 0;
        uint32_t calls = 0;
        dc_hook_test_state(&installed, &armed, &calls);
        return armed != 0;
    }
    long issue(std::vector<u32> words, bool in_flight = false) {
        D3DKMT_ESCAPE request{987, 0, 0, 8, words.data(), static_cast<u32>(words.size() * 4), 0};
        if (hooked() || in_flight) return dc_hook_test_entry(&request);
        return reinterpret_cast<druta::win::KmtFn>(card.gdi.at("D3DKMTEscape"))(&request);
    }
};
Getters::Step own(std::vector<u32> words) {
    return [words](Getters& g) { g.issue(words); };
}
Getters::Step foreign(std::vector<u32> words) {
    return [words](Getters& g) { std::thread([&] { g.issue(words); }).join(); };
}
// Enters the hook although the entry is no longer patched: a jump already in flight.
Getters::Step in_flight(std::vector<u32> words) {
    return [words](Getters& g) { g.issue(words, true); };
}

struct PowerTransport {
    dc_status status;
    dc_rm_transport transport;
    dc_error error;
    std::string text() const { return error.message; }
};
PowerTransport power_transport(dc_gpu* gpu) {
    PowerTransport out{DC_OK, sized<dc_rm_transport>(), sized<dc_error>()};
    out.status = dc_rm_power_transport(gpu, &out.transport, &out.error);
    return out;
}

}  // namespace

// ---- adapter selection ------------------------------------------------------------------------------

TEST(transport_escape_goes_to_the_adapter_at_the_paired_address) {
    Bus bus;
    dc_gpu* gpu = bus.card.open(slot(2).c_str());
    REQUIRE(gpu);
    const Reply out = raw(gpu, {987, 11, 12, 13, 14});
    CHECK(out.status == DC_OK);
    CHECK_EQ(out.ntstatus, 0);
    REQUIRE(bus.sent.size() == 1);
    const D3DKMT_ESCAPE& sent = bus.sent[0];
    CHECK_EQ(sent.hAdapter, 222u);  // the caller's adapter handle is never used
    CHECK(sent.hDevice == 11 && sent.Type == 12 && sent.Flags == 13 && sent.hContext == 14);
    CHECK_EQ(sent.PrivateDriverDataSize, 160u);
    CHECK_EQ(out.packet[17], 2u);
    CHECK_EQ(out.packet[16], 0x5A5A5A5Au);
    CHECK(bus.wire.open_adapters.empty());

    bus.wire.adapters[1].handle = 444;  // a new handle for the same card
    CHECK(raw(gpu).status == DC_OK);
    CHECK_EQ(bus.sent.back().hAdapter, 444u);
}

TEST(transport_escape_status_is_returned_to_the_caller) {
    Bus bus;
    bus.status = static_cast<long>(0xC000000D);
    const Reply out = raw(bus.card.open());
    CHECK(out.status == DC_OK);
    CHECK_EQ(static_cast<u32>(out.ntstatus), 0xC000000Du);
    CHECK(bus.wire.open_adapters.empty());
}

TEST(transport_refuses_a_missing_or_ambiguous_address) {
    const struct {
        const char* name;
        std::vector<Transport::Adapter> adapters;
        const char* message;
    } cases[] = {
        {"none", {{222, 2, 0, 0}}, "no adapter at the paired PCI slot 0000:01:00.0"},
        {"function", {{111, 1, 0, 1}}, "no adapter at the paired PCI slot 0000:01:00.0"},
        {"device", {{111, 1, 1, 0}}, "no adapter at the paired PCI slot 0000:01:00.0"},
        {"two", {{111, 1, 0, 0}, {333, 1, 0, 0}}, "2 adapters at the paired PCI slot 0000:01:00.0"},
    };
    for (const auto& c : cases) {
        Bus bus;
        bus.wire.adapters = c.adapters;
        const Reply out = raw(bus.card.open());
        CHECK(out.status == DC_E_UNAVAILABLE && out.error.kind == DC_ERR_TRANSIENT && !out.error.fixed);
        CHECK(out.text().find(c.message) != std::string::npos);
        CHECK(bus.sent.empty() && bus.wire.open_adapters.empty());
    }
}

TEST(transport_an_unreadable_adapter_hides_only_itself) {
    Bus bus;
    bus.wire.query_fail = {222, 333};
    dc_gpu* gpu = bus.card.open();
    CHECK(raw(gpu).status == DC_OK);
    bus.wire.query_fail = {111};
    const Reply out = raw(gpu);
    CHECK(out.status == DC_E_UNAVAILABLE);
    CHECK_EQ(out.error.kind, DC_ERR_TRANSIENT);
    CHECK_EQ(bus.sent.size(), 1u);
    CHECK(bus.wire.open_adapters.empty());
}

TEST(transport_a_failed_enumeration_is_transient) {
    Bus bus;
    bus.wire.enum_status = -1;
    dc_gpu* gpu = bus.card.open();
    const Reply out = raw(gpu);
    CHECK(out.status == DC_E_UNAVAILABLE && out.error.kind == DC_ERR_TRANSIENT);
    CHECK_EQ(out.text(), "D3DKMTEnumAdapters2 failed; nothing was closed");
    bus.wire.enum_status = 0;
    CHECK(raw(gpu).status == DC_OK);
}

TEST(transport_an_address_outside_pci_is_refused_before_any_adapter_is_opened) {
    Identity odd;
    odd.bus = 0x100;
    Bus bus({odd});
    dc_gpu* gpu = bus.card.open();
    REQUIRE(gpu);
    const Reply out = raw(gpu);
    CHECK(out.status == DC_E_UNAVAILABLE && out.error.kind == DC_ERR_INVALID);
    CHECK(out.text().find("0000:100:00.0") != std::string::npos);
    CHECK(bus.sent.empty() && bus.wire.packets.empty());
}

TEST(transport_a_missing_export_is_permanent_and_named) {
    const std::pair<const char*, const char*> cases[] = {
        {"D3DKMTQueryAdapterInfo", "gdi32 lacks D3DKMTQueryAdapterInfo"},
        {"D3DKMTCloseAdapter", "gdi32 lacks D3DKMTCloseAdapter"},
        {"D3DKMTEnumAdapters2", "gdi32 lacks D3DKMTEnumAdapters2; display-name fallback lacks "},
        {"D3DKMTEscape", "XPDM: no D3DKMT escape path; driver escapes are not possible on this image"},
    };
    for (const auto& [name, message] : cases) {
        Bus bus;
        bus.card.gdi.erase(name);
        dc_gpu* gpu = bus.card.open();
        const Reply out = raw(gpu);
        CHECK(out.status == DC_E_UNAVAILABLE && out.error.kind == DC_ERR_UNSUPPORTED && out.error.fixed);
        CHECK_EQ(out.text().rfind(message, 0), 0u);
        CHECK(bus.sent.empty());
        auto capability = sized<dc_escape_capability>();
        CHECK(dc_escape_capability_get(&capability) == DC_OK);
        CHECK(!capability.complete && out.text() == capability.detail);
    }
    Bus bus;
    bus.card.gdi.clear();
    CHECK_EQ(raw(bus.card.open()).text().rfind("gdi32.dll not loadable: ", 0), 0u);
}

// ---- older systems: adapters opened by display name or by device interface ---------------------------

namespace {

// A system without D3DKMTEnumAdapters2. Each row is one output or one display interface.
struct OldSystem {
    struct Row {
        u32 handle, luid_low;
        i32 luid_high;
        u32 bus;
    };
    std::vector<Row> outputs, interfaces;
    std::vector<u32> list_status;  // of the successive interface-list reads
    std::size_t list_reads = 0;
    std::vector<u32> opened;
    std::map<std::string, void*> user32, cfgmgr32;
    Bus bus;

    OldSystem(std::vector<Row> screens, std::vector<Row> devices)
        : outputs(std::move(screens)), interfaces(std::move(devices)) {
        self = this;
        bus.card.gdi.erase("D3DKMTEnumAdapters2");
        bus.wire.adapters.clear();
        for (const auto* rows : {&outputs, &interfaces})
            for (const Row& row : *rows) bus.wire.adapters.push_back({row.handle, row.bus, 0, 0});
        bus.card.gdi["D3DKMTOpenAdapterFromGdiDisplayName"] = bind_kmt([this](void* data) -> long {
            auto& request = *static_cast<druta::win::D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME*>(data);
            return open(outputs, request.DeviceName[0], request);
        });
        bus.card.gdi["D3DKMTOpenAdapterFromDeviceName"] = bind_kmt([this](void* data) -> long {
            auto& request = *static_cast<druta::win::D3DKMT_OPENADAPTERFROMDEVICENAME*>(data);
            return open(interfaces, request.pDeviceName[0], request);
        });
        user32["EnumDisplayDevicesW"] = reinterpret_cast<void*>(enumerate);
        cfgmgr32["CM_Get_Device_Interface_List_SizeW"] = reinterpret_cast<void*>(list_size);
        cfgmgr32["CM_Get_Device_Interface_ListW"] = reinterpret_cast<void*>(list);
        dc_set_export_resolver(resolve, this);
    }
    ~OldSystem() { self = nullptr; }

private:
    static OldSystem* self;
    template <typename Request>
    long open(const std::vector<Row>& rows, char16_t name, Request& request) {
        const Row& row = rows.at(static_cast<std::size_t>(name - u'A'));
        request.hAdapter = row.handle;
        request.LuidLow = row.luid_low;
        request.LuidHigh = row.luid_high;
        opened.push_back(row.handle);
        bus.wire.open_adapters.push_back(row.handle);
        return 0;
    }
    static i32 DRUTA_STDCALL enumerate(const char16_t* parent, u32 index, druta::win::DisplayDeviceW* out, u32) {
        if (parent || index >= self->outputs.size()) return 0;
        out->DeviceName[0] = static_cast<char16_t>(u'A' + index);
        out->StateFlags = 1;
        return 1;
    }
    static u32 DRUTA_STDCALL list_size(u32* length, const void*, const void*, u32) {
        *length = static_cast<u32>(self->interfaces.size() * 2 + 1);
        return 0;
    }
    static u32 DRUTA_STDCALL list(const void*, const void*, char16_t* out, u32 capacity, u32) {
        const std::size_t read = self->list_reads++;
        if (read < self->list_status.size() && self->list_status[read]) return self->list_status[read];
        CHECK(capacity >= self->interfaces.size() * 2 + 1);
        for (std::size_t i = 0; i < self->interfaces.size(); ++i) {
            *out++ = static_cast<char16_t>(u'A' + i);
            *out++ = 0;
        }
        *out = 0;
        return 0;
    }
    static void* DC_CALL resolve(void* context, const char* library, const char* name) {
        auto& system = *static_cast<OldSystem*>(context);
        const std::string which = library;
        static int loaded;
        const std::map<std::string, void*>* table = which == "nvml"     ? &system.bus.card.nvml
                                                    : which == "gdi32"  ? &system.bus.card.gdi
                                                    : which == "user32" ? &system.user32
                                                    : which == "cfgmgr32" ? &system.cfgmgr32
                                                                          : nullptr;
        if (which == "nvapi") {
            if (*name && std::string(name) != "nvapi_QueryInterface") return nullptr;
            return *name ? reinterpret_cast<void*>(query) : &loaded;
        }
        if (!table) return nullptr;
        if (!*name) return &loaded;
        const auto found = table->find(name);
        return found == table->end() ? nullptr : found->second;
    }
    static void* DC_CALL query(unsigned interface) {
        const auto found = self->bus.card.nvapi.find(interface);
        return found == self->bus.card.nvapi.end() ? nullptr : found->second;
    }
};
OldSystem* OldSystem::self = nullptr;

int32_t route() {
    auto capability = sized<dc_escape_capability>();
    CHECK(dc_escape_capability_get(&capability) == DC_OK);
    return capability.method;
}

}  // namespace

TEST(transport_two_outputs_of_one_adapter_are_one_match) {
    OldSystem old({{10, 1, 0, 2}, {20, 2, 3, 1}, {30, 2, 3, 1}}, {});
    dc_gpu* gpu = old.bus.card.open();
    CHECK_EQ(route(), 3);
    CHECK(raw(gpu).status == DC_OK);
    REQUIRE(old.bus.sent.size() == 1);
    CHECK(old.bus.sent[0].hAdapter == 20 || old.bus.sent[0].hAdapter == 30);
    CHECK((old.opened == std::vector<u32>{10, 20, 30}));
    CHECK(old.bus.wire.open_adapters.empty());
}

TEST(transport_outputs_without_one_shared_identity_are_ambiguous) {
    for (const auto& luids : {std::pair<OldSystem::Row, OldSystem::Row>{{20, 12, 1, 1}, {30, 12, 2, 1}},
                              std::pair<OldSystem::Row, OldSystem::Row>{{20, 0, 0, 1}, {30, 0, 0, 1}}}) {
        OldSystem old({luids.first, luids.second}, {{40, 9, 0, 1}});
        const Reply out = raw(old.bus.card.open());
        CHECK(out.status == DC_E_UNAVAILABLE && out.error.kind == DC_ERR_TRANSIENT);
        CHECK(old.bus.sent.empty() && old.bus.wire.open_adapters.empty());
        CHECK_EQ(old.list_reads, 0u);  // an ambiguity is not looked up another way
    }
}

TEST(transport_a_card_without_a_monitor_is_found_through_its_device_interface) {
    OldSystem old({{51, 4, 0, 2}}, {{61, 4, 0, 2}, {72, 8, 0, 1}});
    dc_gpu* gpu = old.bus.card.open();
    old.list_status = {0x1A};  // the list grew between the size and the read
    CHECK(raw(gpu).status == DC_OK);
    CHECK_EQ(old.list_reads, 2u);
    REQUIRE(old.bus.sent.size() == 1);
    CHECK_EQ(old.bus.sent[0].hAdapter, 72u);
    CHECK(old.bus.wire.open_adapters.empty());

    old.list_reads = 0;
    old.list_status = {0x1A, 0x1A, 0x1A, 0x1A};
    const Reply out = raw(gpu);
    CHECK(out.status == DC_E_UNAVAILABLE && out.error.kind == DC_ERR_TRANSIENT);
    CHECK_EQ(old.list_reads, 3u);
    CHECK_EQ(old.bus.sent.size(), 1u);
}

// ---- the capture hook -------------------------------------------------------------------------------

TEST(transport_capture_takes_the_getters_own_packet) {
    Getters g;
    dc_gpu* gpu = g.card.open();
    const std::vector<u32> wanted = power_packet(7766);
    g.steps = {own(packet(0x20800111, 132, 64)), own(wanted), own(power_packet(1))};
    const dc_rm_transport got = capture(gpu);
    REQUIRE(got.captured);
    CHECK_EQ(got.header_count, 17u);
    CHECK(std::equal(got.header, got.header + 17, wanted.begin()));
    CHECK(got.fields.hAdapter == 987 && got.fields.Flags == 8);
    // Every escape reached the driver unpatched, and nothing was intercepted after the match.
    CHECK((g.commands == std::vector<u32>{0x20800111, kGetA612, kGetA612}));
    CHECK((g.patched == std::vector<bool>{false, false, false}));
}

TEST(transport_capture_ignores_another_threads_escape) {
    Getters g;
    dc_gpu* gpu = g.card.open();
    g.steps = {foreign(power_packet(1))};
    CHECK(!capture(gpu).captured);
    CHECK(!observed(gpu).seen);
    CHECK_EQ(g.commands.size(), 1u);  // it was still forwarded
    g.steps = {foreign(power_packet(1)), own(power_packet(2))};
    const dc_rm_transport got = capture(gpu);
    REQUIRE(got.captured);
    CHECK_EQ(got.header[13], 2u);
}

TEST(transport_capture_refuses_an_ambiguous_or_failed_getter) {
    Getters g;
    dc_gpu* gpu = g.card.open();
    g.steps = {own(power_packet(1)), in_flight(power_packet(2))};
    CHECK(!capture(gpu).captured);
    g.steps = {own(power_packet())};
    g.getter_status = -5;
    CHECK(!capture(gpu).captured);
    CHECK(observed(gpu).seen && observed(gpu).packet_bytes == 54420 && observed(gpu).parameter_bytes == 54352);
    g.steps.clear();
    g.getter_status = 0;
    CHECK(!capture(gpu).captured);
    CHECK(!observed(gpu).seen);  // an earlier observation is not reused
}

TEST(transport_capture_needs_consistent_packet_sizes) {
    Getters g;
    dc_gpu* gpu = g.card.open();
    std::vector<u32> lying = power_packet();
    lying[2] = 54424;
    g.steps = {own(lying)};
    CHECK(!capture(gpu).captured && !observed(gpu).seen);
    g.steps = {own(packet(kGetA612, 54424, 54352))};  // not the 68-byte prologue
    CHECK(!capture(gpu).captured);
    CHECK_EQ(observed(gpu).packet_bytes, 54424u);
}

TEST(transport_capture_does_not_run_the_getter_when_it_cannot_hook) {
    const std::pair<const char*, std::function<void(Getters&)>> cases[] = {
        {"no getter", [](Getters& g) { g.card.nvapi.erase(kPowerInfo); }},
        {"generation without a profile", [](Getters& g) { g.card.set_nvml_architecture(9); }},
        {"unknown generation", [](Getters& g) { g.card.set_nvml_architecture(std::nullopt); }},
        {"no escape", [](Getters& g) { g.card.gdi.erase("D3DKMTEscape"); }},
        {"no close", [](Getters& g) { g.card.gdi.erase("D3DKMTCloseAdapter"); }},
        {"page protection refused", [](Getters&) { dc_hook_test_fail_protect(1); }},
    };
    for (const auto& [name, prepare] : cases) {
        Getters g;
        g.steps = {own(power_packet())};
        prepare(g);
        dc_gpu* gpu = g.card.open();
        const bool captured = capture(gpu).captured != 0;
        dc_hook_test_fail_protect(0);
        if (!CHECK(!captured && g.runs == 0)) std::printf("  with %s\n", name);
    }
}

TEST(transport_clock_capture_negotiates_the_newer_block_first) {
    const u32 kRails = id::VoltRailsCtlGet;
    std::vector<u32> old = packet(0x20803213, 716, 648), modern = packet(0x2080B213, 976, 908);
    old[17] = 1;     // one record
    modern[18] = 1;
    for (const bool newer : {true, false}) {
        Getters g;
        std::vector<u32> versions;
        g.card.nvapi[kRails] = bind<int(void*, void*)>([&](void*, void* data) {
            versions.push_back(*static_cast<u32*>(data));
            if (versions.back() == 0x20AC8 && !newer) return -9;
            g.issue(newer ? modern : old);
            return 0;
        });
        dc_gpu* gpu = g.card.open();
        versions.clear();
        const dc_rm_transport got = capture(gpu, DC_TRANSPORT_LEGACY_CLK);
        REQUIRE(got.captured);
        CHECK_EQ(got.header[14], newer ? 0x2080B213u : 0x20803213u);
        CHECK((versions == (newer ? std::vector<u32>{0x20AC8} : std::vector<u32>{0x20AC8, 0x10AC8})));
    }
}

TEST(transport_clock_capture_accepts_only_the_exact_one_record_get) {
    std::vector<u32> good = packet(0x20803213, 716, 648);
    good[17] = 1;
    const auto changed = [&](std::size_t word, u32 value) {
        std::vector<u32> out = good;
        out[word] = value;
        return out;
    };
    const std::vector<Getters::Step> refused[] = {
        {own(changed(17, 2))}, {own(changed(17, 0))}, {own(changed(2, 720))}, {own(changed(14, 0x20803214))},
        {own(changed(15, 652))}, {own(packet(0x20803213, 720, 648))},
        {own(packet(0x20800111, 132, 64)), own(good)},  // interception is not renewed
        {foreign(good), own(good)}, {own(good), in_flight(good)},
    };
    Getters g;
    g.card.nvapi[id::VoltRailsCtlGet] = bind<int(void*, void*)>([&](void*, void* data) {
        if (*static_cast<u32*>(data) != 0x10AC8) return -9;
        for (const auto& step : g.steps) step(g);
        return 0;
    });
    dc_gpu* gpu = g.card.open();
    for (const auto& steps : refused) {
        g.steps = steps;
        CHECK(!capture(gpu, DC_TRANSPORT_LEGACY_CLK).captured);
    }
    g.steps = {own(good)};
    CHECK(capture(gpu, DC_TRANSPORT_LEGACY_CLK).captured);
}

TEST(transport_hook_thunk_bytes) {
    uint8_t out[14] = {};
    uint32_t size = 0;
    CHECK(dc_hook_thunk(0, 0x1122334455667788, 8, out, &size) == DC_OK);
    const uint8_t wide[] = {0xFF, 0x25, 0, 0, 0, 0, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11};
    CHECK(size == 14 && std::equal(std::begin(wide), std::end(wide), out));
    const struct {
        uint64_t address, target;
        uint8_t bytes[5];
    } narrow[] = {{0xFFFFFFF0, 0x10, {0xE9, 0x1B, 0, 0, 0}}, {0x401000, 0x1000, {0xE9, 0xFB, 0xFF, 0xBF, 0xFF}}};
    for (const auto& c : narrow) {
        CHECK(dc_hook_thunk(c.address, c.target, 4, out, &size) == DC_OK);
        CHECK(size == 5 && std::equal(std::begin(c.bytes), std::end(c.bytes), out));
    }
    CHECK(dc_hook_thunk(0, 0, 2, out, &size) == DC_E_ARGUMENT);
}

// ---- the kept power transport -------------------------------------------------------------------------

TEST(transport_power_transport_is_captured_once_and_kept) {
    Getters g;
    dc_gpu* gpu = g.card.open();
    g.steps = {own(power_packet())};
    CHECK(dc_rm_layout_choice_set(gpu, 1, 2) == DC_OK);
    CHECK(power_transport(gpu).status == DC_OK);
    int32_t has = 1;
    u32 choice = 9;
    CHECK(dc_rm_layout_choice_get(gpu, &has, &choice) == DC_OK && !has);  // it belonged to another transport
    CHECK(power_transport(gpu).status == DC_OK);
    CHECK_EQ(g.runs, 1u);
    CHECK(dc_rm_transport_reset(gpu, DC_TRANSPORT_POWER) == DC_OK);
    CHECK(power_transport(gpu).status == DC_OK);
    CHECK_EQ(g.runs, 2u);
}

TEST(transport_a_failed_capture_is_transient_and_an_unknown_layout_is_not) {
    const struct {
        std::vector<u32> packet;
        int getter_status;
        int32_t kind;
        const char* message;
    } cases[] = {
        {packet(0x20800111, 132, 64), 0, DC_ERR_TRANSIENT,
         "unsupported current-policy transport: no recognized power GET captured"},
        {packet(kGetA612, 54424, 54352), 0, DC_ERR_UNSUPPORTED,
         "unsupported current-policy transport: observed 0x2080A612, 54424/54352 bytes"},
        {power_packet(), -5, DC_ERR_TRANSIENT,
         "unsupported current-policy transport: observed 0x2080A612, 54420/54352 bytes, "
         "but the capture did not complete"},
    };
    for (const auto& c : cases) {
        Getters g;
        dc_gpu* gpu = g.card.open();
        g.steps = {own(c.packet)};
        g.getter_status = c.getter_status;
        const PowerTransport out = power_transport(gpu);
        CHECK(out.status == DC_E_FAILED);
        CHECK_EQ(out.error.kind, c.kind);
        CHECK_EQ(out.text(), c.message);
        g.steps = {own(power_packet())};
        g.getter_status = 0;
        CHECK(power_transport(gpu).status == DC_OK);  // the next call captures again
    }
}

TEST(transport_a_missing_escape_explains_the_power_refusal) {
    Getters g;
    g.card.gdi.erase("D3DKMTEscape");
    const PowerTransport out = power_transport(g.card.open());
    CHECK(out.status == DC_E_FAILED);
    CHECK(out.text().find("XPDM: no D3DKMT escape path") != std::string::npos);
}

// ---- the older combined envelope, read passively ------------------------------------------------------

namespace {

constexpr u32 kEnvelope = 0x3518, kRoleGet = 0x20802612, kInfoGet = 0x20802618, kControlGet = 0x2080261A;

std::vector<u32> envelope(u32 command, u32 object = 0x999, u32 mask = 0) {
    std::vector<u32> words(kEnvelope / 4);
    const u32 header[] = {0x4E564441, 0x10002, kEnvelope, 0x4E562A2A, 0x07000047};
    std::copy(std::begin(header), std::end(header), words.begin());
    words[12] = object;
    words[13] = command;
    words[14] = mask;
    return words;
}
void put(u32* words, std::size_t at, std::initializer_list<u32> values) {
    std::copy(values.begin(), values.end(), words + at);
}

}  // namespace

TEST(transport_the_combined_envelope_is_recognized_but_not_written) {
    Getters g;
    g.public_range(73333, 100000, 125556);
    dc_gpu* gpu = g.card.open();
    const auto refusal = [&](std::vector<Getters::Step> steps) {
        g.steps = std::move(steps);
        return power_transport(gpu);
    };
    const PowerTransport out = refusal({own(envelope(kRoleGet)), own(envelope(kInfoGet))});
    CHECK(out.status == DC_E_FAILED && out.error.kind == DC_ERR_UNSUPPORTED);
    CHECK(out.text().find("legacy power-policy envelope") != std::string::npos);
    // One packet, the wrong order or another object is an ordinary failed capture.
    CHECK_EQ(refusal({own(envelope(kRoleGet))}).error.kind, DC_ERR_TRANSIENT);
    CHECK_EQ(refusal({own(envelope(kInfoGet)), own(envelope(kRoleGet))}).error.kind, DC_ERR_TRANSIENT);
    CHECK_EQ(refusal({own(envelope(kRoleGet)), own(envelope(kInfoGet, 0x99A))}).error.kind, DC_ERR_TRANSIENT);
    g.board.count = 0;
    CHECK_EQ(refusal({own(envelope(kRoleGet)), own(envelope(kInfoGet))}).error.kind, DC_ERR_TRANSIENT);
}

TEST(transport_the_combined_envelope_supplies_the_board_definition) {
    enum Damage { none, role, mask, unit, limits };
    for (const Damage damage : {none, role, mask, unit, limits}) {
        Getters g;
        g.public_range(73333, 100000, 125556);
        g.steps = {own(envelope(kRoleGet)), own(envelope(kInfoGet))};
        g.reply = [&](u32* words) {
            words[11] = 1;
            if (words[13] == kRoleGet) {
                words[14] = damage == role ? 0 : 1;
                return;
            }
            words[14] = 0x130;
            words[15] = damage == mask ? 0 : 1u << 9;
            words[21] = 9;  // the board policy
            put(words, (0x70 + 68 * 9) / 4, {0x30, damage == unit ? 1u : 0u, 73333, 100000,
                                             damage == limits ? 120000u : 125556u, 0xFFFFFFFF, 0x0C00072B, 0x1080});
        };
        auto board = sized<dc_legacy_board_info>();
        const dc_status status = dc_cl_legacy_board_info(g.card.open(), &board, nullptr);
        if (damage != none) {
            CHECK(status != DC_OK && board.rated_mw == 0);
            continue;
        }
        CHECK(status == DC_OK);
        CHECK(board.policy == 9 && board.minimum_mw == 73333 && board.rated_mw == 100000 && board.maximum_mw == 125556);
        CHECK(board.past_samples == 43 && board.next_samples == 7);
        CHECK(board.lower_ratio == 3072 && board.upper_ratio == 4224);
    }
}

TEST(transport_the_combined_envelope_feedback_is_all_or_nothing) {
    constexpr u32 kBoard = 2, kPeer = 15, kAll = 1u << kBoard | 1u << kPeer;
    enum Damage { none, missing, target, object, mask, completion, high_bit, unknown_class, projection, version, caller };
    for (int damage = none; damage <= caller; ++damage) {
        Getters g;
        const auto issue = [&](u32 command, u32 selected = 0) {
            const bool other = damage == object || (damage == target && selected == kAll);
            g.issue(envelope(command, static_cast<u32>(kNvapiHandle) + other, selected));
        };
        g.public_range(50000, 100000, 150000);
        g.steps = {[&](Getters&) { issue(kRoleGet); issue(kInfoGet); }};
        g.card.nvapi[id::PowerPolStatus] = bind<int(void*, void*)>([&](void*, void* data) {
            issue(kRoleGet);
            issue(kInfoGet);
            issue(kControlGet, 1u << kBoard);
            put(static_cast<u32*>(data), 1, {1, 0, 0, 100000});
            return 0;
        });
        if (damage != missing)
            g.card.nvapi[0x8B3E7343] = bind<int(void*, void*)>([&](void*, void* data) {
                u32* block = static_cast<u32*>(data);
                CHECK_EQ(block[0], 0x10298u);
                CHECK_EQ(block[1], kAll);
                issue(kControlGet, block[1]);
                block[6 + 10 * kBoard + 1] = 2000;
                put(block, 6 + 10 * kPeer, {6, 109});
                block[6 + 10 * kPeer + 6] = damage == projection ? 0 : 0xFA01;
                if (damage == version) ++block[0];
                return 0;
            });
        std::vector<u32> commands;
        g.reply = [&](u32* words) {
            commands.push_back(words[13]);
            words[11] = 1;
            if (words[13] == kRoleGet) {
                words[14] = 1;
            } else if (words[13] == kInfoGet) {
                put(words, 14, {0x130, damage == high_bit ? kAll | 1u << 16 : kAll});
                words[21] = 0xFF00 | kBoard;
                put(words, 28 + 17 * kBoard, {0x30, 0, 1000, 2000, 3000});
                put(words, 28 + 17 * kPeer, {0x30, damage == unknown_class ? 7u : 11u});
            } else {
                words[16 + 3 * kBoard] = 2000;
                if (words[14] != kAll) return;
                put(words, 15 + 3 * kPeer, {11, 109, 0xFA01});
                if (damage == mask) words[14] ^= 1u << kBoard;
                if (damage == completion) words[11] = 0;
            }
        };
        dc_gpu* gpu = g.card.open();
        commands.clear();
        const auto out = std::make_unique<dc_legacy_feedback>();
        out->size = sizeof(*out);
        out->version = damage == caller ? 2 : 1;
        const dc_status status = dc_cl_legacy_feedback_read(gpu, out.get(), nullptr);
        if (damage == none) {
            CHECK(status == DC_OK);
            CHECK((commands == std::vector<u32>{kRoleGet, kInfoGet, kRoleGet, kInfoGet, kControlGet, kControlGet}));
            CHECK(out->board_policy == kBoard && out->info[1] == kAll && out->control[0] == kAll);
            const u32* peer = out->control + 1 + 3 * kPeer;
            CHECK(peer[0] == 11 && peer[1] == 109 && peer[2] == 0xFA01);
            continue;
        }
        const auto zero = [](u32 word) { return word == 0; };
        if (!CHECK(status != DC_OK && std::all_of(out->info, out->info + 865, zero) &&
                   std::all_of(out->control, out->control + 207, zero)))
            std::printf("  with damage %d\n", damage);
        if (damage == missing || damage == caller) CHECK(commands.empty());
        if (damage == high_bit || damage == unknown_class)
            CHECK(std::find(commands.begin(), commands.end(), kControlGet) == commands.end());
    }
}
