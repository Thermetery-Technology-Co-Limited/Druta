// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// The legacy P0 hold, the PERF diagnostics and clock-BIOS readers, and reset-all.
#include "fake_driver.h"
#include "test.h"

#include <algorithm>
#include <future>
#include <memory>

using namespace fake;

namespace {

using Bytes = std::vector<std::uint8_t>;
using List = std::vector<u32>;
using Texts = std::vector<std::string>;

struct Result {
    bool ok;
    std::string text;
    bool operator==(const Result& other) const { return ok == other.ok && text == other.text; }
};
std::ostream& operator<<(std::ostream& out, const Result& result) {
    return out << (result.ok ? "ok: " : "failed: ") << result.text;
}
using Entry = dc_status(DC_CALL*)(dc_gpu*, dc_outcome*);
Result run(Entry entry, dc_gpu* gpu) {
    dc_outcome out{};
    CHECK(entry(gpu, &out) == DC_OK);
    return {out.ok != 0, out.message};
}

// A reader's refusal: the kind decides whether anything is retried.
struct Refusal {
    i32 kind;
    std::string text;
    bool operator==(const Refusal& other) const { return kind == other.kind && text == other.text; }
};
std::ostream& operator<<(std::ostream& out, const Refusal& refusal) {
    return out << refusal.kind << ": " << refusal.text;
}
Refusal refusal(const dc_error& error) { return {error.kind, error.message}; }

template <typename T>
void put(Bytes& bytes, std::size_t offset, T value) {
    std::memcpy(bytes.data() + offset, &value, sizeof value);
}

// ---- the legacy P0 hold ----

struct P0 {
    struct Sample {
        std::optional<u32> pstate, memory, core;
    };
    explicit P0(u32 architecture = 2) {
        card.set_nvml_architecture(architecture);
        card.nvapi.erase(id::AllClocksPriv);  // it would fill a missing core clock
        card.nvapi_struct<nv::ClkFreqs>(id::AllClocks, [this](nv::ClkFreqs& clocks) {
            now = samples[std::min(reads++, samples.size() - 1)];
            if (now.core) clocks.domain[0] = {1, *now.core * 1000};
            if (now.memory) clocks.domain[4] = {1, *now.memory * 1000};
            return 0;
        });
        card.nvapi[id::CurrentPstate] = bind<int(void*, void*)>([this](void*, void* out) {
            if (!now.pstate) return -1;
            std::memcpy(out, &*now.pstate, 4);
            return 0;
        });
        card.nvapi[id::ForcePstate] = bind<int(void*, unsigned, unsigned)>([this](void*, u32 state, u32 flags) {
            card.log("ForcePstate", {state, flags});
            const std::size_t index = card.count("ForcePstate") - 1;
            return index < replies.size() ? replies[index] : 0;
        });
    }
    Card card;
    std::vector<Sample> samples{{0, 7000, 1100}};  // one per telemetry read, the last repeats
    std::vector<int> replies;                      // one per request, then 0
    std::size_t reads = 0;
    Sample now;

