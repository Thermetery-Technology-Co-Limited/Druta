// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "power_weight_capture.h"
#include "power_weight_registry_host.h"
#include "pascal_clock_table.h"
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <memory>
#include <utility>
namespace druta::ui {
namespace {
using A=VoltagePolicyAvailability;using Bytes=std::vector<uint8_t>;
constexpr uint32_t kPolicyInfo=0x2080a618u;
struct IdentityError:VoltageEquationEvidenceError {IdentityError(const std::string& message,A kind=A::invalid):VoltageEquationEvidenceError(message,kind){}};
[[noreturn]]void fail(const std::string& message,A kind=A::invalid){throw VoltageEquationEvidenceError(message,kind);}
void require(bool condition,const char* message){if(!condition)fail(message);}
bool terminated(const char* text,size_t size){return std::memchr(text,0,size)!=nullptr;}
A error_kind(const dc_error& error){return error.kind==DC_ERR_TRANSIENT||error.kind==DC_ERR_UNSTABLE?A::transient:error.kind==DC_ERR_UNSUPPORTED?A::unsupported:A::invalid;}
[[noreturn]]void api_fail(const char* message,const dc_error& error){if(error.kind==DC_ERR_IDENTITY)throw IdentityError(message);fail(message,error_kind(error));}
bool target_equal(const dc_target& a,const dc_target& b){return a.size==sizeof(a)&&b.size==sizeof(b)&&terminated(a.slot,sizeof(a.slot))&&terminated(b.slot,sizeof(b.slot))&&a.slot[0]&&a.handle&&a.handle==b.handle&&std::strcmp(a.slot,b.slot)==0&&a.architecture==b.architecture&&a.device_id==b.device_id&&a.subsystem_id==b.subsystem_id;}
bool windows_equal(const VoltageScaffoldWindowsTarget& a,const VoltageScaffoldWindowsTarget& b){return a.slot==b.slot&&a.instance_id==b.instance_id&&a.driver_key==b.driver_key;}
struct Provider {
 enum class Purpose { relationships, clocks, inventory, feedback };
 PowerWeightCaptureApi api;dc_gpu_identity opened;Purpose purpose;
 Provider(PowerWeightCaptureApi value,const dc_gpu_identity& identity,Purpose use):api(std::move(value)),opened(identity),purpose(use){}
 dc_target bind(dc_gpu* gpu,dc_gpu_identity* adapter=nullptr){auto& a=api.evidence.target;
  const bool relationships=purpose==Purpose::relationships || purpose==Purpose::feedback;
  const bool rom_bind=!relationships&&api.clock_bind;
  if(!a.identity||(purpose==Purpose::inventory&&!rom_bind)||(!rom_bind&&(!a.bind||(relationships&&!a.architecture_supported))))
      throw IdentityError(relationships ? "Relationship paired-target interfaces unavailable" : "Firmware ROM target interface unavailable",A::unsupported);
  dc_gpu_identity current{};current.size=sizeof(current);const auto status=a.identity(gpu,&current);if(status!=DC_OK)throw IdentityError("Relationship identity read failed",status==DC_E_ARGUMENT?A::invalid:A::transient);
  const bool valid=opened.size==sizeof(opened)&&current.size==sizeof(current)&&terminated(opened.slot,sizeof(opened.slot))&&terminated(current.slot,sizeof(current.slot))&&terminated(opened.uuid,sizeof(opened.uuid))&&terminated(current.uuid,sizeof(current.uuid))&&terminated(opened.pairing_error,sizeof(opened.pairing_error))&&terminated(current.pairing_error,sizeof(current.pairing_error));
  if(!valid)throw IdentityError("Adapter identity record has invalid size or text");
  if(opened.pairing_error[0] || current.pairing_error[0])throw IdentityError("NVAPI and NVML adapter pairing conflict");
  if(!current.slot[0] || std::strcmp(current.slot,opened.slot))throw IdentityError("Adapter PCI slot changed");
  if(std::strcmp(current.uuid,opened.uuid))throw IdentityError("Adapter UUID changed");
  if(current.nvapi_selected!=opened.nvapi_selected || current.nvapi_handle!=opened.nvapi_handle)
      throw IdentityError("NVAPI adapter selection or handle changed");
  if(current.nvapi_devid!=opened.nvapi_devid || current.nvapi_subsys!=opened.nvapi_subsys)
      throw IdentityError("NVAPI PCI device or subsystem changed");
  if(current.nvml_selected!=opened.nvml_selected || current.nvml_has_devid!=opened.nvml_has_devid ||
     current.nvml_devid!=opened.nvml_devid || current.nvml_subsys!=opened.nvml_subsys)
      throw IdentityError("NVML selection or PCI identity changed");
  // Selection is cached for the lifetime of a core GPU. A freshly opened
  // NVML-only handle after a refresh must be discarded before retrying.
  if(!opened.nvapi_ok || !opened.nvapi_selected || !current.nvapi_ok || !current.nvapi_selected)
      throw IdentityError("Selected NVAPI adapter unavailable",A::transient);
  dc_target target{};target.size=sizeof(target);dc_error error{};error.size=sizeof(error);
  auto result=rom_bind ? api.clock_bind(gpu,&target,&error) : a.bind(gpu,1,&target,&error);
  if(rom_bind&&result!=DC_OK&&error.kind==DC_ERR_TRANSIENT){
      target={};target.size=sizeof(target);error={};error.size=sizeof(error);
      result=api.clock_bind(gpu,&target,&error);
  }
  if(result!=DC_OK)throw IdentityError(relationships ? "Relationship PERF target unavailable" : "Firmware ROM target unavailable",error_kind(error));
  if(!target_equal(target,target)||std::strcmp(target.slot,current.slot)||target.handle!=current.nvapi_handle||target.device_id!=current.nvapi_devid||target.subsystem_id!=current.nvapi_subsys)
      throw IdentityError("Capture target binding differs from current paired adapter");
  // Older core DLLs exposed only the PERF bind. Pascal already used that
  // interface; the older firmware layouts require the separate ROM binding.
  if(purpose==Purpose::clocks && !(rom_bind ? clock_override_architecture(target.architecture) : target.architecture==4))
      throw IdentityError("Firmware clock layout unavailable for this architecture", A::unsupported);
  if(relationships && !a.architecture_supported(target.architecture))
      throw IdentityError("Relationship architecture unavailable", A::unsupported);
  if(adapter)*adapter=current;
  return target;
 }
 void bound(dc_gpu* gpu,const dc_target& expected){if(!target_equal(bind(gpu),expected))throw IdentityError("Relationship target changed during capture");}
 Bytes image_once(dc_gpu* gpu,const dc_target& target){bound(gpu,target);Bytes result(DC_VBIOS_IMAGE_CAPACITY);uint32_t size=0;dc_error error{};error.size=sizeof(error);const auto status=api.evidence.image(gpu,result.data(),DC_VBIOS_IMAGE_CAPACITY,&size,&error);bound(gpu,target);if(status!=DC_OK)api_fail("Current relationship ROM capture failed",error);require(size>=32&&size<=DC_VBIOS_IMAGE_CAPACITY,"Current relationship ROM length malformed");result.resize(size);return result;}
 Bytes image(dc_gpu* gpu,const dc_target& target){if(!api.evidence.image)fail("Current ROM getter unavailable",A::unsupported);for(unsigned attempt=0;attempt<3;++attempt){try{auto first=image_once(gpu,target),second=image_once(gpu,target);if(first==second)return second;if(attempt==2)fail("Current ROM changed between read pairs",A::transient);}catch(const IdentityError&){throw;}catch(const VoltageEquationEvidenceError& error){if(error.kind!=A::transient||attempt==2)throw;}}fail("ROM stability unavailable",A::transient);}
 struct Info {PowerRelationshipLayout layout;Bytes bytes,control;};
 Info info_once(dc_gpu* gpu,const dc_target& target){bound(gpu,target);dc_power_layout native{};native.size=sizeof(native);uint32_t index=0;dc_error error{};error.size=sizeof(error);const auto status=api.abi(gpu,&native,&index,&error);bound(gpu,target);if(status!=DC_OK){
   if(purpose!=Purpose::feedback || error.kind!=DC_ERR_UNSUPPORTED || !api.legacy_feedback)
    api_fail("Power policy INFO layout unavailable",error);
   dc_legacy_feedback data{};data.size=sizeof(data);data.version=1;
   error={};error.size=sizeof(error);
   const auto read=api.legacy_feedback(gpu,&data,&error);
   bound(gpu,target);
   if(read!=DC_OK)api_fail("Legacy feedback read failed",error);
   require(data.size==sizeof(data) && data.version==1 && data.board_policy<16 &&
           data.info[0]==0x130 && data.info[1]<=0xffff && (data.info[1]&(1u<<data.board_policy)) &&
           data.control[0]==data.info[1] && (data.info[7]&0xffff)==(0xff00u|data.board_policy),
           "Legacy feedback role or mask malformed");
   Info result;result.layout={0x20802618,3460,56,68};
   result.bytes.resize(sizeof(data.info));result.control.resize(sizeof(data.control));
   std::memcpy(result.bytes.data(),data.info,result.bytes.size());
   std::memcpy(result.control.data(),data.control,result.control.size());return result;
  }
  require(native.size==sizeof(native)&&(native.has_commands==0||native.has_commands==1),"Power policy layout descriptor malformed");const auto wire_command=native.has_commands?native.commands[0]:kPolicyInfo;
  Info result;result.layout={wire_command,native.sizes[0],native.info_base,native.info_stride};
  if(!power_policy_info_layout_supported(result.layout)){char detail[192];std::snprintf(detail,sizeof(detail),"Power policy INFO command/geometry unqualified: command 0x%08X, size %u, base 0x%X, stride 0x%X",wire_command,native.sizes[0],native.info_base,native.info_stride);fail(detail,A::unsupported);}
  // The ABI expects the canonical command and remaps it to the captured wire family.
  std::vector<uint32_t> words(result.layout.info_size/sizeof(uint32_t));uint32_t count=0;error={};error.size=sizeof(error);const auto read=api.rm(gpu,kPolicyInfo,nullptr,0,0,0,0,words.data(),static_cast<uint32_t>(words.size()),&count,&error);bound(gpu,target);if(read!=DC_OK)api_fail("Relationship INFO read failed",error);require(count==words.size(),"Relationship INFO returned incomplete words");
  result.bytes.resize(result.layout.info_size);std::memcpy(result.bytes.data(),words.data(),result.bytes.size());const auto decoded=decode_power_relationships(result.layout,result.bytes);require(decoded.policies_available,"Power policy INFO decode unavailable");
  if(purpose==Purpose::feedback){
   const uint32_t commands[]={0x2080a618,0x2080a619,0x2080a61a,0x2080e61b};
   const uint32_t legacy_commands[]={0x20802618,0x20802619,0x2080261a,0x2080261b};
   const auto geometry=firmware_feedback_geometry(result.layout,native.sizes[1]);
   const auto* wire_commands=wire_command==legacy_commands[0]?legacy_commands:commands;
   if(!geometry || native.sizes[1]!=geometry->status_bytes || native.sizes[2]!=geometry->control_bytes ||
      native.sizes[3]!=geometry->control_bytes || native.status_base!=geometry->status_base ||
      native.status_stride!=geometry->status_stride || native.control_base!=geometry->control_base ||
      native.control_stride!=geometry->control_stride || native.has_status_mask_word>1 || native.has_control_mask_word>1 ||
      (native.has_status_mask_word && native.status_mask_word!=geometry->status_mask_word) ||
      (native.has_control_mask_word && native.control_mask_word!=4) ||
      (native.has_commands && !std::equal(wire_commands,wire_commands+4,native.commands)))
    fail("Firmware feedback CONTROL geometry is unverified",A::unsupported);
   const uint32_t mask=words[1];
   words.assign(native.sizes[2]/4,0);count=0;error={};error.size=sizeof(error);
   const auto rc=api.rm(gpu,commands[2],nullptr,0,1,mask,0,words.data(),static_cast<uint32_t>(words.size()),&count,&error);
   bound(gpu,target);
   if(rc!=DC_OK)api_fail("Board policy CONTROL read failed",error);
   require(count==words.size(),"Board policy CONTROL read incomplete");
   result.control.resize(native.sizes[2]);std::memcpy(result.control.data(),words.data(),result.control.size());
  }
  return result;
 }
 Info info(dc_gpu* gpu,const dc_target& target){
  if(!api.abi||!api.rm)fail("Relationship INFO interfaces unavailable",A::unsupported);
  for(unsigned attempt=0;attempt<2;++attempt){
   try{
    auto first=info_once(gpu,target),second=info_once(gpu,target);
    const auto& a=first.layout;
    const auto& b=second.layout;
    if(a.info_command==b.info_command&&a.info_size==b.info_size&&a.policy_base==b.policy_base&&
       a.policy_stride==b.policy_stride&&first.bytes==second.bytes&&first.control==second.control)return second;
    fail("Relationship INFO changed between matching reads",A::transient);
   }catch(const IdentityError&){throw;}
   catch(const VoltageEquationEvidenceError& error){
    if(error.kind!=A::transient||attempt)throw;
    if(api.evidence.target.reset_transport)api.evidence.target.reset_transport(gpu,DC_TRANSPORT_POWER);
   }
  }
  fail("Relationship INFO stability unavailable",A::transient);
 }
 VoltageScaffoldWindowsTarget windows(dc_gpu* gpu,const dc_target& target){bound(gpu,target);auto result=api.resolve_windows?api.resolve_windows(opened,target):resolve_voltage_scaffold_windows_target(opened,target);bound(gpu,target);
  if(result.slot!=target.slot)throw IdentityError("Windows relationship target names another adapter");require(!result.instance_id.empty()&&!result.driver_key.empty()&&result.instance_id.find('\0')==std::string::npos&&result.driver_key.find('\0')==std::string::npos,"Windows relationship target malformed");return result;}
 template<class F>void component(A& availability,std::string& message,F&& work){try{work();availability=A::available;}catch(const IdentityError&){throw;}catch(const VoltageEquationEvidenceError& error){availability=error.kind;message=error.what();}catch(const std::exception& error){availability=A::invalid;message=error.what();}}
 int p0_memory_clock(dc_gpu* gpu) {
  dc_telemetry t{};t.size=sizeof(t);
  if(!api.telemetry||api.telemetry(gpu,&t)!=DC_OK||t.size!=sizeof(t)||
     (t.present&(DC_T_PSTATE|DC_T_MEM))!=(DC_T_PSTATE|DC_T_MEM))
   fail("Cannot read the current GPU performance state and memory clock",A::transient);
  if(t.pstate!=0||!t.mem||t.mem>INT32_MAX)
   fail("Read firmware timings while the selected GPU is in P0 at a stable memory clock",A::transient);
  return static_cast<int>(t.mem);
 }
 PascalTimingSample timings(dc_gpu* gpu, const dc_target& target) {
  if(target.architecture!=4)fail("Firmware timing verification is available on Pascal",A::unsupported);
  if(!api.telemetry)fail("The core does not supply a performance-state and memory-clock read",A::unsupported);
  const auto sample=[&] {
   bound(gpu,target);
   const int before=p0_memory_clock(gpu);
   auto words=api.timing_config(gpu);
   const int after=p0_memory_clock(gpu);
   bound(gpu,target);
   if(before!=after)fail("The memory clock changed during the timing read",A::transient);
   words.memory_mhz=before;
   return words;
  };
  const auto first=sample(),second=sample();
  if(first.memory_mhz!=second.memory_mhz||first.config1!=second.config1||first.config3!=second.config3||
     (first.present&second.present&0x0a)!=0x0a)
   fail("The two P0 controller timing readings differ",A::transient);
  PascalTimingSample stable{second.memory_mhz,second.config1,second.config3};
  for(unsigned word:{0u,2u,4u,5u})
   if((first.present&second.present&(1u<<word)) && first.word(word)==second.word(word))
    stable.set_word(word,second.word(word));
  return stable;
 }
 PowerWeightCapture read(dc_gpu* gpu,bool registry_requested){auto& a=api.evidence.target;if(!a.lock||!a.unlock)fail("Relationship capture lock interface unavailable",A::unsupported);if(a.lock(gpu)!=DC_OK)fail("Relationship capture lock unavailable",A::transient);struct Unlock{VoltagePolicyApi& api;dc_gpu* gpu;~Unlock(){api.unlock(gpu);}}unlock{a,gpu};
  PowerWeightCapture result;result.target=bind(gpu,&result.adapter);result.identity={result.target.slot,result.target.architecture,result.target.device_id,result.target.subsystem_id};
  component(result.image_availability,result.image_message,[&]{result.image=image(gpu,result.target);result.image_message="Matching current ROM reads captured";});
  if(purpose==Purpose::relationships||purpose==Purpose::feedback)component(result.info_availability,result.info_message,[&]{const auto captured=info(gpu,result.target);result.info=captured.bytes;result.feedback_control=captured.control;result.layout=captured.layout;result.info_message="Matching configured relationship INFO captured";});
  if(registry_requested)component(result.registry_availability,result.registry_message,[&]{const auto first=windows(gpu,result.target);bound(gpu,result.target);auto registry=api.registry_read?api.registry_read(first):read_power_weight_registry(first);bound(gpu,result.target);const auto last=windows(gpu,result.target);if(!windows_equal(first,last))throw IdentityError("Windows instance/driver key changed during registry read");result.windows=last;result.registry=std::move(registry);result.registry_message="Current managed registry snapshot captured read-only";});
  else result.registry_message="Registry capture not requested";
  if(purpose==Purpose::clocks&&api.timing_config)
   component(result.timing_availability,result.timing_sample_message,[&]{
    result.timing_sample=timings(gpu,result.target);
    result.timing_sample_message="Two matching controller reads at P0 and the same memory clock";
   });
  const auto final=bind(gpu,&result.adapter);if(!target_equal(final,result.target))throw IdentityError("Relationship final adapter binding changed");return result;
 }
};
}
std::function<PowerWeightCapture(dc_gpu*,bool)> make_power_weight_capture(PowerWeightCaptureApi api,const dc_gpu_identity& identity,bool clock_only){auto provider=std::make_shared<Provider>(std::move(api),identity,clock_only ? Provider::Purpose::clocks : Provider::Purpose::relationships);return [provider](dc_gpu* gpu,bool registry){return provider->read(gpu,registry);};}
PowerWeightCapture capture_feedback_firmware(PowerWeightCaptureApi api,const dc_gpu_identity& id,dc_gpu* gpu,bool registry){
 return Provider(std::move(api),id,Provider::Purpose::feedback).read(gpu,registry);
}
PowerWeightCapture capture_firmware_image(PowerWeightCaptureApi api,const dc_gpu_identity& identity,dc_gpu* gpu,bool include_registry) {
 return Provider(std::move(api),identity,Provider::Purpose::inventory).read(gpu,include_registry);
}
void verify_pascal_timing_sample(const PowerWeightCapture& capture,const PascalTimingSample& expected) {
 if(!capture.timing_sample)
  fail("P0 controller verification pending. "+capture.timing_sample_message,capture.timing_availability);
 const auto& actual=*capture.timing_sample;
 if(actual.memory_mhz!=expected.memory_mhz)
  fail("Verify firmware timings again at the reviewed P0 memory clock ("+std::to_string(expected.memory_mhz)+" MHz)",A::transient);
 if((actual.present & expected.present)!=expected.present)
  fail("P0 controller verification pending. A previously reviewed CONFIG word is unavailable or unstable",A::transient);
 if(!matches_pascal_timing(actual,expected))
  fail("The running firmware image matched, but the controller timing words differ from the reviewed values");
}
}
