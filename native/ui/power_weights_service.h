// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "power_weight_capture.h"
#include "power_weight_receipt.h"
#include "maxwell_power_table.h"
namespace druta::ui {
struct BoardCeilingEvidence {
 std::optional<dc_legacy_board_info> legacy_info;
 dc_cpc_metadata role{};
 std::vector<dc_policy_row> policies;
 uint32_t nvml_min_mw=0,nvml_max_mw=0;
 dc_gpu_identity adapter{};
 std::optional<uint32_t> nvml_limit_mw;
};
struct PowerWeightsApi {
 std::function<PowerWeightCapture(dc_gpu*,bool include_registry)> capture;
 std::function<PowerWeightCapture(dc_gpu*,bool include_registry)> firmware_capture;
 std::function<void(const PowerWeightReceipt&)> create_receipt;
 std::function<std::optional<PowerWeightReceipt>(const std::string&,const std::string&)> discover_receipt;
 std::function<PowerWeightReceipt(const std::string&)> read_receipt;
 std::function<BoardCeilingEvidence(dc_gpu*)> board_ceiling_evidence;
 std::function<PowerWeightCapture(dc_gpu*,bool)> feedback_capture;
};
struct PowerWeightRow {
 uint32_t index=0,type=0,target=0;std::optional<uint16_t> weight_raw;
 std::optional<PowerRelationshipTarget> target_metadata;
 bool eligible_for_preview=false,stale=false;
 VoltagePolicyAvailability availability=VoltagePolicyAvailability::unknown;std::string message;
};
struct PowerWeightsPreview {
 struct State;bool ok=false,no_change=false;std::string message;
 std::vector<PowerWeightSelection> selected;std::vector<PowerWeightRegistryValue> registry_added;
 std::optional<MaxwellPowerEdit> maxwell_edit;
 std::optional<FirmwareFeedbackEdit> feedback_edit;
 std::string image_sha256,expected_image_sha256;VoltageScaffoldWindowsTarget windows;
 std::shared_ptr<const State> state;
};
struct PowerWeightsData {
 uint64_t revision=0;dc_gpu_identity identity{};
 std::vector<PowerWeightRow> rows;PowerRelationshipReport report;PowerWeightImage image;
 VoltagePolicyAvailability image_availability=VoltagePolicyAvailability::unknown,info_availability=VoltagePolicyAvailability::unknown,registry_availability=VoltagePolicyAvailability::unknown;
 bool image_stale=false,info_stale=false,registry_stale=false;
 bool maxwell_power=false;
 bool board_ceiling_available=false;
 std::optional<MaxwellPowerEdit> board_ceiling_draft;
 std::optional<BoardCeilingReadback> board_ceiling_readback;
 std::optional<MaxwellPowerEdit> maxwell_current;
 uint32_t maxwell_min_mw=0,maxwell_rated_mw=0,maxwell_max_request_mw=0;
 std::string image_message,info_message,registry_message,message;
 std::shared_ptr<const PowerWeightsPreview> preview;
 std::shared_ptr<const PowerWeightReceipt> receipt;
 bool receipt_from_active_pointer=false;
 std::string receipt_message;
};
struct PowerWeightsResult {bool ok=false;std::string message;};
PowerWeightsResult verify_board_ceiling_cycle(const BoardCeilingReadback& before,
 const BoardCeilingReadback& active,const BoardCeilingReadback& restored,const MaxwellPowerEdit& edit,
 const std::string& reviewed_active_sha256);
class PowerWeightsService {
public:
 PowerWeightsService(PowerWeightsApi,dc_gpu*,const dc_gpu_identity&);
 ~PowerWeightsService(); // No writes, registration, restart or activation.
 const PowerWeightsData& read();const PowerWeightsData& state()const;
 const PowerWeightsData& read_maxwell_power();
 PowerWeightsPreview preview(const std::vector<PowerWeightRequest>&);
 PowerWeightsPreview preview_firmware_feedback(const FirmwareFeedbackEdit&);
 PowerWeightsPreview preview_maxwell_power(const MaxwellPowerEdit&);
 PowerWeightsResult validate_preview(const PowerWeightsPreview&);
 PowerWeightsResult inspect_receipt(const std::string& id={});
 PowerWeightsResult prepare_activation(const FirmwareFeedbackEdit* feedback=nullptr,const std::string& expected_image_sha256={});
private:struct Impl;std::unique_ptr<Impl> impl_;
};
}