    bool owned() {
        i32 value = -1;
        CHECK(dc_legacy_p0_owned(card.gpu, &value) == DC_OK);
        return value == 1;
    }
    bool supported() {
        i32 value = -1;
        CHECK(dc_legacy_p0_supported(card.gpu, &value) == DC_OK);
        return value == 1;
    }
    std::vector<Call> forced() const { return card.named("ForcePstate"); }
};
const Call kRequest{"ForcePstate", {0, 2}}, kRelease{"ForcePstate", {16, 2}};
const char* const kHeld = "P0 held; core 1100 MHz, memory 7000 MHz (not a maximum-core lock)";
const char* const kReleased = "P0 request released; automatic performance states restored";
const char* const kNoHold = "legacy P0 hold is unavailable on this GPU/driver";

bool lock_is_free(dc_gpu* gpu) {
    return std::async(std::launch::async, [gpu] {
               i32 acquired = 0;
               CHECK(dc_gpu_trylock(gpu, &acquired) == DC_OK);
               if (acquired) CHECK(dc_gpu_unlock(gpu) == DC_OK);
               return acquired == 1;
           }).get();
}
struct Waits {
    dc_gpu* gpu = nullptr;
    std::vector<bool> free;
};
Waits* waits = nullptr;

// ---- the readers behind a captured power GET ----

constexpr u32 kPolicyInfo = 0x2080A0CC, kPolicyControl = 0x2080A0CE;
constexpr u32 kPolicyInfoBytes = 0x230, kPolicyControlBytes = 0x88;
const dc_escape_fields kFields{0, 5, 0, 8, 6};

struct Reader {
    Reader() : transport(card) {
        card.set_nvml_architecture(6);
        for (u32 one : {0x1CAC3865u, 0x69DE2C54u, 0x4D2C0A9Cu, 0xA59BE705u, DC_CLOCK_BIOS_INFO_EXPORT})
            card.nvapi[one] = bind<int(void*, void*)>([this](void*, void*) { card.log("getter"); return -1; });
        for (u32 k = 0; k < 17; ++k) header[k] = 0x11110000 | k;
        header[2] = 54420, header[14] = 0x2080A612, header[15] = 54352, header[16] = 0;
        header[0] = 0x4E564441, header[1] = 0x10002, header[3] = 0x4E562A2A, header[4] = 0x0500002B;
        transport.escape = [this](u32* words, std::size_t count, const druta::win::D3DKMT_ESCAPE& request) -> long {
            CHECK(request.hAdapter == 111 && request.hDevice == 5 && request.Flags == 8 && request.hContext == 6);
            const auto answer = answers.find(words[14]);
            if (answer == answers.end() || answer->second.size() != 4 * count - 68) return -1;
            std::memcpy(words + 17, answer->second.data(), answer->second.size());
            words[5] = words[11] = 1;
            const std::size_t index = transport.packets.size() - 1;
            return index < faults.size() && faults[index] ? faults[index](words) : 0;
        };
    }
    dc_gpu* open() {
        card.open();
        auto seed = sized<dc_rm_transport>();
        seed.captured = 1;
        seed.header_count = 17;
        std::copy(header.begin(), header.end(), seed.header);
        seed.fields = kFields;
        CHECK(dc_rm_transport_set(card.gpu, DC_TRANSPORT_POWER, &seed) == DC_OK);
        return card.gpu;
    }
    bool captured() {
        auto now = sized<dc_rm_transport>();
        CHECK(dc_rm_transport_get(card.gpu, DC_TRANSPORT_POWER, &now) == DC_OK);
        return now.captured != 0;
    }
    Refusal get(u32 command, u32 size, const Bytes* mask = nullptr) {
        Bytes out(size);
        auto error = sized<dc_error>();
        const dc_status status =
            dc_perf_get(card.gpu, command, size, header.data(), 17, &kFields, mask ? mask->data() : nullptr,
                        mask ? static_cast<u32>(mask->size()) : 0, mask ? DC_PERF_MASK_BYTES : DC_PERF_MASK_NONE,
                        out.data(), size, &error);
        CHECK((status == DC_OK) == (error.kind == DC_ERR_NONE));
        if (status == DC_OK) CHECK(out == answers[command]);
        return refusal(error);
    }
    Card card;
    Transport transport;
    std::array<u32, 17> header{};
    std::map<u32, Bytes> answers;                          // RM command -> parameters
    std::vector<std::function<long(u32* words)>> faults;  // one per escape, after the answer
};

// Policies 3, 5 and 9, and the three registry targets the group names.
struct Policies {
    Bytes info = Bytes(kPolicyInfoBytes), control = Bytes(kPolicyControlBytes);
    Policies() {
        info[0] = control[0] = 0x21;
        put<u32>(info, 4, 1u << 3 | 1u << 5 | 1u << 9);
        put<u32>(control, 4, 1u << 3 | 1u << 5 | 1u << 9);
        put<std::uint16_t>(info, 0x18, 3);
        put<std::uint16_t>(info, 0x14, 5);
        put<std::uint16_t>(info, 0x20, 9);
        row(3, 0, 7, 1);
        row(5, 0, 5, 2);
        row(9, 4, 11, 0);
    }
    void row(u32 index, std::uint8_t type, std::uint8_t role, std::uint8_t flag) {
        const std::size_t at = 0x30 + 0x10 * index, current = 8 + 4 * index;
        info[at] = control[current] = type;
        info[at + 1] = 0xA5;
        info[at + 2] = 0x70;
        info[at + 3] = role;
        put<u32>(info, at + 0xC, 0x100u + index);
        control[current + 1] = 0x5A;
        control[current + 2] = flag;
    }
};
struct Group {
    std::unique_ptr<dc_perf_group_result> value = std::make_unique<dc_perf_group_result>();
    dc_status status;
    Refusal error;
    const dc_perf_entry& row(u32 k) const { return value->snapshot.entries[k]; }
};
Group read_group(dc_gpu* gpu, const char* name, u32 attempts) {
    Group out;
    out.value->size = sizeof *out.value;
    out.value->snapshot.size = sizeof out.value->snapshot;
    auto error = sized<dc_error>();
    out.status = dc_perf_read_group(gpu, name, attempts, out.value.get(), &error);
    out.error = refusal(error);
    return out;
}
struct Decoded {
    std::unique_ptr<dc_perf_snapshot> value = std::make_unique<dc_perf_snapshot>();
    Refusal error;
};
Decoded decode(const char* name, const Bytes& info, const Bytes* control) {
    Decoded out;
    out.value->size = sizeof *out.value;
    auto error = sized<dc_error>();
    dc_perf_decode_group(name, info.data(), info.size(), control ? control->data() : nullptr,
                         control ? control->size() : 0, control != nullptr, out.value.get(), &error);
    out.error = refusal(error);
    return out;
}

// Clock INFO: row 1 carries the BIOS range, row 30 is of a type nothing decodes.
Bytes clock_info() {
    Bytes info(DC_CLOCK_BIOS_INFO_SIZE);
    put<u32>(info, 4, 1u << 1 | 1u << 30);
    const std::size_t one = 0x30 + 0x180, other = 0x30 + 30 * 0x180;
    info[one] = info[one + 1] = 16;
    put<u32>(info, one + 4, 0x10);
    put<std::int16_t>(info, one + 0x26, -200);
    put<std::int16_t>(info, one + 0x28, 400);
    info[other] = 16;
    info[other + 1] = 15;
    put<std::int16_t>(info, other + 0x26, 77);
    return info;
}
struct ClockReader : Reader {
    ClockReader() { answers[DC_CLOCK_BIOS_INFO_COMMAND] = clock_info(); }
    ClockDomains domains{card};

    Refusal info() {
        Bytes payload(DC_CLOCK_BIOS_INFO_SIZE);
        auto target = sized<dc_target>();
        auto error = sized<dc_error>();
        const dc_status status = dc_clock_bios_info(card.gpu, &target, payload.data(), DC_CLOCK_BIOS_INFO_SIZE, &error);
        if (status == DC_OK) CHECK(payload == clock_info() && std::string(target.slot) == slot(1));
        return refusal(error);
    }
    std::unique_ptr<dc_clock_bios_observation> read(Refusal* message = nullptr) {
        auto out = std::make_unique<dc_clock_bios_observation>();
        out->size = sizeof *out;
        out->rows.size = sizeof out->rows;
        out->identity.size = sizeof out->identity;
        auto error = sized<dc_error>();
        CHECK(dc_clock_bios_read(card.gpu, out.get(), &error) == DC_OK);
        if (message) *message = refusal(error);
        return out;
    }
};

// ---- reset-all ----

struct Steps {
    std::vector<dc_reset_step> rows = std::vector<dc_reset_step>(DC_RESET_STEPS_MAX);
    Texts names() const {
        Texts out;
        for (const dc_reset_step& row : rows) out.push_back(row.name);
        return out;
    }
    std::size_t place(const std::string& name) const {
        const Texts all = names();
        return static_cast<std::size_t>(std::find(all.begin(), all.end(), name) - all.begin());
    }
    bool has(const std::string& name) const { return place(name) < rows.size(); }
    Result at(const std::string& name) const {
        if (!has(name)) return {false, "(no such step)"};
        const dc_reset_step& row = rows[place(name)];
        return {row.ok != 0, row.message};
    }
};

struct Tuned {
    explicit Tuned(u32 architecture = 6) {
        card.set_nvml_architecture(architecture);
        card.nvml["nvmlDeviceGetPowerManagementLimit"] =
            bind<int(void*, void*)>([this](void*, void* out) { std::memcpy(out, &limit_mw, 4); return 0; });
        card.nvml["nvmlDeviceSetPowerManagementLimit"] = bind<int(void*, unsigned)>([this](void*, unsigned mw) {
            card.log("SetPowerLimit", {mw});
            limit_mw = mw;
            return 0;
        });
    }
    Card card;
    Lock lock{card};
    Curve curve{card};
    Clocks clocks{card};
    Fans fans{card};
    ClockDomains domains{card};
    u32 limit_mw = 300000;
    i32 default_state = DC_CL_STATIC_VALUE;
    std::int64_t default_mw = 280000;
    i32 statics_status = 0;

