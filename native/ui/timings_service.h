/* Druta - Copyright (C) 2026 Thermetery Technology Co Limited
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "timing_transport.h"
#include <drutacore/drutacore.h>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>
namespace druta::ui {
struct TimingsApi {
    decltype(&dc_gpu_identity_get) identity = nullptr;
    decltype(&dc_gpu_read_telemetry) telemetry = nullptr;
    decltype(&dc_gpu_capabilities_get) capabilities = nullptr;
    decltype(&dc_gpu_lock) lock = nullptr;
    decltype(&dc_gpu_unlock) unlock = nullptr;
};
struct TimingWord { std::string name, confidence; uint32_t offset = 0, value = 0; };
struct TimingField { std::string name, reg, description; uint32_t lo=0, hi=0, maximum=0; bool structural=false, inferred=false, overlapping=false;
    // Released 1.9.1 FieldTable.note_text(register): the helper's notes on this
    // field's register ('INFERRED: ...'), joined by two spaces; display only.
    std::string note; };
struct TimingPartition { std::string scope; std::vector<TimingWord> words; };
struct TimingUnitEvidence { std::string field, reg, codename; uint32_t lo=0, hi=0; bool cycles=false, nanoseconds=false; std::string provenance; };
struct TimingDiagnosticEvidence {
    std::vector<TimingPartition> partitions;
    bool partitions_stale=false;
    std::vector<TimingUnitEvidence> units;
    std::optional<double> memory_clock_divisor;
    std::string divisor_provenance;
};
struct TimingSnapshot {
    bool ok = false, memory_clock_stable = false, top_band = false;
    std::string slot, codename, message, helper_token;
    std::optional<uint32_t> memory_before_mhz, memory_after_mhz, pstate_before, pstate_after;
    std::optional<int32_t> offset_before, offset_after; // raw driver units
    std::vector<TimingWord> broadcast;
    std::vector<TimingField> fields;
    std::vector<std::pair<std::string,std::string>> aliases; // helper spelling -> canonical field
    TimingDiagnosticEvidence diagnostic_evidence;
    // Display-only identity from the helper's save JSON (empty when absent or
    // unreadable), and the adapter's own memory type and enumerated clocks.
    std::string pci_id, aperture, boot0, memory_type;
    // The save JSON's broadcast words, display-only; kept only when every
    // dump word it shares agrees. Never used for planning or writes.
    std::vector<TimingWord> saved_broadcast;
    std::vector<uint32_t> memory_states; // ascending, unique, reported MHz
    std::optional<int64_t> captured_unix; // wall time the capture started
};
// Released 1.9.1 known_timing_layout: nvtune identified a chip rather than a
// generic layout.
bool timing_layout_known(const std::string& codename);
struct TimingRequest { std::string field; uint32_t value=0; };
struct TimingPlan {
    bool ok=false, no_change=false;
    std::string message, slot, codename, field, reg, helper_token;
    uint32_t value=0, prior=0, offset=0, mask=0, prior_word=0, target_word=0;
    // Undo records only: further values this session wrote to the field after
    // the recorded original. Undo accepts them as its own.
    std::vector<uint32_t> written;
};
// What to do when the helper's preview warns that a value is outside its usual
// range. Any other warning always stops the write.
enum class TimingRange {
    enforce,       // stop
    user_override, // the user allowed it for exactly this target
    captured       // going back to a value this session read from this card
};
struct TimingResult { bool ok=false, may_have_changed=false; std::string message; std::optional<TimingPlan> undo; };
struct TimingBatchPlan {
    bool ok=false,no_change=false;
    std::string message,slot,codename,helper_token;
    TimingSnapshot baseline;
    std::vector<TimingPlan> fields;
};
struct TimingBatchResult {
    bool ok=false,may_have_changed=false;
    std::string message;
    std::optional<TimingBatchPlan> undo;
    // Successfully launched, or entered commit with launch outcome unknown
    // because transport threw. Never contains a later undispatched field.
    std::vector<std::string> launched_fields;
};
// The one-field batch form of a single edit's Undo.
TimingBatchPlan timing_undo_record(const TimingPlan& undo);
// Adds a later edit's Undo to a record: each field keeps the earliest original,
// and what the session wrote since stays known as its own.
void merge_timing_undo(std::optional<TimingBatchPlan>& record,const TimingBatchPlan& next);
// Tells a record what another edit, given by its own Undo, wrote to its fields.
void note_timing_writes(TimingBatchPlan& record,const TimingBatchPlan& issued);
class TimingsService {
public:
    TimingsService(TimingsApi api, dc_gpu* gpu, const dc_gpu_identity& target, TimingTransport& transport);
    bool pending() const { return transport_.pending(); }
    TimingSnapshot capture();
    // Caller owns an already pinned transport throughout this call.
    TimingSnapshot capture_pinned();
    TimingPlan preview(const std::string& field, uint32_t value);
    TimingResult apply(const TimingPlan& plan, const std::function<void(const TimingPlan&)>& before_write = {},TimingRange range=TimingRange::enforce);
    TimingResult restore(const TimingPlan& undo);
    TimingBatchPlan preview(const std::vector<TimingRequest>& requests);
    // Callback is cumulative before each commit attempt; returned Undo narrows
    // it to the issued/possibly-launched subset when launch status is known.
    TimingBatchResult apply(const TimingBatchPlan& plan,const std::function<void(const TimingBatchPlan&)>& before_write = {},TimingRange range=TimingRange::enforce);
    TimingBatchResult restore(const TimingBatchPlan& undo,const std::function<void(const TimingBatchPlan&)>& before_write = {});
    TimingBatchPlan preview_initial();
    TimingBatchResult restore_initial(const std::function<void(const TimingBatchPlan&)>& before_write = {});
    const std::optional<TimingSnapshot>& initial_snapshot() const {return initial_;}
private:
    TimingsApi api_; dc_gpu* gpu_; dc_gpu_identity target_{}; TimingTransport& transport_;
    std::optional<TimingSnapshot> initial_;
    std::optional<TimingSnapshot> last_diagnostic_;
    std::string last_diagnostic_token_;
    std::string initial_token_;
    TimingSnapshot capture_pinned_locked();
    void remember_initial(const TimingSnapshot& snapshot,const std::string& token);
    TimingBatchResult apply_batch(const TimingBatchPlan& plan,const std::function<void(const TimingBatchPlan&)>& before_write,TimingRange range);
};
}
