// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A driver's power-policy table behind D3DKMTEscape: the table GETs and the
// one-policy SET, the client power request that shares the same table, the
// getter whose packet the core captures, and NVML's board limit over the same
// request. Offsets are bytes into a command's parameters, masks are word
// indices. Everything a test does not name is filled with nonzero bytes.
#pragma once

#include "fake_driver.h"
#include "test.h"

#include <algorithm>
#include <cstdio>
#include <memory>

namespace fake {

// ---- the parameter layouts drivers use ------------------------------------------------------------

struct PolicyAbi {
    const char* name;
    u32 get, packet, params;  // the power GET that identifies the layout, and its two sizes
    u32 info, status, control;
    u32 info_base, info_stride, status_base, status_stride, control_base, control_stride;
    u32 status_mask, control_mask;
    bool fallback;  // tried after the first layout with the same power GET
};
inline constexpr u32 kGet26 = 0x20802612, kGetA6 = 0x2080A612;
inline constexpr PolicyAbi kPolicyAbis[] = {
    {"pascal", kGet26, 2524, 2456, 5008, 14148, 2108, 52, 116, 12, 372, 4, 52, 0, 0, false},
    {"extended", kGet26, 3548, 3480, 5520, 69148, 2124, 60, 132, 100, 2088, 20, 52, 0, 4, false},
    {"extended-128", kGet26, 3548, 3480, 5392, 70684, 2124, 60, 128, 100, 2136, 20, 52, 0, 4, true},
    {"compact", kGetA6, 3548, 3480, 5392, 70684, 2124, 60, 128, 100, 2136, 20, 52, 0, 4, false},
    {"turing", kGetA6, 11748, 11680, 8620, 172080, 4432, 88, 228, 112, 5204, 20, 124, 1, 4, false},
    {"turing-short", kGetA6, 11740, 11672, 8620, 171048, 4432, 88, 228, 104, 5172, 20, 124, 1, 4, false},
    {"info216", kGetA6, 3676, 3608, 8236, 171048, 4432, 88, 216, 104, 5172, 20, 124, 1, 4, false},
    {"info200", kGetA6, 3676, 3608, 7724, 149928, 4172, 88, 200, 104, 4520, 20, 116, 1, 4, true},
    {"modern-252", kGetA6, 54420, 54352, 20000, 396024, 13840, 204, 252, 156, 5920, 20, 196, 1, 4, false},
    {"ampere", kGetA6, 54420, 54352, 8632, 190272, 6356, 88, 228, 128, 5772, 20, 184, 1, 4, true},
    {"modern", kGetA6, 54420, 54352, 20512, 397048, 13876, 204, 260, 156, 5936, 20, 196, 1, 4, true},
};
inline const PolicyAbi& policy_abi(const std::string& name) {
    for (const PolicyAbi& abi : kPolicyAbis)
        if (name == abi.name) return abi;
    std::abort();
}

// Client rows: 36-byte INFO and 12-byte CONTROL records in the A6 family with a
// four-word mask, shorter ones in the 26 family. The role reply is one native record.
struct ClientAbi {
    u32 info, control, info_mask, info_base, info_stride, control_mask, control_base;
};
inline ClientAbi client_abi(const PolicyAbi& abi) {
    if (abi.info >= 20000) return {0x924, 0x328, 1, 0x24, 0x24, 1, 0x28};
    if (abi.info == 5008) return {644, 388, 0, 4, 20, 0, 4};
    if (abi.info < 6000) return {900, 388, 0, 4, 28, 0, 4};
    return {1160, 392, 1, 8, 36, 1, 8};
}

// ---- the driver -------------------------------------------------------------------------------------

enum Op : u32 { kInfo = 0x18, kStatus = 0x19, kControl = 0x1A, kSet = 0x1B, kRole = 0x1C,
                kClientInfo = 0x30, kClientControl = 0x32, kClientSet = 0x33 };

struct Policy {
    u32 type, channel, unit;  // unit: 0 mW, 1 mA
    u32 minimum, standard, maximum;
    std::optional<u32> request{};       // unset: the default
    std::optional<u32> effective{};     // unset: the request
    std::optional<u32> control_type{};  // unset: the type
    u32 version = 0x40;
    u32 value = 1000;
};

class RmDriver {
public:
    RmDriver(Card& card, const PolicyAbi& layout, std::map<u32, Policy> table)
        : wire(card), abi(layout), client(client_abi(layout)), policies(std::move(table)), card_(card) {
        wire.escape = [this](u32* words, std::size_t count, const druta::win::D3DKMT_ESCAPE& request) {
            return answer(words, count, request);
        };
        for (std::size_t i = 0; i < abi.info / 4; ++i) info_fill.push_back(static_cast<u32>(i * 13 + 43));
        for (std::size_t i = 0; i < abi.control / 4; ++i) control_fill.push_back(static_cast<u32>(i * 17 + 31));
        card.nvapi[kPowerPolInfo] = bind<int(void*, void*)>([this](void*, void*) {
            ++captures;
            if (!getter_status) issue(power_get());
            return getter_status;
        });
    }

