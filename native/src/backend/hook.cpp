// Druta - a monitor and tuner for NVIDIA GPUs.
// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "backend/hook.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "backend/exports.h"
#include "backend/power_layouts.h"
#include "backend/structs.h"
#include "core/mutex.h"
#include "win/d3dkmt.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace druta::backend {
namespace {

using win::D3DKMT_ESCAPE;
using win::KmtFn;

using HandlePtrFn = int(DRUTA_CDECL*)(void*, void*);

// STATUS_INVALID_PARAMETER, as a signed NTSTATUS.
const long kStatusInvalidParameter = static_cast<long>(static_cast<std::int32_t>(0xC000000Du));

std::uintptr_t current_thread_id() {
#if defined(_WIN32)
    return static_cast<std::uintptr_t>(::GetCurrentThreadId());
#else
    return static_cast<std::uintptr_t>(::pthread_self());
#endif
}

// ---- patchers --------------------------------------------------------------------------------------

// Tests and non-Windows builds: nothing is written anywhere; the state is the whole effect.
class BufferPatcher final : public CodePatcher {
public:
    bool begin(void*, const std::uint8_t*, std::size_t) override {
        if (fail_begin.load()) return false;
        patched_.store(false);
        active_.store(true);
        return true;
    }
    void write_patch() override {
        if (active_.load()) patched_.store(true);
    }
    void write_original() override {
        if (active_.load()) patched_.store(false);
    }
    void end() override {
        write_original();
        active_.store(false);
    }
    bool patched() const override { return patched_.load(); }

    std::atomic<bool> fail_begin{false};

private:
    std::atomic<bool> active_{false}, patched_{false};
};

#if defined(_WIN32)
// The real one: VirtualProtect(0x40) for the hooked window, memcpy, FlushInstructionCache.
class VirtualProtectPatcher final : public CodePatcher {
public:
    bool begin(void* address, const std::uint8_t* patch, std::size_t n) override {
        address_ = static_cast<std::uint8_t*>(address);
        n_ = n;
        std::memcpy(original_, address, n);
        std::memcpy(patch_, patch, n);
        DWORD old = 0;
        if (!::VirtualProtect(address, n, PAGE_EXECUTE_READWRITE, &old)) return false;
        old_ = old;
        patched_.store(false);
        active_.store(true);
        return true;
    }
    void write_patch() override {
        if (!active_.load()) return;
        std::memcpy(address_, patch_, n_);
        flush();
        patched_.store(true);
    }
    void write_original() override {
        if (!active_.load()) return;
        std::memcpy(address_, original_, n_);
        flush();
        patched_.store(false);
    }
    void end() override {
        write_original();
        active_.store(false);  // a late foreign re-arm is a no-op once the page is protected again
        DWORD previous = 0;
        ::VirtualProtect(address_, n_, old_, &previous);
    }
    bool patched() const override { return patched_.load(); }

private:
    void flush() { ::FlushInstructionCache(::GetCurrentProcess(), address_, n_); }
    std::uint8_t* address_ = nullptr;
    std::size_t n_ = 0;
    DWORD old_ = 0;
    std::uint8_t original_[14] = {}, patch_[14] = {};
    std::atomic<bool> active_{false}, patched_{false};
};
#endif

// ---- the session -----------------------------------------------------------------------------------

enum class HookPolicy : int { power_capture = 0, legacy_clk_capture = 1, rail_splice = 2, feedback_capture = 3 };

// _volt_rail_write_error, as a code: any thread may set it (last writer wins, as the Python
// attribute), and only the owner turns it into text after the getter returns.
enum RailError : int { rail_ok = 0, rail_foreign = 1, rail_validation = 2, rail_preserve = 3 };

// Namespace-scope statics with constant initialization: no guarded local statics on the MinGW
// win32 thread model, and the patch is process-wide anyway.
struct FeedbackCapture {
    dc_legacy_feedback receipt{};
    std::array<std::uint32_t, 207> ordinary{};
    unsigned phase = 0, roles = 0, infos = 0, controls = 0;
    std::uint32_t object = 0, mask = 0;
    bool malformed = false, transport_error = false;
};

long observe_feedback(FeedbackCapture& f, KmtFn original, D3DKMT_ESCAPE& e) {
    const auto* data = static_cast<const std::uint8_t*>(e.pPrivateDriverData);
    if (!data || e.PrivateDriverDataSize != 0x3518) return original(&e);
    const ByteView packet(data, 0x3518);
    const auto valid_header = [&] {
        return packet.u32(0) == 0x4e564441u && packet.u32(1) == 0x10002u &&
            packet.u32(2) == 0x3518u && packet.u32(3) == 0x4e562a2au && packet.u32(4) == 0x07000047u;
    };
    if (!valid_header()) return original(&e);
    const auto command = *packet.u32(13), object = *packet.u32(12);
    const auto adapter = e.hAdapter;
    const bool role = command == 0x20802612, info = command == 0x20802618, control = command == 0x2080261a;
    const unsigned extent = role ? 2456 : info ? 3460 : 828;
    const auto mask = control ? f.mask : 0;
    if (!adapter || e.Type || e.Flags != 8 || e.hContext || e.hDevice || !object ||
        (f.object && object != f.object) || packet.u32(11) != 0u || packet.u32(14) != mask ||
        std::any_of(data + 60, data + 56 + extent, [](auto b){ return b != 0; }) ||
        !(role || info || control)) f.malformed = true;
    f.object = object;
    const long status = original(&e);
    if (status) { f.transport_error = true; return status; }
    if (e.hAdapter != adapter || e.pPrivateDriverData != data || e.PrivateDriverDataSize != 0x3518 ||
        !valid_header() || packet.u32(11) != 1u || packet.u32(12) != object || packet.u32(13) != command) {
        f.malformed = true;
        return status;
    }
    if (role) {
        if (f.phase > 1 || f.roles != f.infos || f.controls || packet.u32(14) != 1u) f.malformed = true;
        ++f.roles;
    } else if (info) {
        if (f.phase > 1 || f.roles != f.infos + 1 || packet.u32(14) != 0x130u) f.malformed = true;
        if (!f.phase) std::memcpy(f.receipt.info, data + 56, sizeof(f.receipt.info));
        else if (std::memcmp(f.receipt.info, data + 56, sizeof(f.receipt.info))) f.malformed = true;
        ++f.infos;
    } else if (control) {
        if (!f.phase || f.roles != f.infos || f.controls || packet.u32(14) != mask) f.malformed = true;
        ++f.controls;
        std::memcpy(f.phase == 1 ? f.ordinary.data() : f.receipt.control, data + 56, sizeof(f.receipt.control));
    }
    return status;
}

struct HookSession {
    FeedbackCapture* feedback = nullptr;
    std::atomic<bool> active{false};
    std::atomic<KmtFn> original{nullptr};
    std::atomic<std::uintptr_t> owner{0};
    std::atomic<int> policy{0};
    std::atomic<CodePatcher*> patcher{nullptr};
    std::atomic<std::uint32_t> calls{0};
    // Owner-thread state. found[] saturates at 2: only "exactly one" matters.
    std::atomic<unsigned> found_count{0};
    CapturedTransport found[2];
    bool get_confirmed = false;
    Observed observed;
    std::uint32_t legacy_power_object = 0;
    unsigned legacy_power_stage = 0;
    bool legacy_role_returned = false, legacy_get_failed = false;
    std::optional<LegacyBoardInfo> legacy_board;

