// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "clock_gating_service.h"
#include "voltage_limits_service.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
namespace druta::ui {
namespace {
using Bytes=std::vector<uint8_t>;using A=VoltagePolicyAvailability;using Family=ClockGatingFamily;using Mode=ClockGatingMode;
struct Error:std::runtime_error{A kind;Error(const std::string& s,A k):std::runtime_error(s),kind(k){}};
[[noreturn]]void fail(const std::string& why,A kind=A::invalid){throw Error(why,kind);}
A api_kind(const dc_error& e){return e.kind==DC_ERR_TRANSIENT||e.kind==DC_ERR_UNSTABLE?A::transient:e.kind==DC_ERR_UNSUPPORTED?A::unsupported:A::invalid;}
uint32_t word(const Bytes& b,size_t at){if(at+4>b.size())fail("Clock request field exceeds packet geometry");uint32_t n;std::memcpy(&n,b.data()+at,4);return n;}
void put(Bytes& b,size_t at,uint32_t n){if(at+4>b.size())fail("Clock request projection exceeds packet geometry");std::memcpy(b.data()+at,&n,4);}
void short_word(Bytes& b,size_t at,uint16_t n){std::memcpy(b.data()+at,&n,2);}
bool text(const char* s,size_t n){return std::memchr(s,0,n)!=nullptr;}
size_t index(Family family){const auto n=static_cast<size_t>(family);if(n>=4)fail("Select an understood clock-gating family");return n;}
bool same_fields(const dc_escape_fields& a,const dc_escape_fields& b){return a.hAdapter==b.hAdapter&&a.hDevice==b.hDevice&&a.Type==b.Type&&a.Flags==b.Flags&&a.hContext==b.hContext;}
const char* label(Family f){switch(f){case Family::engine:return "Engine clock gating (ELCG)";case Family::block:return "Block clock gating (BLCG)";case Family::second_level:return "Second-level clock gating (SLCG)";case Family::pcie:return "PCIe speed target";}return "Unknown";}
bool has(uint32_t value,std::initializer_list<uint32_t> allowed){return std::find(allowed.begin(),allowed.end(),value)!=allowed.end();}
std::string layout_name(const std::array<uint32_t,4>& native){const auto arch=native[0],impl=native[1];if(arch==0x1B0&&has(impl,{2,3,5,6,7}))return "gb20x";if(arch==0x170&&has(impl,{2,3,4,6,7}))return "ga10x";if(arch==0x190&&has(impl,{2,3,4,6,7}))return "ad10x";if(arch==0x160&&has(impl,{2,4,6,8,7}))return "tu10x";return {};}
std::map<uint32_t,uint32_t> source_values(Family f,const std::string& layout){
 // Pinned Python source tables selected by native architecture/implementation
 // HAL mapping. These are not device-specific observed values.
 if(f==Family::block){if(layout=="gb20x")return {{0x4041F0,0xC646},{0x409890,0x7F},{0x405BF0,0xC044},{0x407000,0x4000C042}};return {{0x4041F0,0xC646},{0x409890,0x7F},{0x4098B0,0x7F},{0x405BF0,0xC444},{0x407000,0x4000C242}};}
 if(layout=="gb20x")return {{0x2B409C,0x80000000},{0x2B4090,0x80000000},{0x2A0090,0x80000000},{0x2AA09C,0x80000000},{0x2AA090,0x80000000},{0x2A4090,0x80000000},{0x2AA49C,0x80000000},{0x2AA490,0x80000000},{0x2B0844,1},{0x2B6C3C,1},{0x2B6C7C,1},{0x2B6CBC,1},{0x2B6CFC,1}};
 if(layout=="tu10x")return {{0x24A124,0}};return {{0x248018,3},{0x251A18,3},{0x251818,3}};
}
struct Guard{VoltagePolicyApi& api;dc_gpu* gpu;bool held;Guard(VoltagePolicyApi& a,dc_gpu* g):api(a),gpu(g),held(g&&a.lock&&a.unlock&&a.lock(g)==DC_OK){}~Guard(){if(held)api.unlock(gpu);}};
struct Owner {
 bool anchored=false,requested=false,owned=false,uncertain=false,arbitration=false;
 dc_rm_transport transport{};std::optional<uint32_t> handle,probe;
 Mode mode=Mode::released;ClockGatingState baseline;uint64_t observed=0;std::map<uint32_t,uint32_t> bits;
 uint64_t lifecycle=0;
 bool allocation_unknown=false;
 bool free_unknown=false;
};
struct Undo {Family family;Mode before=Mode::released,after=Mode::released;std::optional<uint32_t> generation,attempted;std::string binding;std::optional<uint32_t> preserved;};
struct OwnerStamp {std::optional<uint32_t> handle,probe;Mode mode=Mode::released;bool owned=false,requested=false,uncertain=false;uint64_t lifecycle=0;bool allocation_unknown=false,free_unknown=false;};
OwnerStamp stamp(const Owner& owner){return {owner.handle,owner.probe,owner.mode,owner.owned,owner.requested,owner.uncertain,owner.lifecycle,owner.allocation_unknown,owner.free_unknown};}
bool same_stamp(const OwnerStamp& a,const OwnerStamp& b){return a.handle==b.handle&&a.probe==b.probe&&a.mode==b.mode&&a.owned==b.owned&&a.requested==b.requested&&a.uncertain==b.uncertain&&a.lifecycle==b.lifecycle&&a.allocation_unknown==b.allocation_unknown&&a.free_unknown==b.free_unknown;}
bool same_inventory(const ClockGatingState& a,const ClockGatingState& b){if(a.native!=b.native||a.layout!=b.layout||a.support!=b.support||a.registers.size()!=b.registers.size())return false;for(size_t i=0;i<a.registers.size();++i){const auto& x=a.registers[i];const auto& y=b.registers[i];if(x.address!=y.address||x.available!=y.available||x.status!=y.status||x.qualification!=y.qualification)return false;}return true;}
bool same_sample(Family f,const ClockGatingState& a,const ClockGatingState& b){if(f==Family::engine)return a.support==b.support&&a.supported_engines==b.supported_engines&&a.eligible_engines==b.eligible_engines;
 if(!same_inventory(a,b))return false;for(size_t i=0;i<a.registers.size();++i)if(a.registers[i].available&&a.registers[i].value!=b.registers[i].value)return false;return true;}
}
struct ClockGatingPlan::State {std::shared_ptr<int> session;dc_target target{};std::vector<ClockGatingRequest> requests;std::vector<ClockGatingState> before;std::vector<OwnerStamp> owners;};
struct ClockGatingReceipt::State {
 struct Change {Undo record;OwnerStamp original,expected;bool unknown_allocation=false;};
 std::shared_ptr<int> session;dc_target target{};std::vector<Change> changes;
 std::vector<Undo> previous_undo,previous_completed;
 std::weak_ptr<State> previous_external;
};
struct ClockGatingService::Impl {
 ClockGatingApi api;dc_gpu* gpu;dc_gpu_identity identity;std::optional<dc_target> sticky;ClockGatingData data;std::array<Owner,3> owners;std::vector<Undo> undo,completed;std::optional<Undo> pcie_pending;
 bool pcie_refused=false; // the driver answered the last PCIe SET in full, with an error status

