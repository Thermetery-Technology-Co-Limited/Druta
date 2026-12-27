// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "fake_driver.h"

#include "backend/nvapi.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace fake {
namespace {

using druta::win::D3DKMT_ADAPTERADDRESS;
using druta::win::D3DKMT_CLOSEADAPTER;
using druta::win::D3DKMT_ENUMADAPTERS2;
using druta::win::D3DKMT_ESCAPE;
using druta::win::D3DKMT_QUERYADAPTERINFO;

Card* active = nullptr;  // the sleep and clock hooks carry no context

void put(void* pointer, u32 value) { std::memcpy(pointer, &value, sizeof(value)); }
void put_text(void* pointer, const std::string& text, std::size_t size) {
    const std::size_t length = std::min(text.size(), size - 1);
    std::memcpy(pointer, text.data(), length);
    static_cast<char*>(pointer)[length] = '\0';
}
std::size_t mask_bits(const u32 (&masks)[4]) {
    std::size_t bits = 0;
    for (u32 mask : masks)
        for (; mask; mask &= mask - 1) ++bits;
    return bits;
}
const char* DC_CALL error_text(int status) {
    switch (status) {
        case 0: return "Success";
        case 2: return "Invalid Argument";
        case 3: return "Not Supported";
        case 4: return "Insufficient Permissions";
        default: return "Unknown Error";
    }
}
int copy_clocks(const std::vector<u32>& wanted, void* count, void* values) {
    u32 capacity;
    std::memcpy(&capacity, count, sizeof(capacity));
    put(count, static_cast<u32>(wanted.size()));
    if (!values || capacity < wanted.size()) return 7;  // insufficient size
    std::memcpy(values, wanted.data(), wanted.size() * sizeof(u32));
    return 0;
}

std::vector<std::function<long(void*)>>& kmt_slots() {
    static std::vector<std::function<long(void*)>> all;
    return all;
}
template <std::size_t I>
long DRUTA_STDCALL kmt_thunk(void* request) {
    const auto call = kmt_slots()[I];
    return call(request);
}
template <std::size_t... I>
void* kmt_address(std::size_t index, std::index_sequence<I...>) {
    static const druta::win::KmtFn table[] = {&kmt_thunk<I>...};
    return reinterpret_cast<void*>(table[index]);
}

}  // namespace

void* bind_kmt(std::function<long(void*)> call) {
    constexpr std::size_t kSlots = 32;
    if (kmt_slots().empty()) releases().push_back([] { kmt_slots().clear(); });
    if (kmt_slots().size() == kSlots) std::abort();
    kmt_slots().push_back(std::move(call));
    return kmt_address(kmt_slots().size() - 1, std::make_index_sequence<kSlots>{});
}

Identity titan_rtx() { return {}; }
Identity titan_xp() { return {0, 2, 0, 0x1B02, 0x119A10DE, "TITAN Xp", "GPU-bbbb", "86.02.39.00.01"}; }

// ---- Card -------------------------------------------------------------------------------------------

Card::Card(std::vector<Identity> all) : cards(std::move(all)) {
    if (active) std::abort();  // one installed driver at a time
    active = this;
    identity_exports();
    telemetry_exports();
    dc_set_export_resolver(resolve, this);
    dc_set_sleep_hook(sleep);
    dc_set_clock_hook(clock);
}
Card::~Card() {
    close();
    dc_set_export_resolver(nullptr, nullptr);
    dc_set_sleep_hook(nullptr);
    dc_set_clock_hook(nullptr);
    active = nullptr;
    release_callbacks();
}

void* DC_CALL Card::resolve(void* self, const char* library, const char* name) {
    auto& card = *static_cast<Card*>(self);
    const std::string which = library;
    static int loaded;
    const auto find = [&](const std::map<std::string, void*>& table) {
        const auto found = table.find(name);
        return found == table.end() ? nullptr : found->second;
    };
    if (which == "nvml" && card.with_nvml) return *name ? find(card.nvml) : &loaded;
    if (which == "gdi32" && !card.gdi.empty()) return *name ? find(card.gdi) : &loaded;
    if (which == "nvapi" && card.with_nvapi) {
        if (!*name) return &loaded;
        if (std::strcmp(name, "nvapi_QueryInterface") != 0) return nullptr;
        void*(DC_CALL* const query)(unsigned) = [](unsigned wanted) -> void* {
            const auto found = active->nvapi.find(wanted);
            return found == active->nvapi.end() ? nullptr : found->second;
        };
        return reinterpret_cast<void*>(query);
    }
    return nullptr;
}
void DC_CALL Card::sleep(u32 milliseconds) {
    active->sleeps.push_back(milliseconds);
    active->now += milliseconds / 1000.0;
}
double DC_CALL Card::clock() { return active->now; }

