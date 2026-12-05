// Druta - a monitor and tuner for NVIDIA GPUs.
// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The current-policy operations on the borrowed RM transport: the layout
// choice by read-only probe, the four measured policy GET/SET operations with
// their request validation, and the whole-table read. Port of
// nvbackend.GPU._current_limit_abi, _current_limit_probe_info,
// _current_limit_rm, _power_policy_table and _current_limit_capacity.
//
// Every refusal is Python's, byte for byte: a ValueError raised before the
// driver is touched is an `invalid` error, one raised after a failed read a
// `transient` one (with `fixed` where Python sets exc.fixed), and a
// CurrentLimitUnsupported an `unsupported` one.
//
// Increment 6b adds the policy rows and the setter: _current_limit_state,
// get_current_limits, set_current_limit_ma and the attributes they keep. The
// read_live_power_request dependency is a callback the caller supplies: since
// increment A6 the binding's callback reads the live request through the
// native ClientPowerController (dc_cpc_live_read), and without a callback a
// named current's derived clamp stays an invalid record.
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "backend/clkdom.h"
#include "backend/gpu.h"
#include "backend/power_layouts.h"
#include "backend/rm_error.h"
#include "backend/rm_transport.h"
#include "backend/telemetry.h"

namespace druta::backend {

inline constexpr std::uint32_t kRmCurrentPolicySizeRejected = 0x1F;  // RM_CURRENT_POLICY_SIZE_REJECTED

struct Words {
    std::optional<std::vector<std::uint32_t>> words;  // the parameter words after the 17-word header
    RmError error;
};

struct AbiResult {
    const PowerLayout* layout = nullptr;  // the chosen layout; nullptr with error
    std::uint32_t index = 0;              // its position among power_layouts(key) (the stored choice)
    RmError error;
};

struct PolicyTable {  // _last_policy_table: (layout, info, control, status)
    const PowerLayout* layout = nullptr;
    std::vector<std::uint32_t> info;
    std::optional<std::vector<std::uint32_t>> control;  // nullopt when the mask is empty
    std::optional<std::vector<std::uint32_t>> dynamic;
};

struct PolicyTableResult {
    std::optional<PolicyTable> table;
    RmError error;
};

// One row of _current_limit_state / get_current_limits.
struct CurrentRow {
    std::uint32_t policy = 0;
    std::string label;
    std::uint32_t channel = 0, minimum_ma = 0, maximum_ma = 0, normal_maximum_ma = 0, default_ma = 0;
    std::uint32_t limit_ma = 0, requested_ma = 0, value_ma = 0;
};

// One entry of _current_limit_unavailable. Python's dict carries "unsupported" only when present.
struct UnavailablePolicy {
    std::uint32_t policy = 0;
    std::string label;
    bool present = false;
    bool unsupported = false;
    std::string error;
};

// The read_live_power_request branch of _current_limit_state: whether a fresh paired FE
// observation confirms the derived clamp (requested, effective) of `policy` against the table
// just read. The caller owns that read (the binding's callback makes it through the native live
// read, dc_cpc_live_read, under the recursive GPU lock); nullptr never confirms.
using ConfirmDerivedClamp = bool (*)(void* context, std::uint32_t policy, std::uint32_t requested_ma,
                                     std::uint32_t effective_ma, const std::vector<std::uint32_t>& info,
                                     const std::vector<std::uint32_t>& control);

struct StateResult {  // _current_limit_state: (rows, control), or the exception it raised
    std::vector<CurrentRow> rows;
    std::optional<std::vector<std::uint32_t>> control;  // None when the mask is empty
    RmError error;                                      // kind != none: Python raised
};

struct SetResult {  // set_current_limit_ma: (ok, message)
    bool ok = false;
    std::string message;
};

// ---- increment B2: every policy in the table (GPU._power_policy_rows, read_power_policies) ---- //

// One key of the binding's `static` dict as _power_policy_rows reads it: absent, present as None,
// or present with an integer value. The binding owns the dict and supplies these; nothing here
// derives them from the core's capability snapshot.
struct StaticKey {
    enum class Kind { absent, none, value };
    Kind kind = Kind::absent;
    std::int64_t value = 0;
};
struct StaticTriState {  // pl_min_mw, pl_def_mw, pl_max_mw
    StaticKey pl_min, pl_def, pl_max;
};

inline constexpr std::int32_t kPolicyUnitMw = 0, kPolicyUnitMa = 1, kPolicyUnitNone = -1;

// One dict of _power_policy_rows. unit is kPolicyUnitMw / kPolicyUnitMa, or kPolicyUnitNone for
// Python's None (any other value is a unit Druta does not print).
struct PolicyRow {
    std::uint32_t policy = 0, type = 0, channel = 0;
    std::int32_t unit = kPolicyUnitNone;
    std::int64_t minimum = 0, default_value = 0, maximum = 0, requested = 0, limit = 0, value = 0;
    std::optional<std::int64_t> pinned;
    bool named_current = false, board = false;
    std::string maybe_board;  // "" or why this may be the board limit
    bool consistent = false, in_range = false, writable = false;
};

struct PolicyRowsResult {
    bool in_bounds = true;                  // false: a record index lies outside a block (Python's IndexError)
    std::vector<PolicyRow> rows;
    std::optional<std::uint32_t> remember;  // the unique candidate to store as GPU._board_policy
};

// What read_power_policies reads after the table, in Python's order: read_power_limit_mw (None
// when it raised), then, inside _power_policy_rows, the static keys and GPU._board_policy.
// failed: the caller's reading raised what Python lets escape (a KeyboardInterrupt from
// read_power_limit_mw, an AttributeError from a `static` without .get): the call stops there,
// before any row is built, anything stored or anything written; the rest is then unread.
struct PolicyInputs {
    bool failed = false;
    std::optional<std::int64_t> board_mw;
    StaticTriState statics;
    std::optional<std::uint32_t> board_policy;
};
using ReadPolicyInputs = PolicyInputs (*)(void* context);

struct ReadPoliciesResult {  // read_power_policies: (rows, error)
    bool legacy_power_pair = false;
    bool legacy_nominal_only = false;  // no validated current-policy profile; NVML board control is independent
    RmError table_error;
    bool in_bounds = true;  // as PolicyRowsResult::in_bounds (Python raises instead of returning)
    bool caller_failed = false;  // PolicyInputs::failed: Python raised; no rows, nothing to store
    std::vector<PolicyRow> rows;
    std::optional<std::string> error;
    std::optional<std::uint32_t> remember;  // as PolicyRowsResult::remember
};

// ---- increment B3: writing one policy and keeping the user's values (GPU._write_policy_limit, -- //
// ---- set_power_policy, _reapply_power_policy_pins) ---------------------------------------------- //

// Stores a policy as GPU._board_policy (ClientPowerController::set_board_policy behind the ABI), at
// the point where Python assigns it, so a later read in the same call sees it.
using StoreBoardPolicy = void (*)(void* context, std::uint32_t policy);

struct PolicyWriteResult {  // (ok, message), or the IndexError Python lets escape
    bool in_bounds = true;  // false: Python raised IndexError ("list index out of range"); ok/message unset
    bool caller_failed = false;  // set_power_policy: the inputs callback failed (Python raised from
                                 // read_power_policies); nothing written, pinned or stored
    bool ok = false;
    std::string message;
};

class CurrentLimits {
public:
    CurrentLimits(Gpu& gpu, Telemetry& telemetry, RmTransport& rm, ClkDom& clkdom)
        : gpu_(gpu), telemetry_(telemetry), rm_(rm), clkdom_(clkdom) {}