    // The rail splice (2.5). A foreign thread touches only the two atomics.
    std::atomic<bool> aborted{false};
    std::atomic<int> error_code{rail_ok};
    bool done = false;
    std::optional<std::uint32_t> status;
    std::string error_detail;  // the %s of the owner-thread errors
    std::optional<RailWriteResult::Protocol> protocol;
    std::string observed_packets[8];
    unsigned observed_count = 0;
    std::uint32_t rail_mask = 0, boost = 0, control_version = 0;
    unsigned v1_972_count = 0;
    std::array<std::uint32_t, 5> v1_972_record = {};
    rail::Record records[2] = {};
    std::size_t record_count = 0;
    std::vector<std::uint8_t> payload, returned, current, prepared;  // owner-thread scratch
};

HookSession g_session;
BufferPatcher g_buffer_patcher;
#if defined(_WIN32)
VirtualProtectPatcher g_protect_patcher;
#endif

Mutex& hook_mutex() {  // GPU._RAIL_HOOK_LOCK
    static Mutex mutex;
    return mutex;
}

CodePatcher& select_patcher() {
#if defined(_WIN32)
    if (!test_resolver_installed()) return g_protect_patcher;
#endif
    return g_buffer_patcher;
}

void append_found(HookSession& s, const std::uint32_t* words, const D3DKMT_ESCAPE& e) {
    unsigned n = s.found_count.load();
    if (n >= 2) return;
    CapturedTransport& t = s.found[n];
    std::memcpy(t.header.data(), words, 17 * sizeof(std::uint32_t));
    t.fields = EscapeFields{e.hAdapter, e.hDevice, e.Type, e.Flags, e.hContext};
    s.found_count.store(n + 1);
}

// 2.4, power capture: any self-consistent power GET is observed (the last one wins); one whose
// packet is exactly the 68-byte prologue plus its parameters is found.
void inspect_power(HookSession& s, const D3DKMT_ESCAPE& e) {
    if (!e.pPrivateDriverData || e.PrivateDriverDataSize < 68) return;
    std::uint32_t w[17];
    std::memcpy(w, e.pPrivateDriverData, sizeof w);
    // Older dispatch places the command at word 13 of a fixed-size mailbox. Recognize
    // the driver's own role/INFO sequence without reusing this envelope for escapes.
    if (w[0] == 0x4e564441 && w[1] == 0x10002 && w[2] == 0x3518 &&
        w[2] == e.PrivateDriverDataSize && w[3] == 0x4e562a2a && w[4] == 0x07000047 &&
        w[12] && e.hAdapter && (w[13] == 0x20802612 || w[13] == 0x20802618)) {
        if (w[13] == 0x20802612 && s.legacy_power_stage == 0) {
            s.legacy_power_object = w[12];
            s.legacy_power_stage = 1;
        } else if (w[13] == 0x20802618 && s.legacy_power_stage == 1 &&
                   w[12] == s.legacy_power_object) {
            s.legacy_power_stage = 2;
        } else s.legacy_power_stage = 3;
        return;
    }
    if (w[2] != e.PrivateDriverDataSize || !(w[14] == 0x2080A612u || w[14] == 0x20802612u)) return;
    s.observed = Observed{true, w[14], w[2], w[15]};
    if (static_cast<std::uint64_t>(w[2]) == 68u + static_cast<std::uint64_t>(w[15])) append_found(s, w, e);
}

// Borrow the selected GPU's RM client envelope from a known rail GET. Older
// clients use V1; later clients can expose the same getter through V2.
// This fixed mailbox carries an inline response immediately after the command.
void inspect_legacy_power_reply(HookSession& s, unsigned stage, const std::uint8_t* bytes) {
    const ByteView reply(bytes, 0x3518);
    const auto cmd = stage == 1 ? 0x20802612u : 0x20802618u;
    if (reply.u32(0) != 0x4e564441u || reply.u32(1) != 0x10002u || reply.u32(2) != 0x3518u ||
        reply.u32(3) != 0x4e562a2au || reply.u32(4) != 0x07000047u || reply.u32(11) != 1u ||
        reply.u32(12) != s.legacy_power_object || reply.u32(13) != cmd) return;
    if (stage == 1) {
        s.legacy_role_returned = reply.u32(14) == 1u;
        return;
    }
    if (!s.legacy_role_returned || reply.u32(14) != 0x130u) return;
    // The first policy selector indexes the occupied V30 board definition.
    const unsigned policy = bytes[0x54];
    if (policy >= 32 || !(*reply.u32(15) & (1u << policy))) return;
    const auto a = (0x70 + policy * 68) / 4;
    if (reply.u32(a) != 0x30u || reply.u32(a + 1) != 0u) return;
    const auto feedback = *reply.u32(a + 6);
    s.legacy_board = LegacyBoardInfo{policy, *reply.u32(a + 2), *reply.u32(a + 3), *reply.u32(a + 4),
        static_cast<std::uint8_t>(feedback), static_cast<std::uint8_t>(feedback >> 8),
        static_cast<std::uint16_t>(feedback >> 16), static_cast<std::uint16_t>(*reply.u32(a + 7))};
}

void inspect_legacy(HookSession& s, const D3DKMT_ESCAPE& e) {
    if (!e.pPrivateDriverData || e.PrivateDriverDataSize < 716 || e.PrivateDriverDataSize > 1104) return;
    std::uint32_t w[19];
    std::memcpy(w, e.pPrivateDriverData, sizeof w);
    if (w[0] != 0x4E564441u || w[3] != 0x4E562A2Au ||
        w[2] != e.PrivateDriverDataSize || w[15] != e.PrivateDriverDataSize - 68 || !e.hAdapter) return;
    const bool older = (w[2] == 716 || w[2] == 972) && w[14] == 0x20803213u && w[17] == 1;
    const bool newer = (w[2] == 976 || w[2] == 1104) && w[14] == 0x2080B213u && w[18] == 1;
    if (older || newer) append_found(s, w, e);
}

// ---- the rail splice (2.5) --------------------------------------------------------------------------

const char* rail_error_text(rail::Error error) {
    switch (error) {
        case rail::Error::mask: return "requested_mask must select rail 0, rail 1, or both";
        case rail::Error::records: return "requested_mask must exactly match the record rails";
        case rail::Error::boost: return "boost must be an integer from 0 through 100";
        case rail::Error::unrecognized: return "payload is not an exact known rail GET packet";
        case rail::Error::none: break;
    }
    return "";
}

struct Matched {
    void* data;
    std::uint32_t size;
    std::size_t layout;
};

// Steps 4.1-4.7: read the GET back, prepare the SET over it, issue it. "" on success, else the
// text Python's exception carries. rc is the GET's status in, the SET's status out.
std::string splice(HookSession& s, void* escape, const Matched& m, long& rc) {
    const D3DKMT_ESCAPE& e = *static_cast<const D3DKMT_ESCAPE*>(escape);
    if (e.pPrivateDriverData != m.data || e.PrivateDriverDataSize != m.size)
        return "native GET changed the packet buffer or size";
    try {
        const auto* bytes = static_cast<const std::uint8_t*>(m.data);
        s.returned.assign(bytes, bytes + m.size);
        const std::uint32_t rm_status = ByteView(s.returned).u32(rail::kStatusWord).value_or(0);
        if (rc != 0 || rm_status != 0) {
            char text[96];
            std::snprintf(text, sizeof text, "native GET failed (NTSTATUS 0x%08X, RM 0x%08X)",
                          static_cast<unsigned>(static_cast<std::uint64_t>(static_cast<std::int64_t>(rc)) & 0xFFFFFFFFu),
                          static_cast<unsigned>(rm_status));
            return text;
        }
        if (rail::recognize_packet(ByteView(s.returned), s.rail_mask) != std::optional<std::size_t>(m.layout))
            return "native GET response does not match its request layout and mask";
        // The input GET contains empty records. Read them first so a full-record SET preserves
        // fields whose meaning is unknown. Keep the original request header: GET output includes
        // a valid mask that the native SET constructor leaves zero.
        const rail::Layout& layout = rail::known_layouts()[m.layout];
        std::size_t boundary = static_cast<std::size_t>(layout.record0) * 4;
        if (boundary > s.payload.size()) boundary = s.payload.size();
        s.current.assign(s.payload.begin(), s.payload.begin() + static_cast<std::ptrdiff_t>(boundary));
        s.current.insert(s.current.end(), s.returned.begin() + static_cast<std::ptrdiff_t>(boundary), s.returned.end());
        rail::Error error =
            rail::prepare_write(ByteView(s.current), s.rail_mask, s.records, s.record_count, s.boost, s.prepared);
        if (error != rail::Error::none) return rail_error_text(error);
        std::memcpy(m.data, s.prepared.data(), s.prepared.size() < m.size ? s.prepared.size() : m.size);
        s.done = true;
        s.status = 0xFFFFFFFFu;  // not success until SET returns
        s.protocol = RailWriteResult::Protocol{layout.get_command, layout.set_command, layout.packet_size,
                                               s.control_version};
        rc = s.original.load()(escape);
        if (rc == 0)
            s.status = ByteView(bytes, m.size).u32(rail::kStatusWord).value_or(0);
        else
            s.status = static_cast<std::uint32_t>(static_cast<std::uint64_t>(static_cast<std::int64_t>(rc)) & 0xFFFFFFFFu);
        return "";
    } catch (...) {
        return "out of memory";
    }
}

long rail_splice_entry(HookSession& s, void* escape) {
    s.calls.fetch_add(1);
    CodePatcher* patcher = s.patcher.load();
    const bool owned = current_thread_id() == s.owner.load();
    if (!owned) {
        s.aborted.store(true);
        s.error_code.store(rail_foreign);
    }
    std::optional<Matched> matched;
    std::optional<std::uint32_t> v1_972_command;
    if (escape && owned && !s.done && !s.aborted.load()) {
        const D3DKMT_ESCAPE& e = *static_cast<const D3DKMT_ESCAPE*>(escape);
        if (e.pPrivateDriverData && 68 <= e.PrivateDriverDataSize && e.PrivateDriverDataSize <= 8192) {
            try {
                const auto* bytes = static_cast<const std::uint8_t*>(e.pPrivateDriverData);
                s.payload.assign(bytes, bytes + e.PrivateDriverDataSize);
                const ByteView view(s.payload);
                if (s.observed_count < 8) s.observed_packets[s.observed_count++] = rail::packet_summary(view);
                if (auto layout = rail::recognize_packet(view, s.rail_mask))
                    matched = Matched{e.pPrivateDriverData, e.PrivateDriverDataSize, *layout};
                const auto command = view.u32(14);
                if (!matched && s.control_version == 0x00010AC8 && s.rail_mask == 1 &&
                    e.PrivateDriverDataSize == 972 && view.u32(0) == 0x4E564441u &&
                    view.u32(2) == 972u && view.u32(3) == 0x4E562A2Au &&
                    (command == 0x20803213u || command == 0x2080B213u) &&
                    view.u32(15) == 904u && view.u32(17) == 1u)
                    v1_972_command = command;
            } catch (...) {
                s.aborted.store(true);
                s.error_code.store(rail_validation);
                s.error_detail = "out of memory";
            }
        }
    }
    const auto* input = v1_972_command ? static_cast<const D3DKMT_ESCAPE*>(escape)->pPrivateDriverData : nullptr;
    patcher->write_original();  // real bytes back before calling
    long rc = s.original.load()(escape);
    if (input && rc == 0) {
        const auto& e = *static_cast<const D3DKMT_ESCAPE*>(escape);
        if (e.pPrivateDriverData == input && e.PrivateDriverDataSize == 972) {
            const ByteView reply(static_cast<const std::uint8_t*>(input), 972);
            if (reply.u32(0) == 0x4E564441u && reply.u32(2) == 972u &&
                reply.u32(3) == 0x4E562A2Au && reply.u32(14) == v1_972_command &&
                reply.u32(15) == 904u && reply.u32(11) == 1u && reply.u32(16) == 0u && reply.u32(17) == 1u) {
                ++s.v1_972_count;
                for (std::size_t i = 0; i < 5; ++i) s.v1_972_record[i] = *reply.u32(19 + i);
            }
        }
    }
    if (matched) {
        std::string why = splice(s, escape, *matched, rc);
        if (!why.empty()) {
            s.aborted.store(true);
            s.error_code.store(rail_preserve);
            s.error_detail = why;
        }
    } else if (owned && s.active.load() && !s.aborted.load() && !s.done && s.calls.load() < 16) {
        patcher->write_patch();
    }
    return rc;
}

// Install, run the getter, uninstall (2.3). The caller holds Gpu::lock(); this takes the hook
// mutex. Nothing here throws: the thunk is C-callable and the getter is a C function.
template <typename Getter>
CaptureResult run_capture(HookPolicy policy, Getter&& getter, FeedbackCapture* feedback = nullptr) {
    CaptureResult r;
    LockGuard guard(hook_mutex());
    void* address = escape_export();
    if (!address) {  // _legacy_clk_gdi() is None: no hook
        r.no_escape_path = true;
        return r;
    }
    CodePatcher& patcher = select_patcher();
    Thunk thunk = thunk_bytes(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(address)),
                              static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&hook_entry)),
                              static_cast<unsigned>(sizeof(void*)));
    if (!patcher.begin(address, thunk.bytes, thunk.size)) return r;  // VirtualProtect failed
    HookSession& s = g_session;
    s.original.store(reinterpret_cast<KmtFn>(address));
    s.owner.store(current_thread_id());
    s.policy.store(static_cast<int>(policy));
    s.patcher.store(&patcher);
    s.calls.store(0);
    s.found_count.store(0);
    s.get_confirmed = false;
    s.observed = Observed{};
    s.feedback = feedback;
    s.legacy_power_stage = 0;
    s.legacy_role_returned = false;
    s.legacy_get_failed = false;
    s.legacy_board.reset();
    s.active.store(true, std::memory_order_release);
    patcher.write_patch();
    const int status = getter();
    // Python's finally: restore, then the old protection. A foreign thread that arrives after
    // this point only forwards (hook_entry's !active branch).
    s.active.store(false, std::memory_order_release);
    patcher.end();
    s.feedback = nullptr;
    r.hooked = true;
    r.get_confirmed = s.get_confirmed;
    r.observed = s.observed;
    r.legacy_power_pair = status == 0 && s.legacy_power_stage == 2 && !r.observed.seen;
    r.legacy_get_failed = s.legacy_get_failed || (s.legacy_power_stage == 2 && status != 0);
    if (r.legacy_power_pair && s.legacy_role_returned) r.legacy_board = s.legacy_board;
    if (status == 0 && s.found_count.load() == 1) r.transport = s.found[0];
    return r;
}