dc_gpu* Card::open(const char* where) {
    close();
    if (dc_gpu_open(where, &gpu) != DC_OK) gpu = nullptr;
    return gpu;
}
void Card::close() {
    if (gpu) dc_gpu_close(gpu);
    gpu = nullptr;
}

std::vector<Call> Card::named(const std::string& name) const {
    std::vector<Call> found;
    for (const Call& call : calls)
        if (call.name == name) found.push_back(call);
    return found;
}
std::size_t Card::count(const std::string& name) const { return named(name).size(); }

void Card::set_nvml_architecture(std::optional<u32> value) {
    nvml_u32("nvmlDeviceGetArchitecture", value.value_or(0), value ? 0 : 3);
}
void Card::nvml_u32(const std::string& name, u32 value, int status) {
    nvml[name] = bind<int(void*, void*)>([=](void*, void* out) { put(out, value); return status; });
}
void Card::nvapi_u32(u32 interface, u32 value, int status) {
    nvapi[interface] = bind<int(void*, void*)>([=](void*, void* out) { put(out, value); return status; });
}

void Card::identity_exports() {
    const auto card_of = [this](void* handle, std::uintptr_t base) -> const Identity& {
        const std::uintptr_t index = reinterpret_cast<std::uintptr_t>(handle) - base;
        if (index >= cards.size()) {
            std::fprintf(stderr, "the core passed a handle the fake driver never issued\n");
            std::abort();
        }
        return cards[index];
    };

    nvml["nvmlInit_v2"] = bind<int()>([] { return 0; });
    nvml["nvmlDeviceGetCount_v2"] = bind<int(void*)>([this](void* out) {
        put(out, static_cast<u32>(cards.size()));
        return 0;
    });
    nvml["nvmlDeviceGetHandleByIndex_v2"] = bind<int(unsigned, void**)>([](unsigned index, void** out) {
        *out = reinterpret_cast<void*>(kNvmlHandle + index);
        return 0;
    });
    nvml["nvmlDeviceGetPciInfo_v3"] = bind<int(void*, void*)>([=](void* device, void* out) {
        const Identity& one = card_of(device, kNvmlHandle);
        const u32 words[] = {one.domain, one.bus, one.device, one.devid << 16 | 0x10DE, one.subsys};
        std::memcpy(static_cast<char*>(out) + 16, words, sizeof(words));
        return 0;
    });
    const auto text = [&](const char* name, std::string Identity::*field) {
        nvml[name] = bind<int(void*, void*, unsigned)>([=](void* device, void* out, unsigned size) {
            put_text(out, card_of(device, kNvmlHandle).*field, size);
            return 0;
        });
    };
    text("nvmlDeviceGetName", &Identity::name);
    text("nvmlDeviceGetUUID", &Identity::uuid);
    text("nvmlDeviceGetVbiosVersion", &Identity::vbios);
    nvml["nvmlSystemGetDriverVersion"] = bind<int(void*, unsigned)>([](void* out, unsigned size) {
        put_text(out, "581.57", size);
        return 0;
    });
    nvml["nvmlErrorString"] = reinterpret_cast<void*>(error_text);

    using namespace nv::nvapi_id;
    nvapi[Initialize] = bind<int()>([] { return 0; });
    nvapi[EnumPhysicalGPUs] = bind<int(void**, void*)>([this](void** handles, void* count) {
        for (std::size_t i = 0; i < cards.size(); ++i) handles[i] = reinterpret_cast<void*>(kNvapiHandle + i);
        put(count, static_cast<u32>(cards.size()));
        return 0;
    });
    nvapi[GetPCIIdentifiers] = bind<int(void*, void*, void*, void*, void*)>(
        [=](void* handle, void* devid, void* subsys, void*, void*) {
            const Identity& one = card_of(handle, kNvapiHandle);
            put(devid, one.devid << 16 | 0x10DE);
            put(subsys, one.subsys);
            return 0;
        });
    nvapi[GetBusId] = bind<int(void*, void*)>(
        [=](void* handle, void* out) { put(out, card_of(handle, kNvapiHandle).bus); return 0; });
    nvapi[GetBusSlotId] = bind<int(void*, void*)>(
        [=](void* handle, void* out) { put(out, card_of(handle, kNvapiHandle).device); return 0; });
    nvapi[GetFullName] = bind<int(void*, void*)>(
        [=](void* handle, void* out) { put_text(out, card_of(handle, kNvapiHandle).name, 64); return 0; });
    nvapi[GetDriverAndBranchVersion] = bind<int(void*, void*)>([](void* version, void* branch) {
        put(version, 58157);
        put_text(branch, "r581_00", 64);
        return 0;
    });
}

