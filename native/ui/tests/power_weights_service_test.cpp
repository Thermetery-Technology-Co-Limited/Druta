// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "power_weights_service.h"
#include "maxwell_power_receipt_fixture.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>
using namespace druta::ui;
namespace {
unsigned weight_checks=0;
void weight_check(bool yes,const char* message){++weight_checks;if(!yes){std::fprintf(stderr,"Power weights: %s\n",message);throw std::runtime_error(message);}}
void weight_u16(std::vector<uint8_t>& b,size_t at,uint16_t n){b.at(at)=static_cast<uint8_t>(n);b.at(at+1)=static_cast<uint8_t>(n>>8);}
void weight_u32(std::vector<uint8_t>& b,size_t at,uint32_t n){for(unsigned k=0;k<4;++k)b.at(at+k)=static_cast<uint8_t>(n>>(8*k));}
void weight_pci(std::vector<uint8_t>& b,uint32_t start,uint32_t size,uint8_t type,uint16_t device,bool npds=false,uint16_t header=0x80){b.at(start)=static_cast<uint8_t>(npds?'V':0x55);b.at(start+1)=static_cast<uint8_t>(npds?'N':0xaa);weight_u16(b,start+24,header);const auto at=start+header;std::memcpy(b.data()+at,npds?"NPDS":"PCIR",4);weight_u16(b,at+4,0x10de);weight_u16(b,at+6,device);weight_u16(b,at+10,24);weight_u16(b,at+16,static_cast<uint16_t>(size/512));b.at(at+20)=type;b.at(at+21)=128;}
struct WeightFake {
 PowerWeightCapture current;unsigned reads=0,registry_reads=0;int thrown_transients=0;
 explicit WeightFake(bool alternate=false){auto& c=current;auto& id=c.adapter;id.size=sizeof(id);std::strcpy(id.slot,alternate?"0000:7b:01.1":"0000:39:00.0");std::strcpy(id.uuid,alternate?"GPU-weight-alternate":"GPU-weight-current");id.nvapi_ok=id.nvapi_selected=id.nvml_ok=id.nvml_selected=id.nvml_has_devid=1;id.nvapi_handle=alternate?99:42;id.nvapi_devid=id.nvml_devid=alternate?0x1234:0x99aa;id.nvapi_subsys=id.nvml_subsys=alternate?0x76543210:0x12345678;std::strcpy(id.nvapi_slot,id.slot);std::strcpy(id.nvml_slot,id.slot);
  auto& t=c.target;t.size=sizeof(t);std::strcpy(t.slot,id.slot);t.handle=id.nvapi_handle;t.device_id=id.nvapi_devid;t.subsystem_id=id.nvapi_subsys;t.architecture=alternate?10u:7u;c.identity={id.slot,t.architecture,t.device_id,t.subsystem_id};c.image_availability=c.info_availability=c.registry_availability=VoltagePolicyAvailability::available;
  c.windows=VoltageScaffoldWindowsTarget{id.slot,alternate?"PCI\\VEN_10DE&DEV_1234&SUBSYS_76543210\\ALT":"PCI\\VEN_10DE&DEV_99AA&SUBSYS_12345678\\CURRENT","SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\0007"};c.registry=PowerWeightRegistrySnapshot{{L"Unrelated",4,{0xde,0xad,0xbe,0xef}}};
  auto& b=c.image;b.resize(0x8000);const auto device=static_cast<uint16_t>(t.device_id);weight_pci(b,0,0x1000,0,device);weight_pci(b,0x1000,0x1000,3,device);weight_pci(b,0x2000,0x1000,0xe0,device,false,0x700);weight_pci(b,0x3000,0x9000,0xe0,device,true);
  constexpr uint32_t directory=0x2200,count=3,object_base=directory+16+60*count,table=0x4000;weight_u32(b,directory,3);weight_u32(b,directory+4,16);weight_u32(b,directory+8,count);weight_u32(b,directory+12,device);const uint32_t ids[]={0xfb,0xbe,0x13},offsets[]={object_base,0x2700,table},sizes[]={8,24,0x1500};for(unsigned i=0;i<count;++i){const auto at=directory+16+60*i;weight_u32(b,at,ids[i]);weight_u32(b,at+4,offsets[i]-object_base);weight_u32(b,at+8,sizes[i]);}
  const uint8_t signature[]={0xff,0xb8,'B','I','T',0};std::copy_n(signature,6,b.begin()+0x100);b[0x108]=12;b[0x109]=6;b[0x10a]=2;b[0x10c]='P';b[0x10d]=2;weight_u16(b,0x10e,0x130);weight_u16(b,0x110,0x200);b[0x112]='i';b[0x113]=2;weight_u16(b,0x114,5);weight_u16(b,0x116,0x360);unsigned sum=0;for(size_t i=0x100;i<0x10c;++i)sum+=b[i];b[0x10b]=static_cast<uint8_t>(0u-sum);weight_u32(b,0x360,0x12345678);b[0x364]=0x9a;weight_u32(b,0x22c,table-0x1000);
  b[table]=0x40;b[table+1]=static_cast<uint8_t>(alternate?0x3d:0x38);b[table+2]=0x66;b[table+3]=32;b[table+4]=18;b[table+5]=32;const auto header=b[table+1];const auto policy=[&](uint32_t index,uint8_t kind,uint32_t flags,uint8_t channel,uint32_t lo,uint32_t def,uint32_t hi){const auto at=table+header+0x66*index;b[at]=kind;weight_u32(b,at+1,flags);b[at+5]=channel;weight_u32(b,at+13,lo);weight_u32(b,at+17,def);weight_u32(b,at+21,hi);};policy(9,11,0xa5a50001,9,1,45000,45000);policy(2,1,0xf0000000,3,5,100,300);const auto base=table+header+32*0x66;b[base]=0x81;b[base+1]=9;weight_u16(b,base+2,4096);b[base+31*18]=1;b[base+31*18+1]=2;weight_u16(b,base+31*18+2,6144);
  c.info.resize(20512);weight_u32(c.info,4,(1u<<9)|(1u<<2));weight_u32(c.info,0x41cc,(1u<<0)|(1u<<31));const auto row=[&](uint32_t index,uint32_t format,uint32_t type,uint32_t channel,uint32_t unit,uint32_t lo,uint32_t def,uint32_t hi){const auto at=0xcc+0x104*index;weight_u32(c.info,at,format);weight_u32(c.info,at+4,type|(channel<<8)|(unit<<16));weight_u32(c.info,at+8,lo);weight_u32(c.info,at+12,def);weight_u32(c.info,at+16,hi);};row(9,0x40,30,9,1,1,45000,45000);row(2,0x30,0,3,0,5,100,300);c.info[0x41d0+1]=9;weight_u16(c.info,0x41d0+6,4096);c.info[0x41d0+31*0x24+1]=2;weight_u16(c.info,0x41d0+31*0x24+6,6144);c.info[0x5000]=0xab;
 }
 PowerWeightsApi api(){return {[this](dc_gpu*,bool include_registry){++reads;if(include_registry)++registry_reads;if(thrown_transients){--thrown_transients;throw VoltageEquationEvidenceError("Injected read-only capture transient",VoltagePolicyAvailability::transient);}auto out=current;if(!include_registry){out.windows.reset();out.registry.reset();out.registry_availability=VoltagePolicyAvailability::unknown;}return out;}};}
};
template<class F>void weight_refuses(F f,const char* s){weight_check(!f().ok,s);}
void weight_tests(){for(bool alternate:{false,true}){WeightFake fake(alternate);const auto original_image=fake.current.image,original_info=fake.current.info;PowerWeightsService service(fake.api(),reinterpret_cast<dc_gpu*>(1),fake.current.adapter);weight_check(fake.reads==0,"Construction performs no I/O");const auto& data=service.read();weight_check(fake.reads==1&&fake.registry_reads==0&&data.rows.size()==2&&data.rows[0].eligible_for_preview&&data.rows[1].eligible_for_preview,"Read-only actual parser qualifies alternate current image and sparse INFO without registry");
  auto preview=service.preview({{0,1.25,4096},{31,0,6144}});if(!preview.ok)std::fprintf(stderr,"Preview: %s\n",preview.message.c_str());weight_check(preview.ok&&!preview.no_change&&preview.selected.size()==2&&preview.registry_added.size()==2&&fake.registry_reads==1,"Two selected exact Q4.12 spans project dense registry additions");weight_check(fake.current.image==original_image&&fake.current.info==original_info&&fake.current.registry->size()==1,"Preview changes no capture/image/INFO/registry input");weight_check(preview.image_sha256.size()==64&&preview.expected_image_sha256!=preview.image_sha256&&preview.windows.slot==fake.current.identity.slot&&service.state().preview&&service.state().preview->ok,"Immutable preview published with target and image hashes");
  preview.selected[0].after_raw=1;preview.registry_added.clear();preview.windows.slot="forged";preview.image_sha256="forged";weight_check(service.validate_preview(preview).ok,"Mutable review projection cannot change private validation authority");
  auto stale=service.preview({{0,1.5,4096}});fake.current.info[0x5000]^=1;weight_refuses([&]{return service.validate_preview(stale);},"Unrelated INFO byte invalidates complete Preview");fake.current.info[0x5000]^=1;weight_refuses([&]{return service.validate_preview(stale);},"Failed revalidation cannot revive old preview when bytes return");
  auto valid=service.preview({{0,1.5,4096}});fake.current.image[0x700]^=1;service.read();weight_check(!service.state().preview,"Read notices changed image and clears previous Preview");fake.current.image[0x700]^=1;weight_refuses([&]{return service.validate_preview(valid);},"Read-retired Preview remains invalid");
  auto no_op=service.preview({{0,1,4096}});weight_check(no_op.ok&&no_op.no_change&&no_op.registry_added.empty()&&no_op.image_sha256==no_op.expected_image_sha256&&service.validate_preview(no_op).ok,"Matching selection yields successful zero-mutation no-op Preview");
  auto registry_changed=service.preview({{0,1.5,4096}});fake.current.registry->front().bytes[0]^=1;weight_refuses([&]{return service.validate_preview(registry_changed);},"Exact unrelated registry value changes invalidate Preview");fake.current.registry->front().bytes[0]^=1;
  auto windows_changed=service.preview({{0,1.5,4096}});fake.current.windows->driver_key+="x";weight_refuses([&]{return service.validate_preview(windows_changed);},"Driver-key change invalidates Preview");fake.current.windows->driver_key.pop_back();
  PowerWeightsService other(fake.api(),reinterpret_cast<dc_gpu*>(1),fake.current.adapter);weight_refuses([&]{return other.validate_preview(no_op);},"Another service cannot adopt preview state");auto invalid=service.preview({{0,1.5,4000}});weight_check(!invalid.ok&&service.state().preview&&!service.state().preview->ok,"Stale expected weight clears prior published successful Preview");
 }
 WeightFake fake;PowerWeightsService service(fake.api(),reinterpret_cast<dc_gpu*>(1),fake.current.adapter);service.read();fake.current.info_availability=VoltagePolicyAvailability::transient;fake.current.info_message="Transient INFO";fake.current.info.clear();const auto& stale=service.read();weight_check(stale.info_stale&&stale.rows[0].stale&&stale.rows[0].weight_raw==4096&&!stale.rows[0].eligible_for_preview&&stale.image_availability==VoltagePolicyAvailability::available,"Transient INFO retains stale last-good rows independently of image");fake=WeightFake();service.read();fake.current.image_availability=VoltagePolicyAvailability::unsupported;fake.current.image_message="No ROM";fake.current.image.clear();const auto& partial=service.read();weight_check(partial.image_stale&&partial.rows[0].weight_raw==4096&&!partial.rows[0].stale&&!partial.rows[0].eligible_for_preview&&partial.info_availability==VoltagePolicyAvailability::available,"Missing image leaves fresh independent relationship inspection");
 fake=WeightFake();fake.current.info[0x41d0+31*0x24]=7;service.read();weight_check(service.state().rows[0].eligible_for_preview&&!service.state().rows[1].eligible_for_preview,"Unknown peer relationship does not suppress understood selected row");weight_check(service.preview({{0,1.25,4096}}).ok,"Qualified selection previews despite unrelated unknown peer");
 fake=WeightFake();fake.current.registry_availability=VoltagePolicyAvailability::transient;fake.current.registry_message="Registry read failed";fake.current.registry.reset();weight_check(!service.preview({{0,1.25,4096}}).ok&&service.state().rows[0].eligible_for_preview,"Registry failure blocks Preview without removing read-only row qualification");fake=WeightFake();fake.thrown_transients=1;weight_check(service.read().rows[0].eligible_for_preview,"One thrown transient capture receives bounded read-only recovery");fake.thrown_transients=2;weight_check(service.read().rows[0].stale,"Exhausted bounded capture retains last-good stale rows");fake.current.adapter.uuid[4]='X';weight_check(!service.preview({{0,1.5,{}}}).ok,"Changed selected UUID refuses Preview");
 WeightFake sampled;PowerWeightsService sampled_service(sampled.api(),reinterpret_cast<dc_gpu*>(1),sampled.current.adapter);sampled_service.read();sampled.thrown_transients=2;weight_check(!sampled_service.preview({{0,1.25,4096}}).ok&&sampled_service.state().rows[0].stale&&!sampled_service.state().rows[0].eligible_for_preview&&sampled_service.state().image_stale&&sampled_service.state().info_stale&&sampled_service.state().info_availability==VoltagePolicyAvailability::transient,"Exhausted Preview sampling marks retained image/INFO/rows stale");
 auto sampled_plan=sampled_service.preview({{0,1.25,4096}});weight_check(sampled_plan.ok&&!sampled_service.state().rows[0].stale,"Successful Preview recovers sampling freshness");sampled.thrown_transients=2;weight_check(!sampled_service.validate_preview(*sampled_service.state().preview).ok&&sampled_service.state().rows[0].stale&&!sampled_service.state().rows[0].eligible_for_preview&&sampled_service.state().image_stale&&sampled_service.state().info_stale&&!sampled_service.state().preview,"Exhausted validation sampling marks stale and clears published Preview");
 auto invalid_request=sampled_service.preview({{0,1.25,4000}});weight_check(!invalid_request.ok&&!sampled_service.state().rows[0].stale&&sampled_service.state().rows[0].eligible_for_preview&&sampled_service.state().image_availability==VoltagePolicyAvailability::available&&sampled_service.state().info_availability==VoltagePolicyAvailability::available,"Stale expected request after successful capture does not downgrade fresh evidence");
 WeightFake unavailable;unavailable.current.info_availability=VoltagePolicyAvailability::unsupported;unavailable.current.info.clear();PowerWeightsService first(unavailable.api(),reinterpret_cast<dc_gpu*>(1),unavailable.current.adapter);weight_check(first.read().rows.empty()&&!first.state().info_stale,"First unsupported INFO does not fabricate stale last-good rows");
}
void policy_only_reads() {
 WeightFake fixture;
 auto& capture=fixture.current;
 PowerWeightsService service(fixture.api(),reinterpret_cast<dc_gpu*>(1),capture.adapter);
 weight_check(!service.read().rows.empty(),"Existing verified relationship rows are initially visible");
 capture.layout={0x2080a618,5392,60,128};
 capture.info.assign(5392,0);
 weight_u32(capture.info,4,1u<<9);
 const auto offset=capture.layout.policy_base+9*capture.layout.policy_stride;
 capture.info[offset]=0x30;
 capture.info[offset+4]=30;
 capture.info[offset+5]=9;
 capture.info[offset+6]=1;
 weight_u32(capture.info,offset+8,1);
 weight_u32(capture.info,offset+12,45000);
 weight_u32(capture.info,offset+16,45000);
 const auto& result=service.read();
 weight_check(result.rows.empty() && !result.report.available && result.report.policies_available &&
     result.info_availability==VoltagePolicyAvailability::available &&
     std::string(firmware_power_policy_evidence(result.image.policies.at(9),result.report))=="Matches driver definition",
     "Policy-only packet publishes a fresh binding and clears obsolete relationship editors");
 weight_check(!service.preview({{0,1.25,4096}}).ok,"Readable power definitions alone cannot produce a weight Preview");
 capture.info_availability=VoltagePolicyAvailability::transient;
 weight_check(service.read().info_stale && service.state().report.policies[9],"A later read failure marks retained policy-only data stale");
}
void maxwell_power_service_checks() {
 auto current=druta::ui::test::maxwell_power_receipt_capture();
 std::optional<PowerWeightReceipt> saved;
 unsigned captures=0;
 PowerWeightsApi api;
 api.firmware_capture=[&](dc_gpu*,bool with_registry) {
  ++captures;
  auto answer=current;
  if(!with_registry){answer.registry.reset();answer.windows.reset();answer.registry_availability=VoltagePolicyAvailability::unknown;}
  return answer;
 };
 api.create_receipt=[&](const PowerWeightReceipt& receipt){saved=receipt;};
 api.discover_receipt=[](const std::string&,const std::string&)->std::optional<PowerWeightReceipt>{return std::nullopt;};
 PowerWeightsService service(api,reinterpret_cast<dc_gpu*>(1),current.adapter);
 const auto& read=service.read_maxwell_power();
 weight_check(captures==1&&read.maxwell_power&&read.maxwell_current&&
              read.maxwell_current->expected_max_mw==330000&&read.maxwell_rated_mw==263200&&
              read.maxwell_max_request_mw==363000,"Maxwell read exposes only the selected board maximum");
 auto excessive=service.preview_maxwell_power({5,330000,364000});
 weight_check(!excessive.ok,"Preview refuses a value above the bounded experiment range");
 auto wrong_policy=service.preview_maxwell_power({4,330000,350000});
 weight_check(!wrong_policy.ok,"Preview refuses a different policy index");
 auto preview=service.preview_maxwell_power({5,330000,350000});
 weight_check(preview.ok&&!preview.no_change&&preview.maxwell_edit&&
              preview.registry_added.size()==1&&preview.image_sha256!=preview.expected_image_sha256,
              "Maxwell Preview projects one exact ROM record without writing it");
 current.registry->front().bytes[0]^=1;
 weight_check(!service.validate_preview(preview).ok,"Registry drift invalidates Maxwell Preview");
 current.registry->front().bytes[0]^=1;
 preview=service.preview_maxwell_power({5,330000,350000});
 current.image[0x280]^=1;
 weight_check(!service.validate_preview(preview).ok,"Unrelated ROM-byte drift invalidates Maxwell Preview");
 current.image[0x280]^=1;
 preview=service.preview_maxwell_power({5,330000,350000});
 weight_check(preview.ok&&service.prepare_activation().ok&&saved&&saved->is_maxwell_power(),
              "Only a fresh Maxwell Preview creates a durable recovery receipt");
}
}
int main(){weight_tests();policy_only_reads();maxwell_power_service_checks();std::printf("Power weights service: %u checks\n",weight_checks);return 0;}