bool confirmed_get(const CapturedTransport& t, const D3DKMT_ESCAPE& reply, const void* data) {
    const auto& h = t.header;
    if (!t.fields.hAdapter || reply.hAdapter != t.fields.hAdapter || reply.pPrivateDriverData != data ||
        reply.PrivateDriverDataSize != h[2] || !h[12] || !h[13] || h[11] != 0) return false;
    for (const auto& word : kRmEnvelope)
        if (h[word.index] != word.value) return false;
    const ByteView response(static_cast<const std::uint8_t*>(data), h[2]);
    if (response.u32(5) != 0u && response.u32(5) != 1u) return false;
    for (std::size_t i = 0; i < 16; ++i)
        if (i != 5 && i != 11 && response.u32(i) != h[i]) return false;
    return response.u32(11) == 1u && response.u32(16) == 0u;
}

// A shared LUID alone says nothing about which GPU an RM packet targets.
// Compare the same read-only getter on every member at capture time. Keep
// the selected GPU's original packet, handles and opaque routing words.
template <typename Capture>
CaptureResult capture_for_gpu(Gpu& gpu, Capture&& capture) {
    auto result = capture(gpu.nvapi.gpu);
    if (!result.transport || !result.get_confirmed) return result;
    auto link = gpu.nvapi.linked_adapter();
    if (!link || !gpu.pairing_error.empty() || gpu.slot() != gpu.nvapi.selected->slot) return result;
    const auto& selected = result.transport->header;
    for (const auto* member : link->members) {
        if (member == gpu.nvapi.selected) continue;
        const auto peer = capture(member->handle);
        if (!peer.transport || !peer.get_confirmed) return result;
        const auto& h = peer.transport->header;
        if (h[13] == selected[13] || h[14] != selected[14] || h[15] != selected[15]) return result;
    }
    result.transport->linked = std::move(link);
    return result;
}

}  // namespace