void Card::telemetry_exports() {
    using namespace id;
    nvapi[ThermalSettings] = bind<int(void*, unsigned, void*)>([](void*, unsigned sensor, void* data) {
        auto& ts = *static_cast<nv::ThermalSettings*>(data);
        if (sensor != 15) return 1;
        ts.count = 2;
        ts.sensor[0].target = 1;
        ts.sensor[0].cur = 61;
        ts.sensor[1].target = 7;
        ts.sensor[1].cur = 99;
        return 0;
    });
    nvapi_struct<nv::ThermalSensorsEx>(ThermalSensors, [](nv::ThermalSensorsEx& tx) {
        if (tx.mask >> 6) return -1;  // this card has six channels
        const i32 values[] = {61 * 256, 72 * 256 + 64, 0, 200 * 256, 70 * 256 + 128, 5};
        for (u32 k = 0; k < 6; ++k)
            if (tx.mask >> k) tx.temps[k] = values[k];
        return 0;
    });
    nvapi_struct<nv::PwrTopo>(PowerTopo, [](nv::PwrTopo& pt) {
        pt.count = 2;
        pt.entries[0].domain = 0;
        pt.entries[0].power_pcm = 45678;
        pt.entries[1].domain = 1;
        pt.entries[1].power_pcm = 50123;
        return 0;
    });
    nvapi_struct<nv::PwrPolStatus>(PowerPolStatus, [](nv::PwrPolStatus& ps) {
        ps.count = 1;
        ps.entries[0].target_pcm = 112000;
        return 0;
    });
    nvapi_struct<nv::VoltStatus>(VoltRailsStatus, [](nv::VoltStatus& vs) { vs.value_uV = 1043750; return 0; });
    nvapi_struct<nv::DynPstates>(DynPstates, [](nv::DynPstates& dp) {
        const nv::UtilDomain rows[] = {{1, 97}, {1, 54}, {0, 0}, {1, 12}};
        std::copy(std::begin(rows), std::end(rows), dp.util);
        return 0;
    });
    nvapi_u32(PerfDecrease, 0x2);
    nvapi_u32(CurrentPstate, 0);
    nvapi_u32(RamType, 14);
    nvapi_struct<nv::VoltBoost>(VoltCtrlGet, [](nv::VoltBoost& vc) { vc.percent = 25; return 0; });
    nvapi_struct<nv::ClkFreqs>(AllClocks, [](nv::ClkFreqs& cf) {
        if (cf.clockType != 0) return 1;
        cf.domain[0] = {1, 1935000};
        cf.domain[4] = {1, 7000500};
        cf.domain[8] = {1, 1710000};
        return 0;
    });
    nvapi_struct<nv::AllClocksPriv>(AllClocksPriv, [](nv::AllClocksPriv& pc) {
        pc.w[0] = 1935000;
        pc.w[2] = 1600500;
        pc.w[8] = 7000500;
        pc.w[42] = 1710000;
        pc.w[64] = 1920000;
        pc.w[65] = 7;
        return 0;
    });
    nvapi_struct<nv::ClockLock>(BoostLock, [](nv::ClockLock& lock) {
        if (lock.version != nv::nvapi_ver<nv::ClockLock>(2)) return -9;
        lock.count = 3;
        lock.locks[0] = {0, 0, 3, 0, 893750, 0};
        lock.locks[1] = {0, 0, 2, 0, 1500000, 0};
        lock.locks[2] = {1, 0, 2, 0, 1200000, 0};
        return 0;
    });
    // Version 3 only, with a RANGE core clock and a SINGLE memory clock in P0.
    nvapi_struct<nv::Pstates20V2>(Pstates20Get, [](nv::Pstates20V2& info) {
        if (info.version != nv::nvapi_ver<nv::Pstates20V2>(3)) return -9;
        info.num_pstates = 2;
        info.num_clocks = 2;
        info.num_voltages = 1;
        info.pstates[0].pstate = 0;
        info.pstates[0].clocks[0] = {0, 1, 1, {150000, -1000000, 1000000}, {300000, 2100000, 0, 0, 0}};
        info.pstates[0].clocks[1] = {4, 0, 1, {250000, -500500, 1500500}, {7000500, 0, 0, 0, 0}};
        info.pstates[1].pstate = 8;
        return 0;
    });
    nvapi_struct<nv::FanCoolersControl>(FanCoolersControl, [](nv::FanCoolersControl& control) {
        control.count = 2;
        control.entries[0] = {5, 40, 0, {}};
        control.entries[1] = {7, 55, 1, {}};
        return 0;
    });
    nvapi_struct<nv::FanCoolersStatus>(FanCoolersStatus, [](nv::FanCoolersStatus& status) {
        status.count = 2;
        status.entries[0] = {7, 1700, 30, 100, 55, {}};
        status.entries[1] = {5, 1400, 30, 100, 40, {}};
        return 0;
    });

    nvml_u32("nvmlDeviceGetPowerUsage", 180500);
    nvml_u32("nvmlDeviceGetEnforcedPowerLimit", 280000);
    nvml_u32("nvmlDeviceGetPowerManagementLimit", 285000);
    nvml_u32("nvmlDeviceGetPowerManagementDefaultLimit", 280000);
    nvml_u32("nvmlDeviceGetCurrPcieLinkGeneration", 3);
    nvml_u32("nvmlDeviceGetCurrPcieLinkWidth", 16);
    nvml_u32("nvmlDeviceGetNumFans", 2);
    set_nvml_architecture(7);
    const auto u64 = [&](const char* name, std::uint64_t value) {
        nvml[name] = bind<int(void*, void*)>([=](void*, void* out) { std::memcpy(out, &value, 8); return 0; });
    };
    u64("nvmlDeviceGetCurrentClocksEventReasons", 0x104);
    u64("nvmlDeviceGetTotalEnergyConsumption", 123456789);
    const auto pair = [&](const char* name, u32 low, u32 high) {
        nvml[name] = bind<int(void*, void*, void*)>(
            [=](void*, void* a, void* b) { put(a, low); put(b, high); return 0; });
    };
    pair("nvmlDeviceGetMinMaxFanSpeed", 25, 100);
    pair("nvmlDeviceGetPowerManagementLimitConstraints", 100000, 320000);
    nvml["nvmlDeviceGetFieldValues"] = bind<int(void*, int, void*)>([](void*, int count, void* data) {
        auto* fields = static_cast<nv::FieldValue*>(data);
        for (int k = 0; k < count; ++k) {
            nv::FieldValue& field = fields[k];
            field.nvmlReturn = 0;
            switch (field.fieldId) {
                case 173: field.valueType = 3; field.value.ull = 7; break;
                case 179: field.valueType = 1; field.value.ui = 2; break;
                case 180: field.valueType = 5; field.value.si = 1; break;
                case 182: field.valueType = 3; field.value.ull = 40; break;
                default: field.nvmlReturn = 3;
            }
        }
        return 0;
    });
    nvml["nvmlDeviceGetMinMaxClockOfPState"] = bind<int(void*, unsigned, unsigned, void*, void*)>(
        [](void*, unsigned type, unsigned pstate, void* low, void* high) {
            if (type != 0 || pstate != 0) return 3;
            put(low, 300);
            put(high, 2100);
            return 0;
        });
    nvml["nvmlDeviceGetFanSpeed_v2"] = bind<int(void*, unsigned, void*)>([](void*, unsigned fan, void* out) {
        if (fan > 1) return 3;
        put(out, 41 + fan);
        return 0;
    });
    nvml["nvmlDeviceGetFanSpeedRPM"] = bind<int(void*, void*)>([](void*, void* data) {
        auto& info = *static_cast<nv::FanSpeedInfo*>(data);
        if (info.fan > 1) return 3;
        info.speed = 1500 + 100 * info.fan;
        return 0;
    });
    nvml["nvmlDeviceGetSupportedMemoryClocks"] = bind<int(void*, void*, void*)>(
        [](void*, void* count, void* values) { return copy_clocks({7001, 5001, 810, 405}, count, values); });
    nvml["nvmlDeviceGetSupportedGraphicsClocks"] = bind<int(void*, unsigned, void*, void*)>(
        [](void*, unsigned memory, void* count, void* values) {
            std::vector<u32> wanted{300};
            if (memory == 7001) {
                wanted.clear();
                for (u32 k = 0; k < 100; ++k) wanted.push_back(2100 - 15 * k);
            }
            return copy_clocks(wanted, count, values);
        });
}

