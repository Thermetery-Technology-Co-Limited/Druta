// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "power_weights_service.h"
#include "power_weight_transaction.h"
#include "../../src/core/sha256.h"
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
PowerWeightCapture feedback_fixture(bool legacy=false,std::optional<PowerRelationshipLayout> layout=std::nullopt){
 WeightFake fake(true);auto c=fake.current;
 c.target.architecture=c.identity.architecture=legacy?4u:7u;
 std::strcpy(c.adapter.driver,"fixture-driver");std::strcpy(c.adapter.vbios,"fixture-vbios");
 c.registry->clear();c.image=test::maxwell_power_receipt_image();
 weight_u16(c.image,0x84,0x10de);weight_u16(c.image,0x86,static_cast<uint16_t>(c.identity.device_id));
 constexpr uint32_t table=0x300,policy=3;
 const uint8_t header=legacy?38:44,stride=legacy?54:71;
 std::fill(c.image.begin()+table,c.image.end(),0);
 c.image[table]=48;c.image[table+1]=header;c.image[table+2]=stride;c.image[table+3]=5;c.image[table+10]=policy;
 c.layout={legacy?0x20802618u:0x2080a618u,legacy?5520u:5392u,60,legacy?132u:128u};
 if(layout)c.layout=*layout;
 const auto geometry=firmware_feedback_geometry(c.layout).value();
 c.info.assign(c.layout.info_size,0);weight_u32(c.info,0,0x130);weight_u32(c.info,4,(1u<<policy)|2);
 c.feedback_control.assign(geometry.control_bytes,0);if(geometry.control_mask_offset) c.feedback_control[12]=255;
 else {c.info[28]=policy;c.info[29]=255;}
 weight_u32(c.feedback_control,geometry.control_mask_offset,(1u<<policy)|2);
 for(uint32_t i:{1u,policy}){
  const auto row=table+header+i*stride,at=c.layout.policy_base+i*c.layout.policy_stride;
  c.image[row]=i==policy?1:4;c.image[row+1]=i==policy?0:7;c.image[row+34]=2;
  c.info[at]=0x30;c.info[at+4]=i==policy?0:3;c.info[at+5]=c.image[row+1];
  weight_u32(c.image,row+2,90000);weight_u32(c.image,row+6,140000);weight_u32(c.image,row+10,180000);
  std::copy_n(c.image.begin()+row+2,12,c.info.begin()+at+8);
  c.image[row+35]=15;c.image[row+36]=9;weight_u16(c.image,row+37,3000);weight_u16(c.image,row+39,4608);
  std::copy_n(c.image.begin()+row+35,6,c.info.begin()+at+geometry.integral_offset);
  c.feedback_control[geometry.control_base+i*geometry.control_stride]=c.info[at+4];weight_u32(c.feedback_control,geometry.control_base+4+i*geometry.control_stride,140000);
 }
 return c;
}
void firmware_feedback_checks(){
 {
  const PowerRelationshipLayout layout{0x20802618,3460,56,68};
  auto current=feedback_fixture(true,layout);
  // Class 11 has two additional words following its scalar request.
  const size_t peer_info=layout.policy_base+layout.policy_stride;
  current.image[0x300+38+54+34]=0;
  std::fill_n(current.info.begin()+peer_info+24,6,0);
  current.info[peer_info+4]=11;current.feedback_control[16]=11;
  current.feedback_control[24]=0xd1;current.feedback_control[26]=0xe3;
  const auto receipt=decode_weight_receipt(encode_weight_receipt(make_feedback_receipt(current,{3,4608,4500,false})));
  const auto derived=derive_weight_receipt(receipt);
  weight_check(matches_feedback_capture(receipt,derived,current,true),"Fresh legacy baseline matches full receipt");
  auto loaded=current;loaded.image=*derived.plan.expected_image;loaded.info=*derived.plan.expected_info;
  weight_check(matches_feedback_capture(receipt,derived,loaded,false),"Legacy firmware word projected at packed offset");
  loaded.feedback_control[26]^=1;
  weight_check(!matches_feedback_capture(receipt,derived,loaded,false),"Legacy peer extension drift invalidates verify");
  current.feedback_control[0]^=2;
  weight_check(!plan_firmware_feedback(current.image,current.identity,layout,current.info,current.feedback_control,{3,4608,4500,false}).ok,
               "Missing legacy peer invalidates baseline");
 }
 struct Shape{uint32_t info,stride,status,control,row;};
 for(const Shape shape: {Shape{7724,200,149928,4172,116},Shape{8236,216,171048,4432,124},
                        Shape{8620,228,171048,4432,124},Shape{8620,228,172080,4432,124},
                        Shape{8632,228,190272,6356,184}}){
  PowerRelationshipLayout layout{0x2080a618,shape.info,88,shape.stride};
  const auto geometry=firmware_feedback_geometry(layout,shape.status);
  weight_check(geometry && geometry->control_bytes==shape.control && geometry->control_stride==shape.row &&
               !firmware_feedback_geometry(layout,shape.status+4),"Only complete compact layout families bind");
  auto current=feedback_fixture(false,layout);
  const auto peer=geometry->control_base+geometry->control_stride+8;
  current.feedback_control[peer]=0x42;
  const auto receipt=decode_weight_receipt(encode_weight_receipt(make_feedback_receipt(current,{3,4608,4500,false})));
  const auto derived=derive_weight_receipt(receipt);
  current.image=*derived.plan.expected_image;current.info=*derived.plan.expected_info;
  weight_check(matches_feedback_capture(receipt,derived,current,false),"Bound compact receipt projects only the selected INFO/image word");
  current.feedback_control[peer]^=1;
  weight_check(!matches_feedback_capture(receipt,derived,current,false),"Unrelated peer CONTROL mutation prevents proof");
  const auto baseline=feedback_fixture(false,layout);
  auto wrong=baseline.feedback_control;wrong.resize(shape.control-4);
  weight_check(!plan_firmware_feedback(baseline.image,baseline.identity,layout,baseline.info,wrong,{3,4608,4500,false}).ok,
               "Short CONTROL does not qualify despite a matching prefix");
  layout.policy_base=0;
  weight_check(!firmware_feedback_geometry(layout),"Zero INFO base is invalid");
 }
 for(bool legacy:{false,true}){
  auto c=feedback_fixture(legacy);WeightFake fake;auto api=fake.api();
  api.feedback_capture=[&](dc_gpu*,bool){return c;};
  std::optional<PowerWeightReceipt> saved;
  api.create_receipt=[&](const auto& r){saved=decode_weight_receipt(encode_weight_receipt(r));};
  api.discover_receipt=[&](const auto&,const auto&){return saved;};
  PowerWeightsService service(api,nullptr,c.adapter);
  const FirmwareFeedbackEdit upper{3,4608,4500,false},lower{3,3000,3100,true};
  weight_u32(c.feedback_control,24+52*3,139000);
  weight_check(!service.preview_firmware_feedback(upper).ok && !saved,"Nondefault board request rejected before journal creation");
  weight_u32(c.feedback_control,24+52*3,140000);
  auto preview=service.preview_firmware_feedback(upper);
  if(!preview.ok)std::fprintf(stderr,"Feedback fixture: %s\n",preview.message.c_str());
  weight_check(preview.ok && preview.feedback_edit && !preview.expected_image_sha256.empty(),
               "Alternate board and policy role produce a firmware upper preview");
  weight_check(!service.prepare_activation().ok && !service.prepare_activation(&lower,preview.expected_image_sha256).ok,
               "Generic and cross-bound prepare cannot authorize a feedback receipt");
  weight_check(!service.prepare_activation(&upper,"stale").ok,"Require the reviewed projected image hash");
  const auto peer=20+52+4;c.feedback_control[peer]^=1;
  weight_check(!service.prepare_activation(&upper,preview.expected_image_sha256).ok,"Ordinary peer request drift invalidates prepare");
  c.feedback_control[peer]^=1;preview=service.preview_firmware_feedback(lower);
  weight_check(preview.ok && service.prepare_activation(&lower,preview.expected_image_sha256).ok && saved&&saved->feedback_edit->lower,
               "A lower-bound preview produces a typed, decodable journal");
  const auto plan=derive_weight_receipt(*saved);
  weight_check(matches_feedback_capture(*saved,plan,c,true),"Original baseline including every INFO and CONTROL byte verifies");
  c.image=*plan.plan.expected_image;c.info=*plan.plan.expected_info;
  weight_check(matches_feedback_capture(*saved,plan,c,false),"Fresh complete image and loaded lower default verify");
  c.info[c.layout.policy_base+c.layout.policy_stride+34]^=1;
  weight_check(!matches_feedback_capture(*saved,plan,c,false),"Peer feedback drift fails post-refresh proof");
  weight_check(!service.preview_firmware_feedback(upper).ok,"Peer binding mismatch rejects fresh firmware draft");
  c=feedback_fixture(legacy);
  const auto row=0x300+c.image[0x301]+3*c.image[0x302];
  weight_u16(c.image,row+37,0);weight_u16(c.info,c.layout.policy_base+3*c.layout.policy_stride+34,0);
  weight_check(!service.preview_firmware_feedback({3,4608,0,false}).ok,"A zero lower default cannot authorize a zero upper");
  c=feedback_fixture(legacy);
  weight_check(!service.preview_firmware_feedback({3,4608,4700,false}).ok &&
                !service.preview_firmware_feedback({3,3000,2900,true}).ok &&
                !service.preview_firmware_feedback({1,4608,4550,false}).ok,
               "Reject loosening beyond loaded interval or selecting a nonboard policy");
 }
}
std::optional<PowerWeightReceipt> board_ceiling_receipt;  // for the tests that include this file
void board_ceiling_draft_checks() {
 for(const bool gp102:{true,false}) {
  WeightFake fake;
  auto firmware=fake.current;
  firmware.image=test::maxwell_power_receipt_image();
  firmware.target.architecture=firmware.identity.architecture=gp102?4:7;
  auto& bytes=firmware.image;
  weight_u16(bytes,0x84,0x10de);
  weight_u16(bytes,0x86,static_cast<uint16_t>(firmware.identity.device_id));
  constexpr uint32_t table=0x300, index=2;
  const uint8_t header=gp102?0x26:0x2c, stride=gp102?0x36:0x47;
  std::fill(bytes.begin()+table,bytes.end(),0);
  bytes[table]=0x30;bytes[table+1]=header;bytes[table+2]=stride;bytes[table+3]=4;
  bytes[table+0xa]=index;
  const auto row=table+header+stride*index;
  bytes[row]=1;bytes[row+1]=3;
  const uint32_t low=gp102?125000:100000,rated=gp102?250000:900000,high=gp102?300000:900000;
  weight_u32(bytes,row+2,low);weight_u32(bytes,row+6,rated);weight_u32(bytes,row+10,high);
  BoardCeilingEvidence live;
  std::strcpy(firmware.adapter.driver,"566.36");
  std::strcpy(firmware.adapter.vbios,"fixture-vbios");
  live.nvml_limit_mw=rated;
  live.adapter=firmware.adapter;live.nvml_min_mw=low;live.nvml_max_mw=high;
  auto& role=live.role;
  role.size=sizeof(role);role.schema=1;role.stable_reads=2;role.semantic_role=1;role.client=0xfe;
  role.architecture=firmware.identity.architecture;role.device_id=firmware.identity.device_id;
  role.subsystem_id=firmware.identity.subsystem_id;role.native_index=index;
  std::strcpy(role.slot,firmware.adapter.slot);std::strcpy(role.units,"mW");
  role.minimum_mw=low;role.rated_mw=rated;role.maximum_mw=high;
  dc_policy_row policy{};
  policy.size=sizeof(policy);policy.policy=index;policy.channel=3;policy.board=policy.consistent=1;
  policy.minimum=low;policy.default_value=rated;policy.maximum=high;policy.requested=rated;
  live.policies.push_back(policy);
  bool constraints_available=true;
  auto api=fake.api();
  firmware.registry->clear();
  std::optional<PowerWeightReceipt> journal;
  api.create_receipt=[&](const PowerWeightReceipt& r){journal=decode_weight_receipt(encode_weight_receipt(r));};
  api.discover_receipt=[&](const std::string&,const std::string&){return journal;};
  api.firmware_capture=[&](dc_gpu*,bool){
   return firmware;
  };
  api.board_ceiling_evidence=[&](dc_gpu*){
   if(!constraints_available)throw std::runtime_error("NVML constraint read failed");
   return live;
  };
  PowerWeightsService service(api,reinterpret_cast<dc_gpu*>(1),firmware.adapter);
  const auto& initial=service.read_maxwell_power();
  if(!initial.board_ceiling_available)std::fprintf(stderr,"Board ceiling: %s\n",initial.message.c_str());
  weight_check(initial.board_ceiling_available&&!initial.maxwell_power&&initial.maxwell_current&&
               initial.maxwell_min_mw==low&&initial.maxwell_rated_mw==rated&&
               initial.maxwell_current->expected_max_mw==high,"Versioned board geometry and all three power limits bind");
  const MaxwellPowerEdit edit{index,high,high+1000};
  weight_check(initial.board_ceiling_readback.has_value(),"Independent requested power and ceiling are available");
  const auto before=*initial.board_ceiling_readback;
  auto reviewed_image=bytes;
  weight_u32(reviewed_image,row+10,edit.requested_max_mw);
  const auto reviewed_digest=druta::sha256_hex(reviewed_image.data(),reviewed_image.size());
  weight_u32(bytes,row+10,high+1000);role.maximum_mw=live.nvml_max_mw=high+1000;
  live.policies[0].maximum=high+1000;
  const auto active=service.read_maxwell_power().board_ceiling_readback;
  weight_u32(bytes,row+10,high);role.maximum_mw=live.nvml_max_mw=high;live.policies[0].maximum=high;
  const auto restored=service.read_maxwell_power().board_ceiling_readback;
  weight_check(active&&restored&&verify_board_ceiling_cycle(before,*active,*restored,edit,reviewed_digest).ok,
               "Fresh typed reads bind three phases across a maximum change");
  auto changed=*active;
  auto unknown_before=before,unknown_active=*active,unknown_restored=*restored;
  unknown_before.vbios.clear();unknown_active.vbios.clear();unknown_restored.vbios.clear();
  weight_check(!verify_board_ceiling_cycle(unknown_before,unknown_active,unknown_restored,edit,reviewed_digest).ok,
               "Three empty VBIOS identities cannot establish a verified cycle");
  reviewed_image.back()^=1;
  changed.image_sha256=druta::sha256_hex(reviewed_image.data(),reviewed_image.size());
  weight_check(!verify_board_ceiling_cycle(before,changed,*restored,edit,reviewed_digest).ok,
               "Unreviewed active image rejects cycle even when board readings match");
  changed=*active;--changed.requested_mw;
  weight_check(!verify_board_ceiling_cycle(before,changed,*restored,edit,reviewed_digest).ok,"Requested power drift rejects cycle");
  changed=*restored;changed.image_sha256=active->image_sha256;
  weight_check(!verify_board_ceiling_cycle(before,*active,changed,edit,reviewed_digest).ok,"Partial image restoration rejects cycle");
  changed=*active;changed.uuid+="x";
  weight_check(!verify_board_ceiling_cycle(before,changed,*restored,edit,reviewed_digest).ok,"Different adapter rejects cycle");
  live.nvml_limit_mw=rated-1;
  weight_check(!service.read_maxwell_power().board_ceiling_readback,"Policy and NVML limit disagreement clears readback");
  live.nvml_limit_mw=rated;
  weight_check(service.preview({{0,1.25,4096}}).ok,"Relationship preview can precede numeric board draft");
  const auto result=service.preview_maxwell_power(edit);
  weight_check(result.ok&&result.state&&service.state().preview&&result.expected_image_sha256==reviewed_digest&&
               service.prepare_activation().ok&&journal&&journal->board_ceiling,
               "Exact singleton maximum plan survives durable receipt encoding");
  board_ceiling_receipt=journal;
  auto damaged=*journal;
  damaged.board_ceiling->channel++;
  bool rejected=false;
  try{derive_weight_receipt(damaged);}catch(const std::exception&){rejected=true;}
  weight_check(rejected,"A durable board receipt with a different channel cannot derive a registry change");
  PowerWeightTransactionApi boundaries;
  boundaries.capture=[&](dc_gpu*,bool){return firmware;};
  PowerWeightTransaction transaction(boundaries,nullptr,firmware.adapter);
  const auto absent=transaction.run(PowerWeightOperation::apply,*journal);
  weight_check(!absent.ok&&!absent.may_have_changed&&absent.message.find("before activation")!=std::string::npos,
               "Apply requires a fresh semantic observation before registry staging");
  firmware.board_ceiling=before;
  ++firmware.board_ceiling->requested_mw;
  const auto drifted=transaction.run(PowerWeightOperation::apply,*journal);
  weight_check(!drifted.ok&&!drifted.may_have_changed&&drifted.message.find("before activation")!=std::string::npos,
               "A changed requested limit blocks Apply before registry staging");
  firmware.board_ceiling=before;
  auto pending=*journal;pending.phase="remove_verifying";pending.restoring=true;pending.uncertain=true;
  unsigned proofs=0,clears=0;
  boundaries.persist=[](const auto&,bool){};
  boundaries.clear_active=[&](const auto&){++clears;return true;};
  boundaries.fresh_verify=[&](const auto&,bool original){
   PowerWeightBoundaryResult proof;
   ++proofs;proof.retryable=proofs==1;proof.ok=original && proofs==2;
   return proof;
  };
  PowerWeightTransaction recovering(boundaries,nullptr,firmware.adapter);
  const auto restored_proof=recovering.run(PowerWeightOperation::verify,pending);
  weight_check(restored_proof.ok && restored_proof.receipt->phase=="removed" && proofs==2 && clears==1,
               "Verify restores a pending ceiling receipt after a transient fresh proof without a registry write or refresh");
  firmware.board_ceiling.reset();
  const auto second_preview=service.preview_maxwell_power(edit);
  ++live.policies[0].requested;++*live.nvml_limit_mw;
  weight_check(!service.validate_preview(second_preview).ok,"A simultaneous policy and NVML request change retires a preview");
  --live.policies[0].requested;--*live.nvml_limit_mw;
  weight_check(!service.preview_maxwell_power({index,high,rated-1}).ok&&!service.state().board_ceiling_draft,
               "A maximum below rated rejects and retires previous draft");
  weight_check(service.preview_maxwell_power({index,high,high*11/10+1}).ok,
               "Draft accepts representable values above 110 percent of the current ceiling");
  constexpr uint32_t field_max=INT32_MAX;
  weight_check(service.state().maxwell_max_request_mw==field_max&&
               service.preview_maxwell_power({index,high,field_max}).ok&&
               service.state().board_ceiling_draft->requested_max_mw==field_max,
               "Draft preserves the signed field's exact maximum");
  weight_check(!service.preview_maxwell_power({index,high,field_max+1}).ok&&!service.state().board_ceiling_draft,
               "First unrepresentable maximum rejects and clears the draft");
  ++role.native_index;
  weight_check(!service.preview_maxwell_power(edit).ok,"Role identity drift during draft rejects");
  --role.native_index;service.read_maxwell_power();
  weight_u32(bytes,row+10,high+1);++role.maximum_mw;++live.nvml_max_mw;++live.policies[0].maximum;
  weight_check(!service.preview_maxwell_power(edit).ok,"Changed current maximum rejects obsolete draft");
  weight_u32(bytes,row+10,high);--role.maximum_mw;--live.nvml_max_mw;--live.policies[0].maximum;
  ++live.policies[0].channel;
  weight_check(!service.read_maxwell_power().board_ceiling_available,"Live channel disagreement rejects matching bounds");
  --live.policies[0].channel;++live.nvml_max_mw;
  weight_check(!service.read_maxwell_power().board_ceiling_available,"Independent NVML constraint disagreement rejects");
  --live.nvml_max_mw;constraints_available=false;
  weight_check(!service.read_maxwell_power().board_ceiling_available,"Missing public constraints reject");
  constraints_available=true;++live.adapter.nvml_subsys;
  weight_check(!service.read_maxwell_power().board_ceiling_available,"Different NVML adapter rejects");
  --live.adapter.nvml_subsys;
  weight_u32(bytes,row+10,field_max+1);
  role.maximum_mw=live.nvml_max_mw=field_max+1;live.policies[0].maximum=field_max+1;
  weight_check(!service.read_maxwell_power().board_ceiling_available,
               "An independently corroborated ceiling outside the signed field is ineligible");
  if(gp102){
   weight_u32(bytes,row+10,high);bytes[row+1]=0;
   live.nvml_max_mw=high;
   live.role={};live.policies.clear();
   live.legacy_info=dc_legacy_board_info{sizeof(dc_legacy_board_info),index,low,rated,high};
   const auto sample=service.read_maxwell_power().board_ceiling_readback;
   weight_check(sample&&sample->legacy_info_nvml_request&&sample->requested_mw==rated,
                "Legacy board INFO and ROM bind the maximum while NVML supplies the request");
   journal.reset();
   weight_check(service.preview_maxwell_power(edit).ok&&service.prepare_activation().ok&&journal&&
                journal->board_ceiling&&journal->board_ceiling->legacy_info_nvml_request,
                "Prepared legacy INFO receipt preserves the request observation source");
   ++live.legacy_info->maximum_mw;
   weight_check(!service.read_maxwell_power().board_ceiling_available,"Legacy INFO maximum must match NVML and firmware");
   --live.legacy_info->maximum_mw;
   live.nvml_limit_mw.reset();
   weight_check(!service.read_maxwell_power().board_ceiling_readback,"Missing NVML request cannot prove legacy request");
   live.nvml_limit_mw=rated;
   bytes[table+0xa]=0xff;
   weight_check(!service.read_maxwell_power().board_ceiling_available,"Legacy INFO requires an explicit matching firmware board selector");
  }
 }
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
int main(){firmware_feedback_checks();weight_tests();policy_only_reads();board_ceiling_draft_checks();maxwell_power_service_checks();std::printf("Power weights service: %u checks\n",weight_checks);return 0;}
