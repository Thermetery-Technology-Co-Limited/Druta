// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "power_weights_service.h"
#include "../src/core/sha256.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <cwctype>
#include <map>
#include <stdexcept>
#include <tuple>
namespace druta::ui {
namespace {
using Availability=VoltagePolicyAvailability;
[[noreturn]]void fail(const std::string& s,Availability kind=Availability::invalid){throw VoltageEquationEvidenceError(s,kind);}
void require(bool ok,const char* s){if(!ok)fail(s);}
template<size_t N>std::string text(const char(&s)[N]){const auto* end=static_cast<const char*>(std::memchr(s,0,N));require(end,"Power weight adapter identity string malformed");return {s,end};}
bool same_target(const dc_target& a,const dc_target& b){return a.size==sizeof(a)&&b.size==sizeof(b)&&text(a.slot)==text(b.slot)&&a.handle&&a.handle==b.handle&&a.architecture==b.architecture&&a.device_id==b.device_id&&a.subsystem_id==b.subsystem_id;}
bool same_layout(const PowerRelationshipLayout& a,const PowerRelationshipLayout& b){return a.info_command==b.info_command&&a.info_size==b.info_size&&a.policy_base==b.policy_base&&a.policy_stride==b.policy_stride;}
bool same_windows(const std::optional<VoltageScaffoldWindowsTarget>& a,const std::optional<VoltageScaffoldWindowsTarget>& b){return a.has_value()==b.has_value()&&(!a||(a->slot==b->slot&&a->instance_id==b->instance_id&&a->driver_key==b->driver_key));}
using RegistryMap=std::map<std::wstring,std::pair<uint32_t,std::vector<uint8_t>>>;
RegistryMap registry_map(const PowerWeightRegistrySnapshot& snapshot){RegistryMap out;for(const auto& value:snapshot){require(value.name.find(L'\0')==std::wstring::npos,"Registry name contains NUL");auto folded=value.name;for(auto& c:folded)c=static_cast<wchar_t>(std::towlower(c));require(out.emplace(std::move(folded),std::make_pair(value.type,value.bytes)).second,"Registry names conflict case-insensitively");}return out;}
bool same_registry(const std::optional<PowerWeightRegistrySnapshot>& a,const std::optional<PowerWeightRegistrySnapshot>& b){return a.has_value()==b.has_value()&&(!a||registry_map(*a)==registry_map(*b));}
std::string hash(const std::vector<uint8_t>& b){return druta::sha256_hex(b.data(),b.size());}
}
struct PowerWeightsPreview::State {
 std::shared_ptr<int> session;mutable std::atomic_bool valid{true};
 PowerWeightCapture original;PowerWeightPlan plan;PowerWeightRegistryProjection registry;
 std::optional<MaxwellPowerPlan> maxwell_plan;
 bool no_change=false;
};
struct PowerWeightsService::Impl {
 PowerWeightsApi api;dc_gpu* gpu;dc_gpu_identity opened;PowerWeightsData data;
 std::shared_ptr<int> session=std::make_shared<int>(0);
 bool registry_known=false;
 std::string board_ceiling_image_hash;
 Impl(PowerWeightsApi a,dc_gpu* g,const dc_gpu_identity& id):api(std::move(a)),gpu(g),opened(id){data.identity=id;}
 void cancel_preview(){if(data.preview&&data.preview->state)data.preview->state->valid=false;data.preview.reset();}
 void binding(const PowerWeightCapture& c){const auto& id=c.adapter;
  require(opened.size==sizeof(opened)&&id.size==sizeof(id)&&id.nvapi_ok&&id.nvapi_selected&&!text(opened.slot).empty()&&text(id.slot)==text(opened.slot)&&text(id.uuid)==text(opened.uuid)&&text(opened.pairing_error).empty()&&text(id.pairing_error).empty()&&id.nvapi_handle==opened.nvapi_handle&&id.nvapi_devid==opened.nvapi_devid&&id.nvapi_subsys==opened.nvapi_subsys&&id.nvml_selected==opened.nvml_selected&&id.nvml_has_devid==opened.nvml_has_devid&&id.nvml_devid==opened.nvml_devid&&id.nvml_subsys==opened.nvml_subsys,"Power weight selected adapter identity changed");
  require(c.target.size==sizeof(c.target)&&c.target.handle==id.nvapi_handle&&c.target.handle&&text(c.target.slot)==text(id.slot)&&c.target.device_id==id.nvapi_devid&&c.target.subsystem_id==id.nvapi_subsys&&c.identity.slot==text(id.slot)&&c.identity.architecture==c.target.architecture&&c.identity.device_id==c.target.device_id&&c.identity.subsystem_id==c.target.subsystem_id,"Power weight capture target differs from paired adapter");
 }
 PowerWeightCapture capture(bool registry){if(!api.capture)fail("Power weight capture interface unavailable",Availability::unsupported);for(unsigned attempt=0;attempt<2;++attempt)try{auto c=api.capture(gpu,registry);binding(c);return c;}catch(const VoltageEquationEvidenceError& e){if(e.kind!=Availability::transient||attempt)throw;}fail("Power weight bounded capture failed",Availability::transient);}
 PowerWeightCapture firmware_capture(bool registry){if(!api.firmware_capture)fail("Firmware power capture unavailable",Availability::unsupported);for(unsigned attempt=0;attempt<2;++attempt)try{auto c=api.firmware_capture(gpu,registry);binding(c);return c;}catch(const VoltageEquationEvidenceError& e){if(e.kind!=Availability::transient||attempt)throw;}fail("Firmware power bounded capture failed",Availability::transient);}
 PowerWeightCapture feedback_capture(){
  require(bool(api.feedback_capture),"Firmware feedback capture interface unavailable");
  auto c=api.feedback_capture(gpu,true);binding(c);complete(c);return c;
 }
 PowerWeightCapture sample(bool registry){try{return capture(registry);}catch(const VoltageEquationEvidenceError& e){unavailable(e.kind,e.what());throw;}catch(const std::exception& e){unavailable(Availability::invalid,e.what());throw;}}
 bool same_read(const PowerWeightCapture& a,const PowerWeightCapture& b){return same_target(a.target,b.target)&&same_layout(a.layout,b.layout)&&a.image_availability==Availability::available&&b.image_availability==Availability::available&&a.info_availability==Availability::available&&b.info_availability==Availability::available&&a.image==b.image&&a.info==b.info;}
 void unavailable(Availability kind,const std::string& message){data.image_stale=data.image.ok;data.info_stale=data.report.policies_available;data.image_availability=data.info_availability=kind;data.image_message=data.info_message=message;for(auto& r:data.rows){r.stale=r.weight_raw.has_value();r.eligible_for_preview=false;r.availability=kind;r.message=message;}data.message=message;cancel_preview();++data.revision;}
 void publish(const PowerWeightCapture& c,bool registry){
  if(data.preview&&data.preview->state&&!same_read(data.preview->state->original,c))cancel_preview();
  data.image_availability=c.image_availability;data.info_availability=c.info_availability;data.image_message=c.image_message;data.info_message=c.info_message;
  if(c.image_availability==Availability::available){auto image=inspect_power_weight_image(c.image,c.identity.device_id);if(image.ok){data.image=std::move(image);data.image_stale=false;}else{data.image_availability=Availability::invalid;data.image_message=image.message;data.image_stale=data.image.ok;}}
  else data.image_stale=data.image.ok;
  if(c.info_availability==Availability::available){auto report=decode_power_relationships(c.layout,c.info);if(report.policies_available){data.report=std::move(report);data.info_stale=false;}else{data.info_availability=Availability::invalid;data.info_message=report.reason;data.info_stale=data.report.policies_available;}}
  else data.info_stale=data.report.policies_available;
  if(registry){data.registry_availability=c.registry_availability;data.registry_message=c.registry_message;data.registry_stale=c.registry_availability!=Availability::available&&registry_known;if(c.registry_availability==Availability::available&&c.registry)registry_known=true;}
  if(data.info_availability==Availability::available){std::vector<PowerWeightRow> rows;for(const auto& record:data.report.relationships){PowerWeightRow row;row.index=record.index;row.type=record.type;row.target=record.target;row.weight_raw=record.weight_raw;row.target_metadata=record.target_metadata;
    row.availability=record.weight_raw&&record.target_metadata?Availability::available:Availability::unsupported;row.message=record.target_reason;
    if(data.image_availability==Availability::available&&record.weight_raw){auto plan=plan_power_relationship_weights(c.image,c.identity,c.layout,c.info,{{record.index,double(*record.weight_raw)/4096.0,record.weight_raw}});row.eligible_for_preview=plan.ok;if(!plan.ok)row.message=plan.message;}
    else if(data.image_availability!=Availability::available)row.message=data.image_message.empty()?"Current image unavailable for weight preview":data.image_message;
    rows.push_back(std::move(row));}data.rows=std::move(rows);
  }else for(auto& row:data.rows){row.stale=row.weight_raw.has_value();row.eligible_for_preview=false;row.availability=data.info_availability;row.message=data.info_message;}
  if (data.info_availability != Availability::available) data.message="Relationship read unavailable: "+data.info_message;
  else if (!data.report.available) data.message=data.report.reason;
  else data.message="Relationship inspection only; Preview does not write registry or activate weights";
  ++data.revision;
 }
 void complete(const PowerWeightCapture& c){require(!text(opened.uuid).empty(),"Preview requires the current adapter UUID");require(c.image_availability==Availability::available&&c.info_availability==Availability::available&&c.registry_availability==Availability::available&&c.registry.has_value()&&c.windows.has_value(),"Complete image, INFO and registry evidence required for Preview");require(c.windows->slot==text(c.target.slot)&&!c.windows->instance_id.empty()&&!c.windows->driver_key.empty()&&c.windows->instance_id.find('\0')==std::string::npos&&c.windows->driver_key.find('\0')==std::string::npos,"Preview Windows target incomplete");registry_map(*c.registry);}
};
PowerWeightsService::PowerWeightsService(PowerWeightsApi api,dc_gpu* gpu,const dc_gpu_identity& id):impl_(std::make_unique<Impl>(std::move(api),gpu,id)){}
PowerWeightsService::~PowerWeightsService()=default;
PowerWeightsResult verify_board_ceiling_cycle(const BoardCeilingReadback& before,
 const BoardCeilingReadback& active,const BoardCeilingReadback& restored,const MaxwellPowerEdit& edit,
 const std::string& reviewed_active_sha256){
 const auto binding=[](const BoardCeilingReadback& sample){
  return std::tie(sample.slot,sample.uuid,sample.driver,sample.vbios,sample.device_id,sample.subsystem_id,
                  sample.architecture,sample.policy,sample.type,sample.channel,sample.minimum_mw,sample.rated_mw,
                  sample.legacy_info_nvml_request);
 };
 if(before.slot.empty()||before.uuid.empty()||before.driver.empty()||before.vbios.empty()||
    binding(before)!=binding(active)||binding(before)!=binding(restored))
  return {false,"Board policy or adapter identity changed"};
 if(edit.policy!=before.policy||edit.expected_max_mw!=before.maximum_mw||
    edit.requested_max_mw!=active.maximum_mw||before.maximum_mw!=restored.maximum_mw||
    before.maximum_mw==active.maximum_mw)
  return {false,"Recorded board maxima differ from the reviewed change and restoration"};
 if(before.requested_mw!=active.requested_mw||before.requested_mw!=restored.requested_mw)
  return {false,"Requested board power changed during the cycle"};
 const auto valid_digest=[](const std::string& digest){
  return digest.size()==64 && digest.find_first_not_of("0123456789abcdef")==std::string::npos;
 };
 if(!valid_digest(before.image_sha256)||!valid_digest(reviewed_active_sha256)||
    active.image_sha256!=reviewed_active_sha256||
    before.image_sha256==active.image_sha256||before.image_sha256!=restored.image_sha256)
  return {false,"Running firmware image change or restoration unconfirmed"};
 return {true,"Board maximum changed and restored with unchanged requested power"};
}
const PowerWeightsData& PowerWeightsService::state()const{return impl_->data;}
const PowerWeightsData& PowerWeightsService::read(){auto& p=*impl_;try{auto current=p.capture(false);p.publish(current,false);}catch(const VoltageEquationEvidenceError& e){p.unavailable(e.kind,e.what());}catch(const std::exception& e){p.unavailable(Availability::invalid,e.what());}return p.data;}
const PowerWeightsData& PowerWeightsService::read_maxwell_power(){auto& p=*impl_;p.cancel_preview();p.data.maxwell_current.reset();p.data.maxwell_power=false;
 p.data.board_ceiling_available=false;p.data.board_ceiling_draft.reset();p.data.board_ceiling_readback.reset();
 try {auto current=p.firmware_capture(false);
  if(current.identity.architecture!=3){
   if(current.image_availability!=Availability::available)fail(current.image_message,current.image_availability);
   require(bool(p.api.board_ceiling_evidence),"Board role and NVML constraint interfaces unavailable");
   const auto image=inspect_power_weight_image(current.image,current.identity.device_id);
   require(image.ok,image.message.c_str());
   const auto evidence=p.api.board_ceiling_evidence(p.gpu);
   const auto& id=evidence.adapter;
   const auto& captured=current.adapter;
   require(id.size==sizeof(id)&&id.nvapi_ok&&id.nvapi_selected&&id.nvml_ok&&id.nvml_selected&&id.nvml_has_devid&&
           captured.nvml_ok&&captured.nvml_selected&&captured.nvml_has_devid&&text(id.pairing_error).empty()&&
           text(id.slot)==current.identity.slot&&text(id.nvapi_slot)==text(id.slot)&&text(id.nvml_slot)==text(id.slot)&&
           text(captured.nvml_slot)==text(id.slot)&&text(captured.nvapi_slot)==text(id.slot)&&
           id.nvapi_handle==current.target.handle&&id.nvapi_devid==current.target.device_id&&id.nvml_devid==id.nvapi_devid&&
           id.nvapi_subsys==current.target.subsystem_id&&id.nvml_subsys==id.nvapi_subsys&&
           captured.nvml_devid==id.nvml_devid&&captured.nvml_subsys==id.nvml_subsys&&
           !text(id.uuid).empty()&&text(id.uuid)==text(captured.uuid)&&!text(id.driver).empty()&&
           text(id.driver)==text(captured.driver)&&!text(id.vbios).empty()&&text(id.vbios)==text(captured.vbios),
           "Board role and firmware adapter identities differ");
   const auto& role=evidence.role;
   const auto& legacy=evidence.legacy_info;
   const auto index=legacy?legacy->policy:role.native_index;
   require(index<32&&index<image.policies.size(),"Board selector exceeds running firmware table");
   if(!legacy)require(role.size==sizeof(role)&&role.schema==1&&role.stable_reads==2&&role.semantic_role==1&&
           role.client==0xfe&&text(role.units)=="mW"&&text(role.slot)==current.identity.slot&&
           role.architecture==current.identity.architecture&&role.device_id==current.identity.device_id&&
           role.subsystem_id==current.identity.subsystem_id&&role.native_index<32&&role.native_index<image.policies.size(),
           "Board role or native policy identity unavailable");
   const auto& firmware_row=image.policies[index];
   const auto& policy=firmware_row.metadata;
   const auto total_graphics=std::find_if(image.policies.begin(),image.policies.end(),[](const auto& row){
    return std::find(row.header_roles.begin(),row.header_roles.end(),"Total graphics power")!=row.header_roles.end();
   });
   require(total_graphics==image.policies.end()?!legacy:total_graphics->index==index,
           "Firmware total graphics power selector differs from the live board role");
   const dc_policy_row* board=nullptr;
   for(const auto& row:evidence.policies){
    if(!row.board&&row.policy!=role.native_index)continue;
    require(!board&&row.board&&row.policy==role.native_index,"Live board policy identity is ambiguous");
    board=&row;
   }
   require(policy&&policy->policy==index&&policy->unit==0&&policy->minimum>0&&
           policy->minimum<=policy->default_value&&policy->default_value<=policy->maximum&&policy->maximum<=INT32_MAX&&
           policy->minimum==evidence.nvml_min_mw&&policy->maximum==evidence.nvml_max_mw,
           "Firmware board row and NVML constraints disagree");
   if(legacy){
    // The typed legacy INFO decoder accepts only the occupied mW row with type/channel zero.
    require(legacy->size==sizeof(*legacy)&&evidence.policies.empty()&&firmware_row.bios_type==1&&
            firmware_row.maximum_offset&&policy->type==0&&policy->channel==0&&
            legacy->minimum_mw==policy->minimum&&legacy->rated_mw==policy->default_value&&
            legacy->maximum_mw==policy->maximum,"Legacy board INFO differs from selected firmware definition");
   }else require(board&&board->size==sizeof(*board)&&board->consistent&&board->unit==0&&policy->type==board->type&&
           policy->channel==board->channel&&policy->minimum==board->minimum&&
           policy->default_value==board->default_value&&policy->maximum==board->maximum&&
           policy->minimum==role.minimum_mw&&policy->default_value==role.rated_mw&&policy->maximum==role.maximum_mw,
           "Firmware policy, board role and NVML constraints disagree");
   p.data.maxwell_current=MaxwellPowerEdit{policy->policy,policy->maximum,policy->maximum};
   p.data.maxwell_min_mw=policy->minimum;p.data.maxwell_rated_mw=policy->default_value;
   p.data.maxwell_max_request_mw=INT32_MAX;
   p.data.board_ceiling_available=true;p.data.image_stale=false;p.data.image_availability=Availability::available;
   p.board_ceiling_image_hash=hash(current.image);
   p.data.message=legacy?"Board ceiling confirmed by firmware, legacy driver INFO and NVML constraints":
                         "Board ceiling confirmed by firmware, driver role and NVML constraints";
   if(evidence.nvml_limit_mw&&(legacy||board->requested==*evidence.nvml_limit_mw)&&
      *evidence.nvml_limit_mw>=policy->minimum&&*evidence.nvml_limit_mw<=policy->maximum){
    p.data.board_ceiling_readback=BoardCeilingReadback{text(id.slot),text(id.uuid),text(id.driver),text(id.vbios),
     p.board_ceiling_image_hash,id.nvapi_devid,id.nvapi_subsys,current.identity.architecture,index,policy->type,
     policy->channel,policy->minimum,policy->default_value,policy->maximum,*evidence.nvml_limit_mw,bool(legacy)};
    p.data.message+="; requested power "+std::to_string(*evidence.nvml_limit_mw)+
                    (legacy?" mW reported by NVML":" mW confirmed by policy and NVML");
   }else p.data.message+="; requested power unverified";
   ++p.data.revision;return p.data;
  }
  require(current.image_availability==Availability::available,current.image_message.c_str());
  auto image=inspect_maxwell_power_table(current.image,current.identity.architecture,current.identity.device_id);
  require(image.ok,image.message.c_str());require(image.rows.size()==1,"No unique class-1 board-power policy in this Maxwell image");
  const auto& row=image.rows.front();MaxwellPowerEdit edit{row.policy,row.max_mw,row.max_mw};
  auto chosen=plan_maxwell_power_table(current.image,current.identity.architecture,current.identity.device_id,edit);
  require(chosen.ok,chosen.message.c_str());
  p.data.image_stale=false;p.data.image_availability=Availability::available;
  p.data.image_message=current.image_message;p.data.maxwell_power=true;p.data.maxwell_current=edit;
  p.data.maxwell_min_mw=chosen.min_mw;p.data.maxwell_rated_mw=chosen.rated_mw;
  p.data.maxwell_max_request_mw=static_cast<uint32_t>(std::min<uint64_t>(UINT32_MAX,uint64_t(chosen.before_max_mw)*110/100));
  p.data.message="Experimental Maxwell power-table maximum read from the selected GPU; effect is unverified";
 }catch(const VoltageEquationEvidenceError& e){p.data.image_availability=e.kind;p.data.message=e.what();}
  catch(const std::exception& e){p.data.image_availability=Availability::invalid;p.data.message=e.what();}
 ++p.data.revision;return p.data;}
PowerWeightsPreview PowerWeightsService::preview(const std::vector<PowerWeightRequest>& requests){auto& p=*impl_;PowerWeightsPreview out;p.cancel_preview();try{auto current=p.sample(true);p.publish(current,true);p.complete(current);auto plan=plan_power_relationship_weights(current.image,current.identity,current.layout,current.info,requests);require(plan.ok,plan.message.c_str());
  auto state=std::make_shared<PowerWeightsPreview::State>();state->session=p.session;state->original=current;state->plan=plan;state->no_change=plan.patches.empty();
  if(state->no_change)state->registry={*current.registry,current.image};else{std::vector<PowerWeightRegistryPatch> patches;for(const auto& patch:plan.patches)patches.push_back({patch.offset,patch.before,patch.after});const auto image=inspect_power_weight_image(current.image);state->registry=project_power_weight_registry(*current.registry,current.image,image.selector_version,image.selector_oem,patches);}
  require(plan.expected_image&&state->registry.expected_image==*plan.expected_image,"Projected registry image differs from selected weight plan");out.no_change=state->no_change;out.selected=plan.selected;out.windows=*current.windows;out.image_sha256=hash(current.image);out.expected_image_sha256=hash(state->registry.expected_image);
  const auto originals=registry_map(*current.registry);for(const auto& value:state->registry.after){auto folded=value.name;for(auto& c:folded)c=static_cast<wchar_t>(std::towlower(c));if(!originals.count(folded))out.registry_added.push_back(value);}
  out.state=std::move(state);out.ok=true;out.message=out.no_change?"Selected weights already match; no registry changes":"Selected exact weight spans and registry additions previewed; no writes or activation";
 }catch(const std::exception& e){out.message=e.what();}p.data.preview=std::make_shared<const PowerWeightsPreview>(out);p.data.message=out.message;++p.data.revision;return out;}
PowerWeightsPreview PowerWeightsService::preview_firmware_feedback(const FirmwareFeedbackEdit& edit){
 auto& p=*impl_;PowerWeightsPreview out;p.cancel_preview();out.feedback_edit=edit;
 try{
  const auto current=p.feedback_capture();
  const auto receipt=make_feedback_receipt(current,edit);
  auto derived=derive_weight_receipt(receipt);
  auto state=std::make_shared<PowerWeightsPreview::State>();
  state->session=p.session;state->original=current;state->plan=std::move(derived.plan);
  out.image_sha256=hash(current.image);out.expected_image_sha256=hash(*state->plan.expected_image);out.windows=*current.windows;
  const auto before=registry_map(*current.registry);
  for(const auto& value:derived.after){
   auto name=value.name;for(auto& c:name)c=static_cast<wchar_t>(std::towlower(c));
   if(!before.count(name))out.registry_added.push_back(value);
  }
  out.state=std::move(state);out.ok=true;out.message="Firmware feedback default previewed; activation requires a selected-GPU refresh";
 }catch(const std::exception& e){out.message=e.what();}
 p.data.preview=std::make_shared<const PowerWeightsPreview>(out);p.data.message=out.message;++p.data.revision;
 return out;
}
PowerWeightsPreview PowerWeightsService::preview_maxwell_power(const MaxwellPowerEdit& edit){auto& p=*impl_;PowerWeightsPreview out;p.cancel_preview();
 const bool bound=p.data.board_ceiling_available;
 if(bound){
  const auto reviewed_hash=p.board_ceiling_image_hash;
  read_maxwell_power();
  const auto& selected=p.data.maxwell_current;
  if(!p.data.board_ceiling_available)out.message=p.data.message;
  else if(reviewed_hash!=p.board_ceiling_image_hash||!selected||selected->policy!=edit.policy||selected->expected_max_mw!=edit.expected_max_mw)
   out.message="Board policy or current maximum differs from the selected draft";
  else if(edit.requested_max_mw<p.data.maxwell_rated_mw||edit.requested_max_mw>p.data.maxwell_max_request_mw)
   out.message="Requested maximum is outside the board ceiling draft range";
  else {
   p.data.board_ceiling_draft=edit;out.ok=true;out.no_change=edit.expected_max_mw==edit.requested_max_mw;
   out.message="Board ceiling draft validated in memory";
  }
  if(!out.ok||!p.data.board_ceiling_readback){p.data.message=out.message;++p.data.revision;return out;}
 }
 try {out.ok=false;require(bound||p.data.maxwell_power,"Read the board ceiling before previewing a maximum");auto current=p.firmware_capture(true);
  if(bound)current.board_ceiling=p.data.board_ceiling_readback;
  require(current.image_availability==Availability::available&&current.registry_availability==Availability::available&&
          current.registry&&current.windows,"Selected GPU image or registry snapshot unavailable");
  require(current.image.size()>=2&&current.image[0]==0x55&&current.image[1]==0xaa,
          "Live override offsets require an unwrapped ROM image; this capture is inspection-only");
  require(current.windows->slot==current.identity.slot,"Firmware registry target differs from selected GPU");
  auto plan=bound?plan_bound_board_ceiling(current.image,*current.board_ceiling,edit):
      plan_maxwell_power_table(current.image,current.identity.architecture,current.identity.device_id,edit);
  require(plan.ok,plan.message.c_str());
  auto state=std::make_shared<PowerWeightsPreview::State>();state->session=p.session;state->original=current;
  state->maxwell_plan=plan;state->no_change=plan.patches.empty();
  if(state->no_change)state->registry={*current.registry,current.image};
  else state->registry=project_power_weight_registry(*current.registry,current.image,plan.selector_version,plan.selector_oem,plan.patches);
  require(state->registry.expected_image==plan.expected_image,"Projected firmware image differs from the bounded power plan");
  out.no_change=state->no_change;out.maxwell_edit=edit;out.windows=*current.windows;
  out.image_sha256=hash(current.image);out.expected_image_sha256=hash(plan.expected_image);
  const auto originals=registry_map(*current.registry);for(const auto& value:state->registry.after){auto folded=value.name;for(auto& c:folded)c=static_cast<wchar_t>(std::towlower(c));if(!originals.count(folded))out.registry_added.push_back(value);}
  out.state=std::move(state);out.ok=true;out.message=out.no_change?"Power-table maximum already matches":"Experimental maximum and exact image delta previewed; driver behavior remains unverified";
 }catch(const std::exception& e){out.message=e.what();}
 p.data.preview=std::make_shared<const PowerWeightsPreview>(out);p.data.message=out.message;++p.data.revision;return out;}
PowerWeightsResult PowerWeightsService::validate_preview(const PowerWeightsPreview& preview){auto& p=*impl_;const auto retained_state=preview.state;PowerWeightsResult result;try{require(retained_state&&retained_state->session==p.session&&retained_state->valid,"Preview is invalid or belongs to another service generation");const auto& saved=*retained_state;
 auto current=preview.feedback_edit?p.feedback_capture():saved.maxwell_plan?p.firmware_capture(true):p.sample(true);
 if(preview.feedback_edit)require(saved.original.feedback_control==current.feedback_control &&
    text(saved.original.adapter.driver)==text(current.adapter.driver) && text(saved.original.adapter.vbios)==text(current.adapter.vbios),
    "Firmware feedback driver identity or ordinary request changed since Preview");
 if(!saved.maxwell_plan){p.publish(current,true);p.complete(current);}
 require(saved.valid&&(saved.maxwell_plan ? same_target(saved.original.target,current.target) : p.same_read(saved.original,current))&&
         same_windows(saved.original.windows,current.windows)&&same_registry(saved.original.registry,current.registry),
         "Preview evidence changed; create a fresh Preview");
 if(saved.maxwell_plan)require(current.image_availability==Availability::available&&saved.original.image==current.image,"Power image or adapter changed since Preview");
 if(saved.original.board_ceiling){
  PowerWeightsService reader(p.api,p.gpu,p.opened);
  const auto observed=reader.read_maxwell_power().board_ceiling_readback;
  const auto& baseline=*saved.original.board_ceiling;
  require(observed&&matches_board_ceiling(*observed,baseline,baseline.maximum_mw,baseline.image_sha256),
          "Board policy, request or constraints changed since Preview");
 }
 result.ok=true;result.message=saved.maxwell_plan?"Selected GPU, complete image and registry still match Preview":"Original target, complete image, INFO and registry still match Preview; no activation performed";
 }catch(const std::exception& e){if(retained_state&&retained_state->session==p.session)retained_state->valid=false;p.cancel_preview();result.message=e.what();}p.data.message=result.message;++p.data.revision;return result;}
PowerWeightsResult PowerWeightsService::inspect_receipt(const std::string& id){auto& p=*impl_;PowerWeightsResult result;try{
 require(bool(p.api.discover_receipt),"Weight recovery store unavailable");
 const auto found=id.empty()?p.api.discover_receipt(text(p.opened.slot),text(p.opened.uuid)):
  (require(bool(p.api.read_receipt),"Weight receipt history unavailable"),std::optional<PowerWeightReceipt>{p.api.read_receipt(id)});
 if(found)require(found->identity.slot==text(p.opened.slot)&&found->uuid==text(p.opened.uuid),"Saved weight receipt belongs to another adapter");
 p.data.receipt=found?std::make_shared<const PowerWeightReceipt>(*found):nullptr;
 p.data.receipt_from_active_pointer=id.empty()&&found.has_value();
 result.ok=true;result.message=found?found->phase+": "+found->message:"No saved relationship override for this adapter";
 }catch(const std::exception& e){p.data.receipt.reset();result.message=e.what();}
 p.data.receipt_message=result.message;++p.data.revision;return result;}
PowerWeightsResult PowerWeightsService::prepare_activation(const FirmwareFeedbackEdit* feedback,const std::string& expected_image_sha256){auto& p=*impl_;PowerWeightsResult result;try{
 require(bool(p.api.create_receipt)&&bool(p.api.discover_receipt),"Durable weight recovery store unavailable");
 require(p.data.preview&&p.data.preview->ok&&p.data.preview->state&&!p.data.preview->state->no_change,"Create a changed weight Preview first");
 const auto preview=p.data.preview;
 require(bool(preview->feedback_edit)==bool(feedback),"Selected preview belongs to another firmware operation");
 if(feedback){const auto& edit=*preview->feedback_edit;
  require(edit.policy==feedback->policy && edit.expected_raw==feedback->expected_raw &&
          edit.requested_raw==feedback->requested_raw && edit.lower==feedback->lower && expected_image_sha256==preview->expected_image_sha256,
          "Selected feedback default or expected image differs from the reviewed feedback preview");
 }
 const auto verified=validate_preview(*preview);require(verified.ok,verified.message.c_str());
 require(!p.api.discover_receipt(text(p.opened.slot),text(p.opened.uuid)),"A saved override exists; inspect, verify or remove it first");
 const auto& original=preview->state->original;
 PowerWeightReceipt receipt;
  if(preview->feedback_edit)receipt=make_feedback_receipt(original,*preview->feedback_edit);
 else if(preview->state->maxwell_plan){require(preview->maxwell_edit.has_value(),"Maxwell power Preview lost its selected edit");receipt=make_maxwell_power_receipt(original,*preview->maxwell_edit);}
 else {std::vector<PowerWeightRequest> requests;
  for(const auto& row:preview->state->plan.selected)requests.push_back({row.index,row.after_raw/4096.0,row.before_raw});
  receipt=make_weight_receipt(original,requests);}
 p.api.create_receipt(receipt);
 p.data.receipt=std::make_shared<const PowerWeightReceipt>(std::move(receipt));p.cancel_preview();
 result.ok=true;result.message="Recovery record saved; ready for explicit activation and driver refresh";
 }catch(const std::exception& e){result.message=e.what();}
 p.data.receipt_message=p.data.message=result.message;++p.data.revision;return result;}
}
