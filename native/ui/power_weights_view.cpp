// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "power_weights_view.h"
#include "translations.h"
#include "classic_layout.h"
#include "classic_section.h"
#include <imgui.h>
#include <algorithm>
#include <cfloat>
#include <cstdio>
#include <cstring>
#include <initializer_list>
namespace druta::ui {
PowerWeightsIntent PowerWeightsIntent::for_receipt(Operation operation,const PowerWeightReceipt& receipt,uint64_t generation,bool front){
 PowerWeightsIntent result;
 result.operation=operation;result.clock_front=front;result.receipt_generation=generation;
 result.receipt_id=receipt.id;result.receipt_slot=receipt.identity.slot;result.receipt_uuid=receipt.uuid;
 return result;
}
bool PowerWeightsIntent::matches_receipt(const PowerWeightReceipt& receipt,uint64_t generation) const{
 return receipt_generation==generation&&!receipt_id.empty()&&receipt_id==receipt.id&&
        !receipt_slot.empty()&&receipt_slot==receipt.identity.slot&&!receipt_uuid.empty()&&receipt_uuid==receipt.uuid;
}
void sync_power_weights_view(PowerWeightsViewState& view,const PowerWeightsData* data,uint64_t generation){
 if(!view.initialized||view.generation!=generation){view={};view.initialized=true;view.generation=generation;}
 if(!data)return;
 if(data->maxwell_current&&!view.maxwell_dirty)view.maxwell_w=(data->maxwell_current->expected_max_mw+500)/1000;
 for(const auto& row:data->rows){auto it=std::find_if(view.drafts.begin(),view.drafts.end(),[&](const auto& d){return d.index==row.index;});
  if(it==view.drafts.end()){view.drafts.push_back({});it=view.drafts.end()-1;it->index=row.index;}
  if(!it->dirty&&!row.stale&&row.weight_raw){it->multiplier=*row.weight_raw/4096.0;it->expected=row.weight_raw;}
 }
}
namespace {
// power_relationships.py words its decoder's reasons as sentences; the native decoder's
// shorter reasons (also shown in Focused) are reworded here for the released box only.
std::string released_reason(const std::string& reason){
 static constexpr const char* words[][2]={
  {"Policy INFO geometry/command unrecognized","The policy INFO geometry or command is not understood."},
  {"Policy INFO packet invalid/incomplete","The policy INFO packet is invalid or incomplete."},
  {"Target policy absent from INFO mask","The target policy is absent from the INFO mask."},
  {"Target policy row format unrecognized","The target policy row format is not understood."},
  {"Target policy unit unrecognized","The target policy unit is not understood."},
  {"Referenced relationship or target unavailable","A referenced relationship or target is unavailable."},
  {"Source policy row format unrecognized","The source policy row format is not understood."},
  {"Source relationship range exceeds INFO capacity","The source relationship range exceeds INFO capacity."},
  {"Linked relationship absent from INFO mask","The linked relationship is absent from the INFO mask."},
  {"Linked relationship or target unavailable","The linked relationship or target is unavailable."},
  {"Source relationship flags unrecognized","The source relationship flags are not understood."},
  {"Source relationship range invalid","The source relationship range is invalid."}};
 for(const auto& w:words)if(reason==w[0])return w[1];
 return reason;}

std::string policy_amount(uint32_t raw, uint32_t unit) {
 if (raw == UINT32_MAX) return "unavailable (sentinel)";
 if (unit > 1) return std::to_string(raw)+" raw";
 char value[48];
 std::snprintf(value,sizeof(value),"%.10g %s",raw/1000.0,unit == 0 ? "W" : "A");
 return value;
}

void draw_firmware_power_policies(const PowerWeightsData& data) {
 if (!data.image.ok || !ImGui::TreeNode(tr_label("BIOS power and current definitions"))) return;
 ImGui::TextWrapped(tr("Read-only minimum, rated and maximum values stored in the selected BIOS."));
 if (data.image_stale) ImGui::TextWrapped(tr("Showing the previous BIOS capture. %s"),data.image_message.c_str());
 if (data.info_stale) ImGui::TextWrapped(tr("The driver readback is stale. %s"),data.info_message.c_str());
 if (ImGui::BeginTable("bios-power-definitions",5,ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
  for (const auto* label : {tr("Policy / channel"),tr("Minimum"),tr("Rated"),tr("Maximum"),tr("Driver readback")})
   ImGui::TableSetupColumn(label);
  ImGui::TableHeadersRow();
  for (const auto& policy : data.image.policies) {
   const auto& bios=policy.metadata;
   const bool driver_row=policy.index < data.report.policies.size() && (data.report.policy_mask & (uint32_t{1} << policy.index));
   if (!bios && !policy.bios_type && !driver_row) continue;
   ImGui::TableNextRow();
   ImGui::TableSetColumnIndex(0);
   if (bios) ImGui::Text("%u / %u",policy.index,bios->channel);
   else ImGui::Text("%u",policy.index);
   for (const auto& role : policy.header_roles) ImGui::TextUnformatted(role.c_str());
   unsigned col=1;
   for (uint32_t raw : {bios ? bios->minimum : UINT32_MAX,bios ? bios->default_value : UINT32_MAX,
                        bios ? bios->maximum : UINT32_MAX}) {
    ImGui::TableSetColumnIndex(col++);
    if (bios) ImGui::TextUnformatted(policy_amount(raw,bios->unit).c_str());
    else ImGui::TextDisabled("--");
   }
   ImGui::TableSetColumnIndex(4);
   ImGui::TextWrapped("%s",data.image_stale || data.info_stale ? tr("Awaiting fresh comparison") :
                       firmware_power_policy_evidence(policy,data.report));
   if (!data.info_stale && policy.index < data.report.policies.size() && data.report.policies[policy.index] &&
       ImGui::IsItemHovered()) {
    const auto& live=*data.report.policies[policy.index];
    ImGui::SetTooltip(tr("Driver type %u, channel %u\nMinimum %s\nRated %s\nMaximum %s"),
                      live.type,live.channel,policy_amount(live.minimum,live.unit).c_str(),
                      policy_amount(live.default_value,live.unit).c_str(),policy_amount(live.maximum,live.unit).c_str());
   }
  }
  ImGui::EndTable();
 }
 ImGui::TreePop();
}
}
std::string power_relationships_text(const PowerWeightsData* data){
 if(!data)return {};  // registry_panel.py: the box stays empty until the first read
 std::string out;const auto line=[&](const std::string& text){out+=text;out+='\n';};
 const auto& report=data->report;
 const auto first=[](std::initializer_list<const std::string*> texts){for(const auto* t:texts)if(!t->empty())return released_reason(*t);return std::string("No decoded result");};
 if(!report.available){line("Configured relationships read unavailable: "+first({&report.reason,&data->info_message,&data->message}));while(!out.empty()&&out.back()=='\n')out.pop_back();return out;}
 if(data->info_stale){line("Configured relationships read unavailable: "+first({&data->info_message,&data->message}));line("Previous successful read follows; these values are historical.");}
 const auto join=[](const std::vector<uint32_t>& v){std::string s;for(auto x:v)s+=(s.empty()?"":", ")+std::to_string(x);return s;};
 const std::string slot(data->identity.slot,strnlen(data->identity.slot,sizeof(data->identity.slot)));
 line("Configured relationships for adapter "+(slot.empty()?std::string(tr("unknown")):slot));
 const auto why=[](const std::string& reason){return reason.empty()?std::string("unknown reason"):released_reason(reason);};
 for(const auto& s:report.source_references){const auto policy=std::to_string(s.policy);
  if(!s.available)line("Source policy "+policy+": unavailable ("+why(s.reason)+")");
  else if(!s.enabled.value_or(false))line("Source policy "+policy+": configured relationship range disabled");
  else line("Source policy "+policy+" -> configured relationships: "+(s.relationships.empty()?std::string(tr("none")):join(s.relationships)));}
 for(const auto& s:report.linked_references){const auto head="Source policy "+std::to_string(s.policy)+" -> configured relationship "+std::to_string(s.relationship);
  if(s.available&&s.target)line(head+" -> target policy "+std::to_string(*s.target));else line(head+": unavailable ("+why(s.reason)+")");}
 for(const auto& s:report.range_references){const auto head="Source policy "+std::to_string(s.policy)+" -> configured relationship range "+std::to_string(s.first)+".."+std::to_string(s.last);
  if(!s.available)line(head+": unavailable ("+why(s.reason)+")");else if(s.relationships.empty())line(head+": empty");else line(head+": "+join(s.relationships));}
 if(!report.source_uninterpreted_policies.empty())line("Source mapping uninterpreted for policy types at indices: "+join(report.source_uninterpreted_policies));
 for(const auto& r:report.relationships){
  line("Relationship "+std::to_string(r.index)+" -> target policy "+std::to_string(r.target)+" (type "+std::to_string(r.type)+")");
  if(r.type==0&&r.weight_raw){char b[48];std::snprintf(b,sizeof(b),"%.12f",*r.weight_raw/4096.0);std::string v=b;while(!v.empty()&&v.back()=='0')v.pop_back();if(!v.empty()&&v.back()=='.')v.pop_back();
   line("  Weight: "+v+" (raw "+std::to_string(*r.weight_raw)+")");}
  else line("  Relationship type is uninterpreted.");
  if(!r.target_metadata){line("  Target details unavailable: "+why(r.target_reason));continue;}
  const auto& m=*r.target_metadata;
  line("  Target policy type "+std::to_string(m.type)+", channel "+std::to_string(m.channel)+": minimum "+policy_amount(m.minimum,m.unit)
   +"; nominal "+policy_amount(m.default_value,m.unit)+"; maximum "+policy_amount(m.maximum,m.unit));
 }
 if(report.relationships.empty())line("No configured relationships.");
 while(!out.empty()&&out.back()=='\n')out.pop_back();return out;
}
bool draw_power_relationships(const PowerWeightsData* data,bool busy,bool connected){
 ImGui::PushID("power-relationships");
 ImGui::PushTextWrapPos(ImGui::GetCursorPosX()+classic_px(900));
 classic_text("Configured relationships describe policy targets, weights and available source-policy ranges. "
  "This partial mapping does not establish the producer of an active vote. "
  "Qualified weights can be edited through the BIOS field preview and require a driver refresh.");
 ImGui::PopTextWrapPos();
 ImGui::BeginDisabled(busy||!connected);const bool read=ImGui::Button(tr_label("Read relationships"));ImGui::EndDisabled();
 const auto text=power_relationships_text(data);
 ImGui::InputTextMultiline("##relationships",const_cast<char*>(text.c_str()),text.size()+1,ImVec2(-FLT_MIN,classic_px(180)),ImGuiInputTextFlags_ReadOnly);
 ImGui::PopID();return read;
}
std::vector<PowerWeightsIntent> draw_power_weights(PowerWeightsViewState& view,const PowerWeightsData* data,uint64_t generation,bool busy,bool classic,bool unlocked,bool connected){
 sync_power_weights_view(view,data,generation);std::vector<PowerWeightsIntent> intents;ImGui::PushID("power-weights");
 ImGui::BeginDisabled(busy||!connected);if(ImGui::Button(tr_label("Read relationships")))intents.push_back({PowerWeightsIntent::Operation::read,{}});ImGui::EndDisabled();
 ImGui::PushStyleColor(ImGuiCol_Text,ImVec4(1.0f,0.74f,0.26f,1.0f));
 ImGui::TextWrapped(tr("Warning: Applied relationship weights survive GPU resets and Windows reboots. Use Remove override to restore the original weights."));
 ImGui::PopStyleColor();
 ImGui::TextWrapped(tr("Preview changes no settings."));
 ImGui::SameLine();ImGui::BeginDisabled(busy);if(ImGui::Button(tr_label("Inspect saved override")))intents.push_back({PowerWeightsIntent::Operation::inspect,{}});ImGui::EndDisabled();
 if(!view.status.empty())ImGui::TextWrapped("%s",view.status.c_str());
 if(data&&!data->receipt_message.empty())ImGui::TextWrapped("%s",data->receipt_message.c_str());
 if(data){if(!data->message.empty())ImGui::TextWrapped("%s",data->message.c_str());
  if(ImGui::BeginTable("relationships",5,ImGuiTableFlags_SizingStretchProp|ImGuiTableFlags_BordersInnerH)){
   ImGui::TableSetupColumn(tr("Relationship / target"));ImGui::TableSetupColumn(tr("Current multiplier"));ImGui::TableSetupColumn(tr("Staged multiplier"));ImGui::TableSetupColumn(tr("Include"));ImGui::TableSetupColumn(tr("Status"));ImGui::TableHeadersRow();
   for(const auto& row:data->rows){auto it=std::find_if(view.drafts.begin(),view.drafts.end(),[&](const auto& d){return d.index==row.index;});if(it==view.drafts.end())continue;
    ImGui::PushID(static_cast<int>(row.index));ImGui::TableNextRow();ImGui::TableSetColumnIndex(0);ImGui::Text(tr("%u -> policy %u"),row.index,row.target);
    if(row.target_metadata)ImGui::TextDisabled(tr("Channel %u | %s"),row.target_metadata->channel,row.target_metadata->unit==0?tr("power"):tr("current"));
    ImGui::TableSetColumnIndex(1);if(row.weight_raw)ImGui::Text("%.14g%s",*row.weight_raw/4096.0,row.stale?tr(" (stale)"):"");else ImGui::TextUnformatted(tr("Unavailable"));
    ImGui::TableSetColumnIndex(2);ImGui::SetNextItemWidth(-1);ImGui::BeginDisabled(busy||!row.eligible_for_preview||row.stale);if(ImGui::InputDouble("##weight",&it->multiplier,0,0,"%.14g"))it->dirty=true;ImGui::EndDisabled();
    ImGui::TableSetColumnIndex(3);ImGui::Checkbox(tr_label("Include"),&it->include);ImGui::TableSetColumnIndex(4);ImGui::TextWrapped("%s",row.message.c_str());ImGui::PopID();
   }ImGui::EndTable();
  }
  draw_firmware_power_policies(*data);
 }
 std::vector<PowerWeightRequest> requests;bool valid=true;std::string why;
 for(const auto& draft:view.drafts)if(draft.include){
  const auto* row=data?([&]()->const PowerWeightRow*{for(const auto& r:data->rows)if(r.index==draft.index)return &r;return nullptr;})():nullptr;
  if(!row||!row->eligible_for_preview||row->stale||!draft.expected){valid=false;why="Read current qualified relationships before Preview.";continue;}
  try{(void)power_weight_raw(draft.multiplier);requests.push_back({draft.index,draft.multiplier,draft.expected});}catch(const std::exception& e){valid=false;why=e.what();}
 }
 ImGui::BeginDisabled(busy||!connected||!valid||requests.empty());if(ImGui::Button(tr_label("Preview selected weights")))intents.push_back({PowerWeightsIntent::Operation::preview,std::move(requests)});ImGui::EndDisabled();
 if(!why.empty())ImGui::TextWrapped("%s",why.c_str());
 if(data&&data->preview&&!data->preview->maxwell_edit&&!data->preview->feedback_edit){const auto& preview=*data->preview;ImGui::Separator();ImGui::TextWrapped("%s",preview.message.c_str());
  if(preview.ok){for(const auto& selected:preview.selected)ImGui::Text(tr("Relationship %u: %.14g -> %.14g"),selected.index,selected.before_raw/4096.0,selected.after_raw/4096.0);
   ImGui::Text(tr("Registry records to add: %zu"),preview.registry_added.size());
   ImGui::TextWrapped(tr("Apply closes Druta, refreshes this GPU and reopens a fresh session. Ordinary tuning is cleared."));
   ImGui::BeginDisabled(busy||!connected||!unlocked||preview.no_change||(data->receipt&&data->receipt->phase!="removed"));
   if(ImGui::Button(tr_label("Apply preview and refresh GPU")))intents.push_back({PowerWeightsIntent::Operation::prepare,{}});
   ImGui::EndDisabled();
   if(ImGui::CollapsingHeader(tr_label("Preview details"))){ImGui::TextWrapped(tr("Image before: %s"),preview.image_sha256.c_str());ImGui::TextWrapped(tr("Image after: %s"),preview.expected_image_sha256.c_str());
    ImGui::TextWrapped(tr("Adapter: %s"),preview.windows.slot.c_str());for(const auto& r:preview.registry_added){std::string name;for(wchar_t c:r.name)name.push_back(c>=0&&c<128?static_cast<char>(c):'?');ImGui::Text(tr("%s: %zu bytes"),name.c_str(),r.bytes.size());}}
  }
 }
 if(data&&data->receipt&&!data->receipt->is_pascal_clocks()&&!data->receipt->is_maxwell_power()&&!data->receipt->feedback_edit){const auto& receipt=*data->receipt;ImGui::Separator();
  ImGui::TextWrapped(tr("Saved override: %s | %s"),receipt.id.c_str(),receipt.phase.c_str());
  ImGui::TextWrapped("%s",receipt.message.c_str());
  ImGui::BeginDisabled(busy||receipt.phase=="removed");
  if(ImGui::Button(tr_label("Verify saved override")))intents.push_back(PowerWeightsIntent::for_receipt(PowerWeightsIntent::Operation::verify,receipt,generation));
  ImGui::EndDisabled();ImGui::SameLine();ImGui::BeginDisabled(busy||!unlocked||receipt.phase=="removed");
  if(connected&&receipt.phase=="prepared"&&!receipt.uncertain&&receipt.issued_names.empty()){
   if(ImGui::Button(tr_label("Activate saved preview and refresh GPU")))intents.push_back(PowerWeightsIntent::for_receipt(PowerWeightsIntent::Operation::activate_saved,receipt,generation));
   ImGui::SameLine();
  }
  if(ImGui::Button(tr_label("Remove override and refresh GPU")))intents.push_back(PowerWeightsIntent::for_receipt(PowerWeightsIntent::Operation::remove,receipt,generation));
  ImGui::EndDisabled();
  ImGui::TextWrapped(tr("Recovery restores only this override's registry records. Refresh closes and reopens Druta without replaying tuning."));
 }
 // Classic shows the configured references read-only under Diagnostics.
 if(!classic&&data&&ImGui::CollapsingHeader(tr_label("Configured relationship references"))){
  for(const auto& r:data->report.source_references){ImGui::Text(tr("Policy %u: %s | %u..%u"),r.policy,r.enabled?(*r.enabled?tr("enabled"):tr("disabled")):tr("unknown flags"),r.first,r.last);if(!r.available)ImGui::TextWrapped("%s",r.reason.c_str());}
  for(const auto& r:data->report.linked_references){ImGui::Text(tr("Policy %u -> relationship %u"),r.policy,r.relationship);if(!r.available)ImGui::TextWrapped("%s",r.reason.c_str());}
  for(const auto& r:data->report.range_references){ImGui::Text(tr("Policy %u -> %u..%u"),r.policy,r.first,r.last);if(!r.available)ImGui::TextWrapped("%s",r.reason.c_str());}
 }
 ImGui::PopID();return intents;
}
std::vector<PowerWeightsIntent> draw_maxwell_power(PowerWeightsViewState& view,const PowerWeightsData* data,uint64_t generation,bool busy,bool unlocked,bool connected,bool use_board_policy){
 sync_power_weights_view(view,data,generation);std::vector<PowerWeightsIntent> intents;ImGui::PushID("maxwell-power-table");
 if(use_board_policy){
  ImGui::TextWrapped(tr("Preview the board maximum against the live policy and NVML constraints. Applying the override refreshes the selected GPU."));
 }else{
 ImGui::TextColored(ImVec4(1.0f,0.74f,0.26f,1.0f),tr("EXPERIMENTAL — Maxwell BIOS power-table maximum"));
 ImGui::TextWrapped(tr("Changes a selected ROM policy through a driver override, then refreshes the selected GPU. It does not flash the BIOS. The request persists until Remove verifies the original image. A larger configured limit is not proof of greater physical power delivery."));
 }
 ImGui::BeginDisabled(busy||!connected);if(ImGui::Button(use_board_policy ? tr("Read board maximum") : tr("Read Maxwell power table")))intents.push_back({PowerWeightsIntent::Operation::maxwell_read,{}});ImGui::EndDisabled();
 if(!view.status.empty())ImGui::TextWrapped("%s",view.status.c_str());
 if(data&&!data->message.empty())ImGui::TextWrapped("%s",data->message.c_str());
 if(data&&(use_board_policy ? data->board_ceiling_available : data->maxwell_power)&&data->maxwell_current){
  const auto& row=*data->maxwell_current;const int low=static_cast<int>((data->maxwell_rated_mw+999)/1000);
  const int high=static_cast<int>(data->maxwell_max_request_mw/1000);
  ImGui::Text(tr("Policy %u: minimum %.3f W, rated %.3f W, maximum %.3f W"),row.policy,
              data->maxwell_min_mw/1000.0,data->maxwell_rated_mw/1000.0,row.expected_max_mw/1000.0);
  if(use_board_policy) ImGui::Text(tr("Board maximum range: %d to %d W"),low,high);
  else ImGui::Text(tr("Experiment range: %d..%d W (at most 10%% above this image's maximum)"),low,high);
  int requested=static_cast<int>(view.maxwell_w);ImGui::SetNextItemWidth(classic_px(110));
  ImGui::BeginDisabled(busy||!connected||low>high);
  if(ImGui::InputInt(tr("Maximum (W)"),&requested,1,10)){view.maxwell_w=static_cast<uint32_t>(std::max(0,requested));view.maxwell_dirty=true;}
  ImGui::SameLine();if(ImGui::Button(tr_label("Initial"))){view.maxwell_w=(row.expected_max_mw+500)/1000;view.maxwell_dirty=false;}
  ImGui::EndDisabled();
  const bool valid=view.maxwell_w>=static_cast<uint32_t>(low)&&view.maxwell_w<=static_cast<uint32_t>(high)&&view.maxwell_w<=UINT32_MAX/1000;
  ImGui::BeginDisabled(busy||!connected||!valid);
  if(ImGui::Button(use_board_policy && !data->board_ceiling_readback ? tr("Validate local draft") : tr("Preview maximum"))){PowerWeightsIntent intent;intent.operation=PowerWeightsIntent::Operation::maxwell_preview;
   intent.maxwell_edit=MaxwellPowerEdit{row.policy,row.expected_max_mw,view.maxwell_w*1000};intents.push_back(std::move(intent));}
  ImGui::EndDisabled();
  if(!valid)ImGui::TextWrapped(tr("Enter a whole W value inside the displayed range."));
 }
 if(use_board_policy&&(!data||(!data->board_ceiling_readback&&!(data->receipt&&data->receipt->board_ceiling)))){
  if(data&&data->board_ceiling_available&&data->board_ceiling_draft&&data->maxwell_current){
   const auto& draft=*data->board_ceiling_draft;
   if(draft.policy==data->maxwell_current->policy&&draft.expected_max_mw==data->maxwell_current->expected_max_mw&&
      draft.requested_max_mw==uint64_t(view.maxwell_w)*1000)
    ImGui::Text(tr("Validated local draft: %.3f W"),draft.requested_max_mw/1000.0);
  }
  ImGui::BeginDisabled(busy);
  if(ImGui::Button(tr_label("Inspect saved experiment")))intents.push_back({PowerWeightsIntent::Operation::inspect,{}});
  ImGui::EndDisabled();
  ImGui::PopID();
  return intents;
 }
 ImGui::PushStyleColor(ImGuiCol_Text,ImVec4(1.0f,0.74f,0.26f,1.0f));
 ImGui::TextWrapped(tr("Warning: This maximum-power override survives GPU resets and Windows reboots. Use Remove and restore original to undo it."));
 ImGui::PopStyleColor();
 if(data&&data->preview&&data->preview->maxwell_edit){const auto& preview=*data->preview;ImGui::Separator();
  ImGui::TextWrapped("%s",preview.message.c_str());
  if(preview.ok){ImGui::TextWrapped(tr("Original image SHA-256: %s"),preview.image_sha256.c_str());
   ImGui::TextWrapped(tr("Expected image SHA-256: %s"),preview.expected_image_sha256.c_str());
   ImGui::Text(tr("Registry records to add: %zu"),preview.registry_added.size());
   const auto& edit=*preview.maxwell_edit;
   const bool matches_input=data->maxwell_current&&data->maxwell_current->policy==edit.policy&&
    data->maxwell_current->expected_max_mw==edit.expected_max_mw&&uint64_t(view.maxwell_w)*1000==edit.requested_max_mw;
   ImGui::BeginDisabled(busy||!connected||!unlocked||!matches_input||preview.no_change||(data->receipt&&data->receipt->phase!="removed"));
   if(ImGui::Button(tr_label("Apply experiment and refresh GPU")))intents.push_back({PowerWeightsIntent::Operation::prepare,{}});
   ImGui::EndDisabled();}
 }
 if(data&&data->receipt&&data->receipt->is_maxwell_power()){const auto& receipt=*data->receipt;ImGui::Separator();
  ImGui::TextWrapped(tr("Saved experiment: %s | %s"),receipt.id.c_str(),receipt.phase.c_str());
  ImGui::TextWrapped("%s",receipt.message.c_str());
  ImGui::BeginDisabled(busy||!connected||receipt.phase=="removed");if(ImGui::Button(tr_label("Verify saved experiment")))intents.push_back(PowerWeightsIntent::for_receipt(PowerWeightsIntent::Operation::verify,receipt,generation));ImGui::EndDisabled();
  ImGui::SameLine();ImGui::BeginDisabled(busy||!unlocked||receipt.phase=="removed");
  if(connected&&receipt.phase=="prepared"&&!receipt.uncertain&&receipt.issued_names.empty()){
   if(ImGui::Button(tr_label("Activate saved experiment")))intents.push_back(PowerWeightsIntent::for_receipt(PowerWeightsIntent::Operation::activate_saved,receipt,generation));ImGui::SameLine();}
  if(ImGui::Button(tr_label("Remove and restore original")))intents.push_back(PowerWeightsIntent::for_receipt(PowerWeightsIntent::Operation::remove,receipt,generation));
  ImGui::EndDisabled();
 }
 ImGui::BeginDisabled(busy);if(ImGui::Button(tr_label("Inspect saved experiment")))intents.push_back({PowerWeightsIntent::Operation::inspect,{}});ImGui::EndDisabled();
 ImGui::PopID();return intents;
}
}
