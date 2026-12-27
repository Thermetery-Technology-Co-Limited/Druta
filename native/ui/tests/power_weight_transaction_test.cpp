// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "power_weight_transaction.h"
#include "maxwell_power_receipt_fixture.h"
#define main unused_weight_transaction_service_fixture_main
#include "power_weights_service_test.cpp"
#undef main
namespace {
struct TransactionFake {
 WeightFake weights;std::optional<PowerWeightReceipt> durable;bool active=false,offline=false;
 unsigned persists=0,writes=0,restarts=0,verifies=0;int fail_persist=0,fail_write=0;
 PowerWeightBoundaryResult restart_status{true,false,false,false,false,"refreshed"},verify_status{true,false,false,false,false,"verified"};
 explicit TransactionFake(bool alternate=false):weights(alternate){weights.current.registry=PowerWeightRegistrySnapshot{{L"EnableGpuFirmware",4,{0x11,0,0,0}}};}
 PowerWeightReceipt receipt(){return make_weight_receipt(weights.current,{{0,1.25,4096},{31,0,6144}});}
 PowerWeightTransactionApi api(){PowerWeightTransactionApi a;
  a.capture=[this](dc_gpu* gpu,bool registry){if(offline)throw VoltageEquationEvidenceError("Driver unavailable",VoltagePolicyAvailability::unsupported);auto c=weights.api().capture(gpu,registry);c.target.handle+=weights.reads;c.adapter.nvapi_handle=c.target.handle;return c;};
  a.recovery_registry=[this](const PowerWeightReceipt&){return PowerWeightRegistryRecovery{*weights.current.windows,*weights.current.registry};};
  a.persist=[this](const PowerWeightReceipt& r,bool create){++persists;if(static_cast<int>(persists)==fail_persist)throw std::runtime_error("Journal write failed");if(create){weight_check(!active||durable->id==r.id,"Create may only publish current selected receipt");active=true;}else weight_check(active&&durable&&durable->id==r.id,"Progress requires matching active receipt");durable=decode_weight_receipt(encode_weight_receipt(r));};
  a.clear_active=[this](const PowerWeightReceipt& r){weight_check(durable&&durable->id==r.id&&durable->phase=="removed"&&!durable->uncertain,"Clear only after durable original verification");active=false;return true;};
  a.write=[this](const VoltageScaffoldWindowsTarget& t,const PowerWeightRegistrySnapshot& expected,const PowerWeightRegistrySnapshot& desired,const std::function<bool(const std::wstring&,std::string&)>& journal){PowerWeightRegistryWriteApi writer;
   writer.read=[this](const std::wstring&){return *weights.current.registry;};writer.write=[this](const std::wstring&,const std::wstring& name,const std::optional<PowerWeightRegistryValue>& value,std::string& error){weight_check(active&&durable&&std::find(durable->issued_names.begin(),durable->issued_names.end(),name)!=durable->issued_names.end(),"Durable cumulative issued-name journal precedes every effect");++writes;auto& current=*weights.current.registry;auto found=std::find_if(current.begin(),current.end(),[&](const auto& v){return v.name==name;});if(value){if(found==current.end())current.push_back(*value);else *found=*value;}else if(found!=current.end())current.erase(found);if(static_cast<int>(writes)==fail_write){error="Accepted registry effect reported failure";return false;}return true;};return write_power_weight_registry(t,expected,desired,journal,writer);};
  a.restart=[this](const VoltageScaffoldWindowsTarget& target){weight_check(durable&&durable->refresh_requested&&durable->uncertain&&durable->windows.instance_id==target.instance_id,"Refresh intent persisted before selected refresh");++restarts;if(restart_status.ok&&!restart_status.reboot_required&&!restart_status.timed_out&&!restart_status.cleanup_pending&&!restart_status.uncertain){const auto derived=derive_weight_receipt(*durable);weights.current.image=durable->restoring?durable->image:*derived.plan.expected_image;weights.current.info=durable->restoring?durable->info:*derived.plan.expected_info;offline=false;}return restart_status;};
  a.fresh_verify=[this](const PowerWeightReceipt& r,bool original){++verifies;if(!verify_status.ok||verify_status.reboot_required||verify_status.timed_out||verify_status.cleanup_pending||verify_status.uncertain)return verify_status;const auto derived=derive_weight_receipt(r);const auto checked=verify_power_relationship_weights(derived.plan,weights.current.identity,weights.current.layout,weights.current.info,&weights.current.image,original);return PowerWeightBoundaryResult{checked.ok,false,false,false,false,checked.message};};return a;
 }
};
struct MaxwellTransactionFake {
 PowerWeightCapture current=test::maxwell_power_receipt_capture();
 std::optional<PowerWeightReceipt> durable;
 bool active=false,offline=false,tamper_during_write=false,tamper_after_refresh=false;
 unsigned persists=0,writes=0,restarts=0,verifies=0;
 int fail_persist=0,fail_write=0;
 PowerWeightReceipt receipt(uint32_t maximum=350000) {
  return make_maxwell_power_receipt(current,{5,330000,maximum});
 }
 PowerWeightTransactionApi api() {
  PowerWeightTransactionApi out;
  out.capture=[this](dc_gpu*,bool registry) {
   weight_check(registry,"Maxwell transaction captures the selected registry with the ROM");
   if(offline)throw VoltageEquationEvidenceError("Selected GPU temporarily unavailable",VoltagePolicyAvailability::transient);
   return current;
  };
  out.recovery_registry=[this](const PowerWeightReceipt&) {
   return PowerWeightRegistryRecovery{*current.windows,*current.registry};
  };
  out.persist=[this](const PowerWeightReceipt& r,bool create) {
   ++persists;
   if(static_cast<int>(persists)==fail_persist)throw std::runtime_error("Maxwell journal unavailable");
   if(create){weight_check(!active,"Maxwell create requires a free active slot");active=true;}
   else weight_check(active&&durable&&durable->id==r.id,"Maxwell progress belongs to its active receipt");
   durable=decode_weight_receipt(encode_weight_receipt(r));
  };
  out.clear_active=[this](const PowerWeightReceipt& r) {
   weight_check(active&&durable&&durable->id==r.id&&durable->phase=="removed"&&!durable->uncertain,
                "Maxwell pointer clears after durable original proof");
   active=false;return true;
  };
  out.write=[this](const VoltageScaffoldWindowsTarget& target,const PowerWeightRegistrySnapshot& expected,
                   const PowerWeightRegistrySnapshot& desired,
                   const std::function<bool(const std::wstring&,std::string&)>& journal) {
   PowerWeightRegistryWriteApi writer;
   writer.read=[this](const std::wstring&){return *current.registry;};
   writer.write=[this](const std::wstring&,const std::wstring& name,
                       const std::optional<PowerWeightRegistryValue>& value,std::string& error) {
    weight_check(active&&durable&&
                 std::find(durable->issued_names.begin(),durable->issued_names.end(),name)!=durable->issued_names.end(),
                 "Maxwell issued-name journal is durable before each registry effect");
    ++writes;
    auto& values=*current.registry;
    auto found=std::find_if(values.begin(),values.end(),[&](const auto& row){return row.name==name;});
    if(value){if(found==values.end())values.push_back(*value);else *found=*value;}
    else if(found!=values.end())values.erase(found);
    if(tamper_during_write)current.image[0x250]^=1;
    if(static_cast<int>(writes)==fail_write){error="Accepted Maxwell registry effect reported failure";return false;}
    return true;
   };
   return write_power_weight_registry(target,expected,desired,journal,writer);
  };
  out.restart=[this](const VoltageScaffoldWindowsTarget& target) {
   weight_check(active&&durable&&durable->refresh_requested&&durable->uncertain&&
                target.instance_id==durable->windows.instance_id,
                "Selected Maxwell refresh follows a durable intent");
   ++restarts;
   const auto plan=derive_weight_receipt(*durable);
   current.image=durable->restoring?durable->image:plan.maxwell_plan.expected_image;
   if(tamper_after_refresh)current.image[0x250]^=1;
   offline=false;
   return PowerWeightBoundaryResult{true,false,false,false,false,"selected GPU refreshed"};
  };
  out.fresh_verify=[this](const PowerWeightReceipt& r,bool original) {
   ++verifies;
   const auto plan=derive_weight_receipt(r);
   const bool image=current.image==(original?r.image:plan.maxwell_plan.expected_image);
   const bool registry=power_weight_verify_registry(r,*current.registry,original);
   return PowerWeightBoundaryResult{image&&registry,false,false,false,false,
                                    image&&registry?"complete image and registry verified":"complete image or registry differs"};
  };
  return out;
 }
};

void maxwell_transaction_tests() {
 {
  MaxwellTransactionFake fake;
  const auto saved=fake.receipt();
  PowerWeightTransaction transaction(fake.api(),nullptr,fake.current.adapter);
  const auto applied=transaction.run(PowerWeightOperation::apply,saved);
  if(!applied.ok)std::fprintf(stderr,"Maxwell Apply: %s\n",applied.message.c_str());
  weight_check(applied.ok&&applied.receipt->is_maxwell_power()&&applied.receipt->phase=="active"&&
               fake.active&&fake.writes==1&&fake.restarts==1&&fake.verifies==1&&
               fake.current.image==derive_weight_receipt(saved).maxwell_plan.expected_image,
               "One Maxwell maximum activates after owned registry write, refresh and exact complete-image proof");
  fake.current.image[0x250]^=1;
  const auto writes=fake.writes,restarts=fake.restarts;
  const auto tampered=transaction.run(PowerWeightOperation::verify,*applied.receipt);
  weight_check(!tampered.ok&&tampered.recovery_required&&fake.writes==writes&&fake.restarts==restarts,
               "Unrelated byte tamper fails read-only complete-image verification and retains recovery");
  fake.current.image[0x250]^=1;
  const auto verified=transaction.run(PowerWeightOperation::verify,*tampered.receipt);
  weight_check(verified.ok&&verified.receipt->phase=="active"&&fake.writes==writes&&fake.restarts==restarts,
               "Verify can resume from an intact active Maxwell image without another write");
  fake.current.registry->push_back({L"vbios",4,{9}});
  const auto removed=transaction.run(PowerWeightOperation::remove,*verified.receipt);
  if(!removed.ok)std::fprintf(stderr,"Maxwell Remove: %s\n",removed.message.c_str());
  weight_check(removed.ok&&!fake.active&&fake.writes==2&&fake.restarts==2&&fake.verifies==4&&
               fake.current.image==saved.image&&fake.current.registry->size()==2&&
               fake.current.registry->back().name==L"vbios",
               "Maxwell removal restores the exact original image and only its owned registry name");
 }
 {
  MaxwellTransactionFake fake;
  const auto saved=fake.receipt(330000);
  PowerWeightTransaction transaction(fake.api(),nullptr,fake.current.adapter);
  const auto result=transaction.run(PowerWeightOperation::apply,saved);
  weight_check(result.ok&&result.no_change&&fake.persists==0&&fake.writes==0&&fake.restarts==0&&
               fake.verifies==0&&!fake.active,
               "Same-value Maxwell maximum creates no receipt, registry effect, refresh or verification child");
 }
 {
  MaxwellTransactionFake fake;
  const auto saved=fake.receipt();fake.current.image[0x250]^=1;
  PowerWeightTransaction transaction(fake.api(),nullptr,fake.current.adapter);
  const auto result=transaction.run(PowerWeightOperation::apply,saved);
  weight_check(!result.ok&&fake.persists==0&&fake.writes==0&&fake.restarts==0,
               "Stale Maxwell complete image refuses Apply before journal or registry mutation");
 }
 {
  MaxwellTransactionFake fake;
  const auto saved=fake.receipt();const auto opened=fake.current.adapter;fake.current.adapter.uuid[4]='X';
  PowerWeightTransaction transaction(fake.api(),nullptr,opened);
  const auto result=transaction.run(PowerWeightOperation::apply,saved);
  weight_check(!result.ok&&fake.persists==0&&fake.writes==0,
               "Changed selected Maxwell UUID refuses Apply before any effect");
 }
 {
  MaxwellTransactionFake fake;
  const auto saved=fake.receipt();fake.fail_persist=1;
  PowerWeightTransaction transaction(fake.api(),nullptr,fake.current.adapter);
  const auto result=transaction.run(PowerWeightOperation::apply,saved);
  weight_check(!result.ok&&result.recovery_required&&fake.writes==0&&fake.restarts==0,
               "Failed initial Maxwell journal prevents all effects");
 }
 {
  MaxwellTransactionFake fake;
  const auto saved=fake.receipt();fake.fail_write=1;
  PowerWeightTransaction transaction(fake.api(),nullptr,fake.current.adapter);
  const auto pending=transaction.run(PowerWeightOperation::apply,saved);
  weight_check(!pending.ok&&pending.may_have_changed&&pending.receipt->uncertain&&
               fake.durable&&fake.durable->issued_names.size()==1&&fake.restarts==0,
               "Accepted but failed Maxwell registry write leaves a durable owned-name recovery path");
  fake.offline=true;fake.fail_write=0;
  const auto removed=transaction.run(PowerWeightOperation::remove,*pending.receipt);
  weight_check(removed.ok&&!fake.active&&fake.current.image==saved.image&&fake.restarts==1,
               "Disconnected Maxwell removal uses bound registry recovery and exact original proof");
 }
 {
  MaxwellTransactionFake fake;
  const auto saved=fake.receipt();fake.tamper_during_write=true;
  PowerWeightTransaction transaction(fake.api(),nullptr,fake.current.adapter);
  const auto pending=transaction.run(PowerWeightOperation::apply,saved);
  weight_check(!pending.ok&&pending.recovery_required&&fake.writes==1&&fake.restarts==0,
               "Changed complete image during registry staging prevents the Maxwell refresh");
  fake.tamper_during_write=false;
  const auto removed=transaction.run(PowerWeightOperation::remove,*pending.receipt);
  weight_check(removed.ok&&!fake.active&&fake.current.image==saved.image,
               "Interrupted Maxwell staging can restore its owned registry name and original image");
 }
 {
  MaxwellTransactionFake fake;
  const auto saved=fake.receipt();fake.tamper_after_refresh=true;
  PowerWeightTransaction transaction(fake.api(),nullptr,fake.current.adapter);
  const auto pending=transaction.run(PowerWeightOperation::apply,saved);
  weight_check(!pending.ok&&pending.recovery_required&&pending.receipt->phase=="verifying"&&fake.active,
               "Fresh proof refuses a tampered post-refresh Maxwell image while keeping the recovery pointer");
  fake.tamper_after_refresh=false;
  const auto removed=transaction.run(PowerWeightOperation::remove,*pending.receipt);
  weight_check(removed.ok&&!fake.active&&fake.current.image==saved.image,
               "Removal can restore the original image after failed complete-image activation proof");
 }
}
void legacy_transaction_test(uint32_t architecture,uint8_t header,uint8_t stride,uint8_t relation_stride) {
 TransactionFake f(true);
 auto& capture=f.weights.current;
 capture.target.architecture=capture.identity.architecture=architecture;
 const auto original_value=capture.registry->front();
 auto& rom=capture.image;
 rom.resize(0x1000); // Use the fixture's legacy image, with no metadata directory.
 constexpr size_t table=0x400;
 const size_t target=table+header+3*stride, relationships=table+header+4*stride;
 weight_u32(rom,0x22c,table);
 rom[table]=0x30;rom[table+1]=header;rom[table+2]=stride;rom[table+3]=4;rom[table+8]=relation_stride;rom[table+9]=6;
 rom[target]=4;rom[target+1]=7;
 weight_u32(rom,target+2,1000);weight_u32(rom,target+6,63000);weight_u32(rom,target+10,74000);
 constexpr size_t index=5;
 rom[relationships+index*relation_stride]=1;rom[relationships+index*relation_stride+1]=3;
 weight_u16(rom,relationships+index*relation_stride+2,4096);

 capture.layout={0x20802618,5520,0x3c,0x84};
 auto& info=capture.info;
 info.assign(capture.layout.info_size,0);
 constexpr size_t target_info=0x3c+3*0x84, record_info=0x10c0+index*0x24;
 weight_u32(info,4,1u<<3);weight_u32(info,0x10bc,1u<<index);
 info[target_info]=0x30;info[target_info+4]=3;info[target_info+5]=7;
 weight_u32(info,target_info+8,1000);weight_u32(info,target_info+12,63000);weight_u32(info,target_info+16,74000);
 info[record_info+1]=3;weight_u16(info,record_info+4,4096);weight_u16(info,record_info+6,0xf123);
 const auto saved=make_weight_receipt(capture,{{index,4097.0/4096,4096}});
 const auto decoded=decode_weight_receipt(encode_weight_receipt(saved));
 PowerWeightTransaction transaction(f.api(),nullptr,capture.adapter);
 const auto activated=transaction.run(PowerWeightOperation::apply,decoded);
 weight_check(activated.ok&&f.writes==1&&f.restarts==1&&f.verifies==1&&f.active&&
              activated.receipt->phase=="active"&&info[record_info+4]==1&&info[record_info+6]==0x23,
              "Journaled legacy INFO applies through the exact selected weight and fresh verification");
 const auto removed=transaction.run(PowerWeightOperation::remove,*activated.receipt);
 weight_check(removed.ok&&removed.receipt->phase=="removed"&&f.writes==2&&f.restarts==2&&f.verifies==2&&
              !f.active&&rom==saved.image&&info==saved.info&&capture.registry->size()==1 &&
              capture.registry->front().name==original_value.name && capture.registry->front().type==original_value.type &&
              capture.registry->front().bytes==original_value.bytes,
              "Removing a legacy receipt restores the complete original image, INFO and managed registry");
}
void transaction_tests(){for(bool alternate:{false,true}){TransactionFake f(alternate);const auto saved=f.receipt();PowerWeightTransaction transaction(f.api(),reinterpret_cast<dc_gpu*>(1),f.weights.current.adapter);weight_check(f.persists==0&&f.weights.reads==0,"Transaction construction performs no I/O");const auto applied=transaction.run(PowerWeightOperation::apply,saved);if(!applied.ok)std::fprintf(stderr,"Apply: %s\n",applied.message.c_str());weight_check(applied.ok&&!applied.no_change&&f.writes==2&&f.restarts==1&&f.verifies==1&&f.active&&applied.receipt->phase=="active"&&!applied.receipt->uncertain,"Actual receipt/projector and narrow writer activate only after refresh plus complete proof");const auto removed=transaction.run(PowerWeightOperation::remove,*applied.receipt);if(!removed.ok)std::fprintf(stderr,"Remove: %s\n",removed.message.c_str());weight_check(removed.ok&&removed.receipt->restoring&&removed.receipt->phase=="removed"&&f.writes==4&&f.restarts==2&&f.verifies==2&&!f.active&&f.weights.current.image==saved.image&&f.weights.current.info==saved.info&&f.weights.current.registry->size()==1,"Three-way removal restores only owned names and verifies complete original image/INFO");}
 {TransactionFake f;auto saved=make_weight_receipt(f.weights.current,{{0,1,4096}});PowerWeightTransaction transaction(f.api(),nullptr,f.weights.current.adapter);auto result=transaction.run(PowerWeightOperation::apply,saved);weight_check(result.ok&&result.no_change&&f.persists==0&&f.writes==0&&f.restarts==0,"No-op Apply creates no receipt/effects/refresh");}
 {TransactionFake f;auto saved=f.receipt();f.weights.current.info[0x5000]^=1;PowerWeightTransaction transaction(f.api(),nullptr,f.weights.current.adapter);weight_check(!transaction.run(PowerWeightOperation::apply,saved).ok&&f.persists==0&&f.writes==0,"Stale original INFO refuses before journaling/effects");}
 {TransactionFake f;auto saved=f.receipt();f.fail_persist=1;PowerWeightTransaction transaction(f.api(),nullptr,f.weights.current.adapter);auto result=transaction.run(PowerWeightOperation::apply,saved);weight_check(!result.ok&&result.recovery_required&&f.writes==0&&f.restarts==0,"Failed initial journal prevents every effect and reports possible journal recovery");}
 {TransactionFake f;auto saved=f.receipt();f.fail_persist=4;PowerWeightTransaction transaction(f.api(),nullptr,f.weights.current.adapter);auto result=transaction.run(PowerWeightOperation::apply,saved);weight_check(!result.ok&&result.may_have_changed&&result.recovery_required&&f.writes==1&&f.restarts==0&&result.receipt->issued_names.size()==1,"Failed second before-effect journal retains only issued prefix");f.fail_persist=0;auto removed=transaction.run(PowerWeightOperation::remove,*result.receipt);weight_check(removed.ok&&f.writes==2&&!f.active,"Explicit recovery removes issued prefix without touching unissued names");}
 {TransactionFake f;auto saved=f.receipt();f.fail_write=1;PowerWeightTransaction transaction(f.api(),nullptr,f.weights.current.adapter);auto result=transaction.run(PowerWeightOperation::apply,saved);weight_check(!result.ok&&result.may_have_changed&&result.receipt->uncertain&&f.restarts==0,"Accepted-but-failed registry write retains discoverable uncertain receipt");f.fail_write=0;f.offline=true;auto removed=transaction.run(PowerWeightOperation::remove,*result.receipt);weight_check(removed.ok&&f.restarts==1&&!f.offline&&!f.active,"Disconnected removal uses independently bound registry recovery then fresh full original proof");}
 {TransactionFake f;auto saved=f.receipt();PowerWeightTransaction initial(f.api(),nullptr,f.weights.current.adapter);auto pending=initial.run(PowerWeightOperation::apply,saved);weight_check(pending.ok,"Recovery identity fixture activated");auto callbacks=f.api();auto capture=callbacks.capture;unsigned attempts=0;callbacks.capture=[&](dc_gpu* gpu,bool registry){if(!attempts++)throw VoltageEquationEvidenceError("First helper live capture transient",VoltagePolicyAvailability::transient);return capture(gpu,registry);};dc_gpu_identity absent{};PowerWeightTransaction recovering(callbacks,nullptr,absent);auto removed=recovering.run(PowerWeightOperation::remove,*pending.receipt);weight_check(removed.ok&&attempts>=2&&!f.active,"Removal with absent initial helper identity accepts later newly self-paired live capture after registry fallback");PowerWeightTransaction applying(f.api(),nullptr,absent);weight_check(!applying.run(PowerWeightOperation::apply,saved).ok,"Apply never relaxes absent opened identity");}
 {TransactionFake f;auto saved=f.receipt();f.restart_status={false,true,false,false,true,"Reboot required"};PowerWeightTransaction transaction(f.api(),nullptr,f.weights.current.adapter);auto result=transaction.run(PowerWeightOperation::apply,saved);weight_check(!result.ok&&result.reboot_required&&result.recovery_required&&result.receipt->phase=="refresh_pending"&&f.verifies==0,"Reboot requirement is not activation success");}
 {TransactionFake f;auto saved=f.receipt();f.verify_status={false,false,true,false,true,"Fresh process timed out"};PowerWeightTransaction transaction(f.api(),nullptr,f.weights.current.adapter);auto result=transaction.run(PowerWeightOperation::apply,saved);weight_check(!result.ok&&result.timed_out&&result.recovery_required&&result.receipt->phase=="verifying"&&f.active,"Fresh-process timeout retains staged recovery");f.verify_status={true,false,false,false,false,""};auto verified=transaction.run(PowerWeightOperation::verify,*result.receipt);weight_check(verified.ok&&verified.receipt->phase=="active"&&f.restarts==1,"Explicit Verify retries proof without registry write or refresh");f.restart_status={false,false,true,false,true,"Removal refresh timeout"};auto removed=transaction.run(PowerWeightOperation::remove,*verified.receipt);weight_check(!removed.ok&&removed.receipt->restoring&&removed.receipt->phase=="remove_refresh_pending","Failed removal preserves durable original verification direction");f.weights.current.image=saved.image;f.weights.current.info=saved.info;auto original=transaction.run(PowerWeightOperation::verify,*removed.receipt);weight_check(original.ok&&original.receipt->phase=="removed"&&!f.active,"Verify after removal failure uses original direction without message parsing");}
 {TransactionFake f;auto saved=f.receipt();PowerWeightTransaction transaction(f.api(),nullptr,f.weights.current.adapter);auto applied=transaction.run(PowerWeightOperation::apply,saved);f.weights.current.registry->back().bytes.back()^=1;const auto count=f.writes;auto removed=transaction.run(PowerWeightOperation::remove,*applied.receipt);weight_check(!removed.ok&&f.writes==count&&f.active,"Third-value owned-name conflict refuses removal without writes");}
 {TransactionFake f;auto saved=f.receipt();PowerWeightTransaction transaction(f.api(),nullptr,f.weights.current.adapter);auto applied=transaction.run(PowerWeightOperation::apply,saved);f.weights.current.registry->push_back({L"vbios",3,saved.image});const auto removed=transaction.run(PowerWeightOperation::remove,*applied.receipt);weight_check(removed.ok&&f.weights.current.registry->size()==2,"Removal preserves unrelated registry additions");}
 {TransactionFake f;auto saved=f.receipt();PowerWeightTransaction transaction(f.api(),nullptr,f.weights.current.adapter);f.weights.current.adapter.uuid[4]='X';auto result=transaction.run(PowerWeightOperation::apply,saved);weight_check(!result.ok&&f.writes==0&&f.persists==0,"Changed live UUID cannot use removal-only fallback during Apply");}
}
}
void feedback_transaction_checks(){
 TransactionFake f;f.weights.current=feedback_fixture();
 auto receipt=make_feedback_receipt(f.weights.current,{3,4608,4607,false});
 auto api=f.api();int calls=0;
 api.fresh_verify=[&](const PowerWeightReceipt& r,bool original){
  PowerWeightBoundaryResult proof;
  if(++calls==1){proof.retryable=true;proof.message="Driver initializing";return proof;}
  auto derived=derive_weight_receipt(r);
  proof.ok=matches_feedback_capture(r,derived,f.weights.current,original) &&
           power_weight_verify_registry(r,*f.weights.current.registry,original);
  proof.message="Firmware defaults and preserved CONTROL verified";return proof;
 };
 PowerWeightTransaction txn(api,nullptr,f.weights.current.adapter);
 auto applied=txn.run(PowerWeightOperation::apply,receipt);
 weight_check(applied.ok && calls==2 && f.active && f.restarts==1,
              "Firmware feedback apply survives a transient independent post-refresh capture");
 const auto writes=f.writes,restarts=f.restarts;
 f.weights.current.registry->push_back({L"romOverride01",3,{1,2,3,4}});
 auto refused=txn.run(PowerWeightOperation::remove,*applied.receipt);
 weight_check(!refused.ok && f.writes==writes && f.restarts==restarts && f.active,
              "Foreign managed registry edit blocks Undo before any write or refresh");
 f.weights.current.registry->pop_back();
 auto undone=txn.run(PowerWeightOperation::remove,*applied.receipt);
 weight_check(undone.ok && !f.active && f.restarts==2 && f.weights.current.image==receipt.image &&
              f.weights.current.info==receipt.info && f.weights.current.feedback_control==receipt.feedback_control,
              "Undo restores original ROM, INFO and all ordinary requests through the existing owned registry path");
}
// The records of these overrides and of the BIOS field editor share one numbering, in which the driver stops at a gap.
void single_writer_checks(){
 const std::string editor="an override of the BIOS fields and driver settings";
 const auto count=[](const PowerWeightRegistrySnapshot& values,const wchar_t* name){
  return std::count_if(values.begin(),values.end(),[&](const auto& v){return v.name==name;});
 };
 const auto record=[](const TransactionFake& f,const wchar_t* name){ // changes the last byte of the image
  const auto& image=f.weights.current.image;const auto last=static_cast<uint32_t>(image.size()-1);
  std::vector<uint8_t> bytes(5);
  for(unsigned i=0;i<4;++i)bytes.push_back(static_cast<uint8_t>(last>>(8*i)));
  bytes.push_back(1);bytes.push_back(image.back()^1);
  return PowerWeightRegistryValue{name,3,bytes};
 };
 {
  TransactionFake f;auto api=f.api();std::string other=editor;
  api.other_override=[&](const PowerWeightReceipt&){return other;};
  PowerWeightTransaction txn(api,nullptr,f.weights.current.adapter);
  const auto saved=f.receipt();
  const auto refused=txn.run(PowerWeightOperation::apply,saved);
  weight_check(!refused.ok && !refused.recovery_required && refused.message.find(editor)!=std::string::npos &&
               !f.active && !f.persists && !f.writes && !f.restarts,"Apply waits for the editor's override before any effect");
  other.clear();
  const auto applied=txn.run(PowerWeightOperation::apply,saved);
  weight_check(applied.ok,"Apply works once the editor's override is gone");

  // The editor's records came later. Removing ours first would switch them off.
  other=editor;
  auto& values=*f.weights.current.registry;
  values.push_back(record(f,L"romOverride02"));
  const auto both=values.size();
  const auto writes=f.writes,restarts=f.restarts;
  auto held=txn.run(PowerWeightOperation::remove,*applied.receipt);
  weight_check(!held.ok && held.message.find(editor)!=std::string::npos && held.message.find("Remove it first")!=std::string::npos &&
               f.writes==writes && f.restarts==restarts && values.size()==both && f.active,"The last written override goes first");
  weight_check(held.receipt->phase=="active" && !held.receipt->restoring && !held.receipt->uncertain,
               "A removal that waits leaves the override active");
  other.clear();
  held=txn.run(PowerWeightOperation::remove,*applied.receipt);
  weight_check(!held.ok && held.message.find("that Druta did not write")!=std::string::npos && f.writes==writes,
               "Foreign later records are protected too");
  values.pop_back();
  weight_check(txn.run(PowerWeightOperation::remove,*held.receipt).ok && !f.active,"The removal is possible afterwards");
 }
 {
  // An older version took the first record away. Ours are behind the gap already and leave without conditions, although
  // the image saved before them, which had the other override, does not come back.
  TransactionFake f;auto api=f.api();
  const auto card=f.weights.current.image;
  f.weights.current.registry->push_back(record(f,L"romOverride00"));
  f.weights.current.image.back()^=1;
  const auto applied=PowerWeightTransaction(api,nullptr,f.weights.current.adapter).run(PowerWeightOperation::apply,f.receipt());
  weight_check(applied.ok && count(*f.weights.current.registry,L"romOverride01")==1,"Ours follow the existing record");
  auto& values=*f.weights.current.registry;
  values.erase(std::find_if(values.begin(),values.end(),[](const auto& v){return v.name==L"romOverride00";}));
  const auto refresh=api.restart;
  api.restart=[&](const VoltageScaffoldWindowsTarget& t){auto v=refresh(t);f.weights.current.image=card;return v;};
  api.fresh_verify=[&](const PowerWeightReceipt& r,bool original){
   PowerWeightBoundaryResult proof;proof.message="Complete image differs";
   proof.other_image=original && power_weight_other_image(r,derive_weight_receipt(r),f.weights.current);
   return proof;
  };
  const auto removed=PowerWeightTransaction(api,nullptr,f.weights.current.adapter).run(PowerWeightOperation::remove,*applied.receipt);
  weight_check(removed.ok && !f.active && removed.receipt->phase=="removed" && values.size()==1 &&
               removed.message.find("differs from the one saved before")!=std::string::npos,"The removal ends and says what runs");

  const auto derived=derive_weight_receipt(*applied.receipt);
  auto c=f.weights.current;
  weight_check(power_weight_other_image(*applied.receipt,derived,c),"Neither the edited nor the saved image runs");
  for(const auto& image:{*derived.plan.expected_image,applied.receipt->image}){
   c.image=image;weight_check(!power_weight_other_image(*applied.receipt,derived,c),"The edited and the saved image are known");
  }
  c=f.weights.current;c.registry=derived.after;
  weight_check(!power_weight_other_image(*applied.receipt,derived,c),"Records that are still there keep the override open");
  c=f.weights.current;c.image_availability=VoltagePolicyAvailability::transient;
  weight_check(!power_weight_other_image(*applied.receipt,derived,c),"An image that cannot be read proves nothing");
 }
 {
  // The driver was updated: registry and image are original again, but its INFO cannot be compared.
  TransactionFake f;auto api=f.api();
  PowerWeightTransaction txn(api,nullptr,f.weights.current.adapter);
  const auto applied=txn.run(PowerWeightOperation::apply,f.receipt());
  api.fresh_verify=[&](const PowerWeightReceipt& r,bool original){
   PowerWeightBoundaryResult proof;proof.message="Relationship INFO layout changed";
   proof.original_image=original && power_weight_original_image(r,f.weights.current);
   return proof;
  };
  PowerWeightTransaction updated(api,nullptr,f.weights.current.adapter);
  weight_check(!updated.run(PowerWeightOperation::verify,*applied.receipt).ok && f.active,"An active override is still held to the full comparison");
  const auto removed=updated.run(PowerWeightOperation::remove,*applied.receipt);
  weight_check(removed.ok && !f.active && removed.message.find("could not be compared")!=std::string::npos &&
               removed.message.find("INFO layout changed")!=std::string::npos,"The removal ends when nothing is left to undo");
  auto c=f.weights.current;c.image.back()^=1;
  weight_check(!power_weight_original_image(*applied.receipt,c),"Another image is not the original one");
 }
 {
  // A clean driver installation: another key without the records.
  TransactionFake f;auto api=f.api();
  const auto before=*f.weights.current.registry;
  PowerWeightTransaction txn(api,nullptr,f.weights.current.adapter);
  const auto applied=txn.run(PowerWeightOperation::apply,f.receipt());
  f.weights.current.windows->driver_key.back()='9';
  const auto writes=f.writes,restarts=f.restarts;
  weight_check(!txn.run(PowerWeightOperation::remove,*applied.receipt).ok && f.active,"Records that came along keep the override open");
  f.weights.current.registry=before;
  const auto removed=txn.run(PowerWeightOperation::remove,*applied.receipt);
  weight_check(removed.ok && removed.no_change && !f.active && f.writes==writes && f.restarts==restarts &&
               removed.message.find("new driver key")!=std::string::npos,"Nothing is written to the new key");
 }
 {
  // The card moved to another board where it has the same bus number: a new device to Windows, without the records.
  // A clean installation can give it the same key number.
  for(const bool same_key:{false,true}) {
  TransactionFake f;auto api=f.api();
  const auto before=*f.weights.current.registry;
  PowerWeightTransaction txn(api,nullptr,f.weights.current.adapter);
  const auto applied=txn.run(PowerWeightOperation::apply,f.receipt());
  f.weights.current.windows->instance_id+="9";
  if(!same_key)f.weights.current.windows->driver_key.back()='9';
  weight_check(!txn.run(PowerWeightOperation::remove,*applied.receipt).ok && f.active,"Records under the new device keep it open");
  f.weights.current.registry=before;
  const auto writes=f.writes,restarts=f.restarts;
  const auto removed=txn.run(PowerWeightOperation::remove,*applied.receipt);
  weight_check(removed.ok && removed.no_change && !f.active && f.writes==writes && f.restarts==restarts,
               "An override that stayed behind with the old board can be closed");
  }
 }
 {
  // The same for a feedback default, whose undo is otherwise held to the exact registry from before.
  TransactionFake f;f.weights.current=feedback_fixture();auto api=f.api();
  f.weights.current.registry->push_back(record(f,L"romOverride00"));
  f.weights.current.image.back()^=1;
  auto receipt=make_feedback_receipt(f.weights.current,{3,4608,4607,false});
  receipt.phase="active";
  const auto derived=derive_weight_receipt(receipt);
  weight_check(count(derived.after,L"romOverride01")==1,"The feedback records follow the existing one");
  for(const auto& v:derived.after)if(!count(receipt.before,v.name.c_str()))receipt.issued_names.push_back(v.name);
  const auto rest=receipt.before.size()-1;
  f.durable=receipt;f.active=true;
  auto values=derived.after;
  values.erase(std::find_if(values.begin(),values.end(),[](const auto& v){return v.name==L"romOverride00";}));
  f.weights.current.registry=values;
  api.fresh_verify=[&](const PowerWeightReceipt& r,bool original){
   PowerWeightBoundaryResult proof;
   proof.ok=original && power_weight_verify_registry(r,*f.weights.current.registry,original);
   proof.message=proof.ok?"Original feedback":"Registry differs";return proof;
  };
  const auto undone=PowerWeightTransaction(api,nullptr,f.weights.current.adapter).run(PowerWeightOperation::remove,receipt);
  weight_check(undone.ok && !f.active && f.weights.current.registry->size()==rest,"A vanished foreign record does not hold the feedback Undo");
 }
}
int main(){feedback_transaction_checks();single_writer_checks();transaction_tests();maxwell_transaction_tests();
 legacy_transaction_test(6,0x2c,0x42,14);
 legacy_transaction_test(7,0x2c,0x47,14);
 legacy_transaction_test(4,0x25,0x2e,10);
 std::printf("Power weight transaction: %u checks\n",weight_checks);return 0;}