// ---- Transport ----------------------------------------------------------------------------------------

Transport::Transport(Card& card) {
    card.gdi["D3DKMTEnumAdapters2"] = bind_kmt([this](void* data) -> long {
        auto& request = *static_cast<D3DKMT_ENUMADAPTERS2*>(data);
        if (enum_status) return enum_status;
        const u32 capacity = request.pAdapters ? request.NumAdapters : 0;
        request.NumAdapters = static_cast<u32>(adapters.size());
        for (u32 k = 0; k < std::min<u32>(capacity, request.NumAdapters); ++k) {
            request.pAdapters[k].hAdapter = adapters[k].handle;
            request.pAdapters[k].LuidLow = 0x1000 + k;
            request.pAdapters[k].LuidHigh = 0;
            open_adapters.push_back(adapters[k].handle);
        }
        return 0;
    });
    card.gdi["D3DKMTQueryAdapterInfo"] = bind_kmt([this](void* data) -> long {
        const auto& request = *static_cast<D3DKMT_QUERYADAPTERINFO*>(data);
        if (std::count(query_fail.begin(), query_fail.end(), request.hAdapter)) return -1;
        if (request.Type != druta::win::KMTQAITYPE_ADAPTERADDRESS || request.PrivateDriverDataSize != 12) return -1;
        for (const Adapter& one : adapters)
            if (one.handle == request.hAdapter) {
                *static_cast<D3DKMT_ADAPTERADDRESS*>(request.pPrivateDriverData) = {one.bus, one.device, one.function};
                return 0;
            }
        return -1;
    });
    card.gdi["D3DKMTCloseAdapter"] = bind_kmt([this](void* data) -> long {
        const u32 handle = static_cast<D3DKMT_CLOSEADAPTER*>(data)->hAdapter;
        const auto found = std::find(open_adapters.begin(), open_adapters.end(), handle);
        if (found == open_adapters.end()) return -1;
        open_adapters.erase(found);
        return 0;
    });
    card.gdi["D3DKMTEscape"] = bind_kmt([this](void* data) -> long {
        const auto& request = *static_cast<D3DKMT_ESCAPE*>(data);
        auto* words = static_cast<u32*>(request.pPrivateDriverData);
        const std::size_t count = request.PrivateDriverDataSize / 4;
        packets.emplace_back(words, words + count);
        return escape ? escape(words, count, request) : -1;
    });
}