    static i32 DC_CALL inputs(void*, i32* has, std::int64_t*, dc_cl_statics*) {
        *has = 0;
        return 0;
    }
    static i32 DC_CALL statics(void* self, const dc_cl_statics* before, dc_cl_statics* out) {
        const auto& bench = *static_cast<Tuned*>(self);
        if (!before) {
            out->pl_min_state = out->pl_max_state = DC_CL_STATIC_VALUE;
            out->pl_min_mw = 100000, out->pl_max_mw = 320000;
            out->pl_def_state = bench.default_state, out->pl_def_mw = bench.default_mw;
        }
        return bench.statics_status;
    }
    dc_status reset(Steps& steps, u32 capacity = DC_RESET_STEPS_MAX) {
        for (dc_reset_step& row : steps.rows) row.size = sizeof row;
        u32 count = 0;
        const dc_status status = dc_gpu_reset_all(card.gpu, nullptr, nullptr, inputs, nullptr, statics, this, 0,
                                                  steps.rows.data(), capacity, &count, nullptr, nullptr);
        if (status == DC_OK) steps.rows.resize(count);
        return status;
    }
    Steps reset() {
        Steps steps;
        CHECK(reset(steps) == DC_OK);
        return steps;
    }
};

}  // namespace

// ---- the legacy P0 hold ----

TEST(session_p0_is_held_once_three_samples_in_a_row_show_it) {
    for (u32 architecture : {2u, 3u}) {
        P0 bench(architecture);
        dc_gpu* gpu = bench.card.open();
        CHECK(bench.supported() && !bench.owned());
        CHECK_EQ(run(dc_legacy_p0_hold, gpu), (Result{true, kHeld}));
        CHECK(bench.owned());
        CHECK((bench.forced() == std::vector<Call>{kRequest}));
        CHECK((bench.card.sleeps == List{100, 100}));
        CHECK_EQ(run(dc_legacy_p0_release, gpu), (Result{true, kReleased}));
        CHECK(!bench.owned());
        CHECK((bench.forced() == std::vector<Call>{kRequest, kRelease}));
        CHECK_EQ(run(dc_legacy_p0_release, gpu), (Result{true, "this session owns no legacy P0 hold"}));
        CHECK_EQ(bench.forced().size(), 2u);
    }
}

TEST(session_p0_needs_the_state_and_the_top_memory_band_together) {
    const P0::Sample good{0, 7000, 1100};
    const struct {
        P0::Sample middle;
        bool counts;
    } rows[] = {
        {{0, 6790, 1100}, true},  // 97 % of the P0 memory clock
        {{0, 6789, 1100}, false},
        {{1, 7000, 1100}, false},
        {{8, 405, 1100}, false},
        {{std::nullopt, 7000, 1100}, false},
        {{0, std::nullopt, 1100}, false},
    };
    for (const auto& row : rows) {
        P0 bench;
        bench.samples = {good, good, row.middle, good, good, {0, 7000, std::nullopt}};
        CHECK_EQ(run(dc_legacy_p0_hold, bench.card.open()).ok, true);
        CHECK_EQ(bench.card.sleeps.size(), row.counts ? 2u : 5u);
    }
    P0 bench;
    bench.samples = {{0, 7000, std::nullopt}};
    CHECK_EQ(run(dc_legacy_p0_hold, bench.card.open()),
             (Result{true, "P0 held; core ? MHz, memory 7000 MHz (not a maximum-core lock)"}));
}

TEST(session_p0_that_never_settles_is_released_unless_it_was_already_held) {
    const std::string unseen = "P0 and its top memory band were not observed";
    {
        P0 bench;
        bench.samples = {{8, 405, 324}};
        CHECK_EQ(run(dc_legacy_p0_hold, bench.card.open()), (Result{false, unseen + "; " + kReleased}));
        CHECK((bench.card.sleeps == List(20, 100)));
        CHECK((bench.forced() == std::vector<Call>{kRequest, kRelease}));
        CHECK(!bench.owned());
    }
    {
        P0 bench;
        bench.samples = {{8, 405, 324}};
        bench.replies = {0, -5};
        CHECK_EQ(run(dc_legacy_p0_hold, bench.card.open()),
                 (Result{false, unseen + "; RELEASE FAILED: P0 release failed (NVAPI status -5)"}));
        CHECK(bench.owned());  // so that the release can be tried again
        CHECK_EQ(run(dc_legacy_p0_release, bench.card.gpu), (Result{true, kReleased}));
    }
    P0 bench;
    CHECK(run(dc_legacy_p0_hold, bench.card.open()).ok);
    bench.samples = {{8, 405, 324}};
    CHECK_EQ(run(dc_legacy_p0_hold, bench.card.gpu),
             (Result{false, unseen + "; existing session P0 hold retained"}));
    CHECK(bench.owned());
    CHECK((bench.forced() == std::vector<Call>{kRequest}));
}

TEST(session_p0_request_that_fails_may_have_been_accepted) {
    P0 bench;
    bench.replies = {-104, -5, 0};
    dc_gpu* gpu = bench.card.open();
    const Result failed = run(dc_legacy_p0_hold, gpu);
    CHECK_EQ(failed, (Result{false, "P0 request failed (NVAPI status -104); "
                                    "possible ownership retained for explicit release"}));
    CHECK(bench.owned());
    CHECK_EQ(bench.reads, 0u);
    CHECK_EQ(run(dc_legacy_p0_release, gpu), (Result{false, "P0 release failed (NVAPI status -5)"}));
    CHECK(bench.owned());
    CHECK_EQ(run(dc_legacy_p0_release, gpu), (Result{true, kReleased}));
    CHECK(!bench.owned());
    CHECK((bench.forced() == std::vector<Call>{kRequest, kRelease, kRelease}));
}

TEST(session_p0_is_offered_only_where_the_request_is_understood) {
    const struct {
        const char* what;
        std::function<void(P0&)> change;
    } rows[] = {
        {"another architecture", [](P0& b) { b.card.set_nvml_architecture(4); }},
        {"no interface", [](P0& b) { b.card.nvapi.erase(id::ForcePstate); }},
        {"no NVAPI", [](P0& b) { b.card.with_nvapi = false; }},
    };
    for (const auto& row : rows) {
        P0 bench;
        row.change(bench);
        dc_gpu* gpu = bench.card.open();
        CHECK_EQ(std::string(bench.supported() ? "supported: " : "") + row.what, row.what);
        CHECK_EQ(run(dc_legacy_p0_hold, gpu), (Result{false, kNoHold}));
        CHECK(!bench.owned() && bench.forced().empty());
    }
}