    // _current_limit_state: the generation's policy rows from one validated table read. Resets
    // `unavailable` first, as Python does, even when the read then fails.
    StateResult state(ConfirmDerivedClamp confirm, void* context);
    // get_current_limits: the rows, with the error bookkeeping the UI and the profiles read.
    std::vector<CurrentRow> get_current_limits(ConfirmDerivedClamp confirm, void* context, RmError* failure = nullptr);
    // set_current_limit_ma: change one policy, verify stored and effective limits, else restore.
    // `policy` and `ma` are Python ints the binding has already type-checked.
    SetResult set_current_limit_ma(std::int64_t policy, std::int64_t ma, bool pin, ConfirmDerivedClamp confirm,
                                   void* context);

    // _power_policy_rows(layout, info, control, status, named, board_mw): named is a policy mask
    // (a policy >= 32 names no row) and board_policy is GPU._board_policy as read now. Reads only
    // `pins`; the caller stores `remember`.
    PolicyRowsResult policy_rows(const PowerLayout& layout, const std::vector<std::uint32_t>& info,
                                 const std::vector<std::uint32_t>& control, const std::vector<std::uint32_t>& status,
                                 std::uint32_t named, std::optional<std::int64_t> board_mw, const StaticTriState& st,
                                 std::optional<std::uint32_t> board_policy) const;
    // power_policy_unwritable_reason(row): Python's checks in Python's order.
    static std::string unwritable_reason(const PolicyRow& row);
    // _policy_amount(value, unit), for |value| <= 2**53 (where value / 1000 is Python's exact quotient).
    static std::string policy_amount(std::int64_t value, std::int32_t unit);
    // read_power_policies: `inputs` runs where Python calls read_power_limit_mw (only once a table is
    // in hand); the caller stores `remember` as GPU._board_policy. nullptr inputs: board_mw None and
    // every static key None. A failed input (PolicyInputs::failed) returns caller_failed and no rows.
    ReadPoliciesResult read_power_policies(ConfirmDerivedClamp confirm, void* context, ReadPolicyInputs inputs,
                                           void* inputs_context);