// ---- Lock ---------------------------------------------------------------------------------------------

Lock::Lock(Card& card) {
    for (u32 d = 0; d < 7; ++d) table.push_back({d, 0x11000000 | d, 0, 0x22000000 | d, 0, 0x33000000 | d});
    for (u32 k = 0; k < boost_unknown.size(); ++k) boost_unknown[k] = 0x5A000000 | k;
    card.nvapi_struct<nv::ClockLock>(id::BoostLock, [this, &card](nv::ClockLock& lock) {
        card.log("BoostLock");
        if (get_status) return get_status;
        if (lock.version != nv::nvapi_ver<nv::ClockLock>(2)) return -9;
        lock.flags = flags;
        lock.count = reported_count.value_or(static_cast<u32>(table.size()));
        std::copy(table.begin(), table.end(), lock.locks);
        return 0;
    });
    card.nvapi_struct<nv::ClockLock>(id::VfLockSet, [this, &card](nv::ClockLock& lock) {
        std::vector<std::int64_t> values{lock.version, lock.flags, lock.count};
        const u32 count = std::min<u32>(lock.count, 32);
        for (u32 k = 0; k < count; ++k)
            for (u32 word : {lock.locks[k].domain, lock.locks[k].lockMode, lock.locks[k].volt_uV}) values.push_back(word);
        card.log("VfLockSet", std::move(values));
        if (set_status) return set_status;
        if (!reassert) table.assign(lock.locks, lock.locks + count);
        if (fail_get_after_set) {
            get_status = -1;
            fail_get_after_set = false;
        }
        return 0;
    });
    card.nvapi_struct<nv::VoltBoost>(id::VoltCtrlGet, [this](nv::VoltBoost& control) {
        if (volt_get_status) return volt_get_status;
        control.percent = boost_percent;
        std::copy(boost_unknown.begin(), boost_unknown.end(), control.unknown);
        return 0;
    });
    card.nvapi_struct<nv::VoltBoost>(id::VoltCtrlSet, [this, &card](nv::VoltBoost& control) {
        card.log("VoltCtrlSet", {control.version, control.percent});
        if (volt_set_status) return volt_set_status;
        boost_percent = control.percent;
        std::copy(std::begin(control.unknown), std::end(control.unknown), boost_unknown.begin());
        return 0;
    });
}

// ---- Curve --------------------------------------------------------------------------------------------

std::vector<VfRow> turing_rows(std::size_t count) {
    std::vector<VfRow> rows;
    for (u32 i = 0; i < count; ++i) rows.push_back({400000 + 6250 * i, 300000 + 15000 * i});
    return rows;
}
std::vector<VfRow> pascal_rows() {
    std::vector<VfRow> rows;
    for (u32 i = 0; i < 80; ++i) rows.push_back({412500 + 10000 * i, 2 * (139000 + 12657 * i)});
    for (u32 khz : {405000u, 810000u, 5001000u, 7001000u}) rows.push_back({550000, khz});
    return rows;
}

Curve::Curve(Card& card, std::vector<VfRow> all) : rows(std::move(all)) {
    card.nvapi_struct<nv::VfpCurve>(id::VfpCurve, [this, &card](nv::VfpCurve& curve) {
        const std::size_t bits = mask_bits(curve.masks);
        card.log("VfpCurve", {static_cast<std::int64_t>(bits)});
        if (curve.version != nv::nvapi_ver<nv::VfpCurve>(1)) return -9;
        if (curve_status) return curve_status;
        if (bits > rows.size()) return -1;
        for (std::size_t k = 0; k < bits; ++k) {
            curve.entries[k].volt_uV = rows[k].volt_uv;
            curve.entries[k].freq_kHz = rows[k].freq_khz;
        }
        return 0;
    });
    card.nvapi_struct<nv::BoostTable>(id::BoostTableGet, [this, &card](nv::BoostTable& table) {
        const std::size_t bits = mask_bits(table.masks);
        card.log("BoostTableGet", {static_cast<std::int64_t>(bits)});
        if (get_status) return get_status;
        for (std::size_t k = 0; k < bits; ++k) table.rows[k].w[5] = deltas[k];
        return 0;
    });
    card.nvapi_struct<nv::BoostTable>(id::BoostTableSet, [this, &card](nv::BoostTable& table) {
        const std::size_t bits = mask_bits(table.masks);
        std::vector<std::int64_t> written{table.version};
        for (std::size_t k = 0; k < bits; ++k) written.push_back(table.rows[k].w[5]);
        card.log("BoostTableSet", std::move(written));
        if (set_status) return set_status;
        for (std::size_t k = 0; k < bits; ++k) deltas[k] = table.rows[k].w[5];
        return 0;
    });
}

