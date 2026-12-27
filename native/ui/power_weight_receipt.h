// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "power_weight_capture.h"
#include "pascal_clock_table.h"
#include "maxwell_power_table.h"
#include <optional>
namespace druta::ui {
inline constexpr size_t power_weight_receipt_max_bytes=8u*1024u*1024u;
struct PowerWeightReceipt {
 std::string id,uuid,phase="prepared",message;
 PowerRelationshipIdentity identity;
 VoltageScaffoldWindowsTarget windows;
 PowerRelationshipLayout layout;
 std::vector<uint8_t> image,info,feedback_control;
 std::optional<FirmwareFeedbackEdit> feedback_edit;
 std::string feedback_driver,feedback_vbios;
 std::vector<PowerWeightRequest> requests;
 std::vector<PascalClockEdit> clocks;
 std::optional<MaxwellPowerEdit> maxwell_power;
 std::optional<BoardCeilingReadback> board_ceiling;
 // A revision retains the original image and derives its pre-restart image from the previous edits.
 std::vector<PascalClockEdit> previous_clocks;
 bool is_pascal_clocks() const { return !clocks.empty(); }
 bool is_maxwell_power() const { return maxwell_power.has_value(); }
 PowerWeightRegistrySnapshot before;
 std::vector<std::wstring> issued_names;
 bool refresh_requested=false,uncertain=false,restoring=false;
};
enum class PascalTimingPhase {original, previous, applied};
// Expected physical P0 sample for the original, previously running, or requested
// image. Legacy receipts cover CONFIG1/CONFIG3. New receipts retain every reviewed word.
std::optional<PascalTimingSample> receipt_timing_sample(const PowerWeightReceipt&, PascalTimingPhase);
struct PowerWeightReceiptDerived {
 PowerWeightPlan plan;
 PascalClockPlan clock_plan;
 MaxwellPowerPlan maxwell_plan;
 std::vector<uint8_t> clock_source_image;
 PowerWeightRegistrySnapshot after;
};
PowerWeightReceipt make_feedback_receipt(const PowerWeightCapture&,const FirmwareFeedbackEdit&);
bool matches_feedback_capture(const PowerWeightReceipt&,const PowerWeightReceiptDerived&,const PowerWeightCapture&,bool original);
PowerWeightReceipt make_weight_receipt(const PowerWeightCapture&,const std::vector<PowerWeightRequest>&);
PowerWeightReceipt make_maxwell_power_receipt(const PowerWeightCapture&,const MaxwellPowerEdit&);
MaxwellPowerPlan plan_bound_board_ceiling(const std::vector<uint8_t>&,const BoardCeilingReadback&,const MaxwellPowerEdit&);
bool matches_board_ceiling(const BoardCeilingReadback& sample,const BoardCeilingReadback& baseline,
                          uint32_t maximum,const std::string& expected_sha256);
PowerWeightReceipt make_pascal_clock_receipt(const PowerWeightCapture&,const std::vector<PascalClockEdit>&);
PowerWeightReceipt revise_pascal_clock_receipt(const PowerWeightCapture&,const PowerWeightReceipt& active,
                                               const std::vector<PascalClockEdit>&);
PowerWeightReceiptDerived derive_weight_receipt(const PowerWeightReceipt&);
std::string encode_weight_receipt(const PowerWeightReceipt&);
PowerWeightReceipt decode_weight_receipt(const std::string&);
// Explicit direct-child store. Empty directory selects LOCALAPPDATA/Druta/power-weights.
// create writes/flushed receipt first, then atomically publishes one active pointer per slot+UUID.
// replace compares the full predecessor journal, then publishes a fresh Pascal revision.
// save requires the same active receipt; clear only removes a matching pointer, never the journal.
// Throws if the running or saved original cannot be verified.
std::vector<uint8_t> original_power_range_image(const PowerWeightCapture&);
std::wstring power_weight_receipt_directory();
std::wstring power_weight_receipt_path(const std::wstring& directory,const std::string& id);
std::wstring power_weight_operation_lock_path(const std::wstring& directory,const std::string& id);
void create_weight_receipt(const std::wstring& directory,const PowerWeightReceipt&);
void replace_pascal_clock_receipt(const std::wstring& directory,const PowerWeightReceipt& active,
                                  const PowerWeightReceipt& replacement);
// Caller holds the receipt operation lock. A canceled preview cannot retire a started trial.
bool unused_clock_preparation(const PowerWeightReceipt&);
void abandon_prepared_clock_receipt(const std::wstring& directory,const PowerWeightReceipt& prepared);
void save_weight_receipt(const std::wstring& directory,const PowerWeightReceipt&);
PowerWeightReceipt read_weight_receipt(const std::wstring& directory,const std::string& id);
std::optional<PowerWeightReceipt> discover_weight_receipt(const std::wstring& directory,const std::string& slot,const std::string& uuid);
// Bus numbers change when other devices are added. Takes over the one active override that was saved for this Windows
// device and driver key at another slot; clock and timing records do not outlive the restart that renumbers the bus.
bool weight_receipt_elsewhere(const std::wstring& directory,const std::string& slot,const std::string& uuid);
std::optional<PowerWeightReceipt> move_weight_receipt(const std::wstring& directory,const VoltageScaffoldWindowsTarget& now,const std::string& uuid);
// The active receipts of every kind, or those of one PCI slot.
std::vector<PowerWeightReceipt> active_weight_receipts(const std::wstring& directory, const std::string& slot = {});
std::vector<PowerWeightReceipt> active_clock_receipts(const std::wstring& directory, const std::string& slot = {});
// Two features append romOverride records to one driver key: these receipts and the
// override editor (overrides/transaction.h). The driver stops reading at the first
// missing number, so a GPU has one of them at a time. On a PC that already has both,
// the one written last is removed first.
// The editor's active pointer of a device, in its folder.
std::wstring registry_override_pointer_path(const std::wstring& directory, const std::string& instance_id);
// The editor's folder is beside this store. Names its active override of this GPU; empty when there is none.
std::string active_registry_override(const std::wstring& directory, const PowerWeightReceipt&);
std::string weight_override_name(const PowerWeightReceipt&);
// Why a change waits for that override, or why this one cannot be removed before it. No name: not Druta's.
std::string override_conflict(const std::string& name, bool removing);
bool clear_active_weight_receipt(const std::wstring& directory,const PowerWeightReceipt&);
}