    // _write_policy_limit(policy, value): copy the control GET, change only this policy's limit
    // word, SET with only it selected, read back; any failure replays the original record. Python's
    // `never raises` holds except where its first _power_policy_rows (or the request's mask word)
    // indexes outside a block: that IndexError escapes, here in_bounds = false.
    PolicyWriteResult write_policy_limit(std::int64_t policy, std::int64_t value);
    // set_power_policy(policy, value, pin, allow_named): `whole` is Python's `type(value) is int`
    // (value is then the int, clamped to int64 by the caller: beyond it is beyond every range).
    // confirm / inputs are read_power_policies' (B2); its board candidate is stored through `store`.
    // A failed input stops it there (caller_failed): Python's set_power_policy raises before any SET.
    PolicyWriteResult set_power_policy(std::int64_t policy, bool whole, std::int64_t value, bool pin, bool allow_named,
                                       ConfirmDerivedClamp confirm, void* context, ReadPolicyInputs inputs,
                                       void* inputs_context, StoreBoardPolicy store, void* store_context);
    // _reapply_power_policy_pins(board_mw): put back every pinned value the driver recomputed; a
    // unique mW policy whose request is board_mw is stored as the board (and its pin dropped).
    PolicyWriteResult reapply_power_policy_pins(std::optional<std::int64_t> board_mw, StoreBoardPolicy store,
                                                void* store_context);

    // Turing and Ampere are excluded from repair_derived_currents as whole generations: an extended
    // request's derived current above its maximum is documented operative headroom there
    // (MANUAL.md, "Turing adapters can expose several understood packet layouts"), and nothing was
    // measured there for issue 103.
    bool repair_excluded_generation();
    // Run after every verified coupled (v30) live board SET, after the pin re-application, and on
    // a fresh match on that route, where the generation has a current-policy profile and is not
    // repair_excluded_generation: reads the policy table and returns every self-consistent mA policy
    // whose request lies above its own maximum to that maximum (write_policy_limit), pinned or not,
    // except the generation's named currents. A row is named by role, as state() identifies it (the
    // descriptor's index and type, in mA; any channel): the driver raising it with the board request
    // is intended, and state() reads it as a confirmed derived clamp. The write adds no pin and
    // leaves the pins map as it was, so the next board SET re-applies the user's value. mW policies
    // stay as derived. Candidates come from the first read; before each later write a fresh read
    // judges the row again by the same rule and skips one no longer eligible. A first read that
    // fails for a non-transient reason finds no candidate and is not a failure. A first read still
    // transient after the bounded retry, any failed re-read (which stops the pass), or a failed
    // write makes ok false and is named; the board request is kept and nothing is rolled back.
    // message is "" when nothing was returned, no write failed, and the table was either checked
    // or could not be read for a non-transient reason on the first read.
    PolicyWriteResult repair_derived_currents();

    // _current_limit_capacity: indices bounded by the three blocks and the 32-bit mask.
    static std::uint32_t capacity(const PowerLayout& layout);

    // _current_limit_abi: the stored choice, the only candidate, or the first candidate whose
    // read-only info probe the driver accepts.
    AbiResult abi();
    // _current_limit_probe_info: the info GET for one candidate layout; the words on success.
    Words probe_info(const PowerLayout& layout);
    // _current_limit_rm: one of the four policy operations. params nullptr is Python's None.
    Words rm(std::uint32_t command, const std::vector<std::uint32_t>* params, std::optional<std::uint32_t> policy_mask,
             bool any_live_policy);
    // _power_policy_table: one validated read of the whole table.
    PolicyTableResult policy_table();

    std::uint32_t power_policy_mask = 0;           // _power_policy_mask
    // _power_policy_mask is not None: set wherever the table assigns the mask (a mask of 0 included) and never
    // cleared within a session, as Python never clears the attribute
    bool power_policy_mask_read = false;
    std::optional<PolicyTable> last_policy_table;  // _last_policy_table
    std::vector<UnavailablePolicy> unavailable;    // _current_limit_unavailable
    std::vector<CurrentRow> last_rows;             // _current_limit_last_rows
    std::string error, read_error;                 // _current_limit_error, _current_limit_read_error
    std::uint32_t established = 0;                 // _current_limit_established, as a policy mask
    std::map<std::uint32_t, std::int64_t> pins;    // _power_policy_pins (session-only: never persisted)
    std::string policy_message;                    // the last B3 message in full (dc_cl_policy_message_get)

private:
    SetResult set_unpinned(std::int64_t policy, std::int64_t ma, ConfirmDerivedClamp confirm, void* context);
    // The driver evaluated this SET and refused it (issued, NTSTATUS 0, an RM status), and the
    // client is still held: not a transport failure, a rejected client or a request refused here.
    bool refused_by_driver(const Words& set) const;
    // After such a refusal with no SET accepted since: re-send, once, the request of one other
    // in-range mA policy unchanged, from a fresh table read, and verify the control block did not
    // change. Returns the note for the caller's message. Pins are not touched.
    std::string follow_refusal(std::uint32_t refused);

    Gpu& gpu_;
    Telemetry& telemetry_;
    RmTransport& rm_;
    ClkDom& clkdom_;
};

}  // namespace druta::backend