Thunk thunk_bytes(std::uint64_t address, std::uint64_t target, unsigned pointer_bytes) {
    Thunk t;
    if (pointer_bytes == 8) {
        // FF 25 00 00 00 00  jmp qword ptr [rip+0]; then the absolute target (nvbackend 4859-4861)
        t.size = 14;
        t.bytes[0] = 0xFF;
        t.bytes[1] = 0x25;
        for (unsigned i = 0; i < 8; ++i) t.bytes[6 + i] = static_cast<std::uint8_t>(target >> (8 * i));
    } else {
        // E9 rel32: relative to the end of the 5-byte instruction, modulo 2^32
        t.size = 5;
        const std::uint32_t rel = static_cast<std::uint32_t>((target - (address + 5)) & 0xFFFFFFFFu);
        t.bytes[0] = 0xE9;
        for (unsigned i = 0; i < 4; ++i) t.bytes[1 + i] = static_cast<std::uint8_t>(rel >> (8 * i));
    }
    return t;
}

long DRUTA_STDCALL hook_entry(void* escape) {
    HookSession& s = g_session;
    if (!s.active.load(std::memory_order_acquire)) {
        // A foreign thread arriving after uninstall: forward only. Python would call a freed
        // closure here (3.4, deliberate deviation).
        KmtFn original = s.original.load();
        return original ? original(escape) : kStatusInvalidParameter;
    }
    const HookPolicy policy = static_cast<HookPolicy>(s.policy.load());
    if (policy == HookPolicy::rail_splice) return rail_splice_entry(s, escape);
    s.calls.fetch_add(1);
    CodePatcher* patcher = s.patcher.load();
    const bool owned = current_thread_id() == s.owner.load();
    patcher->write_original();  // restore first, on every thread
    if (policy == HookPolicy::feedback_capture) {
        const long status = owned && escape
            ? observe_feedback(*s.feedback, s.original.load(), *static_cast<D3DKMT_ESCAPE*>(escape))
            : s.original.load()(escape);
        patcher->write_patch();
        return status;
    }
    void* captured_data = nullptr;
    void* legacy_data = nullptr;
    unsigned legacy_stage = 0;
    std::uint32_t legacy_adapter = 0;
    if (escape && owned) {
        const D3DKMT_ESCAPE& e = *static_cast<const D3DKMT_ESCAPE*>(escape);
        const auto found_before = s.found_count.load();
        if (policy == HookPolicy::power_capture) {
            const auto stage_before = s.legacy_power_stage;
            inspect_power(s, e);
            if (s.legacy_power_stage == stage_before + 1 && s.legacy_power_stage <= 2) {
                const auto request = ByteView(static_cast<const std::uint8_t*>(e.pPrivateDriverData), e.PrivateDriverDataSize);
                if (request.u32(11) == 0u && request.u32(14) == 0u && request.u32(15) == 0u && request.u32(16) == 0u)
                    legacy_data = e.pPrivateDriverData;
                legacy_adapter = e.hAdapter;
                legacy_stage = s.legacy_power_stage;
            }
        }
        else inspect_legacy(s, e);
        if (!found_before && s.found_count.load() == 1) captured_data = e.pPrivateDriverData;
    }
    const long status = s.original.load()(escape);
    if (captured_data && status == 0)
        s.get_confirmed = confirmed_get(s.found[0], *static_cast<const D3DKMT_ESCAPE*>(escape), captured_data);
    if (legacy_data && status != 0) s.legacy_get_failed = true;
    if (legacy_data && status == 0) {
        const auto& e = *static_cast<const D3DKMT_ESCAPE*>(escape);
        if (e.hAdapter == legacy_adapter && e.pPrivateDriverData == legacy_data && e.PrivateDriverDataSize == 0x3518)
            inspect_legacy_power_reply(s, legacy_stage, static_cast<const std::uint8_t*>(legacy_data));
    }
    // PowerPolInfo can query the architecture before its power getter: stay armed, on any
    // thread, until the header is found. The legacy capture never re-arms.
    if (policy == HookPolicy::power_capture && s.found_count.load() == 0) patcher->write_patch();
    return status;
}

