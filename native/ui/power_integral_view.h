// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "power_integral_service.h"
namespace druta::ui {
struct PowerWeightsData;
struct PowerWeightReceipt;
enum class PowerIntegralAction { refresh,apply,reported_default,undo,restore,save_profile,load_profile,preview_profile,apply_profile,undo_profile,recover_profile,
    firmware_preview,firmware_apply,firmware_inspect,firmware_resume,firmware_undo };
struct PowerIntegralIntent {
    PowerIntegralAction action=PowerIntegralAction::refresh;
    uint32_t policy=0;PowerIntegralField field=PowerIntegralField::lower;uint32_t raw=0;
    uint16_t expected=0;
    uint64_t generation=0;std::string slot,uuid;
    std::vector<PowerIntegralRequest> requests;
    std::vector<PowerIntegralKey> selection;
    std::string receipt_id,preview_sha256,firmware_binding;
};
struct PowerIntegralViewContext {
    uint64_t generation=0;std::string slot,uuid;
    bool connected=false,busy=false,unlocked=false;
    const PowerWeightsData* firmware=nullptr;
    const PowerWeightReceipt* returned_feedback=nullptr;
    bool identity_mismatch=false;
};
bool can_undo_disconnected_feedback(const PowerIntegralIntent&,const PowerIntegralViewContext&,
                                    const PowerWeightReceipt* active);
struct PowerIntegralViewState {
    bool open=false;
    uint64_t generation=0;std::string slot,uuid;
    int selected_policy=-1;
    std::array<std::array<double,2>,32> percent{};
    std::array<std::array<uint16_t,2>,32> baseline{};
    std::array<std::array<bool,2>,32> initialized{},dirty{};
    std::array<std::array<bool,2>,32> included{};
    std::optional<ProfileJson> loaded_document;
    std::vector<PowerIntegralRequest> loaded_requests;
    // The value last sent for a bound. Once it reads back, the edit or the loaded request ends; a refused one stays.
    std::array<std::array<std::optional<uint16_t>,2>,32> loaded_sent{};
    int firmware_policy=-1;
    bool firmware_lower=false;
    uint16_t firmware_before_lower=0,firmware_before_upper=0;
    double firmware_percent=0;
    std::string status;
};
void stage_power_integral_document(PowerIntegralViewState&,const ProfileJson&,const PowerIntegralData&);
// Shared dialog for both skins. Drafts survive refresh and page changes, but
// never adapter/generation changes. This view invokes no driver functions.
// classic: released 1.9.1 PowerIntegralPanel (Read, policy list, Upper and Lower
// adjustment rows, status and readback); the native Undo, Restore and profile
// actions move into a closed "Undo, recovery and profiles" subsection.
std::vector<PowerIntegralIntent> draw_power_integral(PowerIntegralViewState& state,
    const PowerIntegralData& data,const PowerIntegralViewContext& context,bool inline_panel=false,bool classic=false);
// Python PowerIntegralPanel._format for one row; values this read does not carry read "--".
std::string power_integral_readback_text(const PowerIntegralRow& row);
}
