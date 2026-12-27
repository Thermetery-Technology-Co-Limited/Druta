// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#define main established_icx_composed_fixture_entry
#include "core_client_test.cpp"
#undef main
#include "profile_catalog.h"
#include <map>
#include <vector>
namespace {
std::map<uint32_t,std::vector<uint8_t>> icx_regs;std::vector<std::string> event;int icx_writes=0;uint32_t held_clock=0;bool fail_icx=false,fail_clamp=false,mutate_noop=false;
dc_status DC_CALL icx_id(const dc_gpu* gpu,dc_gpu_identity* out){const auto r=identity(gpu,out);out->nvapi_ok=out->nvapi_selected=1;out->nvapi_handle=99;out->nvapi_devid=0x1234;out->nvapi_subsys=0x8888;return r;}
dc_status DC_CALL icx_scalar(dc_gpu*,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t*,dc_error*){return DC_E_UNAVAILABLE;}
dc_status DC_CALL icx_get(dc_gpu*,uint32_t port,uint32_t addr,uint32_t reg,uint8_t* out,uint32_t n,dc_error*){if(port!=1||addr!=0x2d||!icx_regs.count(reg)||icx_regs[reg].size()!=n)return DC_E_UNAVAILABLE;std::copy(icx_regs[reg].begin(),icx_regs[reg].end(),out);return DC_OK;}
dc_status DC_CALL icx_put(dc_gpu*,uint32_t family,uint32_t port,uint32_t addr,uint32_t reg,const uint8_t* data,uint32_t n,dc_error*){CHECK(family==uint32_t(I2cFamily::icx)&&port==1&&addr==0x2d&&held_clock&&data);++icx_writes;event.push_back("icx");if(reg==0xb2)icx_regs[0xb2][1]=0xfc;else if(reg==0x10){for(size_t i=1;i<4;++i)icx_regs[0x19][i]=data[i];}else if(reg==0x18){icx_regs[0x19][8]=data[2];icx_regs[0x19][9]=data[3];}else{const auto target=reg==0x11?0x1a:(reg==0x12||reg==0x1e?0x1b:0x1c);const auto i=(reg==0x1e||reg==0x1f)?2:1;CHECK(n==2);icx_regs[target][i]=data[1];}if(fail_icx&&reg!=0xb2){fail_icx=false;return DC_E_FAILED;}return DC_OK;}
dc_status DC_CALL icx_arch(dc_gpu*,uint32_t* out){*out=7;return DC_OK;}
dc_status DC_CALL icx_clocks(dc_gpu*,dc_clock_row* rows,size_t cap,size_t* count){*count=1;if(!rows||!cap)return DC_E_BUFFER;rows[0].mem_mhz=7000;rows[0].count=1;rows[0].graphics[0]=300;return DC_OK;}
dc_status DC_CALL icx_clamp(dc_gpu*,int64_t low,int64_t high,dc_outcome* out){CHECK(low==300&&high==300);held_clock=300;event.push_back("clamp");out->ok=fail_clamp?0:1;return DC_OK;}
dc_status DC_CALL icx_release(dc_gpu*,int32_t,dc_outcome* out){held_clock=0;event.push_back("release");out->ok=1;return DC_OK;}
dc_status DC_CALL icx_clock(dc_gpu*,dc_clk_lock_status* out){*out={};out->locked=held_clock!=0;out->min_mhz=out->max_mhz=held_clock;return DC_OK;}
dc_status DC_CALL icx_vf(dc_gpu*,int32_t,int64_t,dc_vf_lock_status* out){*out={};return DC_OK;}
dc_status DC_CALL icx_telemetry(dc_gpu*,dc_telemetry* out){out->present=DC_T_CORE;out->core=held_clock;return DC_OK;}
dc_status DC_CALL ordered_rail(dc_gpu* gpu,double value,int64_t domain,int64_t rail,dc_outcome* out){event.push_back("rail");return rail_set(gpu,value,domain,rail,out);}
dc_status DC_CALL ordered_memory(dc_gpu* gpu,uint32_t type,double value,int32_t preserve,dc_outcome* out){event.push_back("memory");const auto status=setter(gpu,type,value,preserve,out);if(mutate_noop)icx_regs[0x1a][1]=3;return status;}
ProfileJson controller(int level){return {{"schema","druta.icx.preset.v1"},{"origin","explicit file"},{"settings",{{"nvvdd_mode","auto"},{"nvvdd_request_mv",nullptr},{"fbvdd_request_mv",1300},{"nvvdd_frequency_khz",500},{"fbvdd_frequency_khz",600},{"nvvdd_ocp_enabled",true},{"fbvdd_ocp_enabled",false},{"loadline_level",level}}}};}
ProfileJson memory(){return {{"format","druta-native-daily"},{"version",1},{"target",{{"uuid","GPU-A"},{"slot","0000:02:00.0"}}},{"controls",{{"memory",{{"value",80},{"unit","MHz eff"},{"scale",2}}}}}};}
Command catalog(const ProfileJson& doc,bool preflight=false){Command c;c.operation=preflight?Command::Operation::preflight_catalog_profile:Command::Operation::apply_catalog_profile;c.catalog_profile=std::make_shared<const ProfileJson>(doc);return c;}
#if defined(_MSC_VER)
__declspec(noinline)
#endif
void run_icx(){
 icx_regs={{0xb1,{5,0xfc,0x2d,0x13,0x77,0x42}},{0xb2,{4,0xfc,0,0,0}},{0x19,{9,0,0,0,0xaa,0xbb,0xcc,0xdd,0x04,0x01}},{0x1a,{2,4,0xaa}},{0x1b,{2,1,0}},{0x1c,{2,5,6}}};current=40;mode=0;writes=icx_writes=0;held_clock=0;event.clear();auto a=api();a.identity=icx_id;a.lock=lock_gpu;a.unlock=unlock_gpu;a.set_offset=ordered_memory;auto& i=a.i2c;i.identity=icx_id;i.lock=lock_gpu;i.unlock=unlock_gpu;i.read=icx_scalar;i.read_bytes=icx_get;i.controller_write=icx_put;i.architecture=icx_arch;i.clocks=icx_clocks;i.clamp=icx_clamp;i.release=icx_release;i.clock_status=icx_clock;i.vf_status=icx_vf;i.telemetry=icx_telemetry;i.sleep=[](unsigned){};
 auto client=create_core_backend_for_test(a);std::string error;CHECK(client->open("0000:02:00.0",error));Command select;select.operation=Command::Operation::i2c_select;select.i2c_family=I2cFamily::icx;select.i2c_route=I2cRoute{1,0x2d};CHECK(client->execute(select).ok);Command gate;gate.operation=Command::Operation::i2c_gate;gate.enabled=true;CHECK(client->execute(gate).ok);Command verify;verify.operation=Command::Operation::i2c_verify;CHECK(client->execute(verify).ok);
 auto preset=controller(5),mem=memory();Command undo;undo.operation=Command::Operation::undo;
 auto timing=ProfileJson{{"format","druta-native-timing"},{"version",1},{"target",{{"uuid","GPU-A"},{"slot","0000:02:00.0"}}},{"codename","AD-other"},{"band",{{"memory_mhz",7001},{"pstate_before",0},{"pstate_after",0},{"memory_offset",0}}},{"fields",ProfileJson::array({{{"field","FAW"},{"value",22},{"register","CONFIG0"},{"offset",4096},{"lo",8},{"hi",15},{"maximum",255}}})}};
 auto incompatible=compose_profiles({{"iCX",preset},{"Timing",timing}});CHECK(!client->execute(catalog(incompatible)).ok&&writes==0&&icx_writes==0);
 ProfileJson other={{"schema",2},{"device",{{"uuid","GPU-A"},{"slot","0000:02:00.0"}}},{"i2c",{{"profile","NCT3933U - three current offsets"},{"sha256","34cd0411ab79509259c3675d28213d87cb9ad3f4d8ad14a69dd5103f9683d90e"},{"port",1},{"addr7",21},{"rail","OUT1/OUT2/OUT3"},{"format","i2c.current_dac_control"},{"display_name","NCT"},{"current_dac_control",{{"outputs",ProfileJson::array({0,0,0})},{"configuration",0}}}}}};
 auto two=compose_profiles({{"iCX",preset},{"NCT",other}});CHECK(!client->execute(catalog(two)).ok&&writes==0&&icx_writes==0);


 for(int n=0;n<2;++n){auto doc=n?compose_profiles({{"Memory",mem},{"iCX",preset}}):compose_profiles({{"iCX",preset},{"Memory",mem}});event.clear();const auto before=icx_writes;CHECK(client->execute(catalog(doc,true)).ok&&event.empty()&&icx_writes==before);CHECK(client->execute(catalog(doc)).ok&&current==80&&held_clock==300&&icx_regs[0x1a][1]==5);CHECK(event.front()=="memory"&&event[1]=="clamp"&&event.back()=="icx");event.clear();CHECK(client->execute(undo).ok&&current==40&&held_clock==0&&icx_regs[0x1a][1]==4);CHECK(event.back()=="memory"&&std::find(event.begin(),event.end(),"release")<std::find(event.begin(),event.end(),"memory"));}
 auto doc=compose_profiles({{"Memory",mem},{"iCX",preset}});fail_icx=true;CHECK(!client->execute(catalog(doc)).ok&&client->read(false).undo_available&&current==80);CHECK(client->execute(undo).ok&&current==40&&held_clock==0);
 fail_clamp=true;CHECK(!client->execute(catalog(doc)).ok&&client->read(false).undo_available);fail_clamp=false;CHECK(client->execute(undo).ok&&current==40&&held_clock==0);
 CHECK(client->execute(catalog(doc)).ok);held_clock=400;const auto blocked_memory=writes;CHECK(!client->execute(undo).ok&&held_clock==400&&writes==blocked_memory&&client->read(false).undo_available);held_clock=300;icx_regs[0x1a][1]=6;const auto before=writes;CHECK(!client->execute(undo).ok&&writes==before&&client->read(false).undo_available);icx_regs[0x1a][1]=5;
 mode=2;CHECK(!client->execute(undo).ok&&client->read(false).undo_available&&held_clock==0);const auto restored=icx_writes;mode=0;CHECK(client->execute(undo).ok&&current==40&&icx_writes==restored);
 auto noop=controller(4);auto noops=compose_profiles({{"Memory",mem},{"iCX",noop}});event.clear();CHECK(client->execute(catalog(noops)).ok&&held_clock==0);CHECK(std::find(event.begin(),event.end(),"clamp")==event.end());CHECK(client->execute(undo).ok);
 auto interfered=compose_profiles({{"Memory",mem},{"iCX",noop}});mutate_noop=true;event.clear();CHECK(!client->execute(catalog(interfered)).ok&&client->read(false).undo_available&&held_clock==0);mutate_noop=false;icx_regs[0x1a][1]=4;CHECK(client->execute(undo).ok&&current==40);
 CHECK(client->execute(catalog(doc)).ok);Command release;release.operation=Command::Operation::i2c_release;CHECK(client->execute(release).ok&&held_clock==0);Command scalar;scalar.operation=Command::Operation::i2c_apply;scalar.i2c_field="loadline";scalar.value=5;CHECK(client->execute(scalar).ok);const auto fresh_writes=icx_writes,prior_memory=writes;CHECK(!client->execute(undo).ok&&icx_writes==fresh_writes&&writes==prior_memory&&client->read(false).undo_available);CHECK(client->execute(release).ok);
 client->close();
 // A fresh session exercises a single mixed Daily document, including the
 // coupled board request and fan restoration through the existing fake ABI.
 current=40;core_value=30;boost_value=10;fan_level=40;fan_mode=0;fan_auto=false;board=200000;peer=100;pinned_value=100;pin_present=true;mode=0;held_clock=0;
 icx_regs[0x1a][1]=4;icx_regs[0x1b][1]=1;icx_regs[0x1c][1]=5;icx_regs[0x1c][2]=6;
 a.telemetry=memory_telemetry;a.clkdom_ok=dom_ok;a.clkdom_layout=dom_layout;a.clkdom_domains=dom_list;a.clkdom_controls=dom_controls;a.clkdom_offered=dom_offered;a.clkdom_requests=dom_read;a.clkdom_set=dom_set;a.rail_cap=rail_cap;a.rail_read=rail_read;a.rail_set=ordered_rail;a.msvdd_reset=rail_reset;a.clkdom_flags=flags_get;a.clkdom_flags_set=flags_set;a.capabilities=capabilities;a.power=power_read;a.power_bounds=bounds;a.power_set=power_set;a.power_message=message;a.policy_read=policies;a.policy_set=policy_set;a.policy_message=message;a.pins_get=pins_get;a.pins_set=pins_set;
 auto mixed_client=create_core_backend_for_test(a);CHECK(mixed_client->open("0000:02:00.0",error));CHECK(mixed_client->execute(select).ok&&mixed_client->execute(gate).ok&&mixed_client->execute(verify).ok);
 ProfileJson daily={{"format","druta-native-daily"},{"version",2},{"target",{{"uuid","GPU-A"},{"slot","0000:02:00.0"}}},{"controls",{{"core",{{"value",50},{"unit","MHz"}}},{"memory",{{"value",80},{"unit","MHz eff"},{"scale",2}}},{"power",{{"value",250000},{"unit","mW"}}},{"boost",{{"value",30},{"unit","%"}}},{"fan",{{"mode","manual"},{"value",60},{"unit","%"}}}}},{"advanced",ProfileJson::array()}};
 auto mixed=compose_profiles({{"iCX",preset},{"Daily",daily}});event.clear();CHECK(mixed_client->execute(catalog(mixed)).ok&&core_value==50&&current==80&&board==250000&&boost_value==30&&fan_level==60&&held_clock==300&&icx_regs[0x1a][1]==5);CHECK(!event.empty()&&event.back()=="icx"&&std::find(event.begin(),event.end(),"memory")<std::find(event.begin(),event.end(),"clamp"));event.clear();CHECK(mixed_client->execute(undo).ok&&core_value==30&&current==40&&board==200000&&boost_value==10&&fan_level==40&&held_clock==0);CHECK(!event.empty()&&event.front()=="icx"&&std::find(event.begin(),event.end(),"release")<std::find(event.begin(),event.end(),"memory"));ProfileJson advanced={{"format","druta-native-daily"},{"version",2},{"target",{{"uuid","GPU-A"},{"slot","0000:02:00.0"}}},{"controls",{{"memory",{{"value",80},{"unit","MHz eff"},{"scale",2}}}}},{"advanced",ProfileJson::array({{{"kind","nvvdd"},{"domain",0},{"value",12500},{"unit","uV"}}})}};auto advanced_mix=compose_profiles({{"iCX",preset},{"Daily advanced",advanced}});event.clear();CHECK(mixed_client->execute(catalog(advanced_mix)).ok&&rail_raw[0]==12500&&current==80&&held_clock==300);CHECK(std::find(event.begin(),event.end(),"rail")<std::find(event.begin(),event.end(),"memory")&&std::find(event.begin(),event.end(),"memory")<std::find(event.begin(),event.end(),"clamp"));CHECK(mixed_client->execute(undo).ok&&rail_raw[0]==0&&current==40&&held_clock==0);
 // While the clock is clamped, fan, power and memory requests go through; a core request waits for the release.
 CHECK(mixed_client->execute(catalog(preset)).ok&&held_clock==300);Command manual;manual.operation=Command::Operation::apply;manual.control=ControlId::memory;manual.value=10;
 CHECK(mixed_client->execute(manual).ok&&current==20&&held_clock==300&&icx_regs[0x1a][1]==5);CHECK(mixed_client->execute(undo).ok&&current==40&&held_clock==300);
 manual.control=ControlId::fan;manual.value=70;CHECK(mixed_client->execute(manual).ok&&fan_level==70);CHECK(mixed_client->execute(undo).ok&&fan_level==40&&held_clock==300);
 manual.control=ControlId::core;manual.value=50;CHECK(!mixed_client->execute(manual).ok&&core_value==30&&held_clock==300);
 CHECK(!mixed_client->execute(catalog(memory())).ok&&current==40);CHECK(mixed_client->execute(undo).ok&&held_clock==0&&icx_regs[0x1a][1]==4);mixed_client->close();
}
}
int main(){run_icx();std::printf("iCX composed catalog: %d checks, %d failures\n",checks,failures);return failures?1:0;}