TEST(session_p0_verification_request_is_for_kepler) {
    const auto request = [](P0& bench) {
        i32 acquired = -1;
        dc_outcome out{};
        CHECK(dc_legacy_p0_request(bench.card.gpu, &acquired, &out) == DC_OK);
        return std::pair<i32, Result>{acquired, {out.ok != 0, out.message}};
    };
    {
        P0 bench;
        bench.card.open();
        CHECK((request(bench) == std::pair<i32, Result>{1, {true, ""}}));
        CHECK((request(bench) == std::pair<i32, Result>{0, {true, ""}}));  // already this session's
        CHECK((bench.forced() == std::vector<Call>{kRequest}));
    }
    {
        P0 bench;
        bench.replies = {-3};
        bench.card.open();
        CHECK((request(bench) == std::pair<i32, Result>{1, {false, "Kepler P0 request failed (NVAPI status -3)"}}));
        CHECK(bench.owned());
    }
    P0 bench(3);
    bench.card.open();
    CHECK((request(bench) ==
           std::pair<i32, Result>{0, {false, "Kepler P0 request is unavailable; verification cannot write"}}));
    CHECK(!bench.owned() && bench.forced().empty());
}

TEST(session_p0_waits_leave_the_handle_to_other_threads) {
    P0 bench;
    dc_gpu* gpu = bench.card.open();
    Waits seen;
    seen.gpu = gpu;
    waits = &seen;
    dc_set_sleep_hook([](u32) { waits->free.push_back(lock_is_free(waits->gpu)); });
    CHECK(run(dc_legacy_p0_hold, gpu).ok);
    CHECK((seen.free == std::vector<bool>{true, true}));
    seen.free.clear();
    CHECK(dc_gpu_lock(gpu) == DC_OK);  // the caller's own level is not given away
    CHECK(run(dc_legacy_p0_hold, gpu).ok);
    CHECK(dc_gpu_unlock(gpu) == DC_OK);
    CHECK((seen.free == std::vector<bool>{false, false}));
}

// ---- PERF diagnostics ----

TEST(session_perf_group_decodes_policies_and_the_targets_they_name) {
    Reader bench;
    const Policies policies;
    bench.answers = {{kPolicyInfo, policies.info}, {kPolicyControl, policies.control}};
    const Group group = read_group(bench.open(), "cf_policy", 3);
    CHECK(group.status == DC_OK);
    REQUIRE(group.value->status == DC_PERF_STATUS_READY);
    CHECK_EQ(group.value->attempts, 1u);
    CHECK_EQ(std::string(group.value->slot), slot(1));
    CHECK_EQ(bench.card.count("getter"), 0u);  // present, never called

    REQUIRE(bench.transport.packets.size() == 2);
    const struct {
        u32 command, bytes, mask;
    } sent[] = {{kPolicyInfo, kPolicyInfoBytes, 0}, {kPolicyControl, kPolicyControlBytes, 0x228}};
    for (std::size_t k = 0; k < 2; ++k) {
        List expected(bench.header.begin(), bench.header.end());
        expected.resize(17 + sent[k].bytes / 4);
        expected[2] = 68 + sent[k].bytes, expected[14] = sent[k].command, expected[15] = sent[k].bytes;
        expected[18] = sent[k].mask;
        CHECK(bench.transport.packets[k] == expected);
    }

    const dc_perf_snapshot& snapshot = group.value->snapshot;
    REQUIRE(snapshot.entry_count == 3 && snapshot.target_count == 3);
    const struct {
        u32 index, type, role;
        std::optional<u32> flag;
        const char* issue;
    } rows[] = {{3, 0, 7, 1, ""},
                {5, 0, 5, {}, "Policy flag is not Boolean"},
                {9, 4, 0, {}, "Policy row type has no decoded flag layout"}};
    for (u32 k = 0; k < 3; ++k) {
        const dc_perf_entry& entry = group.row(k);
        CHECK(entry.index == rows[k].index && entry.type == rows[k].type && entry.control_type == rows[k].type);
        CHECK_EQ(entry.has_policy != 0, rows[k].type == 0);
        if (entry.has_policy) CHECK(entry.role_id == rows[k].role && entry.controller_mask == 0x100 + entry.index);
        CHECK_EQ(entry.has_registry_flag != 0, rows[k].flag.has_value());
        CHECK_EQ(entry.registry_controlled_flag_raw, rows[k].flag.value_or(0));
        CHECK_EQ(std::string(entry.issue), rows[k].issue);
        CHECK(entry.info_bytes == 0x10 && entry.control_bytes == 4);
        CHECK(std::memcmp(entry.info_raw, policies.info.data() + 0x30 + 0x10 * entry.index, 0x10) == 0);
        CHECK(std::memcmp(entry.control_raw, policies.control.data() + 8 + 4 * entry.index, 4) == 0);
    }
    const struct {
        const char* field;
        u32 index;
        const char* issue;
    } targets[] = {{"bit0", 3, ""},
                   {"bits2_1", 5, "Target policy flag layout is not understood"},
                   {"bit3", 9, "Target policy role does not match its INFO role table"}};
    for (u32 k = 0; k < 3; ++k) {
        const dc_perf_target& target = snapshot.targets[k];
        CHECK(std::string(target.field) == targets[k].field && target.present && target.index == targets[k].index);
        CHECK_EQ(std::string(target.issue), targets[k].issue);
        CHECK_EQ(target.has_flag_raw != 0, k == 0);
    }
}