CaptureResult capture_power_transport(Gpu& gpu, Telemetry& telemetry) {
    // _current_limit_profile_supported(): nvapi.ok and a generation-policy table for arch(),
    // in that order (arch() is a driver read); then the PowerPolInfo interface.
    if (!gpu.nvapi.ok) return {};
    if (generation_policies(telemetry.arch()).empty()) return {};
    auto fn = gpu.nvapi.get<HandlePtrFn>(nvapi_id::PowerPolInfo);
    if (!fn) return {};
    PwrPolInfo block{};
    auto result = capture_for_gpu(gpu, [&](void* handle) {
        PwrPolInfo peer{};
        auto& info = handle == gpu.nvapi.gpu ? block : peer;
        info.version = nvapi_ver<PwrPolInfo>(1);
        return run_capture(HookPolicy::power_capture, [&] { return fn(handle, &info); });
    });
    const auto& row = block.entries[0];
    result.legacy_power_pair = result.legacy_power_pair && block.version == nvapi_ver<PwrPolInfo>(1) &&
        block.valid == 1 && block.count == 1 && row.pstate == 0 && row.min_pcm && row.min_pcm <= row.def_pcm &&
        row.def_pcm == 100000 && row.def_pcm <= row.max_pcm;
    if (result.legacy_board) {
        const auto& b = *result.legacy_board;
        // Use exact integer proportions. A rounded or ambiguous pairing cannot qualify a row.
        if (!result.legacy_power_pair || !b.minimum_mw || b.minimum_mw > b.rated_mw || b.rated_mw > b.maximum_mw ||
            std::uint64_t(b.minimum_mw) * row.def_pcm != std::uint64_t(b.rated_mw) * row.min_pcm ||
            std::uint64_t(b.maximum_mw) * row.def_pcm != std::uint64_t(b.rated_mw) * row.max_pcm)
            result.legacy_board.reset();
    }
    return result;
}

