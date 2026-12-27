// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "clock_gating_service.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <stdexcept>
using namespace druta::ui;
static unsigned checks=0;
#define CHECK(x) do{++checks;if(!(x)){std::fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#x);std::abort();}}while(false)
template<class F>static void rejects(F f){bool rejected=false;try{f();}catch(const std::exception&){rejected=true;}CHECK(rejected);}
namespace {
using Family=ClockGatingFamily;using Mode=ClockGatingMode;using Bytes=std::vector<uint8_t>;
dc_gpu_identity device{};uint32_t generation=10;uint32_t native_arch=0x1B0,native_impl=5,parent=0x5678,next_id=0x60000001;uint64_t supported=7,eligible=7;
uint32_t link_cap=9;uint32_t pcie_target=1,pcie_gpu=1,pcie_root=1,pcie_width=16,pcie_other=0x80001060,gpu_max=4,root_max=4;
bool foreign=false,stub=false,free_fails=false,bad_register_geometry=false,ignore_pcie=false,opaque_pcie=false,reject_arb=true;uint32_t pcie_status=0;
bool refuse_allocation=false,allocation_nt=false,free_after_delete_error=false,malformed_allocation=false,malformed_free=false;
bool fail_reads_after_release=false;
int failed_reads=0,bind_failure=0,bind_calls=0,requests=0,releases=0,frees=0,allocations=0,pcie_sets=0;uint32_t unavailable_register=0;
int perf_transport_failure=0,power_transport_failure=0,perf_transport_calls=0,power_transport_calls=0,escape_calls=0;
bool malformed_power=false,bad_power_command=false,missing_power_parent=false,bad_power_capture=false;
bool change_legacy_target_between_reads=false,power_changes_identity=false;
std::map<uint32_t,uint32_t> values;
struct Object{int feature=-1;bool enabled=false,requested=false;uint64_t old_eligible=0;std::map<uint32_t,uint32_t> old_values;};std::map<uint32_t,Object> objects;
uint32_t word(const uint8_t* b,size_t at){uint32_t v;std::memcpy(&v,b+at,4);return v;}void put(uint8_t* b,size_t at,uint32_t v){std::memcpy(b+at,&v,4);}
std::map<uint32_t,uint32_t> blcg(){return {{0x4041F0,0xC646},{0x409890,0x7F},{0x405BF0,0xC044},{0x407000,0x4000C042}};}
std::map<uint32_t,uint32_t> slcg(){return {{0x2B409C,0x80000000},{0x2B4090,0x80000000},{0x2A0090,0x80000000},{0x2AA09C,0x80000000},{0x2AA090,0x80000000},{0x2A4090,0x80000000},{0x2AA49C,0x80000000},{0x2AA490,0x80000000},{0x2B0844,1},{0x2B6C3C,1},{0x2B6C7C,1},{0x2B6CBC,1},{0x2B6CFC,1}};}
dc_status DC_CALL id(const dc_gpu*,dc_gpu_identity* out){*out=device;if(foreign)++out->nvapi_devid;return DC_OK;}dc_status DC_CALL lock(dc_gpu*){return DC_OK;}dc_status DC_CALL unlock(dc_gpu*){return DC_OK;}int32_t DC_CALL arch(uint32_t n){return n>=4&&n<=10;}
dc_status DC_CALL bind(dc_gpu*,int32_t complete,dc_target* out,dc_error* error){++bind_calls;CHECK(complete==1);if(bind_failure){error->kind=bind_failure;bind_failure=0;return DC_E_FAILED;}out->size=sizeof(*out);std::strcpy(out->slot,device.slot);out->architecture=generation;out->device_id=device.nvapi_devid;out->subsystem_id=device.nvapi_subsys;out->handle=device.nvapi_handle;return DC_OK;}
dc_status DC_CALL transport(dc_gpu*,dc_rm_transport* out,dc_error* error){++perf_transport_calls;if(perf_transport_failure){error->kind=perf_transport_failure;return DC_E_FAILED;}out->captured=1;out->header_count=17;out->header[0]=0x4E564441;out->header[1]=0x10002;out->header[2]=72;out->header[3]=0x4E562A2A;out->header[4]=0x0500002B;out->header[6]=71;out->header[12]=0x1234;out->header[13]=parent;out->header[14]=0x2080A612;out->header[15]=4;return DC_OK;}
dc_status DC_CALL power_transport(dc_gpu* gpu,dc_rm_transport* out,dc_error* error){++power_transport_calls;if(power_transport_failure){error->kind=power_transport_failure;return DC_E_FAILED;}const auto saved=perf_transport_failure;perf_transport_failure=0;const auto status=transport(gpu,out,error);perf_transport_failure=saved;--perf_transport_calls;out->header[14]=bad_power_command?0x12345678:0x20802612;if(malformed_power)++out->header[2];if(missing_power_parent)out->header[13]=0;if(bad_power_capture)out->captured=2;if(power_changes_identity)foreign=true;return status;}
void restore_object(Object& object){if(!object.requested)return;if(object.feature==0){eligible=object.enabled?supported:eligible|object.old_eligible;}else if(object.feature==1){for(const auto& pair:object.old_values)values[pair.first]|=pair.second&blcg().at(pair.first);}else if(object.feature==2){for(const auto& pair:slcg())values[pair.first]=0;}object.requested=false;}
dc_status DC_CALL escape(dc_gpu*,uint8_t* raw,size_t size,const dc_escape_fields*,int32_t* nt,dc_error*){++escape_calls;auto* p=reinterpret_cast<uint32_t*>(raw);CHECK(p[2]==size&&p[5]==0&&p[11]==0);*nt=0;const auto type=p[4];
 if(type==0x0500002A){CHECK(size==88&&p[12]==0x1234&&p[13]==parent&&p[15]==0xB2CC&&p[16]==8&&p[17]==0x77FEF81E);CHECK(!objects.count(p[14]));if(refuse_allocation){p[19]=27;p[11]=1;return DC_OK;}objects.emplace(p[14],Object{});++allocations;p[19]=0;p[11]=1;if(allocation_nt)*nt=-1;if(malformed_allocation)++p[12];return DC_OK;}
 if(type==0x0500000C){CHECK(size==64&&p[12]==0x1234&&p[13]==parent&&objects.count(p[14]));if(free_fails)return DC_E_UNAVAILABLE;restore_object(objects.at(p[14]));objects.erase(p[14]);++frees;p[15]=0;p[11]=1;if(free_after_delete_error)*nt=-1;if(malformed_free)++p[12];return DC_OK;}
 CHECK(type==0x0500002B);const auto command=p[14];p[11]=1;p[16]=0;auto* b=raw+68;
 if(command==0xB0CC0301){CHECK(objects.count(p[13])&&p[15]==12);++requests;auto& object=objects.at(p[13]);const auto mask=p[18];int feature=mask&3?0:mask&12?1:2;const auto shift=uint32_t(feature*2);const bool enabled=((mask>>shift)&3)==2;p[17]=p[19]=0;
  if(!enabled&&reject_arb){for(const auto& other:objects)if(other.second.requested&&other.second.feature==feature&&other.second.enabled){p[17]=99;p[19]=1u<<shift;return DC_OK;}}
  object.feature=feature;object.enabled=enabled;object.requested=true;const auto old_eligible=eligible;if(feature==1)for(const auto& pair:blcg())object.old_values[pair.first]=values[pair.first];
  if(!stub){if(feature==0)eligible=enabled?supported:eligible&~uint64_t{3};else if(feature==1)for(const auto& pair:blcg())values[pair.first]&=~pair.second;else for(const auto& pair:slcg())values[pair.first]=enabled?0:pair.second;}object.old_eligible=old_eligible&~eligible;return DC_OK;}
 if(command==0xB0CC0302){CHECK(objects.count(p[13])&&p[15]==4);++releases;restore_object(objects.at(p[13]));if(fail_reads_after_release)failed_reads=2;return DC_OK;}
 if(command==0x20801805){++pcie_sets;const auto gen=word(b,0);if(pcie_status){p[16]=pcie_status;return DC_OK;}if(!ignore_pcie){pcie_target=gen;pcie_gpu=pcie_root=std::min(gen,link_cap);}if(opaque_pcie)pcie_other^=0x100;return DC_OK;}
 if(failed_reads){--failed_reads;*nt=-1;return DC_OK;}
 if(command==0x20801701){CHECK(p[15]==16);put(b,0,native_arch);put(b,4,native_impl);put(b,8,0xB2);put(b,12,0x1357);}
 else if(command==0x2080A801){CHECK(p[15]==0x404&&word(b,0)==4);for(uint32_t i=0;i<4;++i){const size_t at=4+16*i;const uint16_t available=1;std::memcpy(b+at+6,&available,2);const auto bitmap=i<2?supported:eligible;put(b,at+8,uint32_t(bitmap>>(32*(i%2))));}}
 else if(command==0x20801823){CHECK(p[15]==420&&word(b,0)==4);const uint32_t answer[]={gpu_max,root_max,(pcie_gpu<<16)|(pcie_width<<20),(pcie_root<<16)|(pcie_width<<20)};for(size_t i=0;i<4;++i)put(b,8+8*i,answer[i]);}
 else{CHECK(command==0x20800122&&p[15]==48);uint64_t pointer;std::memcpy(&pointer,b+24,8);auto* operations=reinterpret_cast<uint8_t*>(uintptr_t(pointer));const auto count=word(b,20);for(uint32_t i=0;i<count;++i){const auto at=32*i,address=word(operations,at+12);CHECK(operations[at]==0&&operations[at+1]==0);const auto value=address==0x85008?pcie_other|(pcie_target<<16):values[address];put(operations,at+20,value);if(address==0x8c040&&change_legacy_target_between_reads)values[address]^=1u<<18;if(address==unavailable_register)operations[at+2]=32;if(bad_register_geometry)operations[at+16]=1;}}
 return DC_OK;}
void fresh(){generation=10;device={};device.size=sizeof(device);std::strcpy(device.slot,"0000:09:00.0");std::strcpy(device.uuid,"GPU-other-clock");device.nvapi_ok=device.nvapi_selected=1;device.nvapi_handle=99;device.nvapi_devid=0x4567;device.nvapi_subsys=0xAABBCCDD;native_arch=0x1B0;native_impl=5;parent=0x5678;next_id=0x60000001;supported=eligible=7;pcie_target=pcie_gpu=pcie_root=1;pcie_width=16;pcie_other=0x80001060;gpu_max=root_max=4;foreign=stub=free_fails=bad_register_geometry=ignore_pcie=opaque_pcie=allocation_nt=free_after_delete_error=malformed_allocation=malformed_free=fail_reads_after_release=false;reject_arb=true;failed_reads=bind_failure=bind_calls=requests=releases=frees=allocations=pcie_sets=0;unavailable_register=0;perf_transport_failure=power_transport_failure=perf_transport_calls=power_transport_calls=escape_calls=0;malformed_power=bad_power_command=missing_power_parent=bad_power_capture=false;power_changes_identity=false;objects.clear();values.clear();for(const auto& pair:blcg())values[pair.first]=pair.second|0x10000000;for(const auto& pair:slcg())values[pair.first]=0;}
ClockGatingApi api(){ClockGatingApi a;a.transport={id,bind,arch,transport,escape,nullptr,lock,unlock};a.next_object=[] {return next_id++;};a.sleep=[](uint32_t){};return a;}
ClockGatingRequest request(const ClockGatingService& service,Family family,Mode mode=Mode::released,uint32_t generation=0){const auto& s=service.state().families[size_t(family)];return {family,mode,generation,s.binding,family==Family::pcie?s.target_generation:std::nullopt};}
}
static ProfileJson python_clock_profile(const char* scope,const char* kind="elcg",const char* mode="disabled"){
    ProfileJson identity={{"slot",device.slot},{"architecture",10},{"device_id",device.nvapi_devid},{"subsystem_id",device.nvapi_subsys}};
    ProfileJson payload=std::string(scope)=="pcie_speed"?ProfileJson{{"identity",identity},{"target_generation",2}}:ProfileJson{{"identity",identity},{"kind",kind},{"index",nullptr},{"mode",mode}};
    return {{"schema",2},{"scope",scope},{"saved_at","2026-11-13"},{"saved_ts",1},{"device",{{"name","alternate"},{"vbios",nullptr},{"driver",nullptr},{"uuid",device.uuid},{"slot",device.slot}}},{"incomplete",ProfileJson::array()},{scope,payload}};
}
static void catalog_contract(){
 // The driver refuses the object: nothing exists, the PCIe change can be undone and the family tried again.
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();CHECK(service.apply(request(service,Family::pcie,Mode::released,2)).ok);const auto plan=service.preview({request(service,Family::pcie,Mode::released,3),request(service,Family::engine,Mode::disabled)});refuse_allocation=true;ClockGatingReceipt receipt;
  CHECK(plan.ok&&!service.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&pcie_target==3&&objects.empty()&&!service.needs_cleanup());CHECK(service.undo().ok&&pcie_target==2&&service.verify(receipt,true).ok);CHECK(service.undo().ok&&pcie_target==1);
  const auto single=service.apply(request(service,Family::engine,Mode::disabled));CHECK(!single.ok&&!single.may_have_changed&&service.close().ok);refuse_allocation=false;service.read();CHECK(service.apply(request(service,Family::engine,Mode::disabled)).ok&&service.close().ok&&objects.empty());}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();const auto plan=service.preview({request(service,Family::engine,Mode::disabled)});malformed_allocation=true;ClockGatingReceipt receipt;CHECK(!service.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&allocations==1&&requests==0&&frees==0&&service.needs_cleanup());CHECK(!service.close().ok&&!service.restore(receipt).ok&&frees==0&&requests==0);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();const auto plan=service.preview({request(service,Family::engine,Mode::disabled)});ClockGatingReceipt receipt;CHECK(service.apply_profile(plan,[&](const auto& r){receipt=r;}).ok);malformed_free=true;CHECK(!service.restore(receipt).ok&&objects.empty()&&service.needs_cleanup());const auto free_count=frees,release_count=releases;CHECK(!service.close().ok&&!service.release(Family::engine).ok&&!service.restore(receipt).ok&&frees==free_count&&releases==release_count&&service.needs_cleanup());}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();ignore_pcie=true;CHECK(!service.apply(request(service,Family::pcie,Mode::released,3)).ok&&service.state().families[3].uncertain);ClockGatingReceipt receipt;const auto plan=service.preview({request(service,Family::engine,Mode::disabled)});CHECK(plan.ok&&service.apply_profile(plan,[&](const auto& r){receipt=r;}).ok);ignore_pcie=false;CHECK(service.recover(Family::pcie).ok&&!service.state().families[3].uncertain);CHECK(service.restore(receipt).ok&&objects.empty()&&!service.state().families[3].uncertain&&pcie_target==1);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();ClockGatingReceipt receipt;const auto plan=service.preview({request(service,Family::engine,Mode::disabled)});CHECK(service.apply_profile(plan,[&](const auto& r){receipt=r;}).ok);free_after_delete_error=true;CHECK(!service.restore(receipt).ok&&objects.empty()&&service.needs_cleanup());const auto free_count=frees,release_count=releases,request_count=requests;CHECK(!service.release(Family::engine).ok&&!service.close().ok&&!service.restore(receipt).ok&&frees==free_count&&releases==release_count&&requests==request_count&&service.needs_cleanup());}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();ClockGatingReceipt receipt;const auto plan=service.preview({request(service,Family::engine,Mode::disabled)});CHECK(service.apply_profile(plan,[&](const auto& r){receipt=r;}).ok);CHECK(service.undo().ok&&objects.empty()&&service.verify(receipt,true).ok);const auto before=frees;CHECK(service.restore(receipt).ok&&frees==before);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();ClockGatingReceipt receipt;const auto plan=service.preview({request(service,Family::pcie,Mode::released,3)});ignore_pcie=true;CHECK(!service.apply_profile(plan,[&](const auto& r){receipt=r;}).ok);ignore_pcie=false;CHECK(service.recover(Family::pcie).ok&&service.verify(receipt,true).ok&&!service.state().families[3].uncertain);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();ClockGatingReceipt acquire,release;const auto first=service.preview({request(service,Family::engine,Mode::disabled)});CHECK(service.apply_profile(first,[&](const auto& r){acquire=r;}).ok);const auto old_handle=objects.begin()->first;const auto second=service.preview({request(service,Family::engine,Mode::released)});CHECK(service.apply_profile(second,[&](const auto& r){release=r;}).ok&&objects.empty());CHECK(service.restore(release).ok&&objects.size()==1&&objects.begin()->first!=old_handle&&service.verify(acquire).ok);CHECK(service.restore(acquire).ok&&objects.empty()&&service.verify(acquire,true).ok);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();const auto plan=service.preview({request(service,Family::block,Mode::disabled)});const auto binding=service.state().families[1].binding;failed_reads=2;CHECK(!service.verify(plan).ok&&service.state().families[1].stale&&service.state().families[1].availability==VoltagePolicyAvailability::transient&&service.state().families[1].binding==binding&&!service.state().families[0].stale&&allocations==0);service.read(2);CHECK(!service.preview({request(service,Family::block,Mode::enabled)}).ok&&!service.state().families[1].stale);bind_failure=DC_ERR_TRANSIENT;CHECK(!service.verify(plan).ok&&service.state().families[1].stale&&!service.state().families[0].stale);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();auto first=request(service,Family::engine,Mode::disabled),bad=request(service,Family::block,Mode::enabled);CHECK(!service.preview({first,bad}).ok&&allocations==0&&pcie_sets==0);auto plan=service.preview({first,request(service,Family::pcie,Mode::released,1)});CHECK(plan.ok&&allocations==0&&pcie_sets==0);ClockGatingReceipt receipt;unsigned journals=0;CHECK(service.apply_profile(plan,[&](const auto& r){CHECK(allocations==0);++journals;receipt=r;}).ok&&journals==1&&allocations==1&&service.verify(plan).ok&&service.verify(receipt).ok);pcie_target=pcie_gpu=pcie_root=2;CHECK(!service.verify(plan).ok&&service.verify(receipt).ok);CHECK(service.restore(receipt).ok&&objects.empty()&&pcie_target==2&&service.verify(receipt,true).ok);
  ClockGatingService other(api(),reinterpret_cast<dc_gpu*>(1),device);other.read();const auto before=allocations;CHECK(!other.verify(plan).ok&&!other.restore(receipt).ok&&allocations==before);
 }
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();CHECK(service.apply(request(service,Family::engine,Mode::disabled)).ok);auto noop=service.preview({request(service,Family::engine,Mode::disabled)});unsigned journal=0;CHECK(service.apply_profile(noop,[&](const auto&){++journal;}).ok&&journal==0&&objects.size()==1);auto plan=service.preview({request(service,Family::block,Mode::disabled)});ClockGatingReceipt receipt;CHECK(service.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&objects.size()==2&&service.restore(receipt).ok&&objects.size()==1);CHECK(service.undo().ok&&objects.empty()&&eligible==7);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();auto plan=service.preview({request(service,Family::engine,Mode::disabled),request(service,Family::pcie,Mode::released,3)});ClockGatingReceipt receipt;unsigned journal=0;ignore_pcie=true;auto result=service.apply_profile(plan,[&](const auto& r){receipt=r;++journal;});CHECK(!result.ok&&result.may_have_changed&&journal==2&&objects.size()==1&&service.state().families[3].uncertain);service.read();CHECK(service.state().families[3].uncertain);ignore_pcie=false;CHECK(service.restore(receipt).ok&&objects.empty()&&pcie_target==1&&!service.state().families[3].uncertain);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();auto plan=service.preview({request(service,Family::engine,Mode::disabled)});ClockGatingReceipt receipt;CHECK(service.apply_profile(plan,[&](const auto& r){receipt=r;}).ok);free_fails=true;CHECK(!service.restore(receipt).ok&&objects.size()==1&&service.needs_cleanup());free_fails=false;CHECK(service.restore(receipt).ok&&objects.empty()&&service.verify(receipt,true).ok);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();auto plan=service.preview({request(service,Family::engine,Mode::disabled)});ClockGatingReceipt receipt;CHECK(service.apply_profile(plan,[&](const auto& r){receipt=r;}).ok);CHECK(service.release(Family::engine).ok);next_id=0x60000001;CHECK(service.apply(request(service,Family::engine,Mode::disabled)).ok&&objects.count(0x60000001));const auto before=frees;CHECK(!service.restore(receipt).ok&&frees==before&&objects.size()==1);CHECK(service.close().ok);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();CHECK(service.apply(request(service,Family::engine,Mode::disabled)).ok);const auto plan=service.preview({request(service,Family::engine,Mode::released)});ClockGatingReceipt receipt;CHECK(plan.ok&&service.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&objects.empty());CHECK(service.restore(receipt).ok&&objects.size()==1&&service.verify(receipt,true).ok);const auto reused=objects.begin()->first;CHECK(service.release(Family::engine).ok);next_id=reused;CHECK(service.apply(request(service,Family::engine,Mode::disabled)).ok);const auto before=frees,allocated=allocations;CHECK(service.restore(receipt).ok&&service.verify(receipt,true).ok&&frees==before&&allocations==allocated&&objects.size()==1);CHECK(service.close().ok);}
 // A hold released in its own panel is already undone.
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();const auto original=pcie_target;auto plan=service.preview({request(service,Family::engine,Mode::disabled),request(service,Family::pcie,Mode::released,3)});ClockGatingReceipt receipt;CHECK(service.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&service.release(Family::engine).ok&&objects.empty()&&pcie_target==3);CHECK(service.restore(receipt).ok&&service.verify(receipt,true).ok&&pcie_target==original&&objects.empty());}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();const auto plan=service.preview({request(service,Family::engine,Mode::disabled)});ClockGatingReceipt receipt;allocation_nt=true;const auto result=service.apply_profile(plan,[&](const auto& r){receipt=r;});CHECK(!result.ok&&result.may_have_changed&&allocations==1&&frees==0&&objects.size()==1);const auto before=frees;CHECK(service.needs_cleanup()&&!service.close().ok&&frees==before);CHECK(!service.restore(receipt).ok&&!service.verify(receipt,true).ok&&frees==before&&service.needs_cleanup());allocation_nt=false;}
 fresh();{device.uuid[0]=0;ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();const auto plan=service.preview({request(service,Family::pcie,Mode::released,2)});CHECK(plan.ok);ClockGatingReceipt receipt;CHECK(service.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&service.restore(receipt).ok);std::strcpy(device.uuid,"UUID-appeared");const auto before=pcie_sets;CHECK(!service.verify(plan).ok&&pcie_sets==before);}
}
static void opposing_modes(){
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();CHECK(service.apply(request(service,Family::engine,Mode::disabled)).ok&&eligible==4&&service.state().families[0].can_enable);const auto old=objects.begin()->first;CHECK(service.apply(request(service,Family::engine,Mode::enabled)).ok&&eligible==7&&objects.size()==1&&objects.begin()->first!=old&&service.state().families[0].can_disable);CHECK(service.undo().ok&&service.state().families[0].mode==Mode::disabled&&eligible==4&&objects.size()==1);CHECK(service.close().ok&&objects.empty());}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();values[0x12345678]=0x87654321;CHECK(service.apply(request(service,Family::second_level,Mode::disabled)).ok&&service.state().families[2].observed_registers>0);CHECK(service.apply(request(service,Family::second_level,Mode::enabled)).ok&&service.state().families[2].arbitration_verified&&objects.size()==1);for(const auto& r:slcg())CHECK(values[r.first]==0);CHECK(service.apply(request(service,Family::second_level,Mode::disabled)).ok&&objects.size()==1);for(const auto& r:slcg())CHECK(values[r.first]==r.second);CHECK(values[0x12345678]==0x87654321&&service.close().ok);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();ClockGatingReceipt initial,flip;CHECK(service.apply_profile(service.preview({request(service,Family::engine,Mode::disabled)}),[&](const auto& r){initial=r;}).ok);const auto allocated=allocations,release_count=releases;unsigned journal=0;const auto plan=service.preview({request(service,Family::engine,Mode::enabled)});CHECK(plan.ok&&allocations==allocated&&releases==release_count);CHECK(service.apply_profile(plan,[&](const auto& r){flip=r;++journal;CHECK(releases==release_count);}).ok&&journal==1&&service.verify(plan).ok&&objects.size()==1);CHECK(service.restore(flip).ok&&service.verify(initial).ok&&service.state().families[0].mode==Mode::disabled);CHECK(service.restore(initial).ok&&objects.empty());}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();CHECK(service.apply(request(service,Family::engine,Mode::disabled)).ok&&service.apply(request(service,Family::block,Mode::disabled)).ok);const auto allocated=allocations,freed=frees,released=releases;CHECK(!service.preview({request(service,Family::engine,Mode::enabled),request(service,Family::block,Mode::enabled)}).ok&&allocations==allocated&&frees==freed&&releases==released);const auto plan=service.preview({request(service,Family::engine,Mode::enabled)});eligible|=3;CHECK(!service.apply_profile(plan,{}).ok&&allocations==allocated&&frees==freed&&releases==released);eligible=4;CHECK(service.close().ok);}
 fresh();{eligible=3;ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();CHECK(service.apply(request(service,Family::engine,Mode::disabled)).ok&&eligible==0);const auto released=releases,allocated=allocations;CHECK(!service.preview({request(service,Family::engine,Mode::enabled)}).ok&&releases==released&&allocations==allocated);CHECK(service.close().ok);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();ClockGatingReceipt initial,flip;CHECK(service.apply_profile(service.preview({request(service,Family::engine,Mode::disabled)}),[&](const auto& r){initial=r;}).ok);auto plan=service.preview({request(service,Family::engine,Mode::enabled)});const auto allocated=allocations;free_fails=true;auto result=service.apply_profile(plan,[&](const auto& r){flip=r;});CHECK(!result.ok&&result.may_have_changed&&allocations==allocated&&objects.size()==1);free_fails=false;CHECK(service.restore(flip).ok&&service.verify(initial).ok&&service.state().families[0].mode==Mode::disabled);CHECK(service.restore(initial).ok&&objects.empty());}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();CHECK(service.apply(request(service,Family::engine,Mode::disabled)).ok);const auto plan=service.preview({request(service,Family::engine,Mode::enabled)});ClockGatingReceipt receipt;const auto allocated=allocations;fail_reads_after_release=true;auto result=service.apply_profile(plan,[&](const auto& r){receipt=r;});CHECK(!result.ok&&result.may_have_changed&&allocations==allocated&&objects.empty());fail_reads_after_release=false;CHECK(service.restore(receipt).ok&&service.state().families[0].mode==Mode::disabled&&objects.size()==1);CHECK(service.close().ok);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();CHECK(service.apply(request(service,Family::engine,Mode::disabled)).ok);const auto plan=service.preview({request(service,Family::engine,Mode::enabled)});ClockGatingReceipt receipt;allocation_nt=true;auto result=service.apply_profile(plan,[&](const auto& r){receipt=r;});CHECK(!result.ok&&result.may_have_changed&&objects.size()==1&&service.needs_cleanup());const auto freed=frees;CHECK(!service.restore(receipt).ok&&!service.close().ok&&frees==freed);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();CHECK(service.apply(request(service,Family::engine,Mode::disabled)).ok);const auto plan=service.preview({request(service,Family::engine,Mode::enabled)});ClockGatingReceipt receipt;const auto allocated=allocations;free_after_delete_error=true;const auto result=service.apply_profile(plan,[&](const auto& r){receipt=r;});CHECK(!result.ok&&result.may_have_changed&&objects.empty()&&allocations==allocated&&service.needs_cleanup());const auto freed=frees,issued=requests;CHECK(!service.restore(receipt).ok&&!service.close().ok&&frees==freed&&requests==issued);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();ClockGatingReceipt initial,flip;CHECK(service.apply_profile(service.preview({request(service,Family::engine,Mode::disabled)}),[&](const auto& r){initial=r;}).ok);reject_arb=false;const auto result=service.apply_profile(service.preview({request(service,Family::engine,Mode::enabled)}),[&](const auto& r){flip=r;});CHECK(!result.ok&&result.may_have_changed&&service.state().families[0].uncertain&&objects.size()==1);reject_arb=true;CHECK(service.restore(flip).ok&&service.verify(initial).ok&&service.state().families[0].mode==Mode::disabled);CHECK(service.restore(initial).ok&&objects.empty());}
}
static void standalone_history(){
 fresh();{ClockGatingService s(api(),reinterpret_cast<dc_gpu*>(1),device);unsigned captures=0;s.set_history_callback([&]{++captures;CHECK(pcie_sets==0&&allocations==0);});s.read();
  CHECK(s.apply(request(s,Family::pcie,Mode::released,1)).ok&&captures==0);CHECK(!s.apply(request(s,Family::pcie,Mode::released,5)).ok&&captures==0);
  CHECK(s.apply(request(s,Family::pcie,Mode::released,2)).ok&&captures==1&&pcie_sets==1);CHECK(s.apply(request(s,Family::pcie,Mode::released,2)).ok&&captures==1);
  s.set_history_callback([&]{++captures;throw std::runtime_error("History storage failed");});const auto writes=pcie_sets;
  CHECK(!s.apply(request(s,Family::pcie,Mode::released,3)).ok&&captures==2&&pcie_sets==writes);CHECK(s.undo().ok&&pcie_target==1&&captures==2);
  s.set_history_callback([&]{++captures;});CHECK(s.apply(request(s,Family::pcie,Mode::released,2)).ok&&captures==3);
  CHECK(s.restore_initial(Family::pcie).ok&&captures==4&&pcie_target==1);CHECK(s.undo().ok&&captures==4&&pcie_target==2);CHECK(s.close().ok&&captures==4);
 }
 fresh();{ClockGatingService s(api(),reinterpret_cast<dc_gpu*>(1),device);s.read();unsigned captures=0;s.set_history_callback([&]{++captures;CHECK(allocations==0&&objects.empty()&&!s.needs_cleanup());throw std::runtime_error("Required snapshot failed");});
  CHECK(!s.apply(request(s,Family::engine,Mode::disabled)).ok&&captures==1&&allocations==0&&requests==0&&!s.needs_cleanup());
  s.set_history_callback([&]{++captures;CHECK(allocations==0&&objects.empty());});
  CHECK(s.apply(std::vector<ClockGatingRequest>{request(s,Family::engine,Mode::disabled),request(s,Family::pcie,Mode::released,2)}).ok&&captures==2);
  CHECK(s.apply(request(s,Family::engine,Mode::disabled)).ok&&captures==2);s.set_history_callback([&]{++captures;CHECK(!objects.empty());});
  CHECK(s.restore_initial(Family::engine).ok&&captures==3&&objects.empty());CHECK(s.close().ok&&captures==3);
 }
}
static void pascal_timing_power_fallback(){
 fresh();generation=4;
 values[0x9a0294]=0x2966c296;values[0x9a029c]=0x2200394a;
 auto a=api();a.timing_power_transport=power_transport;
 auto gpu=reinterpret_cast<dc_gpu*>(1);
 ClockGatingService service(a,gpu,device);
 // The newer PERF route remains preferred when it works.
 auto modern=service.read_pascal_memory_config();
 CHECK(modern.present==0x3f&&power_transport_calls==0&&escape_calls==5);
 perf_transport_failure=DC_ERR_UNSUPPORTED;escape_calls=0;
 auto old=service.read_pascal_memory_config();
 CHECK(old==modern&&power_transport_calls==5&&escape_calls==5);
 CHECK(!allocations&&!pcie_sets&&!requests&&!releases&&!frees);
 // Profiler clock families never use the read-only fallback envelope.
 power_transport_calls=escape_calls=0;
 service.read(7);
 CHECK(perf_transport_calls>0&&power_transport_calls==0&&escape_calls==0);
 // No fallback on a transient PERF failure, nor when no callback is present.
 perf_transport_failure=DC_ERR_TRANSIENT;
 rejects([&]{service.read_pascal_memory_config();});
 CHECK(power_transport_calls==0&&escape_calls==0);
 perf_transport_failure=DC_ERR_UNSUPPORTED;
 auto no_fallback=api();ClockGatingService without_power(no_fallback,gpu,device);
 rejects([&]{without_power.read_pascal_memory_config();});
 CHECK(power_transport_calls==0&&escape_calls==0);
 // A failed, malformed, unknown, or unpaired envelope must not dispatch.
 power_transport_failure=DC_ERR_TRANSIENT;
 rejects([&]{service.read_pascal_memory_config();});
 power_transport_failure=0;malformed_power=true;
 rejects([&]{service.read_pascal_memory_config();});
 malformed_power=false;bad_power_command=true;
 rejects([&]{service.read_pascal_memory_config();});
 bad_power_command=false;missing_power_parent=true;
 rejects([&]{service.read_pascal_memory_config();});
 missing_power_parent=false;bad_power_capture=true;
 rejects([&]{service.read_pascal_memory_config();});
 bad_power_capture=false;CHECK(escape_calls==0);
 // Even with a good envelope, reject an unsuccessful or malformed READ32.
 failed_reads=1;rejects([&]{service.read_pascal_memory_config();});
 bad_register_geometry=true;rejects([&]{service.read_pascal_memory_config();});
 bad_register_geometry=false;
 CHECK(!allocations&&!pcie_sets&&!requests&&!releases&&!frees);
}
static void pcie_refusal(){
 for(const bool profile:{false,true}){fresh();ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();
  const auto send=[&](uint32_t generation){const auto wanted=request(service,Family::pcie,Mode::released,generation);return profile?service.apply_profile(service.preview({wanted}),{}):service.apply(wanted);};
  CHECK(send(2).ok);
  // Refused in full with nothing changed: no recovery, and the earlier Undo stays.
  pcie_status=86;auto refused=send(3);CHECK(!refused.ok&&!refused.may_have_changed&&refused.message.find("86")!=std::string::npos&&!service.state().families[3].uncertain&&service.state().undo_available&&pcie_target==2);
  CHECK(!service.undo().ok&&!service.state().families[3].uncertain&&service.state().undo_available);
  pcie_status=0;CHECK(send(3).ok&&pcie_target==3&&service.undo().ok&&pcie_target==2);
  // The link follows later: Refresh shows it and the control works again, with Undo kept.
  link_cap=2;CHECK(!send(3).ok&&service.state().families[3].uncertain);link_cap=9;pcie_gpu=pcie_root=3;
  service.read(8);CHECK(!service.state().families[3].uncertain&&service.state().undo_available);
  // Bits the request does not own changed: still in doubt.
  opaque_pcie=true;CHECK(!send(4).ok);opaque_pcie=false;service.read(8);CHECK(service.state().families[3].uncertain);
 }
}
static void read_only_pcie_targets(){
 constexpr uint32_t target_register=0x8c040;
 for(const auto arch:{0x130u,0x170u}){
  fresh();generation=arch==0x130?4:7;native_arch=arch;native_impl=2;
  ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);
  const uint32_t maximum=arch==0x130?3:4;
  gpu_max=maximum;
  for(uint32_t code=0;code<maximum;++code){
   values[target_register]=code<<18;
   const auto state=service.read(8).families[3];
   CHECK(state.availability==VoltagePolicyAvailability::available&&!state.stale);
   CHECK(state.target_generation==maximum-code&&state.generation==1&&state.root_generation==1);
   CHECK(!state.support&&state.allowed_generations.empty()&&!state.initial_generation);
   CHECK(state.layout==(arch==0x130?"gp102-pcie":"ga102-pcie"));
   const auto wanted=request(service,Family::pcie,Mode::released,2);
   CHECK(!service.preview({wanted}).ok&&!service.apply(wanted).ok);
   CHECK(!service.restore_initial(Family::pcie).ok&&pcie_sets==0);
   rejects([&]{capture_clock_gating_profile(service.state(),{Family::pcie});});
  }
  if(arch==0x130){
   values[target_register]=3u<<18;
   CHECK(service.read(8).families[3].availability!=VoltagePolicyAvailability::available);
  }
  values[target_register]=0;change_legacy_target_between_reads=true;
  CHECK(service.read(8).families[3].availability==VoltagePolicyAvailability::transient);
  change_legacy_target_between_reads=false;
  values[target_register]=1;
  CHECK(service.read(8).families[3].availability!=VoltagePolicyAvailability::available);
  values[target_register]=0;unavailable_register=target_register;
  CHECK(service.read(8).families[3].availability!=VoltagePolicyAvailability::available);
  unavailable_register=0;native_impl=4;
  CHECK(service.read(8).families[3].availability==VoltagePolicyAvailability::unsupported);
  CHECK(pcie_sets==0);
 }
}
static void pcie_power_fallback(){
 for(const auto architecture:{4u,7u}){
  fresh();generation=architecture;native_arch=architecture==4?0x130:0x170;native_impl=2;
  values[0x8c040]=0x80485800;gpu_max=architecture==4?3:4;
  auto a=api();a.timing_power_transport=power_transport;
  ClockGatingService service(a,reinterpret_cast<dc_gpu*>(1),device);
  const auto modern=service.read(8).families[3];
  CHECK(modern.availability==VoltagePolicyAvailability::available&&power_transport_calls==0);
  perf_transport_failure=DC_ERR_UNSUPPORTED;escape_calls=0;
  const auto legacy=service.read(8).families[3];
  CHECK(legacy.availability==VoltagePolicyAvailability::available&&!legacy.stale);
  CHECK(legacy.binding==modern.binding&&legacy.target_generation==modern.target_generation);
  CHECK(power_transport_calls==6&&escape_calls==6&&!legacy.support&&legacy.allowed_generations.empty());
  CHECK(!service.apply(request(service,Family::pcie,Mode::released,2)).ok);
  CHECK(!pcie_sets&&!allocations&&!requests&&!frees);
  power_transport_calls=escape_calls=0;service.read(7);
  CHECK(power_transport_calls==0&&escape_calls==0);
  perf_transport_failure=DC_ERR_TRANSIENT;service.read(8);
  CHECK(power_transport_calls==0&&escape_calls==0&&service.state().families[3].stale);
  perf_transport_failure=DC_ERR_UNSUPPORTED;
  for(auto flag:{&malformed_power,&bad_power_command,&missing_power_parent,&bad_power_capture}){
   *flag=true;service.read(8);*flag=false;
   CHECK(escape_calls==0&&service.state().families[3].stale);
  }
  power_transport_failure=DC_ERR_TRANSIENT;service.read(8);power_transport_failure=0;
  CHECK(escape_calls==0);
  values[0x8c040]=0;unavailable_register=0x8c040;service.read(8);
  CHECK(service.state().families[3].availability!=VoltagePolicyAvailability::available);
  unavailable_register=0;
  // A native ID from another architecture is rejected before INFO/READ32.
  native_arch=architecture==4?0x170:0x130;escape_calls=0;service.read(8);
  CHECK(escape_calls==1&&service.state().families[3].availability==VoltagePolicyAvailability::invalid);
  native_arch=architecture==4?0x130:0x170;
  power_changes_identity=true;escape_calls=0;service.read(8);
  CHECK(escape_calls==0&&service.state().families[3].stale);
  power_changes_identity=foreign=false;
  CHECK(!service.close().may_have_changed&&!pcie_sets&&!allocations&&!requests&&!releases&&!frees);
 }
 // The fallback must not make a previously qualified modern PCIe SET work.
 fresh();auto a=api();a.timing_power_transport=power_transport;
 ClockGatingService service(a,reinterpret_cast<dc_gpu*>(1),device);service.read(8);
 const auto wanted=request(service,Family::pcie,Mode::released,2);
 perf_transport_failure=DC_ERR_UNSUPPORTED;escape_calls=0;
 CHECK(!service.apply(wanted).ok&&power_transport_calls==0&&escape_calls==0&&pcie_sets==0);
}
int main(){
 pcie_power_fallback();
 read_only_pcie_targets();
 pcie_refusal();
 pascal_timing_power_fallback();
 fresh();
 {
  auto gpu=reinterpret_cast<dc_gpu*>(1);
  ClockGatingService other(api(),gpu,device);
  rejects([&]{other.read_pascal_memory_config();});
  generation=4;
  values[0x9a0294]=0x2966c296;values[0x9a029c]=0x2200394a;
  ClockGatingService pascal(api(),gpu,device);
  values[0x9a0290]=0x6e6b6640;
  values[0x9a02a4]=0x50;
  const auto sample=pascal.read_pascal_memory_config();
  CHECK(sample.present==0x3f && sample.config0==values[0x9a0290] && sample.config1==values[0x9a0294] &&
        sample.config3==values[0x9a029c] && sample.config5==values[0x9a02a4]);
  unavailable_register=0x9a0290;
  values[0x9a02a4]=UINT32_MAX;
  const auto partial=pascal.read_pascal_memory_config();
  CHECK(partial.present==0x1e && partial.config1==sample.config1 && partial.config3==sample.config3);
  unavailable_register=0;
  values[0x9a029c]=0xBAD00001;
  rejects([&]{pascal.read_pascal_memory_config();});
  values[0x9a029c]=0x2200394a;
  unavailable_register=0x9a0294;
  rejects([&]{pascal.read_pascal_memory_config();});
  CHECK(!allocations&&!pcie_sets&&!requests&&!releases&&!frees);
 }
 standalone_history();
 opposing_modes();
 catalog_contract();
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();auto python=python_clock_profile("lowpower_requests");CHECK(describe_clock_gating_profile(python).targets==std::vector<std::string>{"clock-gating:0"});auto staged=stage_clock_gating_profile(python,service.state());CHECK(staged.size()==1&&staged[0].mode==Mode::disabled&&staged[0].binding==service.state().families[0].binding&&allocations==0);auto wrong=python;wrong["lowpower_requests"]["identity"]["subsystem_id"]=3;rejects([&]{stage_clock_gating_profile(wrong,service.state());});wrong=python;wrong["lowpower_requests"]["kind"]="blcg";wrong["lowpower_requests"]["mode"]="enabled";rejects([&]{describe_clock_gating_profile(wrong);});wrong=python;wrong["lowpower_requests"]["kind"]="individual";wrong["lowpower_requests"]["index"]=4;rejects([&]{stage_clock_gating_profile(wrong,service.state());});
    auto pcie=python_clock_profile("pcie_speed");auto pcie_requests=stage_clock_gating_profile(pcie,service.state());CHECK(pcie_requests.size()==1&&pcie_requests[0].family==Family::pcie&&pcie_requests[0].generation==2&&pcie_requests[0].expected_generation==1&&pcie_sets==0);pcie["pcie_speed"]["target_generation"]=5;rejects([&]{stage_clock_gating_profile(pcie,service.state());});pcie["pcie_speed"]["target_generation"]=true;rejects([&]{describe_clock_gating_profile(pcie);});
    auto native=capture_clock_gating_profile(service.state(),{Family::engine,Family::second_level,Family::pcie});CHECK(describe_clock_gating_profile(native).targets.size()==3);auto subset=select_clock_gating_profile(native,{"clock-gating:2"});CHECK(subset["entries"].size()==1&&stage_clock_gating_profile(subset,service.state()).size()==1);native["entries"][0]["mode"]=3;rejects([&]{select_clock_gating_profile(native,{"clock-gating:2"});});auto stale=service.state();stale.families[0].stale=true;rejects([&]{stage_clock_gating_profile(python,stale);});auto uncertain=service.state();uncertain.families[0].uncertain=true;rejects([&]{stage_clock_gating_profile(python,uncertain);});CHECK(allocations==0&&pcie_sets==0);
 }
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);const auto data=service.read();CHECK(data.families[0].can_disable&&data.families[0].can_enable&&data.families[1].can_disable&&data.families[2].can_enable&&data.families[3].target_generation==1);CHECK(allocations==0&&pcie_sets==0);
 CHECK(service.apply(request(service,Family::engine,Mode::disabled)).ok&&eligible==4&&objects.size()==1&&service.needs_cleanup());CHECK(service.undo().ok&&eligible==7&&objects.empty());
 CHECK(service.apply(request(service,Family::engine,Mode::enabled)).ok&&service.state().families[0].arbitration_verified&&objects.size()==1);CHECK(service.close().ok&&objects.empty()&&!service.needs_cleanup());}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();const auto original=values;CHECK(service.apply(request(service,Family::block,Mode::disabled)).ok);CHECK(values[0x4041F0]==0x10000000);
  // block_clock_gating_panel.py "Registers with observed changes": the registers whose bits the verified hold cleared.
  CHECK(service.state().families[1].observed_registers>0);
  CHECK(service.release(Family::block).ok&&values==original&&service.state().families[1].observed_registers==0);CHECK(service.undo().ok&&values[0x4041F0]==0x10000000);CHECK(service.close().ok);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);unavailable_register=0x2B409C;auto data=service.read(4);CHECK(data.families[2].support&&data.families[2].registers[0].available);CHECK(std::any_of(data.families[2].registers.begin(),data.families[2].registers.end(),[](const auto& r){return !r.available&&r.qualification=="access_denied";}));CHECK(service.apply(request(service,Family::second_level,Mode::disabled)).ok);CHECK(service.close().ok);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();stub=true;auto applied=service.apply(request(service,Family::engine,Mode::disabled));CHECK(!applied.ok&&service.needs_cleanup()&&requests==1);stub=false;CHECK(service.recover(Family::engine).ok&&objects.empty());}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();CHECK(service.apply(request(service,Family::engine,Mode::disabled)).ok);free_fails=true;CHECK(!service.close().ok&&service.needs_cleanup()&&objects.size()==1);free_fails=false;CHECK(service.close().ok&&!service.needs_cleanup()&&objects.empty());}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();parent++;CHECK(!service.apply(request(service,Family::engine,Mode::disabled)).ok&&allocations==0);parent--;const auto before=bind_calls;bind_failure=DC_ERR_IDENTITY;service.read(1);CHECK(bind_calls==before+1&&service.state().families[0].stale);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();failed_reads=2;auto data=service.read(2);CHECK(data.families[1].stale&&data.families[1].availability==VoltagePolicyAvailability::transient&&!data.families[0].stale);bad_register_geometry=true;service.read(2);CHECK(service.state().families[1].availability==VoltagePolicyAvailability::invalid&&allocations==0);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);const auto established=service.read();const auto before=bind_calls;bind_failure=DC_ERR_INVALID;const auto data=service.read(1);CHECK(bind_calls==before+1);CHECK(data.families[0].availability==VoltagePolicyAvailability::invalid&&data.families[0].stale);CHECK(data.families[0].binding==established.families[0].binding&&data.families[0].supported_engines==established.families[0].supported_engines&&data.families[0].eligible_engines==established.families[0].eligible_engines);CHECK(data.families[1].availability==VoltagePolicyAvailability::available&&!data.families[1].stale&&data.families[1].binding==established.families[1].binding);CHECK(allocations==0&&pcie_sets==0);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();CHECK(service.apply(request(service,Family::pcie,Mode::released,3)).ok&&pcie_target==3&&pcie_gpu==3&&pcie_root==3);CHECK(service.undo().ok&&pcie_target==1);root_max=2;service.read(8);CHECK(!service.apply(request(service,Family::pcie,Mode::released,3)).ok);CHECK(service.apply(request(service,Family::pcie,Mode::released,2)).ok);CHECK(service.restore_initial(Family::pcie).ok&&pcie_target==1);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();ignore_pcie=true;auto out=service.apply(request(service,Family::pcie,Mode::released,3));CHECK(!out.ok&&out.may_have_changed&&pcie_sets==1&&service.state().undo_available);service.read(8);CHECK(service.state().families[3].uncertain);CHECK(!service.apply(request(service,Family::pcie,Mode::released,2)).ok&&pcie_sets==1);CHECK(service.apply(request(service,Family::engine,Mode::disabled)).ok&&eligible==4);CHECK(service.state().families[3].uncertain);ignore_pcie=false;CHECK(service.recover(Family::pcie).ok&&!service.state().families[3].uncertain&&eligible==4);CHECK(service.undo().ok&&eligible==7);}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();opaque_pcie=true;const auto opaque=pcie_other;CHECK(!service.apply(request(service,Family::pcie,Mode::released,2)).ok&&pcie_sets==1);opaque_pcie=false;CHECK(service.undo().ok&&pcie_target==1&&pcie_other==(opaque^0x100));}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();auto first=request(service,Family::engine,Mode::disabled),bad=request(service,Family::block,Mode::enabled);CHECK(!service.apply(std::vector<ClockGatingRequest>{first,bad}).ok&&allocations==0);ignore_pcie=true;CHECK(!service.apply(std::vector<ClockGatingRequest>{first,request(service,Family::pcie,Mode::released,2)}).ok&&eligible==4);ignore_pcie=false;CHECK(service.undo().ok&&eligible==7&&objects.empty());}
 fresh();{device.uuid[0]=0;ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();CHECK(service.apply(request(service,Family::pcie,Mode::released,2)).ok);rejects([&]{capture_clock_gating_profile(service.state(),{Family::pcie});});}
 fresh();{ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();auto document=capture_clock_gating_profile(service.state(),{Family::engine,Family::pcie});document["entries"][0]["mode"]=1;document["entries"][1]["generation"]=2;auto staged=stage_clock_gating_profile(document,service.state());CHECK(staged.size()==2&&allocations==0&&pcie_sets==0);CHECK(service.apply(staged).ok);CHECK(service.close().ok&&pcie_target==2);document["entries"][0]["mode"]=1.5;rejects([&]{stage_clock_gating_profile(document,service.state());});}
 {// A link that never trained to its target: Undo restores the target and later requests stay possible.
  fresh();link_cap=2;pcie_target=4;pcie_gpu=pcie_root=2;ClockGatingService service(api(),reinterpret_cast<dc_gpu*>(1),device);service.read();
  CHECK(service.apply(request(service,Family::pcie,Mode::released,1)).ok&&pcie_target==1);CHECK(service.undo().ok&&pcie_target==4&&!service.state().families[3].uncertain);
  CHECK(service.apply(request(service,Family::pcie,Mode::released,2)).ok&&pcie_target==2);
  ignore_pcie=true;CHECK(!service.undo().ok&&pcie_target==2);ignore_pcie=false;link_cap=9;}
 std::printf("Clock gating service: %u checks\n",checks);return 0;
}