TEST(session_perf_group_retries_only_what_may_pass) {
    const Policies policies;
    const auto rejected = [](u32 rm) { return [rm](u32* words) { words[16] = rm; return 0L; }; };
    const auto changed = [](u32 word) { return [word](u32* words) { words[word] ^= 1; return 0L; }; };
    const char* const geometry = "PERF response changed its command or parameter geometry";
    const char* const masks = "PERF INFO and CONTROL group identifiers or masks disagree";
    const auto text = [](const char* rm) { return "PERF GET 0x2080A0CC rejected (RM " + std::string(rm) + ")"; };
    const struct {
        std::vector<std::function<long(u32*)>> faults;
        i32 status;
        u32 attempts;
        Refusal error;
    } rows[] = {
        {{rejected(0x77)}, DC_PERF_STATUS_READY, 2, {DC_ERR_NONE, ""}},
        {{rejected(1), rejected(1), rejected(0x77)}, DC_PERF_STATUS_FAILED, 3, {DC_ERR_TRANSIENT, text("0x77")}},
        {{rejected(0x1F)}, DC_PERF_STATUS_FAILED, 1, {DC_ERR_UNSUPPORTED, text("0x1F")}},
        {{rejected(0x56)}, DC_PERF_STATUS_FAILED, 1, {DC_ERR_UNSUPPORTED, text("0x56")}},
        {{changed(14)}, DC_PERF_STATUS_FAILED, 1, {DC_ERR_MALFORMED, geometry}},
        {{nullptr, changed(18)}, DC_PERF_STATUS_FAILED, 1, {DC_ERR_MALFORMED, masks}},
    };
    for (const auto& row : rows) {
        Reader bench;
        bench.answers = {{kPolicyInfo, policies.info}, {kPolicyControl, policies.control}};
        bench.faults = row.faults;
        const Group group = read_group(bench.open(), "cf_policy", 3);
        CHECK(group.status == DC_OK);
        CHECK_EQ(group.value->status, row.status);
        CHECK_EQ(group.value->attempts, row.attempts);
        CHECK_EQ(group.error, row.error);
        CHECK(bench.captured());  // the packet itself worked
    }
    Reader bench;
    bench.answers = {{kPolicyInfo, policies.info}};
    bench.card.nvapi.erase(0x69DE2C54);
    dc_gpu* gpu = bench.open();
    CHECK_EQ(read_group(gpu, "cf_policy", 3).error,
             (Refusal{DC_ERR_UNSUPPORTED, "PERF getter exports are unavailable"}));
    for (u32 attempts : {0u, 4u}) {
        const Group group = read_group(gpu, "cf_policy", attempts);
        CHECK(group.status == DC_E_FAILED);
        CHECK_EQ(group.error, (Refusal{DC_ERR_INVALID, "PERF read attempts must be between 1 and 3"}));
    }
    CHECK(bench.transport.packets.empty());

    bench.card.nvapi[0x69DE2C54] = bench.card.nvapi[0x1CAC3865];
    bench.answers[kPolicyInfo] = Bytes(kPolicyInfoBytes);  // no policies: nothing to ask CONTROL for
    const Group empty = read_group(gpu, "cf_policy", 1);
    CHECK_EQ(empty.value->status, static_cast<i32>(DC_PERF_STATUS_EMPTY));
    CHECK(empty.value->snapshot.entry_count == 0 && !empty.value->snapshot.has_control_sha256);
    CHECK_EQ(bench.transport.packets.size(), 1u);
}

TEST(session_perf_get_is_limited_to_the_read_only_commands) {
    Reader bench;
    const Policies policies;
    bench.answers = {{kPolicyInfo, policies.info}, {kPolicyControl, policies.control}};
    bench.open();
    const Bytes mask{0x28, 2, 0, 0}, longer(5);
    const Refusal refused{DC_ERR_INVALID, "Only understood read-only PERF commands are allowed"};
    const Refusal control{DC_ERR_INVALID, "PERF CONTROL GET requires an exact INFO mask"};
    CHECK_EQ(bench.get(0x2080A612, kPolicyInfoBytes), refused);
    CHECK_EQ(bench.get(kPolicyInfo, kPolicyInfoBytes + 4), refused);
    CHECK_EQ(bench.get(kPolicyInfo, kPolicyControlBytes), refused);
    CHECK_EQ(bench.get(kPolicyControl, kPolicyControlBytes), control);
    CHECK_EQ(bench.get(kPolicyControl, kPolicyControlBytes, &longer), control);
    CHECK_EQ(bench.get(kPolicyInfo, kPolicyInfoBytes, &mask),
             (Refusal{DC_ERR_INVALID, "PERF INFO GET does not accept a request mask"}));
    CHECK(bench.transport.packets.empty());
    CHECK_EQ(bench.get(kPolicyInfo, kPolicyInfoBytes), (Refusal{DC_ERR_NONE, ""}));
    CHECK_EQ(bench.get(kPolicyControl, kPolicyControlBytes, &mask), (Refusal{DC_ERR_NONE, ""}));
    CHECK(bench.captured());

    bench.answers.clear();  // the escape itself now fails: the captured packet is no longer trusted
    CHECK_EQ(bench.get(kPolicyInfo, kPolicyInfoBytes),
             (Refusal{DC_ERR_TRANSIENT, "PERF GET transport failed (NTSTATUS -1)"}));
    CHECK(!bench.captured());
    CHECK(bench.transport.open_adapters.empty());
}

TEST(session_perf_limits_keep_every_row_whatever_is_understood) {
    Bytes info(0x7A8C), control(0x16850);
    const auto row = [&](u32 index, std::uint8_t type, std::uint8_t current, const std::string& label) {
        info[4 + index / 8] |= 1u << index % 8;
        control[4 + index / 8] |= 1u << index % 8;
        const std::size_t at = 0x288 + 0x3C * index;
        info[at] = type;
        std::memcpy(&info[at + 2], label.data(), label.size());
        info[at + 0x3B] = 0xEE;
        control[0x50 + 0xB4 * index] = current;
    };
    row(0, 6, 6, "PerfCapThermal");
    row(7, 6, 6, std::string(30, 'x'));  // no terminator
    row(8, 2, 2, "ignored");
    row(511, 6, 5, "Last");
    control[0x4C] = 1;
    control[0x4D] = 2;
    const Decoded decoded = decode("limits", info, &control);
    CHECK_EQ(decoded.error, (Refusal{DC_ERR_NONE, ""}));
    const dc_perf_snapshot& snapshot = *decoded.value;
    REQUIRE(snapshot.entry_count == 4 && snapshot.flag_count == 2);
    const struct {
        u32 index;
        const char *label, *issue;
    } rows[] = {{0, "PerfCapThermal", ""},
                {7, "", "Unrecognized driver label encoding"},
                {8, "", "Limit row type has no decoded label layout"},
                {511, "", "INFO and CONTROL row types disagree"}};
    for (u32 k = 0; k < 4; ++k) {
        const dc_perf_entry& entry = snapshot.entries[k];
        CHECK_EQ(entry.index, rows[k].index);
        CHECK_EQ(std::string(entry.driver_label), rows[k].label);
        CHECK_EQ(std::string(entry.issue), rows[k].issue);
        CHECK(std::memcmp(entry.info_raw, &info[0x288 + 0x3C * entry.index], 0x3C) == 0);
    }
    CHECK(snapshot.flags[0].has_boolean && snapshot.flags[0].boolean && !snapshot.flags[1].has_boolean);
    CHECK_EQ(snapshot.flags[1].raw, 2u);
    REQUIRE(snapshot.issue_count == 1);
    CHECK_EQ(std::string(snapshot.issues[0]), "limits_control_0x4d is not Boolean");

    CHECK_EQ(decode("limits", info, nullptr).error,
             (Refusal{DC_ERR_MALFORMED, "A populated PERF group needs matching CONTROL readback"}));
    CHECK_EQ(decode("limits", Bytes(0x7A88), &control).error,
             (Refusal{DC_ERR_MALFORMED, "Unexpected PERF INFO parameter geometry"}));
    CHECK_EQ(decode("limits", info, &info).error,
             (Refusal{DC_ERR_MALFORMED, "Unexpected PERF CONTROL parameter geometry"}));
    CHECK_EQ(decode("rails", info, &control).error,
             (Refusal{DC_ERR_INVALID, "Unknown PERF diagnostic group 'rails'"}));
}