// ---- Clocks -------------------------------------------------------------------------------------------

std::vector<u32> gp102_clocks() {
    std::vector<u32> clocks;
    for (int k = 0; k < 141; ++k) clocks.push_back(static_cast<u32>(std::lround(139 + 12.657 * k)));
    return clocks;
}

Clocks::Clocks(Card& card) {
    for (u32 k = 0; k < 100; ++k) grid.push_back(2100 - 15 * k);
    card.nvml["nvmlDeviceGetSupportedGraphicsClocks"] = bind<int(void*, unsigned, void*, void*)>(
        [this](void*, unsigned memory, void* count, void* values) {
            return copy_clocks(memory == 7001 ? grid : std::vector<u32>{300}, count, values);
        });
    card.nvml["nvmlDeviceGetClockOffsets"] = bind<int(void*, void*)>([this, &card](void*, void* data) {
        auto& request = *static_cast<nv::ClockOffset*>(data);
        card.log("GetClockOffsets", {request.type, request.pstate});
        const auto found = offsets.find(request.type);
        if (found == offsets.end()) return 3;
        request.off = found->second.offset;
        request.mn = found->second.low;
        request.mx = found->second.high;
        return 0;
    });
    card.nvml["nvmlDeviceSetClockOffsets"] = bind<int(void*, void*)>([this, &card](void*, void* data) {
        const auto& request = *static_cast<nv::ClockOffset*>(data);
        card.log("SetClockOffsets", {request.version, request.type, request.pstate, request.off});
        if (set_status) return set_status;
        const auto found = offsets.find(request.type);
        if (apply && found != offsets.end()) {
            found->second.offset = request.off;
            if (request.type == 0) p0[0].value = request.off * 1000;
            else p0[4].value = request.off * 500;
        }
        return 0;
    });
    card.nvml["nvmlDeviceSetGpuLockedClocks"] = bind<int(void*, unsigned, unsigned)>(
        [this, &card](void*, unsigned low, unsigned high) {
            card.log("SetGpuLockedClocks", {low, high});
            return lock_status;
        });
    card.nvml["nvmlDeviceResetGpuLockedClocks"] = bind<int(void*)>([this, &card](void*) {
        card.log("ResetGpuLockedClocks");
        return reset_status;
    });
    card.nvapi_struct<nv::Pstates20V2>(id::Pstates20Get, [this, &card](nv::Pstates20V2& info) {
        if (info.version != nv::nvapi_ver<nv::Pstates20V2>(3)) return -9;
        card.log("Pstates20Get");
        info.num_pstates = 2;
        info.num_clocks = 2;
        info.num_voltages = 1;
        info.pstates[0].pstate = 0;
        const auto clock = [this](u32 domain, u32 kind, u32 low, u32 high) {
            const Delta& row = p0[domain];
            return nv::Pstate20Clock{domain, kind, row.flags, {row.value, row.low, row.high}, {low, high, 0, 0, 0}};
        };
        info.pstates[0].clocks[0] = clock(0, 1, 300000, 2100000);
        info.pstates[0].clocks[1] = clock(4, 0, 7000500, 0);
        info.pstates[1].pstate = 8;
        return 0;
    });
    card.nvapi_struct<nv::Pstates20V2>(id::Pstates20Set, [this, &card](nv::Pstates20V2& request) {
        const nv::Pstate20Clock& clock = request.pstates[0].clocks[0];
        card.log("Pstates20Set", {request.version, request.num_pstates, request.num_clocks, request.pstates[0].pstate,
                                  clock.domain, clock.delta.value});
        if (pstates_set_status) return pstates_set_status;
        p0[clock.domain].value = clock.delta.value;
        return 0;
    });
}

// ---- Fans ---------------------------------------------------------------------------------------------

void Fans::tick() {
    for (std::size_t k = 0; k < pending_.size();) {
        if (--pending_[k].first > 0) {
            ++k;
            continue;
        }
        pending_[k].second();
        pending_.erase(pending_.begin() + static_cast<std::ptrdiff_t>(k));
    }
}
void Fans::write(std::function<void()> apply) {
    if (settle_after) pending_.emplace_back(settle_after, std::move(apply));
    else apply();
}