    Transport wire;
    const PolicyAbi abi;
    const ClientAbi client;
    std::map<u32, Policy> policies;
    std::vector<u32> info_fill, control_fill;  // what lies between the known fields
    static constexpr u32 kPowerPolInfo = 0x34206D86, kObject = 0xC0DE0001;
    u32 object = kObject;  // the RM object the getter's packet names
    int getter_status = 0;
    std::size_t captures = 0;

    // The client whose request is a policy's request. Unset: the command family is refused.
    std::optional<u32> client_row;
    u32 board = 2;                     // that policy, and the one NVML's limit writes
    std::optional<u32> client_request;  // unset: the board policy's
    std::function<void()> coupled;     // what the driver recalculates after a board write
    std::function<u32(u32, const Policy&)> effective_of;

    struct Fault {
        u32 rm = 0;
        long nt = 0;
        bool ignore = false;                   // a SET that answers success and stores nothing
        std::function<void()> change;          // applied after the command
        std::function<void(u32*)> reply;       // edits the reply packet
    };
    static constexpr std::size_t kEvery = 0;
    std::map<std::pair<u32, std::size_t>, Fault> faults;  // the nth command of one kind
    u32 size_refusal = 0x1F;

    struct Write {
        u32 policy, value;
        std::vector<u32> params;
    };
    std::vector<u32> ops;               // every command in order, by its low byte
    std::map<u32, std::vector<u32>> requests;  // the last parameters of each command
    std::vector<Write> sets;            // policy SETs
    std::vector<Write> client_sets;     // client SETs; policy is the client row
    std::size_t count(u32 op) const { return static_cast<std::size_t>(std::count(ops.begin(), ops.end(), op)); }
    void clear() { ops.clear(); sets.clear(); client_sets.clear(); faults.clear(); card_.calls.clear(); }

    u32 mask() const {
        u32 bits = 0;
        for (const auto& [index, policy] : policies) bits |= 1u << index;
        return bits;
    }
    u32 request(u32 index) const { return policies.at(index).request.value_or(policies.at(index).standard); }
    u32 effective(u32 index) const {
        const Policy& policy = policies.at(index);
        if (effective_of) return effective_of(index, policy);
        return policy.effective.value_or(request(index));
    }
    void store(u32 index, u32 value) {
        policies.at(index).request = value;
        if (index == board && coupled) coupled();
    }

    std::vector<u32> info() const {
        std::vector<u32> out = info_fill;
        out[1] = mask();
        for (const auto& [index, p] : policies) {
            const std::size_t at = (abi.info_base + index * abi.info_stride) / 4;
            const u32 record[] = {p.version, p.type | p.channel << 8 | p.unit << 16, p.minimum, p.standard, p.maximum};
            std::copy(std::begin(record), std::end(record), out.begin() + static_cast<std::ptrdiff_t>(at));
        }
        return out;
    }
    std::vector<u32> control() const {
        std::vector<u32> out = control_fill;
        if (abi.control_mask) {
            const u32 header[] = {0, 0, 0, 255, mask()};
            std::copy(std::begin(header), std::end(header), out.begin());
        } else {
            out[0] = mask();
        }
        for (const auto& [index, p] : policies) {
            out[control_word(index) - 1] = p.control_type.value_or(p.type);
            out[control_word(index)] = request(index);
        }
        return out;
    }
    // The word of a policy's request in the CONTROL parameters.
    std::size_t control_word(u32 index) const { return (abi.control_base + index * abi.control_stride) / 4 + 1; }
    std::size_t client_word() const { return (client.control_base + *client_row * 12) / 4 + 1; }

