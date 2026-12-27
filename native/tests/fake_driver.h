// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A fake GPU driver behind dc_set_export_resolver. A card is a table of NVML
// exports, a table of NVAPI interfaces and a table of gdi32 exports, all plain
// callables a test can replace, wrap or remove. The rigs below fill those
// tables from state the setters change. The values are inputs to the logic
// under test, not claims about any board.
#pragma once

#include <drutacore/drutacore.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "backend/structs.h"
#include "win/d3dkmt.h"

namespace fake {

namespace nv = druta::backend;
using u32 = std::uint32_t;
using i32 = std::int32_t;

// ---- closures as C function pointers ------------------------------------------------------------

// bind<int(void*, void*)>(lambda) returns a distinct function pointer that calls
// the lambda. Slots are per signature and live until release_callbacks().
inline std::vector<std::function<void()>>& releases() {
    static std::vector<std::function<void()>> all;
    return all;
}

template <typename Signature>
struct Pool;
template <typename R, typename... A>
struct Pool<R(A...)> {
    static constexpr std::size_t kSlots = 192;
    static std::vector<std::function<R(A...)>>& slots() {
        static std::vector<std::function<R(A...)>> all;
        return all;
    }
    template <std::size_t I>
    static R DC_CALL thunk(A... arguments) {
        const std::function<R(A...)> call = slots()[I];  // a copy: the call may replace itself
        return call(arguments...);
    }
    template <std::size_t... I>
    static void* address(std::size_t index, std::index_sequence<I...>) {
        static R(DC_CALL* const table[])(A...) = {&thunk<I>...};
        return reinterpret_cast<void*>(table[index]);
    }
    static void* bind(std::function<R(A...)> call) {
        if (slots().empty()) releases().push_back([] { slots().clear(); });
        if (slots().size() == kSlots) std::abort();
        slots().push_back(std::move(call));
        return address(slots().size() - 1, std::make_index_sequence<kSlots>{});
    }
};
template <typename Signature>
void* bind(std::function<Signature> call) {
    return Pool<Signature>::bind(std::move(call));
}
inline void release_callbacks() {
    for (const auto& release : releases()) release();
    releases().clear();
}

// gdi32 entry points use the system calling convention, one structure pointer each.
void* bind_kmt(std::function<long(void*)> call);

// ---- the card -----------------------------------------------------------------------------------

struct Identity {
    u32 domain = 0, bus = 1, device = 0, devid = 0x1E02, subsys = 0x12A010DE;
    std::string name = "TITAN RTX", uuid = "GPU-aaaa", vbios = "90.02.0B.00.01";
};
Identity titan_rtx();
Identity titan_xp();  // bus 2

// One driver call: its export or interface name and the values that matter.
struct Call {
    std::string name;
    std::vector<std::int64_t> values;
    bool operator==(const Call& other) const { return name == other.name && values == other.values; }
};

inline constexpr std::uintptr_t kNvmlHandle = 0x1000, kNvapiHandle = 0x2000;  // card i is base + i

class Card {
public:
    // Identity, enumeration and every public telemetry reader of a Turing-class card.
    explicit Card(std::vector<Identity> cards = {titan_rtx()});
    virtual ~Card();
    Card(const Card&) = delete;
    Card& operator=(const Card&) = delete;

    std::vector<Identity> cards;
    std::map<std::string, void*> nvml;  // export name -> function
    std::map<u32, void*> nvapi;         // QueryInterface id -> function
    std::map<std::string, void*> gdi;   // export name -> function; empty: gdi32 does not load
    bool with_nvml = true, with_nvapi = true;

    std::vector<Call> calls;  // what the rigs log; clear() before the step under test
    std::size_t count(const std::string& name) const;
    std::vector<Call> named(const std::string& name) const;
    void log(std::string name, std::vector<std::int64_t> values = {}) { calls.push_back({std::move(name), std::move(values)}); }

    void set_nvml_architecture(std::optional<u32> value);  // NVML's enum; nullopt: the export answers "not supported"
    void nvml_u32(const std::string& name, u32 value, int status = 0);
    void nvapi_u32(u32 id, u32 value, int status = 0);

    // status(handle, struct*) filled through the packet's own layout.
    template <typename S>
    void nvapi_struct(u32 id, std::function<int(S&)> fill) {
        nvapi[id] = bind<int(void*, void*)>([fill](void*, void* data) { return fill(*static_cast<S*>(data)); });
    }