 std::shared_ptr<int> session=std::make_shared<int>(0);
 uint64_t next_lifecycle=0;
 std::function<void()> history_callback;bool history_armed=false;
 void before_history(){if(!history_armed)return;history_armed=false;if(history_callback)history_callback();}
 std::function<void()> catalog_launch;std::function<void(bool,bool)> catalog_finish;
 std::weak_ptr<ClockGatingReceipt::State> external;
 Impl(ClockGatingApi a,dc_gpu* g,const dc_gpu_identity& id):api(std::move(a)),gpu(g),identity(id){data.identity=id;for(size_t i=0;i<4;++i)data.families[i].label=label(Family(i));}
 dc_target bind(){auto& a=api.transport;if(!a.identity||!a.bind||!a.architecture_supported||!a.transport||!a.escape)fail("Paired clock control transport unavailable",A::unsupported);dc_gpu_identity current{};current.size=sizeof(current);
  if(a.identity(gpu,&current)!=DC_OK)fail("Clock control adapter identity unavailable",A::transient);
  if(identity.size!=sizeof(identity)||current.size!=sizeof(current)||!text(identity.slot,sizeof(identity.slot))||!text(current.slot,sizeof(current.slot))||!text(identity.uuid,sizeof(identity.uuid))||!text(current.uuid,sizeof(current.uuid))||!text(identity.pairing_error,sizeof(identity.pairing_error))||!text(current.pairing_error,sizeof(current.pairing_error))||!identity.slot[0]||!current.nvapi_ok||!current.nvapi_selected||current.pairing_error[0]||std::strcmp(identity.slot,current.slot)||std::strcmp(identity.uuid,current.uuid)||identity.nvapi_handle!=current.nvapi_handle||identity.nvapi_devid!=current.nvapi_devid||identity.nvapi_subsys!=current.nvapi_subsys||identity.nvml_selected!=current.nvml_selected||identity.nvml_has_devid!=current.nvml_has_devid||identity.nvml_devid!=current.nvml_devid||identity.nvml_subsys!=current.nvml_subsys)fail("Clock control selected identity/handle changed");
  dc_target target{};target.size=sizeof(target);dc_error error{};error.size=sizeof(error);if(a.bind(gpu,1,&target,&error)!=DC_OK)fail("Complete paired clock target unavailable",api_kind(error));
  if(target.size!=sizeof(target)||!text(target.slot,sizeof(target.slot))||!target.handle||std::strcmp(target.slot,identity.slot)||target.handle!=identity.nvapi_handle||target.device_id!=identity.nvapi_devid||target.subsystem_id!=identity.nvapi_subsys)fail("Clock target does not match the complete paired PCI identity");
  if(!a.architecture_supported(target.architecture))fail("Clock control architecture unsupported",A::unsupported);
  if(sticky&&(sticky->architecture!=target.architecture||sticky->handle!=target.handle||sticky->device_id!=target.device_id||sticky->subsystem_id!=target.subsystem_id||std::strcmp(sticky->slot,target.slot)))fail("Sticky clock target changed");sticky=target;data.target=target;return target;
 }
 dc_rm_transport transport(bool pascal_timing=false,bool pcie_inspection=false){const auto target=bind();dc_rm_transport t{};t.size=sizeof(t);dc_error error{};error.size=sizeof(error);
  if(api.transport.transport(gpu,&t,&error)!=DC_OK){
   // These read-only inspections share the validated RM control envelope.
   // Profiler ownership and PCIe SET still require the PERF transport.
   const bool readonly_pcie=pcie_inspection&&(target.architecture==4||target.architecture==7);
   if((!pascal_timing&&!readonly_pcie)||!api.timing_power_transport||error.kind!=DC_ERR_UNSUPPORTED)fail("Clock RM transport unavailable",api_kind(error));
   t={};t.size=sizeof(t);error={};error.size=sizeof(error);
   if(api.timing_power_transport(gpu,&t,&error)!=DC_OK)fail("Clock read-only RM transport unavailable",api_kind(error));
   if((t.header[14]!=0x20802612&&t.header[14]!=0x2080A612)||!t.header[12]||!t.header[13])fail("Clock read-only RM transport route is not understood");
  }
  if(t.size!=sizeof(t)||t.captured!=1||t.header_count!=17||uint64_t(t.header[2])!=68+uint64_t(t.header[15])||t.header[0]!=0x4E564441||t.header[1]!=0x10002||t.header[3]!=0x4E562A2A||t.header[4]!=0x0500002B)fail("Clock RM transport envelope is not understood");bind();return t;
 }
 void anchor(Owner& owner){const auto t=transport();if(!t.header[12]||!t.header[13])fail("Profiler needs a nonzero borrowed root and parent");if(owner.anchored){if(!same_fields(owner.transport.fields,t.fields))fail("Profiler escape target changed");for(size_t i:{size_t{0},size_t{1},size_t{3},size_t{4},size_t{6},size_t{7},size_t{8},size_t{9},size_t{10},size_t{12},size_t{13}})if(owner.transport.header[i]!=t.header[i])fail("Profiler borrowed root/parent or opaque route changed");}else{owner.transport=t;owner.anchored=true;}}
 std::vector<uint32_t> send(const std::vector<uint32_t>& words,const dc_escape_fields& fields,size_t status_index,const std::vector<size_t>& mutable_words={},bool* dispatched=nullptr,const std::function<void()>& accepted={}){
  std::vector<uint32_t> storage(words.size()+32,0xA5A5A5A5);auto* packet=storage.data()+16;std::copy(words.begin(),words.end(),packet);bind();int32_t nt=0;dc_error error{};error.size=sizeof(error);
  const bool allocation=words[4]==0x0500002A,mutation=allocation||words[4]==0x0500000C||(words.size()>14&&(words[14]==0xB0CC0301||words[14]==0xB0CC0302||words[14]==0x20801805));
  if(mutation&&catalog_launch)catalog_launch();if(dispatched)*dispatched=true;dc_status status;
  try{status=api.transport.escape(gpu,reinterpret_cast<uint8_t*>(packet),words.size()*4,&fields,&nt,&error);}catch(...){if(mutation&&catalog_finish)catalog_finish(true,allocation);throw;}
  if(status==DC_E_UNAVAILABLE&&dispatched)*dispatched=false;
  bool qualified=false,refused=false;try{
   if(!std::all_of(storage.begin(),storage.begin()+16,[](uint32_t v){return v==0xA5A5A5A5;})||!std::all_of(storage.end()-16,storage.end(),[](uint32_t v){return v==0xA5A5A5A5;}))fail("Clock operation exceeded guarded bounds");bind();
   if(status!=DC_OK)fail("Clock escape was not completed",api_kind(error));if(nt||packet[11]!=1)fail("Clock escape failed or has no completed response",A::transient);
   for(size_t i=0;i<words.size();++i)if(i!=5&&i!=11&&i!=status_index&&std::find(mutable_words.begin(),mutable_words.end(),i)==mutable_words.end()&&packet[i]!=words[i])fail("Clock response changed routing, opaque fields or payload geometry");if(packet[5]>1)fail("Clock context output is malformed");
   // An allocation the driver refuses creates no object.
   if(packet[status_index]&&allocation){refused=true;if(dispatched)*dispatched=false;}
   if(packet[status_index]&&words[14]==0x20801805)pcie_refused=true;
   if(packet[status_index])fail("Clock RM request rejected: "+std::to_string(packet[status_index]),packet[status_index]==0x1F||packet[status_index]==0x56?A::unsupported:A::transient);
   qualified=true;if(accepted)accepted();if(mutation&&catalog_finish)catalog_finish(true,false);return {packet,packet+words.size()};
  }catch(...){if(mutation&&catalog_finish&&!pcie_refused)catalog_finish(status!=DC_E_UNAVAILABLE&&!refused,allocation&&status!=DC_E_UNAVAILABLE&&!qualified&&!refused);throw;}
 }
 Bytes control(uint32_t command,const Bytes& request,bool* dispatched=nullptr,Owner* owner=nullptr,bool pascal_timing=false,bool pcie_inspection=false){if(pcie_inspection&&(owner||!((command==0x20801701&&request.size()==16)||(command==0x20801823&&request.size()==420)||(command==0x20800122&&request.size()==48))))fail("PCIe inspection command is not read-only");const auto t=transport(pascal_timing,pcie_inspection);if(owner)anchor(*owner);std::vector<uint32_t> words(17+request.size()/4);std::copy(t.header,t.header+17,words.begin());words[2]=uint32_t(words.size()*4);words[14]=command;words[15]=uint32_t(request.size());words[16]=0;words[5]=words[11]=0;std::memcpy(words.data()+17,request.data(),request.size());std::vector<size_t> outputs;for(size_t i=17;i<words.size();++i)outputs.push_back(i);const auto reply=send(words,t.fields,16,outputs,dispatched);const auto* p=reinterpret_cast<const uint8_t*>(reply.data()+17);return {p,p+request.size()};}
 std::vector<ClockGatingRegister> registers(const std::map<uint32_t,uint32_t>& addresses,bool partial,Owner* owner=nullptr,bool pascal_timing=false,bool pcie_inspection=false){if(pcie_inspection&&(owner||partial||addresses.size()!=1||addresses.begin()->first!=0x8c040u))fail("PCIe inspection register is not qualified");std::vector<uint32_t> guarded(addresses.size()*8+32,0xA5A5A5A5);auto* raw=reinterpret_cast<uint8_t*>(guarded.data()+16);std::memset(raw,0,addresses.size()*32);Bytes expected(addresses.size()*32);size_t i=0;for(const auto& pair:addresses){std::memcpy(raw+i*32+12,&pair.first,4);++i;}std::memcpy(expected.data(),raw,expected.size());
  Bytes params(48,uint8_t{0});put(params,20,uint32_t(addresses.size()));const auto pointer=reinterpret_cast<uintptr_t>(raw);const uint64_t address=uint64_t(pointer);std::memcpy(params.data()+24,&address,8);
  const auto check_bounds=[&]{if(!std::all_of(guarded.begin(),guarded.begin()+16,[](uint32_t v){return v==0xA5A5A5A5;})||!std::all_of(guarded.end()-16,guarded.end(),[](uint32_t v){return v==0xA5A5A5A5;}))fail("READ32 exceeded guarded operation bounds");};
  Bytes reply;try{reply=control(0x20800122,params,nullptr,owner,pascal_timing,pcie_inspection);}catch(...){check_bounds();throw;}check_bounds();if(reply!=params)fail("READ32 changed pointer, route or parameter geometry");
  std::vector<ClockGatingRegister> out;i=0;for(const auto& pair:addresses){const size_t at=i*32;ClockGatingRegister row;row.address=pair.first;row.disabled_value=pair.second;row.status=raw[at+2];std::memcpy(&row.value,raw+at+20,4);const bool poison=row.value==UINT32_MAX||(row.value&0xFFF00000)==0xBAD00000;
   row.available=!row.status&&!poison;row.qualification=row.status?(row.status&8?"unsupported_operation":row.status&23?"invalid_operation":row.status&32?"access_denied":"unknown_operation_status"):poison?"poison":"available";
   if(!partial&&!row.available)fail("READ32 source witness unavailable: "+row.qualification,row.status&8?A::unsupported:A::invalid);
   if(partial)raw[at+2]=expected[at+2];std::memcpy(raw+at+20,expected.data()+at+20,4);out.push_back(row);++i;}
  if(!std::equal(expected.begin(),expected.end(),raw))fail("READ32 changed operation geometry or unknown fields");return out;
 }
 ClockGatingState once(Family family){ClockGatingState state;state.label=label(family);state.availability=A::available;Owner* owner=family==Family::pcie?nullptr:&owners[index(family)];if(owner)anchor(*owner);bind();
  if(family==Family::engine){Bytes request(0x404,uint8_t{0});put(request,0,4);for(uint32_t i=0;i<4;++i){const auto at=4+16*i;short_word(request,at,10);short_word(request,at+4,uint16_t(i<2?1:0x801));put(request,at+12,i%2);}const auto reply=control(0x2080A801,request,nullptr,owner);auto clean=reply;std::array<bool,4> available{};std::array<uint32_t,4> chunks{};
   for(size_t i=0;i<4;++i){const auto at=4+16*i;uint16_t flags;std::memcpy(&flags,reply.data()+at+6,2);if(flags>1)fail("ELCG availability flags are not canonical");available[i]=flags!=0;chunks[i]=word(reply,at+8);std::copy(request.begin()+at+6,request.begin()+at+12,clean.begin()+at+6);}if(clean!=request)fail("ELCG attribute reply changed routing or unknown bytes");
   if(available[0]&&available[1])state.supported_engines=uint64_t(chunks[0])|(uint64_t(chunks[1])<<32);if(available[2]&&available[3])state.eligible_engines=uint64_t(chunks[2])|(uint64_t(chunks[3])<<32);if(state.supported_engines&&state.eligible_engines&&(*state.eligible_engines&~*state.supported_engines))fail("ELCG eligible bitmap exceeds supported engines");state.support=state.supported_engines&&state.eligible_engines&&*state.supported_engines;state.layout="A801 type10 64-bit engine predicates";
  }else{const auto raw=control(0x20801701,Bytes(16,uint8_t{0}),nullptr,owner,false,family==Family::pcie);for(size_t i=0;i<4;++i)state.native[i]=word(raw,i*4);
   if(family==Family::pcie){
    const bool blackwell=state.native[0]==0x1B0&&has(state.native[1],{2,3,5,6,7});
    const bool gp102=state.native[0]==0x130&&state.native[1]==2;
    const bool ga102=state.native[0]==0x170&&state.native[1]==2;
    if(!blackwell&&!gp102&&!ga102)fail("PCIe target register layout is not source-qualified",A::unsupported);
    if((gp102&&sticky->architecture!=4)||(ga102&&sticky->architecture!=7))fail("PCIe native chip differs from the paired architecture");
    state.layout=blackwell?"gb20x-pcie":gp102?"gp102-pcie":"ga102-pcie";
    Bytes request(420,uint8_t{0});put(request,0,4);const uint32_t selectors[]={3,4,7,8};
    for(size_t i=0;i<4;++i)put(request,4+8*i,selectors[i]);
    const auto reply=control(0x20801823,request,nullptr,nullptr,false,!blackwell);auto clean=reply;std::array<uint32_t,4> values{};
    for(size_t i=0;i<4;++i){
     values[i]=word(reply,8+8*i);
     std::copy(request.begin()+8+8*i,request.begin()+12+8*i,clean.begin()+8+8*i);
    }
    if(clean!=request)fail("PCIe INFO changed selector or unknown bytes");
    // A strict READ32 rejects unavailable operations before a valid zero encoding can be decoded.
    const auto target=registers({{blackwell?0x85008u:0x8c040u,0}},false,nullptr,false,!blackwell);
    state.target_register=target.front().value;
    state.gpu_max=values[0]&15;state.root_max=values[1]&15;
    state.generation=(values[2]>>16)&15;state.root_generation=(values[3]>>16)&15;
    state.width=(values[2]>>20)&63;state.root_width=(values[3]>>20)&63;
    if(blackwell)state.target_generation=(state.target_register>>16)&15;
    else{
     const uint32_t rate=(state.target_register>>18)&3;
     state.target_generation=(gp102?3u:4u)-rate;
    }
    if(*state.gpu_max<1||*state.gpu_max>6||*state.root_max<1||*state.root_max>6||*state.generation<1||*state.generation>6||*state.root_generation<1||*state.root_generation>6||!has(*state.width,{1,2,4,8,16,32})||!has(*state.root_width,{1,2,4,8,16,32})||*state.target_generation<1||*state.target_generation>5||(state.target_register&31))fail("PCIe target/link state is busy or has unknown geometry",A::transient);
    if(blackwell){
     for(uint32_t generation=1;generation<=std::min({*state.gpu_max,*state.root_max,5u});++generation)state.allowed_generations.push_back(generation);
     state.support=true;
    }else{
     state.message="Read-only configured PCIe target Gen "+std::to_string(*state.target_generation)+
         ", negotiated GPU/root Gen "+std::to_string(*state.generation)+"/"+std::to_string(*state.root_generation);
    }
   }else{state.layout=layout_name(state.native);if(state.layout.empty())fail("Native clock-gating source layout is unsupported",A::unsupported);state.registers=registers(source_values(family,state.layout),family==Family::second_level,owner);for(auto& r:state.registers)r.release_value=family==Family::second_level&&state.layout=="tu10x"?1:0;state.support=std::any_of(state.registers.begin(),state.registers.end(),[](const auto& r){return r.available;});
    if(family==Family::second_level&&state.layout=="tu10x")state.unverified_source_peers={0x248018,0x246018,0x246218,0x246418,0x246618,0x246818,0x246A18,0x246C18,0x246E18,0x244018,0x244218,0x244418,0x244618,0x244818,0x244A18};}
  }
  std::ostringstream binding;binding<<int(family)<<':'<<state.layout;for(size_t i=0;i<(family==Family::pcie?2u:4u);++i)binding<<':'<<state.native[i];if(family==Family::engine)binding<<':'<<state.supported_engines.value_or(0);for(const auto& r:state.registers)binding<<':'<<r.address<<':'<<r.available<<':'<<r.status<<':'<<r.qualification;if(family==Family::pcie)binding<<':'<<*state.gpu_max<<':'<<*state.root_max;state.binding=binding.str();return state;
 }
 ClockGatingState fresh(Family f){for(int attempt=0;attempt<2;++attempt)try{const auto first=once(f);if(f==Family::pcie){
   if(first.support)return first;
   const auto second=once(f);
   if(first.binding!=second.binding||first.target_generation!=second.target_generation)fail("PCIe configured target changed between reads",A::transient);
   return second;
  }const auto second=once(f);if(!same_sample(f,first,second))fail("Clock-gating witness changed between fresh captures",A::transient);return second;}catch(const Error& e){if(e.kind!=A::transient||attempt)throw;}catch(const std::exception& e){if(attempt)fail(e.what(),A::transient);}fail("Bounded clock witness read failed",A::transient);}
 bool allowed(Family family,Mode mode,const ClockGatingState& s){if(!s.support)return false;if(mode==Mode::released)return true;
  if(family==Family::engine){if(!s.supported_engines||!s.eligible_engines)return false;return mode==Mode::enabled?*s.supported_engines&&s.supported_engines==s.eligible_engines:*s.eligible_engines!=0;}
  if(family==Family::block){if(mode!=Mode::disabled)return false;bool transition=false;for(const auto& r:s.registers){if(!r.available)return false;if(s.layout!="gb20x"&&(r.value&~r.disabled_value))return false;transition=transition||(r.value&r.disabled_value)!=0;}return transition;}
  if(family==Family::second_level){for(const auto& r:s.registers)if(r.available){if(mode==Mode::disabled&&r.value!=r.release_value)return false;if(mode==Mode::enabled&&r.value!=r.release_value&&r.value!=r.disabled_value)return false;}return true;}
  return false;
 }
 void flags(){data.needs_cleanup=false;for(size_t i=0;i<3;++i){auto& s=data.families[i];const auto& o=owners[i];s.owned=o.owned&&o.handle.has_value();s.uncertain=o.uncertain||o.allocation_unknown||o.free_unknown;s.mode=o.mode;s.arbitration_verified=o.arbitration;s.observed_engines=o.observed;s.observed_registers=static_cast<uint32_t>(std::count_if(o.bits.begin(),o.bits.end(),[](const auto& bit){return bit.second!=0;}));s.can_release=o.handle.has_value()||o.probe.has_value();data.needs_cleanup=data.needs_cleanup||s.can_release||o.allocation_unknown||o.free_unknown;
    const bool transition=o.handle&&o.owned&&o.requested&&!o.probe&&o.baseline.binding==s.binding;
    s.can_disable=!s.stale&&!s.uncertain&&(s.can_release?(transition&&o.mode!=Mode::disabled&&allowed(Family(i),Mode::disabled,o.baseline)):allowed(Family(i),Mode::disabled,s));
    s.can_enable=!s.stale&&!s.uncertain&&(s.can_release?(transition&&o.mode!=Mode::enabled&&allowed(Family(i),Mode::enabled,o.baseline)):allowed(Family(i),Mode::enabled,s));}
  data.families[3].uncertain=pcie_pending.has_value();data.undo_available=!undo.empty()||!completed.empty()||pcie_pending.has_value();++data.revision;
 }
 void publish(Family family,ClockGatingState state){auto& old=data.families[index(family)];if(family==Family::pcie&&state.support)state.initial_generation=old.binding==state.binding?old.initial_generation:state.target_generation;
  state.verification_scope=family==Family::pcie?"Configured target and both negotiated links; no throughput claim":family==Family::engine?"Partial independent engine eligibility witness; not physical gating":family==Family::block?"Partial source-bound BLCG READ32 witness; no raw register writes":"Partial source-bound SLCG READ32 witness; unknown peers remain unverified";
  if(state.message.empty())state.message=state.support?"Fresh source-qualified inspection":"Capability currently unavailable";old=std::move(state);flags();
 }
 void unavailable(Family family,A kind,const std::string& message){auto& s=data.families[index(family)];s.stale=!s.binding.empty();s.availability=kind;s.message=message;s.can_disable=s.can_enable=false;flags();}
 ClockGatingState read_one(Family family){try{auto state=fresh(family);publish(family,state);return state;}catch(const Error& e){unavailable(family,e.kind,e.what());throw;}catch(const std::exception& e){unavailable(family,A::transient,e.what());throw;}}
 uint32_t candidate(){uint32_t n=0;if(api.next_object)n=api.next_object();else{std::random_device random;n=0x60000000u|(random()&0xFFFFFFu);}if((n&0xFF000000u)!=0x60000000u)fail("Profiler candidate is outside the owned object namespace");for(const auto& o:owners)if(o.handle==n||o.probe==n)fail("Profiler candidate duplicates another owned handle");return n;}
 void allocate(Owner& o,bool probe=false){anchor(o);auto& handle=probe?o.probe:o.handle;if(handle)fail("Profiler object already allocated");const auto h=candidate();if(h==o.transport.header[12]||h==o.transport.header[13])fail("Profiler candidate collides with borrowed root/parent");
  std::vector<uint32_t> words(o.transport.header,o.transport.header+12);const uint32_t tail[]={o.transport.header[12],o.transport.header[13],h,0xB2CC,8,0x77FEF81E,0,UINT32_MAX,0,0};words.insert(words.end(),std::begin(tail),std::end(tail));words[2]=88;words[4]=0x0500002A;words[5]=words[11]=0;
  bool dispatched=false;try{send(words,o.transport.fields,19,{},&dispatched,[&]{handle=h;if(!probe)o.lifecycle=++next_lifecycle;o.uncertain=true;});anchor(o);}catch(...){if(dispatched&&!handle){o.allocation_unknown=true;o.uncertain=true;}throw;}
 }
 std::vector<uint32_t> profiler_control(Family,Owner& o,bool probe,uint32_t command,const std::vector<uint32_t>& payload,const std::vector<size_t>& outputs={}){if(o.free_unknown)fail("Profiler FREE outcome unknown; numeric handle cannot be controlled again, driver reset required");anchor(o);const auto handle=probe?o.probe:o.handle;if(!handle)fail("No owned profiler object for this operation");std::vector<uint32_t> words(o.transport.header,o.transport.header+17);words.insert(words.end(),payload.begin(),payload.end());words[2]=uint32_t(words.size()*4);words[5]=words[11]=0;words[13]=*handle;words[14]=command;words[15]=uint32_t(payload.size()*4);words[16]=UINT32_MAX;
  bool dispatched=false;try{auto reply=send(words,o.transport.fields,16,outputs,&dispatched);if(command==0xB0CC0301&&!probe)o.requested=true;if(command==0xB0CC0302&&!probe)o.requested=false;return reply;}catch(...){if(command==0xB0CC0301&&!probe&&dispatched)o.requested=true;throw;}
 }
 void free_object(Owner& o,bool probe=false){if(o.free_unknown)fail("Profiler FREE outcome unknown; never re-free an unproved numeric handle, driver reset required");auto& handle=probe?o.probe:o.handle;if(!handle)return;anchor(o);std::vector<uint32_t> words(o.transport.header,o.transport.header+12);const uint32_t tail[]={o.transport.header[12],o.transport.header[13],*handle,UINT32_MAX};words.insert(words.end(),std::begin(tail),std::end(tail));words[2]=64;words[4]=0x0500000C;words[5]=words[11]=0;
  bool dispatched=false,acknowledged=false;try{send(words,o.transport.fields,15,{},&dispatched,[&]{acknowledged=true;handle.reset();if(!probe){o.requested=false;o.owned=false;}});}catch(...){if(dispatched&&!acknowledged){o.free_unknown=true;o.uncertain=true;}throw;}
 }
 uint32_t shift(Family f){return f==Family::engine?0:f==Family::block?2:4;}
 void request_profiler(Family family,Owner& owner,Mode mode){const auto bit=shift(family);const auto reply=profiler_control(family,owner,false,0xB0CC0301,{UINT32_MAX,(mode==Mode::enabled?2u:1u)<<bit,UINT32_MAX},{17,19});if(reply[17]||((reply[19]>>bit)&3u))fail("Named profiler request rejected: global "+std::to_string(reply[17])+", feature "+std::to_string((reply[19]>>bit)&3u),((reply[19]>>bit)&3u)==2?A::unsupported:A::invalid);}
 void arbitration(Family family,Owner& owner){allocate(owner,true);try{const auto bit=shift(family);const auto reply=profiler_control(family,owner,true,0xB0CC0301,{UINT32_MAX,1u<<bit,UINT32_MAX},{17,19});if(reply[17]!=0x63||((reply[19]>>bit)&3u)!=1)fail("Opposing DISABLE did not return exact arbitration rejection (99, selected 1)");free_object(owner,true);}catch(...){try{free_object(owner,true);}catch(...){ }throw;}owner.arbitration=true;}
 void verify_active(Family family,const ClockGatingState& s,const Owner& o){if(family==Family::engine){if(!s.support||s.supported_engines!=o.baseline.supported_engines)fail("Owned ELCG support changed");if(o.mode==Mode::enabled){if(s.eligible_engines!=s.supported_engines)fail("Owned ENABLE eligibility changed");}else if(!s.eligible_engines||(*s.eligible_engines&o.observed))fail("Owned DISABLE is no longer independently visible");}
  else{if(!same_inventory(s,o.baseline))fail("Owned source register inventory changed");for(const auto& r:s.registers)if(r.available){const auto before=std::find_if(o.baseline.registers.begin(),o.baseline.registers.end(),[&](const auto& x){return x.address==r.address;});if(family==Family::block){if(s.layout!="gb20x"&&r.value)fail("Owned full-word BLCG disable no longer visible");const auto observed=o.bits.find(r.address);if(observed!=o.bits.end()&&(r.value&observed->second))fail("Owned BLCG cleared bits became set");(void)before;}else if(r.value!=(o.mode==Mode::enabled?r.release_value:r.disabled_value))fail("Owned SLCG source values changed");}}
 }
 ClockGatingResult hold(Family family,Mode mode){ClockGatingResult result;auto& owner=owners[index(family)];const auto prior_mode=owner.mode;try{if(mode!=Mode::disabled&&mode!=Mode::enabled)fail("Select an explicit named gating mode");if(owner.uncertain||owner.allocation_unknown||owner.free_unknown)fail("Profiler outcome uncertain; release/recover this owned object first");const auto before=read_one(family);
   if(owner.handle){if(owner.mode!=mode)fail("Release the owned family before changing its mode");verify_active(family,before,owner);result.ok=true;result.message="Owned request remains independently corroborated";return result;}
   if(!allowed(family,mode,before))fail("Current source witness cannot qualify the requested mode",A::unsupported);before_history();owner.baseline=before;owner.mode=mode;owner.observed=0;owner.bits.clear();owner.arbitration=false;allocate(owner);owner.uncertain=true;
   request_profiler(family,owner,mode);result.may_have_changed=true;owner.owned=true;const auto after=read_one(family);if(family==Family::engine){if(before.supported_engines!=after.supported_engines||!after.eligible_engines)fail("ELCG support changed during request");if(mode==Mode::enabled){if(after.eligible_engines!=after.supported_engines)fail("ELCG ENABLE did not keep complete eligibility");arbitration(family,owner);const auto final=read_one(family);if(final.supported_engines!=before.supported_engines||final.eligible_engines!=final.supported_engines)fail("ELCG ENABLE changed after arbitration probe");}else{if(*after.eligible_engines&~*before.eligible_engines)fail("ELCG request added eligible engines");owner.observed=*before.eligible_engines&~*after.eligible_engines;if(!owner.observed)fail("ELCG request produced no independent eligibility transition");}}
   else{if(!same_inventory(before,after))fail("Clock register inventory changed during request");bool changed=false;for(const auto& r:after.registers)if(r.available){const auto old=std::find_if(before.registers.begin(),before.registers.end(),[&](const auto& x){return x.address==r.address;});changed=changed||old->value!=r.value;
     if(family==Family::block){const auto cleared=old->value&~r.value;if((r.value&~old->value)||(cleared&~r.disabled_value)||(after.layout!="gb20x"&&r.value))fail("BLCG request changed outside qualified source masks/full words");owner.bits[r.address]=cleared;}
     else{if(r.value!=(mode==Mode::enabled?r.release_value:r.disabled_value))fail("SLCG request did not match source-defined register values");owner.bits[r.address]=old->value^r.value;}}
    if(mode==Mode::disabled&&!changed)fail("Named gating request produced no independent register transition");if(mode==Mode::enabled){arbitration(family,owner);const auto final=read_one(family);if(!same_inventory(after,final))fail("SLCG inventory changed after arbitration probe");for(const auto& r:final.registers)if(r.available&&r.value!=r.release_value)fail("SLCG source enabled values changed after arbitration probe");}}
   owner.uncertain=false;result.ok=true;result.message="Owned named request corroborated by partial independent witnesses; no physical gating claim";
  }catch(const std::exception& e){result.message=e.what();owner.uncertain=owner.handle.has_value()||owner.probe.has_value()||owner.allocation_unknown||owner.free_unknown;if(!owner.uncertain)owner.mode=prior_mode;result.may_have_changed=result.may_have_changed||owner.requested;}flags();return result;
 }
 ClockGatingResult release_one(Family family){ClockGatingResult result;auto& owner=owners[index(family)];if(owner.free_unknown){result.message="Profiler FREE outcome unknown; no further control or FREE is safe, driver reset required";return result;}if(!owner.handle&&!owner.probe){result.ok=!owner.allocation_unknown;result.message=owner.allocation_unknown?"Profiler allocation outcome unproved; driver reset required":"No profiler object owned by this family";return result;}before_history();owner.uncertain=true;std::string errors;std::optional<ClockGatingState> before;
  try{if(owner.probe)free_object(owner,true);}catch(const std::exception& e){errors=e.what();}
  try{before=read_one(family);if(owner.mode==Mode::enabled)verify_active(family,*before,owner);if(owner.handle&&owner.requested){const uint32_t selector=3u<<shift(family);profiler_control(family,owner,false,0xB0CC0302,{selector});owner.owned=false;result.may_have_changed=true;}
   const auto after=read_one(family);if(family==Family::engine){if(before->supported_engines!=after.supported_engines||!before->eligible_engines||!after.eligible_engines)fail("ELCG support changed during release");const auto expected=owner.mode==Mode::enabled?after.supported_engines.value_or(0):*before->eligible_engines|owner.observed;if(*after.eligible_engines!=expected)fail("ELCG release did not match exact eligible mask witness");}
   else{if(!same_inventory(owner.baseline,after))fail("Register inventory changed during release");for(const auto& r:after.registers)if(r.available){uint32_t expected=r.release_value;if(family==Family::block){if(after.layout!="gb20x"){const auto old=std::find_if(owner.baseline.registers.begin(),owner.baseline.registers.end(),[&](const auto& x){return x.address==r.address;});expected=old->value;}else{const auto old=std::find_if(before->registers.begin(),before->registers.end(),[&](const auto& x){return x.address==r.address;});expected=old->value|owner.bits[r.address];}}if(r.value!=expected)fail("Release source register readback differs from qualified restoration witness");}}
  }catch(const std::exception& e){if(!errors.empty())errors+="; ";errors+=e.what();}
  // Free only our known object even if predicates failed; freeing its own
  // request is lifecycle cleanup, never replay of captured register words.
  try{if(owner.handle){result.may_have_changed=result.may_have_changed||owner.requested;free_object(owner);}}catch(const std::exception& e){if(!errors.empty())errors+="; ";errors+=e.what();}
  owner.uncertain=owner.handle.has_value()||owner.probe.has_value()||owner.allocation_unknown;if(!owner.uncertain){owner.owned=false;owner.requested=false;owner.mode=Mode::released;owner.observed=0;owner.bits.clear();owner.arbitration=false;}
  result.ok=errors.empty()&&!owner.uncertain;result.message=result.ok?"Released and freed only this family's owned profiler request; partial source witness verified":"Owned cleanup/verification: "+errors;data.families[index(family)].message=result.message;flags();return result;
 }
 ClockGatingResult pcie(uint32_t generation,const std::optional<uint32_t>& expected={}){ClockGatingResult result;try{const auto before=read_one(Family::pcie);if(expected&&before.target_generation!=expected)fail("PCIe target changed since the draft");if(std::find(before.allowed_generations.begin(),before.allowed_generations.end(),generation)==before.allowed_generations.end())fail("PCIe generation exceeds current GPU/root capability");
   if(before.target_generation==generation&&before.generation==generation&&before.root_generation==generation){result.ok=true;result.message="Target and both negotiated links already match";return result;}before_history();Bytes request(4);put(request,0,generation);bool dispatched=false;pcie_refused=false;
   try{const auto returned=control(0x20801805,request,&dispatched);if(returned!=request)fail("PCIe SET changed its payload");}catch(...){
    // A refused request that reads back as before changed nothing: no recovery is needed.
    if(pcie_refused){pcie_refused=false;try{const auto after=read_one(Family::pcie);dispatched=after.binding!=before.binding||after.target_register!=before.target_register;}catch(const std::exception&){}
     if(catalog_finish)catalog_finish(dispatched,false);}
    result.may_have_changed=dispatched;throw;}result.may_have_changed=true;
   for(unsigned attempt=0;attempt<3;++attempt){if(attempt){const auto ms=attempt==1?50u:200u;if(api.sleep)api.sleep(ms);else std::this_thread::sleep_for(std::chrono::milliseconds(ms));}try{const auto after=read_one(Family::pcie);
     if(after.binding==before.binding&&after.target_generation==generation&&after.generation==generation&&after.root_generation==generation&&after.width==before.width&&after.root_width==before.root_width&&(after.target_register&~0xF0000u)==(before.target_register&~0xF0000u)){result.ok=true;result.message="PCIe target and both link generations verified; widths and unselected register bits preserved";return result;}}
    catch(const Error& e){if(e.kind!=A::transient)throw;}catch(const std::exception&){}}
   result.message="PCIe request dispatched but target/links/width/preserved bits were not verified; typed Undo retained";
  }catch(const std::exception& e){result.message=e.what();}return result;
 }
 // A later read that shows the requested target proves the request. The link itself may train later.
 void settle_pcie(){if(!pcie_pending)return;const auto& s=data.families[3];
  if(s.stale||s.binding!=pcie_pending->binding||!pcie_pending->preserved||pcie_preserved(s)!=pcie_pending->preserved||s.target_generation!=pcie_pending->attempted)return;
  pcie_pending.reset();flags();}
 static uint32_t pcie_preserved(const ClockGatingState& s){return s.target_register&~0xF0000u;}
 void validate(const ClockGatingRequest& request,const ClockGatingState& state){const auto n=index(request.family);if(request.binding.empty()||state.binding!=request.binding)fail("Clock family target/layout binding changed");
  if(request.family==Family::pcie){if(pcie_pending)fail("Recover the retained prior PCIe target before another PCIe request");if(request.mode!=Mode::released||!request.generation||std::find(state.allowed_generations.begin(),state.allowed_generations.end(),request.generation)==state.allowed_generations.end())fail("PCIe request is outside current typed capabilities");if(!state.target_generation||std::find(state.allowed_generations.begin(),state.allowed_generations.end(),*state.target_generation)==state.allowed_generations.end())fail("Original PCIe target cannot be restored within current capabilities");if(request.expected_generation&&request.expected_generation!=state.target_generation)fail("PCIe target changed since the draft");return;}
  if(request.generation||request.expected_generation||(request.mode!=Mode::released&&request.mode!=Mode::disabled&&request.mode!=Mode::enabled))fail("Malformed named gating request");const auto& owner=owners[n];if(request.mode==Mode::released)return;if(owner.uncertain||owner.allocation_unknown||owner.free_unknown)fail("Recover/release the uncertain owned profiler object first");
  if(owner.handle){if(!owner.owned||!owner.requested||owner.probe)fail("An independently witnessed owned request is required before changing its mode");verify_active(request.family,state,owner);if(owner.mode!=request.mode&&(owner.baseline.binding!=state.binding||!allowed(request.family,request.mode,owner.baseline)))fail("Captured independent release-state capability cannot qualify the opposing mode",A::unsupported);}else if(!allowed(request.family,request.mode,state))fail("Current source witness does not qualify that named mode",A::unsupported);
 }
 ClockGatingResult named(Family family,Mode mode){ClockGatingResult result;try{const auto current=read_one(family);validate({family,mode,0,current.binding,{}},current);auto& owner=owners[index(family)];
   if(owner.handle&&owner.mode!=mode){const auto binding=current.binding;const auto released=release_one(family);result.may_have_changed=released.may_have_changed;if(!released.ok){result.message="Opposing mode was not acquired: "+released.message;return result;}
    const auto fresh=read_one(family);if(fresh.binding!=binding||!allowed(family,mode,fresh))fail("Fresh released witness cannot qualify the opposing mode; prior typed request retained for Undo",A::unsupported);
   }
   const auto held=hold(family,mode);result.ok=held.ok;result.may_have_changed=result.may_have_changed||held.may_have_changed;result.message=held.message;
  }catch(const std::exception& e){result.message=e.what();}return result;
 }
 ClockGatingResult apply(const std::vector<ClockGatingRequest>& requests){ClockGatingResult result;history_armed=true;struct HistoryScope {bool& armed;~HistoryScope(){armed=false;}} history_scope{history_armed};Guard guard(api.transport,gpu);if(!guard.held){result.message="GPU lock unavailable";return result;}std::vector<Undo> issued;
  try{if(requests.empty()||requests.size()>4)fail("Select one to four independent families");std::set<size_t> seen;for(const auto& request:requests){if(!seen.insert(index(request.family)).second)fail("Duplicate selected clock family");
    // Explicit release must remain possible when a witness getter failed.
    if(request.family!=Family::pcie&&request.mode==Mode::released){if(request.binding.empty()||request.binding!=data.families[index(request.family)].binding)fail("Release profile binding changed");if(request.generation||request.expected_generation)fail("Release has no generation payload");continue;}
    validate(request,read_one(request.family));}
   for(const auto& request:requests){const auto n=index(request.family);Undo record;record.family=request.family;record.binding=request.binding;record.after=request.mode;
    ClockGatingResult applied;bool changed=false;
    if(request.family==Family::pcie){const auto before=read_one(request.family);validate(request,before);record.generation=before.target_generation;record.attempted=request.generation;record.preserved=pcie_preserved(before);applied=pcie(request.generation,request.expected_generation);changed=applied.may_have_changed;if(!applied.ok&&changed)pcie_pending=record;}
    else{const auto& owner=owners[n];const bool qualified_before=owner.owned&&!owner.uncertain;record.before=qualified_before?owner.mode:Mode::released;
     if(request.mode==Mode::released)applied=release_one(request.family);else applied=named(request.family,request.mode);changed=applied.may_have_changed&&(request.mode==Mode::released?qualified_before:record.before!=request.mode);}
    result.may_have_changed=result.may_have_changed||applied.may_have_changed;if(changed)issued.push_back(record);if(!applied.ok)fail(applied.message,A::transient);
   }
   // Verify all selected requests after other selected families execute.
   for(const auto& request:requests){if(request.family==Family::pcie){const auto now=read_one(request.family);if(now.binding!=request.binding||now.target_generation!=request.generation||now.generation!=request.generation||now.root_generation!=request.generation)fail("Final selected PCIe target/link readback differs");}
    else{const auto& owner=owners[index(request.family)];if(request.mode==Mode::released){if(owner.handle||owner.probe)fail("Selected profiler object remains allocated");}else{const auto now=read_one(request.family);if(owner.mode!=request.mode||!owner.owned||owner.uncertain)fail("Selected owned profiler request is unconfirmed");verify_active(request.family,now,owner);}}}
   result.ok=true;result.message="Selected named requests verified within their documented partial/configured scope";
  }catch(const std::exception& e){result.message=e.what();for(const auto& record:issued)if(record.family==Family::pcie&&!pcie_pending)pcie_pending=record;}
  if(!issued.empty()){undo=std::move(issued);completed.clear();}data.message=result.message;flags();return result;
 }
 ClockGatingResult restore(const Undo& record){ClockGatingResult out;try{if(record.family==Family::pcie){const auto current=read_one(Family::pcie);if(current.binding!=record.binding||!record.generation)fail("Original PCIe target binding unavailable");if(current.target_generation!=record.generation&&current.target_generation!=record.attempted)fail("PCIe target was replaced by another request; Undo retained");out=pcie(*record.generation);
    // The target is all that was changed. Its link may train below it, as it can have done before the edit.
    if(!out.ok&&out.may_have_changed)try{if(restored(record)){out.ok=true;out.message="PCIe target restored and read back; the link has not trained to it";}}catch(const std::exception&){}
    if(out.ok&&pcie_pending&&pcie_pending->binding==record.binding&&pcie_pending->generation==record.generation)pcie_pending.reset();else if(!out.ok&&out.may_have_changed&&!pcie_pending)pcie_pending=record;return out;}
   if(record.before==Mode::released)return release_one(record.family);auto& owner=owners[index(record.family)];if(owner.handle&&owner.mode!=record.before&&owner.mode!=record.after)fail("A different owned gating mode replaced this Undo");const auto state=read_one(record.family);if(state.binding!=record.binding)fail("Original gating source binding changed");
   if(owner.handle&&owner.uncertain){if(owner.allocation_unknown||owner.free_unknown)fail("Unknown object lifecycle cannot be reversed before driver reset");const auto cleanup=release_one(record.family);if(!cleanup.ok)return cleanup;auto restored=named(record.family,record.before);restored.may_have_changed=restored.may_have_changed||cleanup.may_have_changed;return restored;}
   return named(record.family,record.before);
  }catch(const std::exception& e){out.message=e.what();return out;}}
 bool restored(const Undo& record){if(record.family==Family::pcie){const auto current=read_one(Family::pcie);return current.binding==record.binding&&current.target_generation==record.generation;}
  const auto& owner=owners[index(record.family)];if(record.before==Mode::released)return !owner.handle&&!owner.probe;if(!owner.owned||owner.mode!=record.before||owner.uncertain)return false;const auto current=read_one(record.family);if(current.binding!=record.binding)return false;verify_active(record.family,current,owner);return true;
 }
 dc_target profile_bind(uint32_t families){try{return bind();}catch(const Error& e){for(size_t i=0;i<4;++i)if(families&(1u<<i))unavailable(Family(i),e.kind,e.what());throw;}catch(const std::exception& e){for(size_t i=0;i<4;++i)if(families&(1u<<i))unavailable(Family(i),A::transient,e.what());throw;}}
 ClockGatingPlan prepare(const std::vector<ClockGatingRequest>& requests){
  if(requests.empty()||requests.size()>4)fail("Select one to four clock/PCIe families");auto state=std::make_shared<ClockGatingPlan::State>();state->session=session;std::set<size_t> seen;bool changes=false;
  for(const auto& request:requests){const auto n=index(request.family);if(!seen.insert(n).second)fail("Duplicate selected clock family");const auto current=read_one(request.family);validate(request,current);
   if(n<3){const auto& owner=owners[n];if(owner.uncertain||owner.allocation_unknown||owner.free_unknown||owner.probe)fail("Resolve uncertain/probe profiler ownership before catalog preflight");if(owner.handle){if(!owner.owned||!owner.requested)fail("Catalog Release requires a qualified owned request");verify_active(request.family,current,owner);}else if(owner.owned||owner.requested)fail("Profiler ownership is not independently qualified");state->owners.push_back(stamp(owner));}else state->owners.push_back({});
   changes=changes||(n==3?current.target_generation!=request.generation||current.generation!=request.generation||current.root_generation!=request.generation:request.mode!=(owners[n].owned?owners[n].mode:Mode::released));
   auto frozen=request;if(request.family==Family::pcie)frozen.expected_generation=current.target_generation;state->requests.push_back(std::move(frozen));state->before.push_back(current);
  }uint32_t mask=0;for(const auto& request:requests)mask|=1u<<index(request.family);state->target=profile_bind(mask);ClockGatingPlan plan;plan.ok=true;plan.changes=changes;plan.state=std::move(state);plan.message="All selected clock ownership/PCIe targets preflighted without allocation or SET";return plan;
 }
 const ClockGatingPlan::State& qualify(const ClockGatingPlan& plan){if(!plan.ok||!plan.state||plan.state->session!=session||plan.state->requests.empty()||plan.state->before.size()!=plan.state->requests.size()||plan.state->owners.size()!=plan.state->requests.size())fail("Clock plan belongs to another session or is invalid");uint32_t mask=0;for(const auto& r:plan.state->requests)mask|=1u<<index(r.family);const auto target=profile_bind(mask);const auto& old=plan.state->target;if(old.size!=sizeof(old)||old.architecture!=target.architecture||old.handle!=target.handle||old.device_id!=target.device_id||old.subsystem_id!=target.subsystem_id||std::strcmp(old.slot,target.slot))fail("Clock plan exact target changed");return *plan.state;}
 // A request its own panel already put back is what Undo would restore: take over its owner.
 void adopt_original(ClockGatingReceipt::State::Change& change){
  if(change.unknown_allocation||change.record.family==Family::pcie)return;const auto& owner=owners[index(change.record.family)];
  if(owner.uncertain||owner.probe||owner.allocation_unknown||owner.free_unknown||same_stamp(stamp(owner),change.expected))return;
  if(restored(change.record))change.expected=stamp(owner);
 }
 ClockGatingReceipt::State& qualify(const ClockGatingReceipt& receipt){if(!receipt.state||receipt.state->session!=session||receipt.state->changes.empty())fail("Clock receipt belongs to another session or has no issued transition");uint32_t mask=0;for(const auto& c:receipt.state->changes)mask|=1u<<index(c.record.family);const auto target=profile_bind(mask);const auto& old=receipt.state->target;if(old.size!=sizeof(old)||old.architecture!=target.architecture||old.handle!=target.handle||old.device_id!=target.device_id||old.subsystem_id!=target.subsystem_id||std::strcmp(old.slot,target.slot))fail("Clock receipt target changed");return *receipt.state;}
 bool current_undo(const ClockGatingReceipt::State& receipt)const{if(receipt.session!=session||receipt.changes.empty()||receipt.changes.size()!=undo.size()||!completed.empty())return false;for(size_t i=0;i<undo.size();++i){const auto& a=undo[i];const auto& b=receipt.changes[i].record;if(a.family!=b.family||a.before!=b.before||a.after!=b.after||a.generation!=b.generation||a.attempted!=b.attempted||a.binding!=b.binding)return false;}return true;}
 void desired(const ClockGatingRequest& request){const auto n=index(request.family);const auto current=read_one(request.family);if(current.binding!=request.binding)fail("Selected clock source/layout binding changed");if(n==3){if(current.uncertain||current.target_generation!=request.generation||current.generation!=request.generation||current.root_generation!=request.generation)fail("Selected PCIe target/link readback differs");}else{const auto& owner=owners[n];if(request.mode==Mode::released){if(owner.handle||owner.probe||owner.owned||owner.uncertain||owner.allocation_unknown||owner.free_unknown)fail("Selected own profiler request was not released");}else{if(!owner.owned||owner.uncertain||owner.mode!=request.mode)fail("Selected owned clock mode differs");verify_active(request.family,current,owner);}}}
 void original(const ClockGatingPlan::State& plan){for(size_t i=0;i<plan.requests.size();++i){const auto& request=plan.requests[i];const auto n=index(request.family);const auto current=read_one(request.family);if(current.binding!=request.binding)fail("Selected clock binding changed since preflight");if(n==3){if(current.target_generation!=plan.before[i].target_generation)fail("Selected PCIe original target changed");validate(request,current);}else{if(!same_stamp(stamp(owners[n]),plan.owners[i]))fail("Selected profiler owner changed since preflight");validate(request,current);if(owners[n].handle)verify_active(request.family,current,owners[n]);}}}
};
ClockGatingService::ClockGatingService(ClockGatingApi api,dc_gpu* gpu,const dc_gpu_identity& identity):impl_(std::make_unique<Impl>(std::move(api),gpu,identity)){}
ClockGatingService::~ClockGatingService()=default;
PascalTimingSample ClockGatingService::read_pascal_memory_config() try {
 auto& p=*impl_;
 Guard guard(p.api.transport,p.gpu);
 if(!guard.held)fail("Cannot lock the GPU for the timing read",A::transient);
 if(p.bind().architecture!=4)fail("The firmware timing read requires Pascal",A::unsupported);
 // The existing row fingerprint uses CONFIG1 and CONFIG3. Keep their
 // read available on drivers with partial support for the other four words.
 constexpr uint32_t config0=0x009a0290;
 const auto anchors=p.registers({{config0+4,0},{config0+12,0}},false,nullptr,true);
 PascalTimingSample sample{0,anchors[0].value,anchors[1].value};
 for(const unsigned word:{0u,2u,4u,5u}) {
  try {
   const auto row=p.registers({{config0+4*word,0}},true,nullptr,true).front();
   if(row.available)sample.set_word(word,row.value);
  } catch(const Error& error) {
   if(error.kind!=A::unsupported&&error.kind!=A::transient)throw;
  }
 }
 return sample;
} catch(const Error& error) {
 throw VoltageEquationEvidenceError(error.what(),error.kind);
}
void ClockGatingService::set_history_callback(std::function<void()> callback){impl_->history_callback=std::move(callback);}
bool ClockGatingService::needs_cleanup()const{return impl_->data.needs_cleanup;}
const ClockGatingData& ClockGatingService::state()const{return impl_->data;}
void ClockGatingService::publish_result(const std::string& message){impl_->data.message=message;impl_->flags();}
const ClockGatingData& ClockGatingService::read(uint32_t families){auto& p=*impl_;Guard guard(p.api.transport,p.gpu);if(!families||(families&~15u)){p.data.message="Select understood clock-gating families";p.flags();return p.data;}
 for(size_t i=0;i<4;++i)if(families&(1u<<i))try{if(!guard.held)fail("GPU lock unavailable",A::transient);p.read_one(Family(i));if(i==3)p.settle_pcie();}catch(const Error& e){p.unavailable(Family(i),e.kind,e.what());}catch(const std::exception& e){p.unavailable(Family(i),A::transient,e.what());}
 p.data.message="Explicit clock/PCIe inspection completed; each family reports independent status";p.flags();return p.data;
}
ClockGatingResult ClockGatingService::apply(const ClockGatingRequest& request){return impl_->apply({request});}
ClockGatingResult ClockGatingService::apply(const std::vector<ClockGatingRequest>& requests){return impl_->apply(requests);}
ClockGatingPlan ClockGatingService::preview(const std::vector<ClockGatingRequest>& requests){auto& p=*impl_;ClockGatingPlan result;Guard guard(p.api.transport,p.gpu);try{if(!guard.held)fail("GPU lock unavailable");result=p.prepare(requests);}catch(const std::exception& e){result.message=e.what();}p.data.message=result.message;p.flags();return result;}
ClockGatingResult ClockGatingService::apply_profile(const ClockGatingPlan& plan,const std::function<void(const ClockGatingReceipt&)>& journal){
 auto& p=*impl_;ClockGatingResult result;Guard guard(p.api.transport,p.gpu);ClockGatingReceipt receipt;
 try{if(!guard.held)fail("GPU lock unavailable");const auto& prepared=p.qualify(plan);p.original(prepared);
  for(size_t i=0;i<prepared.requests.size();++i){const auto& request=prepared.requests[i];const auto n=index(request.family);
   // Recheck the entire selected prefix/original suffix before the next
   // mutation; full desired verification also includes initial no-ops.
   for(size_t j=0;j<prepared.requests.size();++j){const auto& selected=prepared.requests[j];if(j<i)p.desired(selected);else{const auto fresh=p.read_one(selected.family);if(fresh.binding!=selected.binding)fail("Selected source binding changed during catalog Apply");if(selected.family==Family::pcie){if(fresh.target_generation!=prepared.before[j].target_generation)fail("Selected PCIe baseline changed");}else if(!same_stamp(stamp(p.owners[index(selected.family)]),prepared.owners[j]))fail("Selected profiler owner changed during catalog Apply");}}
   if(!receipt.state){receipt.state=std::make_shared<ClockGatingReceipt::State>();receipt.state->session=p.session;receipt.state->target=prepared.target;receipt.state->previous_undo=p.undo;receipt.state->previous_completed=p.completed;receipt.state->previous_external=p.external;}
   Undo record;record.family=request.family;record.binding=request.binding;record.after=request.mode;if(n==3){record.generation=prepared.before[i].target_generation;record.attempted=request.generation;record.preserved=p.pcie_preserved(prepared.before[i]);}else record.before=prepared.owners[i].owned?prepared.owners[i].mode:Mode::released;
   std::optional<size_t> entry;bool issued=false;
   p.catalog_launch=[&]{if(!entry){entry=receipt.state->changes.size();const auto original=n<3?prepared.owners[i]:OwnerStamp{};receipt.state->changes.push_back({record,original,original,false});try{if(journal)journal(receipt);}catch(...){receipt.state->changes.pop_back();entry.reset();throw;}}};
   p.catalog_finish=[&](bool dispatched,bool unknown_allocation){if(dispatched){issued=true;result.may_have_changed=true;if(entry&&unknown_allocation)receipt.state->changes[*entry].unknown_allocation=true;}else if(!issued&&entry){receipt.state->changes.pop_back();entry.reset();}};
   ClockGatingResult action;try{if(n==3)action=p.pcie(request.generation,request.expected_generation);else if(request.mode==Mode::released)action=p.release_one(request.family);else action=p.named(request.family,request.mode);}catch(...){p.catalog_launch={};p.catalog_finish={};if(entry&&n<3)receipt.state->changes[*entry].expected=stamp(p.owners[n]);throw;}
   p.catalog_launch={};p.catalog_finish={};if(entry){if(n<3){if(receipt.state->changes[*entry].unknown_allocation){p.owners[n].uncertain=true;p.owners[n].allocation_unknown=true;action.ok=false;action.message+="; allocation outcome unproved, no handle may be adopted or freed; driver reset required";}receipt.state->changes[*entry].expected=stamp(p.owners[n]);}else if(!action.ok&&issued)p.pcie_pending=record;}
   if(!action.ok)fail(action.message);
  }
  for(const auto& request:prepared.requests)p.desired(request);result.ok=true;result.message="Entire selected clock/PCIe plan verified within its documented request/witness scope";
 }catch(const std::exception& e){p.catalog_launch={};p.catalog_finish={};if(receipt.state)for(const auto& change:receipt.state->changes)if(change.record.family==Family::pcie&&!p.pcie_pending)p.pcie_pending=change.record;result.message=std::string(e.what())+(result.may_have_changed?"; typed issued clock receipt retained":"; no clock mutation dispatched");}
 if(receipt.state&&!receipt.state->changes.empty()){p.external=receipt.state;p.undo.clear();for(const auto& change:receipt.state->changes)p.undo.push_back(change.record);p.completed.clear();}
 p.data.message=result.message;p.flags();return result;
}
ClockGatingResult ClockGatingService::verify(const ClockGatingPlan& plan){auto& p=*impl_;ClockGatingResult result;Guard guard(p.api.transport,p.gpu);try{if(!guard.held)fail("GPU lock unavailable");const auto& prepared=p.qualify(plan);for(const auto& request:prepared.requests)p.desired(request);result.ok=true;result.message="All selected desired clock requests verified";}catch(const std::exception& e){result.message=e.what();}p.data.message=result.message;p.flags();return result;}
ClockGatingResult ClockGatingService::verify(const ClockGatingReceipt& receipt,bool original){auto& p=*impl_;ClockGatingResult result;Guard guard(p.api.transport,p.gpu);try{if(!guard.held)fail("GPU lock unavailable");auto& state=p.qualify(receipt);for(auto& change:state.changes){if(original)p.adopt_original(change);if(change.unknown_allocation)fail("Profiler allocation outcome unknown; no lifecycle verification possible");const auto& record=change.record;if(original){if(record.family!=Family::pcie&&!same_stamp(stamp(p.owners[index(record.family)]),change.expected))fail("Original profiler ownership lifecycle was replaced");if(!p.restored(record))fail("Original issued clock request differs");}else{const auto n=index(record.family);if(n<3&&!same_stamp(stamp(p.owners[n]),change.expected))fail("Issued profiler owner was replaced");ClockGatingRequest desired{record.family,record.after,record.attempted.value_or(0),record.binding,{}};p.desired(desired);}}result.ok=true;result.message=original?"Original issued clock requests verified":"Issued desired clock requests verified";}catch(const std::exception& e){result.message=e.what();}p.data.message=result.message;p.flags();return result;}
ClockGatingResult ClockGatingService::restore(const ClockGatingReceipt& receipt){
 auto& p=*impl_;ClockGatingResult result;Guard guard(p.api.transport,p.gpu);
 try{if(!guard.held)fail("GPU lock unavailable");auto& state=p.qualify(receipt);
  const auto candidate=[&](ClockGatingReceipt::State::Change& change){p.adopt_original(change);if(change.unknown_allocation)fail("Unproved profiler allocation cannot be freed or called restored; driver reset required");const auto& record=change.record;const auto n=index(record.family);if(n<3&&p.owners[n].free_unknown)fail("Profiler FREE outcome unknown; no restoration SET/free is safe before reset");const auto current=p.read_one(record.family);if(current.binding!=record.binding)fail("Original clock source binding changed");if(n==3){if(current.target_generation!=record.generation&&current.target_generation!=record.attempted)fail("PCIe target replaced externally; no restore issued");}else if(!same_stamp(stamp(p.owners[n]),change.expected))fail("Profiler owner changed outside this receipt; no restore issued");};
  for(auto& change:state.changes)candidate(change);
  bool replace_undo=p.undo.size()==state.changes.size();if(replace_undo)for(size_t i=0;i<p.undo.size();++i){const auto& a=p.undo[i];const auto& b=state.changes[i].record;if(a.family!=b.family||a.binding!=b.binding||a.before!=b.before||a.after!=b.after||a.generation!=b.generation||a.attempted!=b.attempted)replace_undo=false;}
  for(auto it=state.changes.rbegin();it!=state.changes.rend();++it){candidate(*it);const auto restored=p.restore(it->record);result.may_have_changed=result.may_have_changed||restored.may_have_changed;if(it->record.family!=Family::pcie)it->expected=stamp(p.owners[index(it->record.family)]);if(!restored.ok)fail(restored.message);}
  for(const auto& change:state.changes)if(!p.restored(change.record))fail("Final original clock request differs; complete receipt retained");
  if(p.external.lock()==receipt.state){
   // Reacquiring a deliberately released prior request creates a new owned
   // object. Rebase only the proven predecessor receipt whose exact owner
   // was captured by this transition, never an arbitrary same-mode object.
   for(const auto& restored:state.changes)if(restored.record.family!=Family::pcie){auto previous=state.previous_external.lock();while(previous&&previous->session==p.session){bool found=false;for(auto& prior:previous->changes)if(prior.record.family==restored.record.family&&prior.record.after==restored.record.before&&same_stamp(prior.expected,restored.original)){prior.expected=restored.expected;found=true;break;}if(found)break;previous=previous->previous_external.lock();}}
   p.external=state.previous_external;
  }
  if(replace_undo){p.undo=state.previous_undo;p.completed=state.previous_completed;}result.ok=true;result.message="Issued clock requests restored; prior standalone Undo retained";
 }catch(const std::exception& e){result.message=std::string(e.what())+"; clock catalog receipt retained";}
 p.data.message=result.message;p.flags();return result;
}
ClockGatingResult ClockGatingService::release(ClockGatingFamily family){auto& p=*impl_;ClockGatingResult out;Guard guard(p.api.transport,p.gpu);if(!guard.held){out.message="GPU lock unavailable";return out;}try{index(family);if(family==Family::pcie){out.message="PCIe target has no owned profiler object; use captured initial or Undo";return out;}const auto& owner=p.owners[index(family)];const bool qualified=owner.owned&&!owner.uncertain;const auto before=owner.mode;const auto binding=p.data.families[index(family)].binding;out=p.release_one(family);if(qualified&&out.may_have_changed){p.undo={{family,before,Mode::released,{},{},binding}};p.completed.clear();}}catch(const std::exception& e){out.message=e.what();}p.data.message=out.message;p.flags();return out;}
ClockGatingResult ClockGatingService::restore_initial(ClockGatingFamily family){if(family!=Family::pcie){auto& p=*impl_;p.history_armed=true;struct HistoryScope {bool& armed;~HistoryScope(){armed=false;}} history_scope{p.history_armed};try{return release(family);}catch(const std::exception& error){return {false,false,error.what()};}}const auto& state=impl_->data.families[3];if(!state.initial_generation)return {false,false,"Read a qualified captured PCIe target first"};return apply({family,Mode::released,*state.initial_generation,state.binding,state.target_generation});}
ClockGatingResult ClockGatingService::recover(ClockGatingFamily family){auto& p=*impl_;if(auto active=p.external.lock();active&&p.current_undo(*active)&&std::any_of(active->changes.begin(),active->changes.end(),[&](const auto& c){return c.record.family==family;}))return restore({active});if(family!=Family::pcie)return release(family);Guard guard(p.api.transport,p.gpu);ClockGatingResult out;if(!guard.held){out.message="GPU lock unavailable";return out;}auto record=std::find_if(p.undo.begin(),p.undo.end(),[](const auto& u){return u.family==Family::pcie;});if(!p.pcie_pending&&record==p.undo.end()){out.message="No typed prior PCIe target to recover";return out;}const auto receipt=p.pcie_pending?*p.pcie_pending:*record;out=p.restore(receipt);if(out.ok){p.completed.push_back(receipt);if(record!=p.undo.end())p.undo.erase(record);}p.data.message=out.message;p.flags();return out;}
ClockGatingResult ClockGatingService::undo(){auto& p=*impl_;if(auto active=p.external.lock();active&&p.current_undo(*active))return restore({active});ClockGatingResult out;if(p.pcie_pending){out=recover(Family::pcie);if(!out.ok)return out;out.ok=false;}Guard guard(p.api.transport,p.gpu);if(!guard.held){out.message="GPU lock unavailable";return out;}if(p.undo.empty()&&p.completed.empty()){out.message="No clock-gating/PCIe Undo";return out;}
 while(!p.undo.empty()){const auto restored=p.restore(p.undo.back());out.may_have_changed=out.may_have_changed||restored.may_have_changed;if(!restored.ok){out.message="Selected Undo retained: "+restored.message;p.data.message=out.message;p.flags();return out;}p.completed.push_back(std::move(p.undo.back()));p.undo.pop_back();}
 for(auto it=p.completed.begin();it!=p.completed.end();){bool matches=false;try{matches=p.restored(*it);}catch(...){matches=false;}if(!matches){p.undo.push_back(std::move(*it));it=p.completed.erase(it);}else ++it;}
 out.ok=p.undo.empty();out.message=out.ok?"Original owned-request/PCIe targets verified":"Final selected Undo witness differs or is unavailable; typed recovery retained";if(out.ok)p.completed.clear();p.data.message=out.message;p.flags();return out;}
ClockGatingResult ClockGatingService::close(){auto& p=*impl_;ClockGatingResult out;Guard guard(p.api.transport,p.gpu);if(!guard.held){out.message="GPU lock unavailable; owned profiler cleanup retained";return out;}out.ok=true;for(size_t i=0;i<3;++i)if(p.owners[i].handle||p.owners[i].probe){const auto release=p.release_one(Family(i));out.may_have_changed=out.may_have_changed||release.may_have_changed;out.ok=out.ok&&release.ok;if(!release.ok){if(!out.message.empty())out.message+="; ";out.message+=release.message;}}for(const auto& owner:p.owners)if(owner.allocation_unknown||owner.free_unknown){out.ok=false;if(!out.message.empty())out.message+="; ";out.message+=owner.free_unknown?"Profiler FREE outcome unproved; driver reset required, no candidate reused":"Profiler allocation outcome unproved; driver reset required, no unknown candidate freed";}p.flags();if(out.message.empty())out.message="Owned profiler objects released/freed; PCIe target not replayed";p.data.message=out.message;return out;}
namespace {
void keys(const ProfileJson& j,std::initializer_list<const char*> names){if(!j.is_object()||j.size()!=names.size())fail("Clock profile contains missing/unexpected fields");for(auto name:names)if(!j.contains(name))fail("Clock profile field missing");}
int64_t integer(const ProfileJson& j){if(!j.is_number_integer()||(j.is_number_unsigned()&&j.get<uint64_t>()>uint64_t(INT64_MAX)))fail("Clock profile requires exact integers");return j.get<int64_t>();}
template<size_t N>std::string id_string(const char(&s)[N]){const auto* end=static_cast<const char*>(std::memchr(s,0,N));if(!end||end==s)fail("Persistent profile requires target UUID and slot");return std::string(s,end);}
}
ProfileJson capture_clock_gating_profile(const ClockGatingData& data,const std::vector<ClockGatingFamily>& selection){if(selection.empty()||selection.size()>4)fail("Select qualified clock families to save");std::set<size_t> seen;ProfileJson entries=ProfileJson::array();for(const auto family:selection){const auto i=index(family);const auto& state=data.families[i];if(!seen.insert(i).second||state.stale||state.uncertain||state.availability!=A::available||!state.support||state.binding.empty())fail("Selected profile family is stale/unqualified or duplicated");ProfileJson entry={{"family",int(family)},{"binding",state.binding}};if(family==Family::pcie){if(!state.target_generation)fail("PCIe target unavailable");entry["generation"]=*state.target_generation;}else entry["mode"]=int(state.owned?state.mode:Mode::released);entries.push_back(std::move(entry));}
 return {{"format","druta-native-clock-gating"},{"version",1},{"target",{{"uuid",id_string(data.identity.uuid)},{"slot",id_string(data.identity.slot)}}},{"entries",std::move(entries)}};}
std::vector<ClockGatingRequest> stage_clock_gating_profile(const ProfileJson& doc,const ClockGatingData& data){(void)describe_clock_gating_profile(doc);if(!doc.contains("format")){const auto split=split_saving_profile(doc);if(!split.power_saving.empty())fail("Power-saving requests require explicit cross-service splitting");std::vector<ClockGatingRequest> out;for(const auto& child:split.clock_gating){const auto saved=parse_python_saving_profile(child);match_python_saving_target(saved,data.identity,data.target);ClockGatingRequest request;request.family=Family(saved.family);const auto& state=data.families[index(request.family)];if(state.stale||state.uncertain||state.availability!=A::available||!state.support||state.binding.empty())fail("Read current qualified selected clock request before staging");request.binding=state.binding;if(request.family==Family::pcie){if(!state.target_generation||std::find(state.allowed_generations.begin(),state.allowed_generations.end(),*state.target_generation)==state.allowed_generations.end()||std::find(state.allowed_generations.begin(),state.allowed_generations.end(),saved.value)==state.allowed_generations.end())fail("Saved or current PCIe target exceeds qualified capabilities");request.generation=saved.value;request.expected_generation=state.target_generation;}else request.mode=Mode(saved.value);out.push_back(std::move(request));}return out;}keys(doc,{"format","version","target","entries"});if(doc["format"]!="druta-native-clock-gating"||integer(doc["version"])!=1)fail("Unsupported clock profile format");keys(doc["target"],{"uuid","slot"});if(doc["target"]["uuid"]!=id_string(data.identity.uuid)||doc["target"]["slot"]!=id_string(data.identity.slot))fail("Clock profile adapter UUID/slot differs");if(!doc["entries"].is_array()||doc["entries"].empty()||doc["entries"].size()>4)fail("Invalid clock profile selection");std::set<size_t> seen;std::vector<ClockGatingRequest> out;
 for(const auto& entry:doc["entries"]){const auto f=integer(entry.at("family"));if(f<0||f>3)fail("Unknown clock profile family");ClockGatingRequest request;request.family=Family(f);const auto i=index(request.family);const auto& state=data.families[i];if(!seen.insert(i).second||state.stale||state.uncertain||!state.support||state.availability!=A::available||state.binding.empty()||entry.at("binding")!=state.binding)fail("Clock profile current binding unavailable/changed");request.binding=state.binding;
  if(request.family==Family::pcie){keys(entry,{"family","binding","generation"});const auto generation=integer(entry["generation"]);if(generation<1||generation>5||std::find(state.allowed_generations.begin(),state.allowed_generations.end(),uint32_t(generation))==state.allowed_generations.end())fail("Saved PCIe target exceeds current capabilities");request.generation=uint32_t(generation);request.expected_generation=state.target_generation;}
  else{keys(entry,{"family","binding","mode"});const auto mode=integer(entry["mode"]);if(mode<0||mode>2||(request.family==Family::block&&mode==2))fail("Named gating mode is not qualified for this family");request.mode=Mode(mode);}out.push_back(std::move(request));}return out;
}
}