    // ---- NVML's board limit over the same request
    struct {
        int get_status = 0, set_status = 0, limits_status = 0;
        u32 low = 100000, high = 320000;
        std::optional<u32> reported;  // what the getter answers after a write
    } nvml;
    void serve_nvml() {
        card_.nvml["nvmlDeviceGetPowerManagementLimit"] = bind<int(void*, void*)>([this](void*, void* out) {
            const u32 value = nvml.reported.value_or(request(board));
            if (!nvml.get_status) std::memcpy(out, &value, 4);
            return nvml.get_status;
        });
        card_.nvml["nvmlDeviceSetPowerManagementLimit"] = bind<int(void*, unsigned)>([this](void*, unsigned value) {
            card_.log("nvml-set", {value});
            if (!nvml.set_status) store(board, value);
            return nvml.set_status;
        });
        card_.nvml["nvmlDeviceGetPowerManagementLimitConstraints"] =
            bind<int(void*, void*, void*)>([this](void*, void* low, void* high) {
                std::memcpy(low, &nvml.low, 4);
                std::memcpy(high, &nvml.high, 4);
                return nvml.limits_status;
            });
    }
    std::vector<std::int64_t> nvml_writes() const {
        std::vector<std::int64_t> out;
        for (const Call& call : card_.named("nvml-set")) out.push_back(call.values[0]);
        return out;
    }

    // One escape as a vendor getter issues it: through the hook while it is armed.
    long issue(std::vector<u32> packet, u32 adapter = 987) {
        druta::win::D3DKMT_ESCAPE request{};
        request.hAdapter = adapter;
        request.Flags = 1;
        request.pPrivateDriverData = packet.data();
        request.PrivateDriverDataSize = static_cast<u32>(packet.size() * 4);
        int32_t installed = 0, patched = 0;
        uint32_t calls = 0;
        dc_hook_test_state(&installed, &patched, &calls);
        if (patched) return dc_hook_test_entry(&request);
        return reinterpret_cast<druta::win::KmtFn>(card_.gdi.at("D3DKMTEscape"))(&request);
    }
    std::vector<u32> power_get() const {
        std::vector<u32> packet(abi.packet / 4);
        const u32 header[] = {0x4E564441, 0x10002, abi.packet, 0x4E562A2A, 0x0500002B};
        std::copy(std::begin(header), std::end(header), packet.begin());
        packet[12] = 0xCAFE;
        packet[13] = object;
        packet[14] = abi.get;
        packet[15] = abi.params;
        return packet;
    }

private:
    static constexpr long kMisuse = -99;  // a packet no driver would accept

    long answer(u32* words, std::size_t count, const druta::win::D3DKMT_ESCAPE&) {
        const auto reply_header = [&](u32 rm) { words[5] = 1; words[11] = 1; words[16] = rm; };
        if (words[14] == abi.get) {
            reply_header(0);
            return 0;
        }
        const u32 op = words[14] & 0xFF, bytes = words[15];
        ops.push_back(op);
        const u32 family = abi.get == kGet26 ? 0x20802600 : op == kSet || op == kClientSet ? 0x2080E600 : 0x2080A600;
        const bool header = words[0] == 0x4E564441 && words[1] == 0x10002 && words[2] == count * 4 &&
                            words[3] == 0x4E562A2A && words[4] == 0x0500002B && words[13] == object;
        if (!CHECK(header && words[14] == (family | op) && count == 17 + bytes / 4)) return kMisuse;

        Fault fault;
        for (std::size_t nth : {kEvery, this->count(op)})
            if (const auto found = faults.find({op, nth}); found != faults.end()) fault = found->second;
        if (bytes != size_of(op)) {
            reply_header(fault.rm ? fault.rm : size_refusal);
            return fault.nt;
        }
        std::vector<u32> params(words + 17, words + count);
        requests[op] = params;
        apply(op, params, fault);
        if (fault.change) fault.change();
        std::copy(params.begin(), params.end(), words + 17);
        reply_header(fault.rm);
        if (fault.reply) fault.reply(words);
        return fault.nt;
    }