    // Virtual time: waits advance it and are logged here in milliseconds.
    std::vector<u32> sleeps;
    double now = 1000.0;

    dc_gpu* open(const char* slot = nullptr);
    void close();  // the handle open() returned; the destructor also does it
    dc_gpu* gpu = nullptr;

private:
    static void* DC_CALL resolve(void* self, const char* library, const char* name);
    static void DC_CALL sleep(u32 milliseconds);
    static double DC_CALL clock();
    void identity_exports();
    void telemetry_exports();
};

// Interface ids the rigs serve.
namespace id {
inline constexpr u32 ThermalSettings = 0xE3640A56, ThermalSensors = 0x65FE3AAD, PowerTopo = 0xEDCF624E,
                     PowerPolStatus = 0x70916171, VoltRailsStatus = 0x465F9BCF, DynPstates = 0x60DED2ED,
                     PerfDecrease = 0x7F7F4600, CurrentPstate = 0x927DA4F6, RamType = 0x57F7CAAC,
                     VoltCtrlGet = 0x9DF23CA1, VoltCtrlSet = 0xB9306D9B, AllClocks = 0xDCB616C3,
                     AllClocksPriv = 0x1BD69F49, BoostLock = 0xE440B867, VfLockSet = 0x39442CFB,
                     Pstates20Get = 0x6FF81213, Pstates20Set = 0x0F4DAE6B, CoolerSettings = 0xDA141340,
                     CoolerLevelsSet = 0x891FA0AE, CoolerRestore = 0x8F6ED0FB, TachReading = 0x5F608315,
                     FanCoolersControl = 0x814B209F, FanCoolersStatus = 0x35AED5E8,
                     FanCoolersSetControl = 0xA58971A5, VfpCurve = 0x21537AD4, BoostTableGet = 0x23F1B133,
                     BoostTableSet = 0x0733E009, ClkDomCtlGet = 0xF58938F5, ClkDomCtlSet = 0xD14B69CF,
                     ClkMeasureFreq = 0x527FC458, VoltRailsCtlGet = 0xA3070DB0, VoltRailsCtlSet = 0x87C55C8A,
                     VoltRailsAbs = 0x5D0634EE, ForcePstate = 0x025BFB10;
}  // namespace id

// ---- rigs: each adds one feature's getters and setters over state ---------------------------------

// gdi32's adapter enumeration and D3DKMTEscape. adapters: handle, bus, device, function.
struct Transport {
    explicit Transport(Card& card);
    struct Adapter {
        u32 handle, bus, device, function;
    };
    std::vector<Adapter> adapters{{111, 1, 0, 0}, {222, 2, 0, 0}, {333, 3, 0, 0}};
    int enum_status = 0;
    std::vector<u32> query_fail;  // handles whose address query fails
    // Answers one escape: the packet words, in place, and the request around them.
    std::function<long(u32* words, std::size_t count, const druta::win::D3DKMT_ESCAPE& request)> escape;
    std::vector<std::vector<u32>> packets;  // every escape's words as they arrived
    std::vector<u32> open_adapters;         // enumerated and not closed yet
};

// The 780-byte lock table and the voltage-control block.
struct Lock {
    explicit Lock(Card& card);
    std::vector<nv::LockEntry> table;
    u32 flags = 0xF00D;
    std::optional<u32> reported_count;  // unset: table.size()
    int get_status = 0, set_status = 0, volt_get_status = 0, volt_set_status = 0;
    bool reassert = false;            // the setter answers 0 and changes nothing
    bool fail_get_after_set = false;  // the getter stops answering after one accepted write
    i32 boost_percent = 25;
    std::array<u32, 8> boost_unknown{};
};

struct VfRow {
    u32 volt_uv, freq_khz;
};
std::vector<VfRow> turing_rows(std::size_t count = 128);
std::vector<VfRow> pascal_rows();  // 80 core rows and four memory rows

// The V/F curve and its delta table. A mask with more bits than rows fails.
struct Curve {
    explicit Curve(Card& card, std::vector<VfRow> rows = turing_rows());
    std::vector<VfRow> rows;
    std::array<i32, nv::kVfpPoints> deltas{};
    int curve_status = 0, get_status = 0, set_status = 0;
};

// NVML clock offsets, the locked-clock pair, the clock grid and the P-state table.
struct Clocks {
    explicit Clocks(Card& card);
    struct Offset {
        i32 offset, low, high;
    };
    struct Delta {
        i32 value, low, high;
        u32 flags;
    };
    std::map<u32, Offset> offsets{{0, {0, -1000, 1000}}, {2, {0, -2000, 6000}}};  // NVML clock type
    std::map<u32, Delta> p0{{0, {0, -1000000, 1000000, 1}}, {4, {0, -500500, 1500500, 1}}};  // NVAPI domain
    std::vector<u32> grid;  // graphics clocks at the top memory clock
    int set_status = 0, pstates_set_status = 0, lock_status = 0, reset_status = 0;
    bool apply = true;  // false: the NVML setter answers 0 and changes nothing
};
std::vector<u32> gp102_clocks();

// NVML fan policies, the client coolers and (classic) the single cooler.
struct Fans {
    explicit Fans(Card& card, bool classic = false);
    struct Nvml {
        u32 policy, level;
    };
    struct Client {
        u32 id, level, mode;
    };
    std::vector<Nvml> nvml{{0, 41}, {0, 42}};
    std::vector<Client> client{{5, 40, 0}, {7, 55, 0}};
    struct {
        u32 level = 44, policy = 16, default_policy = 16;
    } cooler;
    int set_status = 0;
    int settle_after = 0;  // a write becomes visible after this many reads

private:
    void tick();
    void write(std::function<void()> apply);
    std::vector<std::pair<int, std::function<void()>>> pending_;
};

// The 0x61A4 clock-control block (version 0x261A4).
struct ClockDomains {
    explicit ClockDomains(Card& card, bool blackwell = false);
    struct Entry {
        i32 mode, freq_khz, nvvdd_uv, msvdd_uv;
    };
    static constexpr u32 kVersion = 0x000261A4, kBytes = 0x61A4;
    std::array<Entry, 32> entries;
    u32 accepted = 0x3FF;  // any other mask bit fails the whole GET
    int get_status = 0, set_status = 0;
    std::optional<std::size_t> fail_after;  // GETs fail with fail_status once this many succeeded
    int fail_status = -5;
    std::optional<std::size_t> fail_times;
    u32 echo_version = kVersion;
    bool echo_mask = true, drift = false, reassert = false;
    std::size_t gets = 0, successes = 0, failed = 0;
    std::vector<std::vector<u32>> sets;  // every SET's words
    // Word index of a control's field, and of the opaque filler the GET serves elsewhere.
    std::size_t mode_word(u32 control) const { return word(control, 0); }
    std::size_t freq_word(u32 control) const { return word(control, 1); }
    std::size_t nvvdd_word(u32 control) const { return word(control, 2); }
    std::size_t msvdd_word(u32 control) const { return word(control, 3); }

private:
    std::size_t word(u32 control, int field) const;
    bool blackwell_;
};

// Both rail getters and the setter over one record set.
struct Rails {
    explicit Rails(Card& card);
    static constexpr u32 kV1 = 0x00010AC8, kV2 = 0x00020AC8;
    static constexpr std::size_t kBytes = 0xAC8;
    std::map<u32, std::array<i32, 4>> control{{0, {0, 0, 0, 0}}};  // rail -> signed requests
    std::map<u32, i32> control_type;                               // rail -> the record's first word
    std::map<u32, std::array<u32, 7>> live{{0, {1, 800000, 1068750, 1093750, 1125000, 1068750, 650000}}};
    u32 control_version = kV2, live_version = kV1;
    u32 boost_uv = 0;
    int control_status = 0, live_status = 0, set_status = 0;
    bool reassert = false;
    // Applied after an accepted SET, for example to move the live limits.
    std::function<void()> after_set;
    std::vector<std::vector<u32>> sets;
};

// ---- small readers over the C ABI ------------------------------------------------------------------

template <typename S>
S sized() {
    S value{};
    value.size = sizeof(S);
    return value;
}
inline std::string slot(u32 bus, u32 device = 0) {
    char out[24];
    std::snprintf(out, sizeof(out), "0000:%02x:%02x.0", bus, device);
    return out;
}

}  // namespace fake