RmError capture_legacy_feedback(Gpu& gpu, dc_legacy_feedback& result) {
    const auto info_get = gpu.nvapi.get<HandlePtrFn>(nvapi_id::PowerPolInfo);
    const auto status_get = gpu.nvapi.get<HandlePtrFn>(0x70916171);
    const auto peers_get = gpu.nvapi.get<HandlePtrFn>(0x8b3e7343);
    const auto error = [](RmErrorKind kind, const char* message) {
        RmError e;
        e.kind = kind;
        e.message = message;
        return e;
    };
    if (!info_get || !status_get || !peers_get)
        return error(RmErrorKind::unsupported, "Legacy policy getter is unavailable");

    FeedbackCapture f;
    const auto physical = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(gpu.nvapi.gpu));
    PwrPolInfo info{};
    PwrPolStatus status{};
    std::array<std::uint32_t, 0x298 / 4> peers{};
    info.version = nvapi_ver<PwrPolInfo>(1);
    status.version = nvapi_ver<PwrPolStatus>(1);
    peers[0] = 0x10298;
    bool failed = false;
    const auto capture = run_capture(HookPolicy::feedback_capture, [&] {
        failed = info_get(gpu.nvapi.gpu, &info) != 0;
        if (failed || f.transport_error || f.roles != 1 || f.infos != 1 || f.object != physical || f.malformed)
            return -1;
        const auto* raw = f.receipt.info;
        const auto board = raw[7] & 0xff;
        const auto mask = raw[1];
        const auto& limits = info.entries[0];
        if (!mask || mask > 0xffff || board >= 16 || !(mask & (1u << board)) ||
            (raw[7] & 0xff00) != 0xff00 || info.version != nvapi_ver<PwrPolInfo>(1) ||
            info.valid != 1 || info.count != 1 || limits.pstate || limits.def_pcm != 100000)
            return -1;
        const auto* definition = raw + 14 + board * 17;
        if (definition[0] != 0x30 || definition[1] || !definition[2] || definition[2] > definition[3] ||
            definition[3] > definition[4] ||
            std::uint64_t(definition[2])*100000 != std::uint64_t(definition[3])*limits.min_pcm ||
            std::uint64_t(definition[4])*100000 != std::uint64_t(definition[3])*limits.max_pcm) return -1;
        for (unsigned i = 0; i < 16; ++i) {
            if (!(mask & (1u << i))) continue;
            const auto* row = raw + 14 + i * 17;
            const auto kind = row[1] & 0xff;
            if (row[0] != 0x30 || !(kind == 0 || kind == 1 || kind == 3 || kind == 4 || kind == 9 || kind == 11))
                return -1;
        }
        f.receipt.board_policy = board;
        f.phase = 1;
        f.roles = f.infos = 0;
        f.mask = 1u << board;
        failed = status_get(gpu.nvapi.gpu, &status) != 0;
        const auto* ordinary = f.ordinary.data() + 1 + board * 3;
        if (failed || f.transport_error || f.malformed || f.controls != 1 || status.version != nvapi_ver<PwrPolStatus>(1) ||
            status.count != 1 || status.entries[0].pstate || ordinary[0] ||
            std::uint64_t(ordinary[1])*100000 != std::uint64_t(status.entries[0].target_pcm)*definition[3]) return -1;
        f.phase = 2;
        f.controls = 0;
        peers[1] = f.mask = mask;
        failed = peers_get(gpu.nvapi.gpu, peers.data()) != 0;
        return failed ? -1 : 0;
    }, &f);
    if (failed || f.transport_error || !capture.hooked)
        return error(RmErrorKind::transient, "Legacy policy getter or observer failed");
    if (!f.object) return error(RmErrorKind::unsupported, "Legacy policy envelope was unavailable");
    if (f.phase != 2 || f.controls != 1 || f.malformed || peers[0] != 0x10298 || peers[1] != f.mask)
        return error(RmErrorKind::malformed, "Legacy policy envelope or public projection disagreed");
    for (unsigned i = 0; i < 16; ++i) {
        if (!(f.mask & (1u << i))) continue;
        const auto kind = f.receipt.info[15 + i*17] & 0xff;
        const auto* wire = f.receipt.control + 1 + i*3;
        const auto* projected = peers.data() + 6 + i*10;
        const auto public_kind = kind == 9 ? 11u : kind == 11 ? 6u : kind;
        if (wire[0] != kind || projected[0] != public_kind || projected[1] != wire[1] ||
            ((kind == 1 || kind == 11) && projected[6] != wire[2]) ||
            (i == f.receipt.board_policy && std::memcmp(wire, f.ordinary.data() + 1 + i*3, 12)))
            return error(RmErrorKind::malformed, "Legacy policy peer projection disagreed");
    }
    f.receipt.size = sizeof(result);
    f.receipt.version = 1;
    result = f.receipt;
    return {};
}