Fans::Fans(Card& card, bool classic) {
    const auto getter = [&](const char* name, u32 Nvml::*field) {
        card.nvml[name] = bind<int(void*, unsigned, void*)>([this, field](void*, unsigned fan, void* out) {
            tick();
            if (fan >= nvml.size()) return 3;
            put(out, nvml[fan].*field);
            return 0;
        });
    };
    getter("nvmlDeviceGetFanControlPolicy_v2", &Nvml::policy);
    getter("nvmlDeviceGetTargetFanSpeed", &Nvml::level);
    card.nvml["nvmlDeviceSetFanSpeed_v2"] = bind<int(void*, unsigned, unsigned)>(
        [this, &card](void*, unsigned fan, unsigned speed) {
            card.log("SetFanSpeed", {fan, speed});
            if (set_status) return set_status;
            write([this, fan, speed] { nvml.at(fan) = {1, speed}; });
            return 0;
        });
    card.nvml["nvmlDeviceSetDefaultFanSpeed_v2"] = bind<int(void*, unsigned)>([this, &card](void*, unsigned fan) {
        card.log("SetDefaultFanSpeed", {fan});
        if (set_status) return set_status;
        write([this, fan] { nvml.at(fan).policy = 0; });
        return 0;
    });

    if (classic) {
        card.nvapi.erase(id::FanCoolersControl);
        card.nvapi.erase(id::FanCoolersStatus);
        card.nvapi_u32(id::TachReading, 1480);
        card.nvapi[id::CoolerSettings] = bind<int(void*, unsigned, void*)>([this](void*, unsigned index, void* data) {
            tick();
            if (index != 7) return 1;
            auto& settings = *static_cast<nv::CoolerSettings*>(data);
            settings.count = 1;
            nv::CoolerSetting& row = settings.entries[0];
            row.current_min = 30;
            row.current_max = 100;
            row.current_level = cooler.level;
            row.current_policy = cooler.policy;
            row.default_policy = cooler.default_policy;
            return 0;
        });
        // {version, {level, policy}[20]}; the driver engages manual whatever policy is asked.
        card.nvapi[id::CoolerLevelsSet] = bind<int(void*, unsigned, void*, unsigned)>(
            [this, &card](void*, unsigned index, void* data, unsigned) {
                u32 words[3];
                std::memcpy(words, data, sizeof(words));
                card.log("CoolerLevelsSet", {index, words[1], words[2]});
                if (set_status) return set_status;
                write([this, level = words[1]] { cooler.level = level; cooler.policy = 1; });
                return 0;
            });
        card.nvapi[id::CoolerRestore] = bind<int(void*, void*, unsigned)>([this, &card](void*, void* data, unsigned count) {
            std::vector<std::int64_t> indexes;
            for (unsigned k = 0; k < count; ++k) indexes.push_back(static_cast<u32*>(data)[k]);
            card.log("CoolerRestore", std::move(indexes));
            if (set_status) return set_status;
            write([this] { cooler.policy = cooler.default_policy; });
            return 0;
        });
        return;
    }
    card.nvapi_struct<nv::FanCoolersControl>(id::FanCoolersControl, [this](nv::FanCoolersControl& control) {
        tick();
        control.count = static_cast<u32>(client.size());
        for (std::size_t k = 0; k < client.size(); ++k)  // reserved[0]: an opaque word the setter must keep
            control.entries[k] = {client[k].id, client[k].level, client[k].mode, {0x5A5A0000 | client[k].id}};
        return 0;
    });
    card.nvapi_struct<nv::FanCoolersStatus>(id::FanCoolersStatus, [this](nv::FanCoolersStatus& status) {
        status.count = static_cast<u32>(client.size());
        for (std::size_t k = 0; k < client.size(); ++k) {  // reported in another order than the control table
            const Client& fan = client[client.size() - 1 - k];
            status.entries[k] = {fan.id, 1000 + 100 * fan.id, 30, 100, fan.level, {}};
        }
        return 0;
    });
    card.nvapi_struct<nv::FanCoolersControl>(id::FanCoolersSetControl, [this, &card](nv::FanCoolersControl& control) {
        std::vector<Client> wanted;
        std::vector<std::int64_t> values;
        for (u32 k = 0; k < std::min<u32>(control.count, 32); ++k) {
            const auto& row = control.entries[k];
            wanted.push_back({row.id, row.level, row.mode});
            values.insert(values.end(), {row.id, row.level, row.mode, row.reserved[0]});
        }
        card.log("FanCoolersSetControl", std::move(values));
        if (set_status) return set_status;
        write([this, wanted] {
            for (const Client& row : wanted)
                for (Client& fan : client)
                    if (fan.id == row.id) fan = row;
        });
        return 0;
    });
}

// ---- ClockDomains -------------------------------------------------------------------------------------

