// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// Which card a handle is: enumeration, NVML/NVAPI pairing, the target binding, telemetry and the handle lock.
#include "fake_driver.h"
#include "test.h"

#include "backend/nvapi.h"

#include <atomic>
#include <chrono>
#include <future>

using namespace fake;

namespace {

dc_gpu_identity identity(dc_gpu* gpu) {
    auto out = sized<dc_gpu_identity>();
    CHECK(dc_gpu_identity_get(gpu, &out) == DC_OK);
    return out;
}
std::string status_line(dc_gpu* gpu) {
    char text[1024]{};
    std::size_t needed = 0;
    CHECK(dc_gpu_status_line(gpu, text, sizeof(text), &needed) == DC_OK);
    return text;
}
bool contains(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

// NVAPI reports these cards instead of NVML's, in this order.
void nvapi_cards(Card& card, std::vector<Identity> cards) {
    constexpr std::uintptr_t kBase = 0x5000;
    const auto of = [cards](void* handle) { return cards.at(reinterpret_cast<std::uintptr_t>(handle) - kBase); };
    const auto put = [](void* out, u32 value) { std::memcpy(out, &value, sizeof(value)); };
    using namespace nv::nvapi_id;
    card.nvapi[EnumPhysicalGPUs] = bind<int(void**, void*)>([=](void** handles, void* count) {
        for (std::size_t k = 0; k < cards.size(); ++k) handles[k] = reinterpret_cast<void*>(kBase + k);
        put(count, static_cast<u32>(cards.size()));
        return 0;
    });
    card.nvapi[GetPCIIdentifiers] = bind<int(void*, void*, void*, void*, void*)>(
        [=](void* handle, void* devid, void* subsys, void*, void*) {
            put(devid, of(handle).devid << 16 | 0x10DE);
            put(subsys, of(handle).subsys);
            return 0;
        });
    card.nvapi[GetBusId] = bind<int(void*, void*)>([=](void* h, void* out) { put(out, of(h).bus); return 0; });
    card.nvapi[GetBusSlotId] = bind<int(void*, void*)>([=](void* h, void* out) { put(out, of(h).device); return 0; });
    card.nvapi[GetFullName] = bind<int(void*, void*)>([=](void* h, void* out) {
        const std::string name = of(h).name;
        std::memcpy(out, name.c_str(), name.size() + 1);
        return 0;
    });
}
std::vector<dc_gpu_entry> enumerate() {
    std::size_t count = 0;
    dc_gpu_entry first = sized<dc_gpu_entry>();
    const dc_status status = dc_enumerate_gpus(&first, 0, &count);
    CHECK(status == (count ? DC_E_BUFFER : DC_OK));
    std::vector<dc_gpu_entry> out(count, sized<dc_gpu_entry>());
    if (count) CHECK(dc_enumerate_gpus(out.data(), out.size(), &count) == DC_OK);
    return out;
}

const std::string kMismatch =
    "NVAPI and NVML disagree about the card at 0000:01:00.0: NVAPI says devid 1B02/subsys 119A10DE, NVML says devid "
    "1E02/subsys 12A010DE. NVAPI disabled rather than risk writing the wrong card.";
Identity wrong_card() {
    Identity other = titan_xp();
    other.bus = 1;
    return other;
}

}  // namespace

TEST(identity_slots_parse_exactly) {
    const struct {
        const char* text;
        bool accepted;
    } rows[] = {
        {"0000:01:00.0", true},    {"00000000:01:00.0", true}, {"0010:ab:1f.7", true},   {"", false},
        {"000:01:00.0", false},    {"0000:1:00.0", false},     {"0000:01:00.00", false}, {"0000:01:00", false},
        {"0000-01-00.0", false},   {"0000:01:00.0 x", false},  {"000000000:01:00.0", false},
    };
    for (const auto& row : rows) {
        u32 domain = 0, bus = 0, device = 0, function = 0;
        const dc_status status = dc_parse_slot(row.text, &domain, &bus, &device, &function);
        CHECK_EQ(status, row.accepted ? DC_OK : DC_E_PARSE);
    }
    CHECK_EQ(dc_same_slot("0000:01:00.0", "00000000:01:00.0"), 1);
    CHECK_EQ(dc_same_slot("0000:01:00.0", "0000:02:00.0"), 0);
    CHECK_EQ(dc_same_slot("0000:01:00.0", "junk"), 0);
}

TEST(identity_cards_are_listed_and_paired_by_slot) {
    Card card({titan_xp(), titan_rtx()});  // NVML: bus 2 first
    Identity extra = titan_xp();
    extra.bus = 3;
    extra.name = "NVAPI only";
    nvapi_cards(card, {titan_rtx(), extra, titan_xp()});
    const auto cards = enumerate();
    REQUIRE(cards.size() == 3);
    CHECK_EQ(std::string(cards[0].slot), "0000:01:00.0");
    CHECK(std::string(cards[0].name) == "TITAN RTX" && cards[0].nvml_index == 1 && cards[0].has_nvapi);
    CHECK(cards[0].has_devid && cards[0].devid == 0x1E02 && cards[0].subsys == 0x12A010DE);
    CHECK(std::string(cards[1].uuid) == "GPU-bbbb" && cards[1].nvml_index == 0 && cards[1].has_nvapi);
    CHECK(std::string(cards[2].name) == "NVAPI only" && cards[2].nvml_index == -1);  // kept, not dropped
    CHECK_EQ(std::string(cards[2].uuid), "");

    const auto selected = identity(card.open("00000000:02:00.0"));
    CHECK(std::string(selected.name) == "TITAN Xp" && selected.nvml_index == 0 && selected.nvapi_handle == 0x5002);
    CHECK_EQ(std::string(selected.pairing_error), "");
    CHECK_EQ(std::string(identity(card.open()).slot), "0000:01:00.0");  // unnamed: the lowest slot, not index 0
}

TEST(identity_missing_slot_lists_what_each_library_sees) {
    Card card({titan_xp(), titan_rtx()});
    const auto out = identity(card.open("0000:03:00.0"));
    CHECK(!out.nvml_ok && !out.nvapi_ok);
    CHECK_EQ(std::string(out.nvml_error), "no NVML device at slot 0000:03:00.0 (NVML sees: 0000:02:00.0, 0000:01:00.0)");
    CHECK_EQ(std::string(out.nvapi_error), "no NVAPI GPU at slot 0000:03:00.0 (NVAPI sees: 0000:02:00.0, 0000:01:00.0)");
}

TEST(identity_of_a_healthy_card) {
    Card card;
    dc_gpu* gpu = card.open();
    const auto out = identity(gpu);
    CHECK(out.nvapi_ok && out.nvml_ok);
    CHECK_EQ(std::string(out.name), "TITAN RTX");
    CHECK_EQ(std::string(out.driver), "581.57");
    CHECK_EQ(std::string(out.vbios), "90.02.0B.00.01");
    CHECK_EQ(std::string(out.uuid), "GPU-aaaa");
    CHECK_EQ(out.nvapi_handle, kNvapiHandle);
    CHECK_EQ(status_line(gpu), "NVAPI: ok   |   NVML: ok   |   slot 0000:01:00.0");
}

TEST(identity_disagreement_disables_the_writing_half) {
    Card card;
    nvapi_cards(card, {wrong_card()});
    const auto out = identity(card.open());
    CHECK_EQ(std::string(out.pairing_error), kMismatch);
    CHECK(!out.nvapi_ok && out.nvml_ok);
    CHECK(out.nvapi_selected && out.nvapi_devid == 0x1B02);  // still reported, no longer used
    dc_outcome set{};
    CHECK(dc_gpu_vf_lock_set(card.gpu, 900000, 0, 0, &set) == DC_OK && !set.ok);
}

TEST(identity_unreadable_pci_info_is_not_a_disagreement) {
    Card card;
    nvapi_cards(card, {wrong_card()});
    card.nvml_u32("nvmlDeviceGetPciInfo_v3", 0, 3);
    const auto out = identity(card.open());
    CHECK_EQ(std::string(out.pairing_error), "");
    CHECK(out.nvapi_ok && !out.nvml_has_devid);
    CHECK_EQ(std::string(out.slot), "0000:01:00.0");  // from NVAPI
}

TEST(identity_accepts_a_complete_older_export_set) {
    Card card;
    const auto rename = [&](const char* from, const char* to) {
        card.nvml[to] = card.nvml.at(from);
        card.nvml.erase(from);
    };
    rename("nvmlDeviceGetHandleByIndex_v2", "nvmlDeviceGetHandleByIndex");
    // A v2 count with the v1 index would number the cards differently.
    CHECK_EQ(std::string(identity(card.open()).nvml_error), "NVML has no matching device-count/index exports");
    rename("nvmlDeviceGetCount_v2", "nvmlDeviceGetCount");
    rename("nvmlInit_v2", "nvmlInit");
    rename("nvmlDeviceGetPciInfo_v3", "nvmlDeviceGetPciInfo_v2");
    const auto out = identity(card.open());
    CHECK(out.nvml_ok && out.nvml_has_devid && out.nvml_devid == 0x1E02);
    rename("nvmlDeviceGetPciInfo_v2", "nvmlDeviceGetPciInfo");  // its layout does not carry the full identity
    CHECK(!identity(card.open()).nvml_has_devid);
    card.nvml.erase("nvmlInit");
    CHECK(contains(identity(card.open()).nvml_error, "NVML has no initialization export"));
}

TEST(identity_reports_why_a_library_is_unavailable) {
    {
        Card card;
        card.with_nvml = card.with_nvapi = false;
        const auto out = identity(card.open("0000:01:00.0"));
        CHECK(!out.nvml_ok && !out.nvapi_ok);
        CHECK(contains(out.nvml_error, "nvml.dll not loadable"));
        CHECK(contains(out.nvapi_error, "not loadable"));
        CHECK_EQ(std::string(out.slot), "0000:01:00.0");
        CHECK(enumerate().empty());
    }
    Card card;
    card.nvml["nvmlDeviceGetCount_v2"] = bind<int(void*)>([](void*) { return 7; });
    CHECK(contains(identity(card.open()).nvml_error, "nvmlDeviceGetCount_v2 status 7"));
    card.nvml["nvmlInit_v2"] = bind<int()>([] { return 9; });
    const auto out = identity(card.open());
    CHECK(contains(out.nvml_error, "nvmlInit_v2 status 9"));
    CHECK(out.nvapi_ok && std::string(out.name) == "TITAN RTX" && std::string(out.driver) == "581.57");
    CHECK_EQ(std::string(out.vbios), "?");
}

TEST(identity_target_binding_names_the_paired_card) {
    const auto bind_target = [](dc_gpu* gpu) {
        auto target = sized<dc_target>();
        auto error = sized<dc_error>();
        if (dc_gpu_target_bind(gpu, 0, &target, &error) == DC_OK)
            return std::string(target.slot) + " " + std::to_string(target.architecture) + " " +
                   std::to_string(target.device_id);
        return std::to_string(error.kind) + ": " + error.message;
    };
    const std::string transient = std::to_string(DC_ERR_TRANSIENT) + ": ", wrong = std::to_string(DC_ERR_IDENTITY) + ": ";
    Card card;
    CHECK_EQ(bind_target(card.open()), "0000:01:00.0 7 " + std::to_string(0x1E02));
    card.set_nvml_architecture(3);
    CHECK_EQ(bind_target(card.open()), std::to_string(DC_ERR_UNSUPPORTED) +
                                           ": Modern PERF groups require a Pascal-or-later architecture");
    card.set_nvml_architecture({});
    CHECK_EQ(bind_target(card.open()), transient + "GPU architecture could not be read");
    card.set_nvml_architecture(7);
    card.with_nvapi = false;
    CHECK_EQ(bind_target(card.open()), transient + "A live PCI-paired NVAPI handle is unavailable");
    card.with_nvapi = true;
    card.cards[0].domain = 1;  // NVAPI cannot say which domain its card is in
    CHECK_EQ(bind_target(card.open()), wrong + "NVAPI handle does not identify the selected PCI address");
    card.cards[0].domain = 0;
    nvapi_cards(card, {wrong_card()});
    CHECK_EQ(bind_target(card.open()), wrong + kMismatch);
}

TEST(identity_architecture_is_kept_only_once_recognised) {
    Card card;
    card.set_nvml_architecture(99);
    dc_gpu* gpu = card.open();
    u32 value = 0;
    CHECK(dc_gpu_architecture(gpu, &value) == DC_E_UNRECOGNIZED);
    card.set_nvml_architecture(8);
    CHECK(dc_gpu_architecture(gpu, &value) == DC_OK && value == 8);
    card.set_nvml_architecture({});
    CHECK(dc_gpu_architecture(gpu, &value) == DC_OK && value == 8);

    card.with_nvml = false;
    u32 reported = 0x160;
    card.nvapi_struct<nv::GpuArchInfo>(nv::nvapi_id::GetArchInfo, [&](nv::GpuArchInfo& info) {
        if (info.version != nv::nvapi_ver<nv::GpuArchInfo>(1)) return -9;  // an older driver
        info.architecture = reported;
        return 0;
    });
    CHECK(dc_gpu_architecture(card.open(), &value) == DC_OK && value == 6);
    reported = 0x999;
    CHECK(dc_gpu_architecture(card.open(), &value) == DC_E_UNRECOGNIZED);
}

// ---- telemetry ----

namespace {

dc_telemetry telemetry(dc_gpu* gpu) {
    auto out = sized<dc_telemetry>();
    CHECK(dc_gpu_read_telemetry(gpu, &out) == DC_OK);
    return out;
}

}  // namespace

TEST(identity_telemetry_reports_each_value_in_its_unit) {
    Card card;
    const dc_telemetry t = telemetry(card.open());
    CHECK(t.core == 1935 && t.mem == 7000 && t.video == 1710 && t.xbar == 1600);
    CHECK(t.core_off == 150 && t.mem_off == 500);
    CHECK(t.temp_edge == 61 && t.temp_hotspot == 72.25 && t.temp_delta == 11.25);
    CHECK(t.temp_sensor_count == 4 && t.temp_sensors[1] == 72.2);  // the 200 C channel is not a temperature
    CHECK(t.power_w == 180.5 && t.pl_now_mw == 280000 && t.pl_requested_mw == 285000);
    CHECK(t.vcore_mv == 1043.75 && t.vboost_pct == 25);
    CHECK(t.util_gpu == 97 && t.util_fb == 54 && t.util_bus == 12);
    CHECK(!(t.present & DC_T_UTIL_VID) && t.util_vid == 0);  // absent is not zero
    CHECK(t.pcie_gen == 3 && t.pcie_width == 16 && t.pcie_err_total == 10);
    CHECK(t.fan_count == 2 && t.fans[1].duty == 42 && t.fans[1].rpm == 1600);
    CHECK(t.vf_locked_count == 1 && t.vf_locked_domains[0] == 0 && t.vf_lock_mv == 893.75);
    CHECK(t.clk_lock_min_mhz == 1200 && t.clk_lock_max_mhz == 1500);
    CHECK(t.event_mask == 0x104 && t.perf_decrease == 2 && t.pstate == 0);
}

TEST(identity_one_failed_reader_leaves_every_other_value) {
    const struct {
        u32 interface;
        const char* name;
        std::uint64_t lost;
    } rows[] = {
        {id::ThermalSettings, "", DC_T_TEMP_EDGE | DC_T_TEMP_DELTA},
        {id::ThermalSensors, "", DC_T_TEMP_HOTSPOT | DC_T_TEMP_DELTA},
        {id::PowerTopo, "", DC_T_PWR_GPU_PCT | DC_T_PWR_BOARD_PCT},
        {id::PowerPolStatus, "", DC_T_PL_TARGET_PCT},
        {id::VoltRailsStatus, "", DC_T_VCORE_MV},
        {id::DynPstates, "", DC_T_UTIL_GPU | DC_T_UTIL_FB | DC_T_UTIL_BUS},
        {id::PerfDecrease, "", DC_T_PERF_DECREASE},
        {id::CurrentPstate, "", DC_T_PSTATE},
        {id::VoltCtrlGet, "", DC_T_VBOOST},
        {id::AllClocks, "", 0},  // the private getter still answers for the same clocks
        {id::AllClocksPriv, "", DC_T_PRIV_CLOCKS | DC_T_XBAR},
        {id::BoostLock, "", DC_T_VF_LOCKED | DC_T_VF_LOCK_MV | DC_T_CLK_LOCK},
        {id::Pstates20Get, "", DC_T_CORE_OFF | DC_T_MEM_OFF | DC_T_MEM_P0MAX},
        {id::FanCoolersStatus, "", 0},
        {0, "nvmlDeviceGetPowerUsage", DC_T_POWER_W},
        {0, "nvmlDeviceGetEnforcedPowerLimit", DC_T_PL_NOW},
        {0, "nvmlDeviceGetPowerManagementLimit", DC_T_PL_REQUESTED},
        {0, "nvmlDeviceGetCurrentClocksEventReasons", DC_T_EVENT_MASK},
        {0, "nvmlDeviceGetTotalEnergyConsumption", DC_T_ENERGY_J},
        {0, "nvmlDeviceGetCurrPcieLinkGeneration", DC_T_PCIE_GEN},
        {0, "nvmlDeviceGetCurrPcieLinkWidth", DC_T_PCIE_WIDTH},
    };
    Card card;
    dc_gpu* gpu = card.open();
    const std::uint64_t all = telemetry(gpu).present;
    void* const failing = bind<int(void*, void*, void*)>([](void*, void*, void*) { return -1; });
    for (const auto& row : rows) {
        void*& entry = row.interface ? card.nvapi.at(row.interface) : card.nvml.at(row.name);
        void* const healthy = std::exchange(entry, failing);
        gpu = card.open();
        const std::uint64_t left = telemetry(gpu).present;
        if (!CHECK(left == (all & ~row.lost))) std::printf("    %08X %s\n", row.interface, row.name);
        entry = healthy;
        CHECK_EQ(telemetry(card.open()).present, all);
    }
}

TEST(identity_telemetry_works_with_either_library_alone) {
    Card card;
    card.with_nvml = false;
    dc_telemetry t = telemetry(card.open());
    CHECK(t.core == 1935 && t.temp_edge == 61 && !(t.present & (DC_T_POWER_W | DC_T_PCIE_GEN | DC_T_ENERGY_J)));
    CHECK(t.fan_count == 2 && t.fans[0].duty == 40 && t.fans[0].rpm == 1400 && t.fans[1].duty == 55);
    card.with_nvml = true;
    card.with_nvapi = false;
    t = telemetry(card.open());
    CHECK(t.power_w == 180.5 && t.pcie_gen == 3 && !(t.present & (DC_T_CORE | DC_T_TEMP_EDGE | DC_T_VCORE_MV)));
}

TEST(identity_clock_reader_falls_back_by_revision_and_by_domain) {
    Card card;
    std::vector<u32> versions;
    u32 accepted = 1;
    card.nvapi.erase(id::AllClocksPriv);
    card.nvapi_struct<nv::ClkFreqs>(id::AllClocks, [&](nv::ClkFreqs& clocks) {
        versions.push_back(clocks.version >> 16);
        if (clocks.version >> 16 != accepted) return -9;
        clocks.domain[0] = {1, 1935000};
        clocks.domain[4] = {1, 0xFFFFFFFF};  // not a clock
        return 0;
    });
    card.nvml["nvmlDeviceGetClockInfo"] = bind<int(void*, unsigned, void*)>([](void*, unsigned type, void* out) {
        const u32 mhz = 1000 + type;
        std::memcpy(out, &mhz, sizeof(mhz));
        return type == 3 ? 3 : 0;
    });
    dc_gpu* gpu = card.open();
    versions.clear();
    dc_telemetry t = telemetry(gpu);
    CHECK((versions == std::vector<u32>{3, 2, 1}));
    CHECK(t.core == 1935 && t.mem == 1002);  // NVML fills only what is missing
    CHECK(!(t.present & DC_T_VIDEO));
    accepted = 3;
    versions.clear();
    telemetry(gpu);
    CHECK((versions == std::vector<u32>{3}));
}

TEST(identity_core_voltage_is_absent_rather_than_zero) {
    Card card;
    u32 value = 743001;
    int status = 0;
    card.nvapi_struct<nv::VoltStatus>(id::VoltRailsStatus,
                                      [&](nv::VoltStatus& rails) { rails.value_uV = value; return status; });
    dc_gpu* gpu = card.open();
    const auto read = [&] {
        i32 has = 7;
        double mv = -1;
        CHECK(dc_gpu_read_vcore_mv(gpu, &has, &mv) == DC_OK);
        return has ? mv : -1;
    };
    CHECK_EQ(read(), 743.001);
    value = 0;
    CHECK_EQ(read(), -1);
    value = 743001;
    status = -1;
    CHECK_EQ(read(), -1);
}

// ---- the handle lock ----

TEST(identity_lock_serialises_threads_and_recurses) {
    Card card;
    dc_gpu* gpu = card.open();
    const auto elsewhere = [](auto call) { return std::async(std::launch::async, call).get(); };
    const auto other_thread_acquires = [&] {
        return elsewhere([gpu] {
            i32 acquired = 7;
            CHECK(dc_gpu_trylock(gpu, &acquired) == DC_OK);
            if (acquired == 1) CHECK(dc_gpu_unlock(gpu) == DC_OK);
            return acquired;
        });
    };
    CHECK_EQ(other_thread_acquires(), 1);
    CHECK(dc_gpu_lock(gpu) == DC_OK && dc_gpu_lock(gpu) == DC_OK);
    i32 held = 0;
    CHECK(dc_gpu_lock_held(gpu, &held) == DC_OK && held == 1);
    CHECK_EQ(other_thread_acquires(), 0);
    CHECK_EQ(elsewhere([gpu] { return dc_gpu_unlock(gpu); }), DC_E_STATE);  // not its level to give back
    CHECK_EQ(telemetry(gpu).core, 1935u);                                   // an entry only adds a level
    CHECK(dc_gpu_unlock(gpu) == DC_OK);
    CHECK_EQ(other_thread_acquires(), 0);
    CHECK(dc_gpu_unlock(gpu) == DC_OK);
    CHECK_EQ(other_thread_acquires(), 1);
    CHECK(dc_gpu_unlock(gpu) == DC_E_STATE);
    CHECK(dc_gpu_lock_held(gpu, &held) == DC_OK && held == 0);
    CHECK(dc_gpu_lock(nullptr) == DC_E_ARGUMENT && dc_gpu_unlock(nullptr) == DC_E_ARGUMENT);
}

TEST(identity_lock_makes_a_reader_wait) {
    Card card;
    std::atomic<u32> pstate{5};
    card.nvapi[id::CurrentPstate] = bind<int(void*, void*)>([&](void*, void* out) {
        const u32 value = pstate;
        std::memcpy(out, &value, sizeof(value));
        return 0;
    });
    dc_gpu* gpu = card.open();
    CHECK(dc_gpu_lock(gpu) == DC_OK);
    auto reader = std::async(std::launch::async, [gpu] { return telemetry(gpu).pstate; });
    CHECK(reader.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout);
    pstate = 8;  // set before the lock is given back, so the reader must see it
    CHECK(dc_gpu_unlock(gpu) == DC_OK);
    CHECK_EQ(reader.get(), 8u);
}