// ---- the clock-BIOS reader ----

TEST(session_clock_bios_reads_each_block_twice) {
    ClockReader bench;
    dc_gpu* gpu = bench.open();
    const auto seen = bench.read();
    REQUIRE(seen->available);
    CHECK(std::string(seen->identity.slot) == slot(1) && seen->identity.architecture == 6);
    CHECK(std::equal(std::begin(seen->info), std::end(seen->info), clock_info().begin()));
    CHECK(seen->stable_reads == 2 && !seen->has_user_control_error);
    REQUIRE(seen->has_user_control);
    CHECK_EQ(seen->user_control_mask, 0x3FFu);
    List driver(DC_CLOCK_BIOS_CONTROL_SIZE / 4);
    driver[0] = DC_CLOCK_BIOS_CONTROL_VERSION;
    driver[2] = 0x3FF;
    reinterpret_cast<int(DC_CALL*)(void*, void*)>(bench.card.nvapi[id::ClkDomCtlGet])(nullptr, driver.data());
    CHECK(std::memcmp(seen->user_control, driver.data(), sizeof seen->user_control) == 0);

    CHECK_EQ(seen->rows.present, 1u << 1 | 1u << 30);
    const dc_clock_bios_row &range = seen->rows.rows[1], &other = seen->rows.rows[30];
    CHECK(range.typed && range.minimum_mhz == -200 && range.maximum_mhz == 400 && range.api_domain_mask == 0x10);
    CHECK(!other.typed && other.type == 16 && other.base_type == 15 && other.minimum_mhz == 0);

    REQUIRE(bench.transport.packets.size() == 2);
    List expected(bench.header.begin(), bench.header.end());
    expected.resize(17 + DC_CLOCK_BIOS_INFO_SIZE / 4);
    expected[2] = 68 + DC_CLOCK_BIOS_INFO_SIZE, expected[14] = DC_CLOCK_BIOS_INFO_COMMAND;
    expected[15] = DC_CLOCK_BIOS_INFO_SIZE, expected[5] = expected[11] = 0;
    CHECK(bench.transport.packets[0] == expected && bench.transport.packets[1] == expected);
    i32 held = -1;
    CHECK(dc_clock_bios_held(gpu, &held) == DC_OK && held == 0);  // read() binds a reader of its own
}

TEST(session_clock_bios_keeps_the_range_when_the_requests_are_not_readable) {
    {
        ClockReader bench;
        bench.faults = {nullptr, [&](u32*) { bench.domains.entries[2].freq_khz += 1000; return 0L; }};
        bench.open();
        const auto seen = bench.read();
        REQUIRE(seen->available);
        CHECK(!seen->has_user_control && seen->has_user_control_error);
        CHECK_EQ(std::string(seen->user_control_error), "User-clock requests were not stable");
        CHECK_EQ(seen->rows.rows[1].maximum_mhz, 400);
        CHECK(!bench.captured());  // a second attempt starts from a fresh transport
    }
    {
        ClockReader bench;
        bench.card.nvapi.erase(id::ClkDomCtlGet);
        bench.open();
        const auto seen = bench.read();
        REQUIRE(seen->available);
        CHECK_EQ(std::string(seen->user_control_error), "User-clock CONTROL GET is unavailable");
    }
    ClockReader bench;  // the ranges themselves changed: nothing to show, and here nothing to capture again
    bench.faults = {nullptr, [](u32* words) { words[17 + 40] ^= 1; return 0L; }};
    bench.open();
    Refusal message{};
    CHECK(!bench.read(&message)->available);
    CHECK_EQ(message.text.rfind("unsupported current-policy transport: no recognized power GET captured", 0), 0u);
}

TEST(session_clock_bios_info_judges_the_echo_before_the_status) {
    const Refusal changed{DC_ERR_MALFORMED, "Clock INFO changed its envelope or geometry"};
    const Refusal incomplete{DC_ERR_TRANSIENT, "Clock INFO completion is unavailable"};
    const struct {
        std::vector<std::pair<u32, u32>> words;
        Refusal error;
    } rows[] = {
        {{{5, 0}}, {DC_ERR_NONE, ""}},
        {{{5, 2}}, changed},
        {{{0, 0}}, changed},
        {{{12, 1}}, changed},
        {{{14, 0x2080D01C}, {16, 0x56}}, changed},
        {{{11, 0}, {16, 0x56}}, incomplete},
        {{{11, 2}}, incomplete},
        {{{16, 0x56}}, {DC_ERR_UNSUPPORTED, "Clock INFO RM status 86"}},
        {{{16, 0x1F}}, {DC_ERR_UNSUPPORTED, "Clock INFO RM status 31"}},
        {{{16, 0x77}}, {DC_ERR_TRANSIENT, "Clock INFO RM status 119"}},
    };
    for (const auto& row : rows) {
        ClockReader bench;
        bench.faults = {[&](u32* words) {
            for (const auto& [index, value] : row.words) words[index] = value;
            return 0L;
        }};
        bench.open();
        CHECK_EQ(bench.info(), row.error);
        CHECK(bench.captured());
    }
    for (u32 index : {0u, 1u, 3u, 4u}) {
        ClockReader bench;
        bench.header[index] ^= 1;
        bench.open();
        CHECK_EQ(bench.info(), (Refusal{DC_ERR_MALFORMED, "Clock INFO needs the understood paired envelope"}));
        CHECK(bench.transport.packets.empty());
    }
    ClockReader bench;
    bench.card.nvapi.erase(DC_CLOCK_BIOS_INFO_EXPORT);
    bench.open();
    CHECK_EQ(bench.info(), (Refusal{DC_ERR_UNSUPPORTED, "Clock INFO GET export is unavailable"}));
}