std::size_t ClockDomains::word(u32 control, int field) const {
    constexpr std::size_t turing[] = {0x000, 0x10C, 0x110, 0x114}, blackwell[] = {0x000, 0x114, 0x118, 0x11C};
    return (0x124 + control * std::size_t{0x304} + (blackwell_ ? blackwell : turing)[field]) / 4;
}

ClockDomains::ClockDomains(Card& card, bool blackwell) : blackwell_(blackwell) {
    for (u32 d = 0; d < 32; ++d) entries[d] = {d % 2 == 0 ? 8 : 9, 0, 0, 0};
    card.nvapi[id::ClkDomCtlGet] = bind<int(void*, void*)>([this, &card](void*, void* data) {
        auto* words = static_cast<u32*>(data);
        const u32 mask = words[2];
        card.log("ClkDomCtlGet", {mask});
        ++gets;
        if (words[0] != kVersion) return -9;
        if (get_status) return get_status;
        if (fail_after && successes >= *fail_after && (!fail_times || failed < *fail_times)) {
            ++failed;
            return fail_status;
        }
        if (!mask || mask & ~accepted) return -1;
        for (u32 d = 0; d < 32; ++d) {
            if (!(mask >> d & 1)) continue;
            const std::size_t base = mode_word(d);
            for (u32 k = 0; k < 0x304 / 4; ++k) words[base + k] = 0xC0DE0000 | d << 8 | (k & 0xFF);
            words[mode_word(d)] = static_cast<u32>(entries[d].mode);
            words[freq_word(d)] = static_cast<u32>(entries[d].freq_khz);
            words[nvvdd_word(d)] = static_cast<u32>(entries[d].nvvdd_uv);
            words[msvdd_word(d)] = static_cast<u32>(entries[d].msvdd_uv);
        }
        words[0] = echo_version;
        words[2] = echo_mask ? mask : 0;
        if (drift) words[3] = static_cast<u32>(gets);
        ++successes;
        return 0;
    });
    card.nvapi[id::ClkDomCtlSet] = bind<int(void*, void*)>([this, &card](void*, void* data) {
        const auto* words = static_cast<const u32*>(data);
        sets.emplace_back(words, words + kBytes / 4);
        card.log("ClkDomCtlSet", {words[2]});
        if (set_status) return set_status;
        if (reassert) return 0;
        for (u32 d = 0; d < 32; ++d)
            if (words[2] >> d & 1)
                entries[d] = {static_cast<i32>(words[mode_word(d)]), static_cast<i32>(words[freq_word(d)]),
                              static_cast<i32>(words[nvvdd_word(d)]), static_cast<i32>(words[msvdd_word(d)])};
        return 0;
    });
}

// ---- Rails --------------------------------------------------------------------------------------------

Rails::Rails(Card& card) {
    const auto base = [](u32 rail) { return (0x48 + rail * std::size_t{0x54}) / 4; };
    card.nvapi[id::VoltRailsCtlGet] = bind<int(void*, void*)>([=, &card](void*, void* data) {
        auto* words = static_cast<u32*>(data);
        card.log("VoltRailsCtlGet", {words[0], words[1]});
        if (control_status) return control_status;
        if (words[0] != control_version) return -9;
        const u32 rail = words[1] == 2 ? 1 : 0;
        const auto found = control.find(rail);
        if ((words[1] != 1 && words[1] != 2) || found == control.end()) return -8;
        const auto type = control_type.find(rail);
        words[base(rail)] = type == control_type.end() ? 0 : static_cast<u32>(type->second);
        for (std::size_t k = 0; k < 4; ++k) words[base(rail) + 1 + k] = static_cast<u32>(found->second[k]);
        return 0;
    });
    card.nvapi[id::VoltRailsAbs] = bind<int(void*, void*)>([=, &card](void*, void* data) {
        auto* words = static_cast<u32*>(data);
        card.log("VoltRailsAbs", {words[0], words[1]});
        if (live_status) return live_status;
        if (words[0] != live_version) return -9;
        const u32 rail = words[1] == 2 ? 1 : 0;
        const auto found = live.find(rail);
        if ((words[1] != 1 && words[1] != 2) || found == live.end()) return -8;
        std::copy(found->second.begin(), found->second.end(), words + base(rail));
        words[2] = boost_uv;
        return 0;
    });
    card.nvapi[id::VoltRailsCtlSet] = bind<int(void*, void*)>([=, &card](void*, void* data) {
        const auto* words = static_cast<const u32*>(data);
        sets.emplace_back(words, words + kBytes / 4);
        card.log("VoltRailsCtlSet", {words[0], words[1]});
        if (set_status) return set_status;
        if (words[0] != control_version) return -9;
        if (!reassert)
            for (auto& [rail, values] : control)
                if (words[1] >> rail & 1)
                    for (std::size_t k = 0; k < 4; ++k) values[k] = static_cast<i32>(words[base(rail) + 1 + k]);
        if (after_set) after_set();
        return 0;
    });
}

}  // namespace fake