    u32 size_of(u32 op) const {
        const bool served = client_row.has_value();
        switch (op) {
            case kInfo: return abi.info;
            case kStatus: return abi.status;
            case kControl: case kSet: return abi.control;
            case kRole: return served ? abi.info_stride + 4 : 0;
            case kClientInfo: return served ? client.info : 0;
            case kClientControl: case kClientSet: return served ? client.control : 0;
            default: return 0;
        }
    }

    void apply(u32 op, std::vector<u32>& params, const Fault& fault) {
        const u32 all = mask();
        switch (op) {
            case kInfo:
                params = info();
                break;
            case kControl:
                CHECK_EQ(params[abi.control_mask], all);
                params = control();
                break;
            case kStatus:
                CHECK_EQ(params[abi.status_mask], all);
                std::fill(params.begin(), params.end(), 0u);
                params[abi.status_mask] = all;
                for (const auto& [index, policy] : policies) status_row(params, index, policy);
                break;
            case kSet: {
                const u32 selected = params[abi.control_mask];
                if (!CHECK(selected && !(selected & (selected - 1)) && selected & all)) break;
                u32 index = 0;
                while (!(selected >> index & 1)) ++index;
                sets.push_back({index, params[control_word(index)], params});
                if (!fault.ignore) store(index, sets.back().value);
                break;
            }
            case kRole: {
                CHECK_EQ(params[0], 1u);
                const std::vector<u32> table = info();
                const std::size_t at = (abi.info_base + board * abi.info_stride) / 4;
                std::copy_n(table.begin() + static_cast<std::ptrdiff_t>(at), abi.info_stride / 4, params.begin() + 1);
                break;
            }
            case kClientInfo: client_info(params); break;
            case kClientControl: case kClientSet: {
                CHECK_EQ(params[client.control_mask + *client_row / 32], 1u << *client_row % 32);
                CHECK_EQ(params[client_word() + 1] & 0xFF, 0xFEu);  // the owner of the request
                if (op == kClientControl) {
                    params[client_word()] = client_request.value_or(request(board));
                    params[client_word() + 1] = 0xA1B2C3FE;
                    params[client.control_base / 4 + (*client_row ? 0 : 3) + 1] = 0x0FAC0E01;  // another row
                } else {
                    client_sets.push_back({*client_row, params[client_word()], params});
                    if (!fault.ignore) store(board, client_sets.back().value);
                }
                break;
            }
            default: break;
        }
    }
    void client_info(std::vector<u32>& params) const {
        const Policy& policy = policies.at(board);
        const u32 other = *client_row == 4 ? 7 : 4;  // a row of a kind the core does not know
        params[client.info_mask + *client_row / 32] |= 1u << *client_row % 32;
        params[client.info_mask + other / 32] |= 1u << other % 32;
        const std::size_t at = (client.info_base + *client_row * client.info_stride) / 4;
        params[(client.info_base + other * client.info_stride) / 4] = 0x094DC7C9;
        const u32 record[] = {0x00015353, policy.minimum, policy.standard, policy.maximum};  // role 1, mW
        std::copy(std::begin(record), std::end(record), params.begin() + static_cast<std::ptrdiff_t>(at));
    }
    void status_row(std::vector<u32>& params, u32 index, const Policy& policy) const {
        const std::size_t at = (abi.status_base + index * abi.status_stride) / 4;
        params[at] = policy.type;
        params[at + 1] = effective(index);
        params[at + 2] = policy.value;
        if (abi.info != 20512 || index != board) return;
        for (const auto& [offset, value] : {std::pair<u32, u32>{0x40, request(index)}, {0xE0, effective(index)}}) {
            const u32 vector[] = {0x0100, value, policy.standard, 254, value};  // the minimum over one input
            std::copy(std::begin(vector), std::end(vector), &params[at + offset / 4]);
        }
    }