CaptureResult capture_legacy_clk_transport(Gpu& gpu) {
    if (!gpu.nvapi.ok) return {};
    auto fn = gpu.nvapi.get<HandlePtrFn>(nvapi_id::VoltRailsCtlGet);
    if (!fn) return {};
    CaptureResult result;
    for (std::uint32_t version : {0x00020AC8u, 0x00010AC8u}) {
        result = capture_for_gpu(gpu, [&](void* handle) {
            std::uint32_t block[0xAC8 / 4] = {version, 1};
            return run_capture(HookPolicy::legacy_clk_capture, [&] { return fn(handle, block); });
        });
        if (result.transport || result.no_escape_path) break;
    }
    return result;
}

RailWriteResult rail_write_locked(Gpu& gpu, std::uint32_t control_version, std::uint32_t rail_mask,
                                  const rail::Record* records, std::size_t record_count, std::uint32_t boost) {
    RailWriteResult out;
    LockGuard guard(hook_mutex());
    // Python takes D3DKMTEscape directly, without _legacy_clk_gdi() (open question 3): only the
    // escape export is required. Python would raise AttributeError without it; the native
    // writer reports the capability detail instead.
    void* address = escape_export(false);
    if (!address) {
        out.error = escape_capability().detail;
        return out;
    }
    auto fn = gpu.nvapi.get<HandlePtrFn>(nvapi_id::VoltRailsCtlGet);
    if (!fn) {
        out.error = "VoltRailsCtlGet did not resolve on this driver. Nothing was written.";
        return out;
    }
    HookSession& s = g_session;
    s.aborted.store(false);
    s.error_code.store(rail_ok);
    s.done = false;
    s.status.reset();
    s.error_detail.clear();
    s.protocol.reset();
    s.observed_count = 0;
    s.rail_mask = rail_mask;
    s.boost = boost;
    s.control_version = control_version;
    s.v1_972_count = 0;
    s.record_count = record_count < 2 ? record_count : 2;
    for (std::size_t i = 0; i < s.record_count; ++i) s.records[i] = records[i];
    try {
        for (std::vector<std::uint8_t>* scratch : {&s.payload, &s.returned, &s.current, &s.prepared}) scratch->reserve(8192);
    } catch (...) {
        out.error = "Could not inspect the driver rail request. Nothing was written.";
        return out;
    }
    CodePatcher& patcher = select_patcher();
    Thunk thunk = thunk_bytes(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(address)),
                              static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&hook_entry)),
                              static_cast<unsigned>(sizeof(void*)));
    if (!patcher.begin(address, thunk.bytes, thunk.size)) {
        out.error = "Could not inspect the driver rail request. Nothing was written.";
        return out;
    }
    s.original.store(reinterpret_cast<KmtFn>(address));
    s.owner.store(current_thread_id());
    s.policy.store(static_cast<int>(HookPolicy::rail_splice));
    s.patcher.store(&patcher);
    s.calls.store(0);
    s.active.store(true, std::memory_order_release);
    patcher.write_patch();
    std::uint32_t block[8192 / 4] = {};
    block[0] = control_version;
    block[1] = rail_mask;
    const int getter_status = fn(gpu.nvapi.gpu, block);
    s.active.store(false, std::memory_order_release);
    patcher.end();
    out.done = s.done;
    out.status = s.status;
    out.protocol = s.protocol;
    for (unsigned i = 0; i < s.observed_count; ++i) out.observed.push_back(s.observed_packets[i]);
    switch (s.error_code.load()) {
        case rail_foreign: out.error = "Another driver thread interrupted rail detection. Retry the write."; break;
        case rail_validation: out.error = "Rail packet validation failed: " + s.error_detail; break;
        case rail_preserve: out.error = "Could not preserve the current native rail record: " + s.error_detail; break;
        default: break;
    }
    out.no_matching_get = !s.done && out.error.empty() && getter_status == 0 && s.observed_count != 0 &&
        (rail_mask == 1 || rail_mask == 2) && block[0] == control_version && block[1] == rail_mask;
    out.v1_972_get = out.no_matching_get && s.v1_972_count == 1 && s.v1_972_record[0] == 1 &&
        std::equal(s.v1_972_record.begin(), s.v1_972_record.end(), block + 18);
    if (!s.done && out.error.empty())
        out.error = "The driver did not emit a recognized rail-control packet. Nothing was written. Getter status: " +
                    std::to_string(getter_status) + ". Copy rail diagnostics for this driver.";
    return out;
}

Mutex& rail_hook_mutex() { return hook_mutex(); }

HookState hook_state() {
    HookState state;
    state.installed = g_session.active.load();
    CodePatcher* patcher = g_session.patcher.load();
    state.patched = patcher ? patcher->patched() : false;
    state.calls = g_session.calls.load();
    return state;
}

void hook_test_fail_protect(bool fail) { g_buffer_patcher.fail_begin.store(fail); }

}  // namespace druta::backend