TEST(session_clock_bios_requests_come_from_the_probed_inventory) {
    ClockReader bench;
    bench.domains.accepted = 0b101010;
    dc_gpu* gpu = bench.open();
    struct Caller {
        dc_gpu* gpu;
        i32 answer;
        dc_status stray = DC_OK;
        std::string slot;
    } caller{gpu, 0};
    const auto differs = [](void* context, const dc_target* bound) -> i32 {
        auto& self = *static_cast<Caller*>(context);
        self.slot = bound->slot;
        self.stray = dc_gpu_unlock(self.gpu);  // the entry's own level is not the callback's to release
        return self.answer;
    };
    u32 mask = 0;
    Bytes payload(DC_CLOCK_BIOS_CONTROL_SIZE);
    const auto control = [&] {
        auto error = sized<dc_error>();
        dc_clock_bios_control(gpu, differs, &caller, &mask, payload.data(), DC_CLOCK_BIOS_CONTROL_SIZE, &error);
        return refusal(error);
    };
    CHECK_EQ(control(), (Refusal{DC_ERR_NONE, ""}));
    CHECK_EQ(mask, 0b101010u);
    CHECK_EQ(caller.slot, slot(1));
    CHECK(caller.stray == DC_E_STATE && lock_is_free(gpu));
    caller.answer = 1;
    bench.domains.get_status = -5;  // the identity is judged before the status
    CHECK_EQ(control(), (Refusal{DC_ERR_IDENTITY, "User-clock request target changed"}));
    caller.answer = 0;
    CHECK_EQ(control(), (Refusal{DC_ERR_NONE, "User-clock CONTROL GET failed: -5"}));
}

TEST(session_clock_bios_request_rows_are_signed_and_exact) {
    Bytes block(DC_CLOCK_BIOS_CONTROL_SIZE);
    const u32 mask = 1u << 2 | 1u << 4 | 1u << 31;
    put<u32>(block, 0, DC_CLOCK_BIOS_CONTROL_VERSION);
    put<u32>(block, 8, mask);
    const auto row = [&](u32 index, u32 type, i32 khz) {
        put<u32>(block, 0x124 + 0x304 * index, type);
        put<i32>(block, 0x124 + 0x304 * index + 0x114, khz);
    };
    row(2, 15, -125000);
    row(4, 14, 90000);  // another type: its request is not understood
    row(5, 15, 50000);  // not in the inventory
    row(31, 15, 200000);
    const auto shape = [](const Bytes& bytes, std::uint64_t inventory, dc_clock_bios_requests& out) {
        static const char digits[] = "0123456789abcdef";
        std::string text;
        for (std::uint8_t one : bytes) text += digits[one >> 4], text += digits[one & 15];
        auto error = sized<dc_error>();
        out = sized<dc_clock_bios_requests>();
        const dc_status status =
            dc_clock_bios_control_shape(text.c_str(), static_cast<u32>(text.size()), inventory, &out, &error);
        CHECK(status == (error.message[0] ? DC_E_UNRECOGNIZED : DC_OK));
        return std::string(error.message);
    };
    dc_clock_bios_requests out;
    CHECK_EQ(shape(block, mask, out), "");
    CHECK_EQ(out.present, 1u << 2 | 1u << 31);
    CHECK(out.khz[2] == -125000 && out.khz[31] == 200000 && out.khz[4] == 0 && out.khz[5] == 0);
    CHECK_EQ(shape(block, mask | 1, out), "User-clock requests changed version or inventory");
    CHECK_EQ(shape(block, 0, out), "User-clock request inventory is invalid");
    CHECK_EQ(shape(Bytes(block.begin(), block.end() - 4), mask, out), "Clock readback has invalid packet geometry");
    block[0] ^= 1;
    CHECK_EQ(shape(block, mask, out), "User-clock requests changed version or inventory");
}

// ---- reset-all ----

TEST(session_reset_all_returns_every_control_in_order) {
    Tuned bench;
    bench.clocks.offsets[0].offset = 60;
    bench.clocks.p0[0].value = 60000;
    bench.clocks.offsets[2].offset = 800;
    bench.clocks.p0[4].value = 400000;
    bench.domains.entries[2].freq_khz = 25000;
    bench.domains.entries[0].nvvdd_uv = 12500;
    bench.domains.entries[0].msvdd_uv = 20000;
    bench.lock.boost_percent = 50;
    bench.curve.deltas[5] = 15000;
    for (auto& cooler : bench.fans.client) cooler.mode = 1;
    dc_gpu* gpu = bench.card.open();
    const Steps steps = bench.reset();
    CHECK((steps.names() == Texts{"core offset", "mem offset", "MEM offset", "core rail offset", "MSVDD request 0",
                                  "rail limits", "current limits", "power limit", "clock lock", "v/f point lock",
                                  "fan", "voltage boost", "vf curve"}));
    // What this card does not offer is reported and does not stop the rest.
    CHECK_EQ(steps.at("rail limits"),
             (Result{false, "rail limits were not reset: current values unreadable or incomplete"}));
    CHECK(!steps.at("current limits").ok);
    for (const dc_reset_step& row : steps.rows) {
        const std::string name = row.name;
        if (name != "rail limits" && name != "current limits") CHECK_EQ(name + (row.ok ? "" : " failed"), name);
    }
    CHECK_EQ(steps.at("power limit"), (Result{true, "power limit configured to 280 W"}));
    CHECK(bench.clocks.offsets[0].offset == 0 && bench.clocks.offsets[2].offset == 0);
    CHECK(bench.domains.entries[2].freq_khz == 0 && bench.domains.entries[0].nvvdd_uv == 0);
    CHECK(bench.domains.entries[0].msvdd_uv == 0 && bench.lock.boost_percent == 0 && bench.limit_mw == 280000);
    CHECK((bench.curve.deltas == std::array<i32, nv::kVfpPoints>{}));

    char text[64];
    std::size_t needed = 0;
    CHECK(dc_gpu_reset_message_get(gpu, 7, text, sizeof text, &needed) == DC_OK);
    CHECK_EQ(std::string(text), "power limit configured to 280 W");
    CHECK(dc_gpu_reset_message_get(gpu, 13, text, sizeof text, &needed) == DC_E_RANGE);
}

TEST(session_reset_all_reports_unreadable_offsets_and_can_be_repeated) {
    Tuned bench;
    bench.domains.entries[2].freq_khz = 25000;
    bench.domains.entries[0].nvvdd_uv = 12500;
    dc_gpu* gpu = bench.card.open();
    auto layout = sized<dc_clkdom_layout>();
    CHECK(dc_gpu_clkdom_layout(gpu, &layout) == DC_OK);
    bench.domains.fail_after = bench.domains.successes;
    const Steps first = bench.reset();
    CHECK_EQ(first.at("clock-domain offsets"),
             (Result{false, "clock-domain offsets were not reset: clock-domain read failed (status -5)"}));
    CHECK_EQ(first.at("core rail offset"), (Result{false, "core rail offset was not reset: current value unreadable"}));
    CHECK(!first.has("MEM offset") && first.at("vf curve").ok);
    CHECK(bench.domains.sets.empty());

    bench.domains.fail_after.reset();
    const Steps second = bench.reset();
    CHECK(!second.has("clock-domain offsets") && second.at("MEM offset").ok && second.at("core rail offset").ok);
    CHECK(bench.domains.entries[2].freq_khz == 0 && bench.domains.entries[0].nvvdd_uv == 0);
    CHECK_EQ(bench.domains.sets.size(), 2u);

    const Steps third = bench.reset();  // zeros read back: nothing to do, nothing to report
    CHECK(!third.has("clock-domain offsets") && !third.has("MEM offset") && !third.has("core rail offset"));
    CHECK_EQ(bench.domains.sets.size(), 2u);
}