    Card& card_;
};

// A card whose board request belongs to a client row. Policy 2 (3 beside a board
// policy 2) is of a kind the core does not know.
struct ClientCard {
    const char* layout = "modern";
    u32 arch = 8, row = 37, board = 31, version = 0x40;
};
struct ClientBench {
    Card card;
    RmDriver driver;
    explicit ClientBench(ClientCard kind = {}, std::vector<Identity> cards = {titan_rtx()})
        : card(std::move(cards)), driver(card, policy_abi(kind.layout),
                 {{kind.board == 2 ? 3u : 2u, {213, 4, 9, 1, 2, 3, 87654, {}, {}, 0x81}},
                  {kind.board, {33, 13, 0, 200000, 321000, 550000, {}, {}, {}, kind.version}}}) {
        card.set_nvml_architecture(kind.arch);
        driver.client_row = kind.row;
        driver.board = kind.board;
        driver.nvml.low = 200000;
        driver.nvml.high = 550000;
    }
    // Peers the driver recalculates with the board request: one value at 321 W and another elsewhere.
    std::map<u32, std::pair<u32, u32>> votes;
    void couple() {
        driver.policies[2] = {3, 12, 1, 1000, 50000, 55000, {}, {}, {}, 0x30};
        driver.policies[7] = {10, 12, 0, 1000, 80000, 85000, {}, {}, {}, 0x30};
        votes = {{2, {50000, 60000}}, {7, {80000, 90000}}};
        driver.coupled = [this] {
            for (const auto& [peer, vote] : votes)
                driver.policies[peer].request = driver.request(driver.board) == 321000 ? vote.first : vote.second;
        };
    }
};

// ---- calls ------------------------------------------------------------------------------------------

struct Outcome {
    bool ok = false;
    std::string text;
};
inline dc_cl_statics statics(std::int64_t low, std::int64_t standard, std::int64_t high) {
    auto out = sized<dc_cl_statics>();
    out.pl_min_state = out.pl_def_state = out.pl_max_state = DC_CL_STATIC_VALUE;
    out.pl_min_mw = low;
    out.pl_def_mw = standard;
    out.pl_max_mw = high;
    return out;
}

// What the policy list is told about the board limit.
struct Board {
    std::optional<std::int64_t> mw;
    dc_cl_statics limits = statics(100000, 260000, 320000);
    static int32_t DC_CALL read(void* self, int32_t* has, int64_t* mw, dc_cl_statics* limits) {
        const auto& board = *static_cast<const Board*>(self);
        *has = board.mw.has_value();
        *mw = board.mw.value_or(0);
        *limits = board.limits;
        return 0;
    }
};

template <typename Call>
Outcome text_call(Call call) {
    static char text[8192];
    int32_t ok = 0;
    size_t needed = 0;
    text[0] = '\0';
    const dc_status status = call(&ok, text, sizeof(text), &needed);
    if (!CHECK(status == DC_OK && needed <= sizeof(text))) return {false, "status " + std::to_string(status)};
    return {ok != 0, text};
}
inline Outcome set_current(dc_gpu* gpu, std::int64_t policy, std::int64_t ma, bool pin = true,
                           dc_cl_confirm_fn confirm = nullptr) {
    return text_call([&](int32_t* ok, char* text, size_t size, size_t* needed) {
        return dc_cl_set_current_limit_ma(gpu, confirm, nullptr, policy, ma, pin, ok, text, size, needed);
    });
}
inline Outcome set_policy(dc_gpu* gpu, Board board, std::int64_t policy, std::int64_t value, bool pin = true,
                          bool allow_named = false) {
    return text_call([&](int32_t* ok, char* text, size_t size, size_t* needed) {
        return dc_cl_set_power_policy(gpu, nullptr, nullptr, Board::read, &board, policy, 1, value, pin, allow_named,
                                      ok, text, size, needed);
    });
}
inline Outcome reapply(dc_gpu* gpu, std::optional<std::int64_t> board_mw = {}) {
    return text_call([&](int32_t* ok, char* text, size_t size, size_t* needed) {
        return dc_cl_reapply_pins(gpu, board_mw.has_value(), board_mw.value_or(0), ok, text, size, needed);
    });
}
inline Outcome set_power(dc_gpu* gpu, dc_cl_statics limits, std::int64_t mw, bool xoc = false) {
    return text_call([&](int32_t* ok, char* text, size_t size, size_t* needed) {
        return dc_pl_set(gpu, &limits, mw, xoc, ok, text, size, needed);
    });
}
inline Outcome stock(dc_gpu* gpu, dc_cl_statics limits, std::int64_t policy) {
    const std::string name = std::to_string(policy);
    return text_call([&](int32_t* ok, char* text, size_t size, size_t* needed) {
        return dc_pl_stock_power_policy(gpu, &limits, policy, 1, name.c_str(), name.size(), ok, text, size, needed);
    });
}

inline std::vector<dc_current_row> currents(dc_gpu* gpu, dc_cl_confirm_fn confirm = nullptr) {
    std::vector<dc_current_row> rows(8, sized<dc_current_row>());
    uint32_t count = 0;
    CHECK(dc_cl_get_current_limits(gpu, confirm, nullptr, rows.data(), 8, &count) == DC_OK && count <= 8);
    rows.resize(std::min<uint32_t>(count, 8));
    return rows;
}
// The kept error of the last current-limit operation, or of the last read.
inline std::string current_error(dc_gpu* gpu, int32_t which = DC_CL_READ_ERROR) {
    char text[2048] = "";
    size_t needed = 0;
    CHECK(dc_cl_error_get(gpu, which, text, sizeof(text), &needed) == DC_OK);
    return text;
}
struct PolicyRead {
    dc_status status;
    dc_error error;
    std::map<u32, dc_policy_row> rows;
};
inline PolicyRead read_policies(dc_gpu* gpu, Board board) {
    std::vector<dc_policy_row> rows(32, sized<dc_policy_row>());
    PolicyRead out{DC_OK, sized<dc_error>(), {}};
    uint32_t count = 0;
    out.status = dc_cl_power_policies_read(gpu, nullptr, nullptr, Board::read, &board, rows.data(), 32, &count,
                                           &out.error);
    for (uint32_t i = 0; i < count; ++i) out.rows[rows[i].policy] = rows[i];
    return out;
}
inline std::map<u32, std::int64_t> pins(dc_gpu* gpu) {
    u32 policies[32];
    int64_t values[32];
    uint32_t count = 0;
    CHECK(dc_cl_pins_get(gpu, policies, values, 32, &count) == DC_OK);
    std::map<u32, std::int64_t> out;
    for (uint32_t i = 0; i < count; ++i) out[policies[i]] = values[i];
    return out;
}

struct Bounds {
    dc_status status;
    std::int64_t low, high;
    int32_t kind;
    bool operator==(const std::pair<std::int64_t, std::int64_t>& range) const {
        return status == DC_OK && low == range.first && high == range.second;
    }
};
inline Bounds power_bounds(dc_gpu* gpu, dc_cl_statics limits, bool xoc = false) {
    auto error = sized<dc_error>();
    int64_t low = 0, high = 0;
    const dc_status status = dc_pl_bounds(gpu, &limits, xoc, &low, &high, &error);
    return {status, low, high, error.kind};
}
inline std::optional<u32> read_power(dc_gpu* gpu, dc_cl_statics limits) {
    auto error = sized<dc_error>();
    int32_t has = 0;
    uint32_t mw = 0;
    CHECK(dc_pl_read(gpu, &limits, &has, &mw, &error) == DC_OK);
    return has ? std::optional<u32>(mw) : std::nullopt;
}

}  // namespace fake