TEST(session_reset_all_separates_an_absent_clock_lock_from_a_failed_one) {
    const struct {
        u32 architecture;
        int status;
        Result expected;
    } rows[] = {
        {4, 3, {true, "NVML frequency lock is not applicable to Pascal; nothing to reset"}},
        {4, 4, {false, "reset failed: Insufficient Permissions"}},
        {6, 3, {false, "reset failed: Not Supported"}},
        {6, 0, {true, "GPU clock lock released"}},
    };
    for (const auto& row : rows) {
        Tuned bench(row.architecture);
        bench.clocks.reset_status = row.status;
        bench.lock.table[0].lockMode = 3;
        bench.lock.table[0].volt_uV = 900000;
        bench.card.open();
        const Steps steps = bench.reset();
        CHECK_EQ(steps.at("clock lock"), row.expected);
        CHECK(steps.at("v/f point lock").ok);  // another mechanism: released either way
        CHECK(bench.card.count("VfLockSet") == 1 && bench.lock.table[0].lockMode == 0);
    }
    Tuned bench(4);
    bench.card.nvml.erase("nvmlDeviceResetGpuLockedClocks");
    bench.lock.get_status = -1;
    bench.card.open();
    const Steps steps = bench.reset();
    CHECK_EQ(steps.at("clock lock"), (Result{false, "ResetGpuLockedClocks not available"}));
    CHECK(!steps.at("v/f point lock").ok && steps.at("fan").ok);
    CHECK_EQ(bench.card.count("VfLockSet"), 0u);
}

TEST(session_reset_all_releases_only_its_own_p0_hold) {
    Tuned bench(2);
    std::vector<int> replies{0, -5, 0};
    bench.card.nvapi[id::ForcePstate] = bind<int(void*, unsigned, unsigned)>([&](void*, u32 state, u32 flags) {
        bench.card.log("ForcePstate", {state, flags});
        return replies.at(bench.card.count("ForcePstate") - 1);
    });
    dc_gpu* gpu = bench.card.open();
    CHECK(!bench.reset().has("legacy P0 hold"));
    CHECK(run(dc_legacy_p0_hold, gpu).ok);
    const Steps failed = bench.reset();
    CHECK_EQ(failed.at("legacy P0 hold"), (Result{false, "P0 release failed (NVAPI status -5)"}));
    CHECK(failed.place("legacy P0 hold") == failed.place("clock lock") + 1);
    CHECK(failed.place("fan") > failed.place("legacy P0 hold") && failed.at("fan").ok);
    CHECK(!failed.has("vf curve"));  // no curve on this architecture
    CHECK_EQ(bench.reset().at("legacy P0 hold"), (Result{true, kReleased}));
    CHECK(!bench.reset().has("legacy P0 hold"));
    CHECK((bench.card.named("ForcePstate") == std::vector<Call>{kRequest, kRelease, kRelease}));
}

TEST(session_reset_all_covers_every_msvdd_request_it_knows_of) {
    Tuned bench;
    bench.domains.entries[5].msvdd_uv = 20000;
    bench.domains.entries[9].msvdd_uv = -30000;
    dc_gpu* gpu = bench.card.open();
    CHECK(dc_gpu_clkdom_flags_set(gpu, 1, 1) == DC_OK);
    dc_outcome out{};
    CHECK(dc_gpu_rail_offset_set(gpu, 10, 3, 1, &out) == DC_OK && out.ok);
    CHECK(dc_gpu_clkdom_flags_set(gpu, 0, 0) == DC_OK);
    for (std::int64_t control : {9, 5}) {
        auto capability = sized<dc_rail_offset_capability>();
        CHECK(dc_gpu_rail_offset_capability(gpu, 1, 1, control, &capability) == DC_OK && capability.available);
    }
    bench.domains.accepted &= ~(1u << 5);  // it no longer answers
    const Steps steps = bench.reset();
    Texts requests;
    for (const std::string& name : steps.names())
        if (name.rfind("MSVDD", 0) == 0) requests.push_back(name);
    CHECK((requests == Texts{"MSVDD request 3", "MSVDD request 5", "MSVDD request 9"}));
    CHECK(steps.at("MSVDD request 3").ok && steps.at("MSVDD request 9").ok);
    CHECK_EQ(steps.at("MSVDD request 5"), (Result{false, "stored request could not be read"}));
    CHECK(bench.domains.entries[3].msvdd_uv == 0 && bench.domains.entries[9].msvdd_uv == 0);
    CHECK_EQ(bench.domains.entries[5].msvdd_uv, 20000);
}

TEST(session_reset_all_needs_room_and_a_known_power_default) {
    Tuned bench;
    bench.clocks.offsets[0].offset = 60;
    bench.clocks.p0[0].value = 60000;
    bench.card.open();
    Steps small;
    bench.card.calls.clear();
    CHECK(bench.reset(small, DC_RESET_STEPS_MAX - 1) == DC_E_BUFFER);
    CHECK(bench.card.calls.empty() && bench.clocks.offsets[0].offset == 60);

    for (const auto& [state, milliwatts] : {std::pair<i32, std::int64_t>{DC_CL_STATIC_ABSENT, 0},
                                            {DC_CL_STATIC_NONE, 0},
                                            {DC_CL_STATIC_VALUE, 0}}) {
        bench.default_state = state, bench.default_mw = milliwatts;
        const Steps steps = bench.reset();
        CHECK_EQ(steps.at("power limit"), (Result{false, "power limit: default unknown, left unchanged"}));
        CHECK(steps.at("fan").ok);
    }
    CHECK_EQ(bench.card.count("SetPowerLimit"), 0u);
    CHECK_EQ(bench.clocks.offsets[0].offset, 0);

    bench.statics_status = 1;  // the caller could not say: stop where that is known
    bench.card.calls.clear();
    Steps stopped;
    CHECK(bench.reset(stopped) == DC_E_CALLER);
    CHECK_EQ(bench.card.count("SetPowerLimit") + bench.card.count("SetDefaultFanSpeed"), 0u);
}
