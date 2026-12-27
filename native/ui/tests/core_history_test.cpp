// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#define main history_existing_fixture_main
#include "core_client_test.cpp"
#undef main
#include "profile_catalog.h"
#include "fan_profile.h"
#include "python_scoped_profile.h"
#include "power_saving_fake.h"
#include <functional>
#include <cwchar>
namespace {
struct HistoryRecorder {
 std::vector<std::pair<std::string,ProfileJson>> records;unsigned attempts=0;bool fail=false;std::function<void()> on_save;
 std::shared_ptr<ProfileHistorySink> sink(){auto out=std::make_shared<ProfileHistorySink>();out->save=[this](const auto& action,const auto& document){++attempts;if(on_save)on_save();if(fail)throw std::runtime_error("injected disk failure");records.push_back({action,document});};return out;}
};
void history_reset(){current=40;core_value=30;boost_value=10;mode=0;range_fail=0;fan_mode=0;fan_level=40;fan_auto=false;fan_refuse=false;fan_post_fail=false;fan_read_fail=0;curve_failure=0;curve_corrupt=false;curve_geometry_corrupt=false;delta=123;delta2=456;changed_id=false;no_device=false;writes=boost_writes=curve_writes=advanced_writes=rail_set_calls=0;board=200000;peer=100;pin_present=true;pinned_value=100;power_writes=policy_writes=pin_writes=0;peer_fail=false;table_fail=false;geometry_change=false;board_mismatch=false;policy_external_test=true;policy_change_board=policy_drop_pin=false;flags_fail=false;advanced_fail_reads=0;xoc_flag=0;layout_version=4;domain_raw[1]=0;rail_held=-1;rail_fields_fail=false;rail_failed_index=-1;rail_throw=false;rail_type_flip_at=rail_request_flip_at=0;for(int r=0;r<2;++r)for(int f=0;f<4;++f)raw_limits[r][f]=(r*4+f+1)*100;}
CoreApi history_api(HistoryRecorder& history){auto a=api();a.history=history.sink();a.lock=lock_gpu;a.unlock=unlock_gpu;a.capabilities=capabilities;a.power=power_read;a.power_bounds=bounds;a.power_set=power_set;a.power_message=message;a.policy_read=policies;a.policy_set=policy_set;a.policy_message=message;a.pins_get=pins_get;a.pins_set=pins_set;a.clkdom_ok=dom_ok;a.clkdom_layout=dom_layout;a.clkdom_domains=dom_list;a.clkdom_controls=dom_controls;a.clkdom_offered=dom_offered;a.clkdom_requests=dom_read;a.clkdom_set=dom_set;a.rail_cap=rail_cap;a.rail_read=rail_read;a.rail_set=rail_set;a.msvdd_reset=rail_reset;a.clkdom_flags=flags_get;a.clkdom_flags_set=flags_set;a.rails.lock=lock_gpu;a.rails.unlock=unlock_gpu;a.rails.identity=identity;a.rails.limits=rail_limits;a.rails.fields=rail_fields;a.rails.initial=rail_initial;a.rails.hold=rail_hold;a.rails.set_raw=rail_raw_set;a.rails.reset=rail_initial_set;return a;}
std::unique_ptr<IBackend> history_client(HistoryRecorder& h){auto c=create_core_backend_for_test(history_api(h));std::string why;CHECK(c->open("0000:02:00.0",why));return c;}
ProfileJson history_daily_doc(int memory,int boost){return {{"format","druta-native-daily"},{"version",1},{"target",{{"slot","0000:02:00.0"},{"uuid","GPU-A"}}},{"controls",{{"memory",{{"value",memory},{"unit","MHz eff"},{"scale",2}}},{"boost",{{"value",boost},{"unit","%"}}}}}};}
void history_direct_tests(){history_reset();HistoryRecorder h;auto c=history_client(h);CHECK(h.attempts==0);c->read(false);c->read(true);CHECK(h.attempts==0);
 auto memory=command(Command::Operation::apply,20);CHECK(c->execute(memory).ok&&h.attempts==0&&writes==0);memory.value=100000;CHECK(!c->execute(memory).ok&&h.attempts==0&&writes==0);memory.value=40;h.on_save=[] {CHECK(current==40&&writes==0);};CHECK(c->execute(memory).ok&&h.records.size()==1&&current==80);h.on_save={};if(h.records.empty())return;CHECK(h.records.back().second["controls"]["memory"]["value"]==40);CHECK(c->execute(memory).ok&&h.records.size()==1);Command undo;undo.operation=Command::Operation::undo;CHECK(c->execute(undo).ok&&current==40&&h.records.size()==1);
 Command boost;boost.operation=Command::Operation::apply;boost.control=ControlId::boost;boost.value=30;h.fail=true;const auto before=boost_writes;CHECK(!c->execute(boost).ok&&boost_writes==before&&boost_value==10);h.fail=false;CHECK(c->execute(boost).ok&&h.records.size()==2&&h.records.back().second["controls"]["boost"]["value"]==10);
 Command fan;fan.operation=Command::Operation::apply;fan.control=ControlId::fan;fan.value=40;const auto count=h.records.size();CHECK(c->execute(fan).ok&&h.records.size()==count);fan.value=60;h.fail=true;CHECK(!c->execute(fan).ok&&fan_level==40);fan.operation=Command::Operation::stock;auto auto_result=c->execute(fan);CHECK(auto_result.ok&&fan_auto&&auto_result.message.find("unprotected")!=std::string::npos);h.fail=false;c->close();CHECK(h.records.size()==count);
}
void history_group_tests(){history_reset();HistoryRecorder h;auto c=history_client(h);Command apply;apply.operation=Command::Operation::apply_catalog_profile;auto first=history_daily_doc(80,30);apply.catalog_profile=std::make_shared<const ProfileJson>(first);auto result=c->execute(apply);if(!result.ok)std::fprintf(stderr,"History catalog: %s\n",result.message.c_str());CHECK(result.ok&&current==80&&boost_value==30&&h.records.size()==1);if(h.records.empty())return;auto reverse=h.records.front().second;CHECK(inspect_profile(reverse).valid);apply.catalog_profile=std::make_shared<const ProfileJson>(reverse);CHECK(c->execute(apply).ok&&current==40&&boost_value==10&&h.records.size()==2);CHECK(c->execute(apply).ok&&h.records.size()==2);
 auto invalid=history_daily_doc(9999999,40);apply.catalog_profile=std::make_shared<const ProfileJson>(invalid);const auto old_writes=writes,old_boost=boost_writes;CHECK(!c->execute(apply).ok&&h.records.size()==2&&writes==old_writes&&boost_writes==old_boost);
 h.fail=true;apply.catalog_profile=std::make_shared<const ProfileJson>(first);CHECK(!c->execute(apply).ok&&writes==old_writes&&boost_writes==old_boost);h.fail=false;mode=2;CHECK(!c->execute(apply).ok&&h.records.size()==3);mode=0;Command undo;undo.operation=Command::Operation::undo;const auto count=h.records.size();(void)c->execute(undo);CHECK(h.records.size()==count);c->close();
 // Original full-tune origin survives the catalog's combined staging wrapper.
 history_reset();HistoryRecorder full;full.fail=true;auto f=history_client(full);ProfileJson source={{"schema",2},{"device",{{"slot","0000:02:00.0"},{"uuid","GPU-A"}}},{"mem_off_units",80},{"mem_off_scale",2},{"mem_off_true_mhz",40},{"incomplete",ProfileJson::array()}};apply.catalog_profile=std::make_shared<const ProfileJson>(compose_profiles({{"Full history",source}}));auto warned=f->execute(apply);CHECK(warned.ok&&current==80&&full.attempts==1&&warned.message.find("unprotected")!=std::string::npos);
 // The sign-in profile has nobody to read that warning: it writes nothing without its Undo point.
 history_reset();HistoryRecorder signin;signin.fail=true;auto s=history_client(signin);apply.unattended=true;const auto signin_writes=writes;auto refused=s->execute(apply);CHECK(!refused.ok&&writes==signin_writes&&current==40&&refused.message.find("nothing written")!=std::string::npos);
 signin.fail=false;CHECK(s->execute(apply).ok&&current==80);
}
void history_direct_load_test(){history_reset();HistoryRecorder h;auto c=history_client(h);wchar_t root[MAX_PATH]{},path[MAX_PATH]{};CHECK(GetTempPathW(MAX_PATH,root)&&GetTempFileNameW(root,L"dhh",0,path));write_profile(path,history_daily_doc(80,30));Command load;load.operation=Command::Operation::load_profile;load.profile_path=path;auto result=c->execute(load);DeleteFileW(path);CHECK(result.ok&&current==80&&boost_value==30&&h.records.size()==1);CHECK(h.records[0].second["controls"].contains("memory")&&h.records[0].second["controls"].contains("boost"));}void history_power_advanced_tests(){history_reset();HistoryRecorder h;auto a=history_api(h);with_effect_fixture(a);a.rails.identity=a.identity;auto c=create_core_backend_for_test(a);std::string why;CHECK(c->open("0000:02:00.0",why));confirm_offset(*c,1);Command policy;policy.operation=Command::Operation::apply;policy.control=ControlId::power;policy.power_policy=1;policy.value=0.1;CHECK(c->execute(policy).ok&&h.records.empty());pin_present=false;CHECK(c->execute(policy).ok&&h.records.size()==1&&pin_present);auto captured=parse_python_power_profile(h.records.back().second);CHECK(captured.board_mw==200000&&captured.pins.empty()&&captured.rows&&captured.rows->size()==2);policy.value=0.2;h.fail=true;const auto before=policy_writes;CHECK(!c->execute(policy).ok&&policy_writes==before);board=250000;Command stock;stock.operation=Command::Operation::stock;stock.control=ControlId::power;auto stocked=c->execute(stock);CHECK(stocked.ok&&board==200000&&stocked.message.find("unprotected")!=std::string::npos);h.fail=false;
 Command advanced;advanced.operation=Command::Operation::apply;advanced.advanced=AdvancedId{AdvancedKind::clock_domain,1};advanced.value=10;CHECK(c->execute(advanced).ok&&h.records.size()==2&&h.records.back().second["advanced"][0]["value"]==0);CHECK(c->execute(advanced).ok&&h.records.size()==2);
 Command gate;gate.operation=Command::Operation::set_rail_mode;gate.enabled=true;CHECK(c->execute(gate).ok);Command rail;rail.operation=Command::Operation::apply;rail.rail=RailId{0,0};rail.value=0.2;auto r=c->execute(rail);if(!r.ok)std::fprintf(stderr,"History rail: %s\n",r.message.c_str());CHECK(r.ok&&h.records.size()==3&&raw_limits[0][0]==200);CHECK(h.records.back().second["entries"][0]["value"]==100);
}
const wchar_t* history_state_variable=L"DRUTA_CORE_HISTORY_TIMING_STATE";std::wstring history_state_path;
struct HistoryTimingDisk {uint32_t word=0xa5a50014,commits=0;};
HistoryTimingDisk history_timing_disk(){HistoryTimingDisk state;HANDLE f=CreateFileW(history_state_path.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);CHECK(f!=INVALID_HANDLE_VALUE);DWORD read=0;CHECK(ReadFile(f,&state,static_cast<DWORD>(sizeof(state)),&read,nullptr)&&read==sizeof(state));CloseHandle(f);return state;}
void store_history_timing(HistoryTimingDisk state){HANDLE f=CreateFileW(history_state_path.c_str(),GENERIC_WRITE,0,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);CHECK(f!=INVALID_HANDLE_VALUE);DWORD written=0;CHECK(WriteFile(f,&state,static_cast<DWORD>(sizeof(state)),&written,nullptr)&&written==sizeof(state));CloseHandle(f);}
dc_status DC_CALL history_timing_telemetry(dc_gpu*,dc_telemetry* out){out->present=DC_T_MEM|DC_T_MEM_OFF|DC_T_PSTATE;out->mem=7000+current/2;out->mem_off=current;out->pstate=0;return DC_OK;}
dc_status DC_CALL history_timing_caps(dc_gpu*,dc_capabilities* out){out->mem_clock_count=1;out->mem_clocks[0]=7000;return DC_OK;}
int history_helper(int argc,wchar_t** argv){const std::wstring op=argv[1];if(op==L"--help"){std::printf("Everything defaults to a dry run\n--commit is required to touch hardware\n");return 0;}if(op==L"fields"){std::printf("RC REG0 [7:0] 255 Row cycle\n");return 0;}wchar_t path[32768]{};const auto n=GetEnvironmentVariableW(history_state_variable,path,32768);if(!n||n>=32768)return 2;history_state_path=path;auto state=history_timing_disk();if(argc<4||std::wstring(argv[3])!=L"0000:02:00.0")return 3;
 if(op==L"dump"){std::printf("0000:02:00.0 GP102 (Pascal)\n [broadcast] base 0x001000\n REG0 @0x001000 = 0x%08X (DOCUMENTED)\n",state.word);return 0;}
 if(op==L"save"&&argc==6){HANDLE f=CreateFileW(argv[5],GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);if(f==INVALID_HANDLE_VALUE)return 4;char text[300]{};const auto count=std::snprintf(text,sizeof(text),"{\"slot\":\"0000:02:00.0\",\"codename\":\"GP102\",\"registers\":{\"broadcast\":{\"REG0\":\"0x%08X\"}}}",state.word);DWORD written=0;const bool ok=count>0&&WriteFile(f,text,static_cast<DWORD>(count),&written,nullptr)&&written==static_cast<DWORD>(count);CloseHandle(f);return ok?0:5;}
 if(op==L"set"&&argc>=5&&std::wcsncmp(argv[4],L"RC=",3)==0){const auto value=std::wcstoul(argv[4]+3,nullptr,10);if(value>255)return 6;const auto target=(state.word&~255u)|static_cast<uint32_t>(value);if(argc==6&&std::wstring(argv[5])==L"--commit"){state.word=target;++state.commits;store_history_timing(state);return 0;}std::printf("REG0 @0x001000 0x%08X -> 0x%08X [would write]\n  RC %u -> %lu\n",state.word,target,state.word&255u,value);return 0;}return 7;
}
void history_timing_backup_test(const wchar_t* executable){history_reset();wchar_t dir[MAX_PATH]{},path[MAX_PATH]{};CHECK(GetTempPathW(MAX_PATH,dir)&&GetTempFileNameW(dir,L"dhb",0,path));history_state_path=path;store_history_timing({});wchar_t prior[32768]{};const auto prior_size=GetEnvironmentVariableW(history_state_variable,prior,32768);CHECK(prior_size<32768&&SetEnvironmentVariableW(history_state_variable,path));HistoryRecorder h;auto a=history_api(h);a.telemetry=history_timing_telemetry;a.capabilities=history_timing_caps;auto c=create_core_backend_for_test(a);std::string why;CHECK(c->open("0000:02:00.0",why));Command select;select.operation=Command::Operation::timings_select_helper;select.timing_helper_path=executable;CHECK(c->execute(select).ok);Command preview;preview.operation=Command::Operation::timings_preview;preview.timing_field="RC";preview.timing_value=25;CHECK(c->execute(preview).ok);Command apply=preview;apply.operation=Command::Operation::timings_apply;
 CHECK(!c->execute(apply).ok&&history_timing_disk().commits==0&&h.attempts==0);unsigned backups=0;a.history->backup=[&](const ProfileJson&)->std::string{++backups;throw std::runtime_error("backup disk failure");};CHECK(!c->execute(apply).ok&&backups==1&&history_timing_disk().commits==0&&h.attempts==0);
 a.history->backup=[&](const ProfileJson& doc){++backups;CHECK(doc["format"]=="druta-native-timing"&&doc["fields"][0]["value"]==20);return std::string("C:/fixture/captured-timing.json");};h.fail=true;auto first=c->execute(apply);if(!first.ok)std::fprintf(stderr,"Timing history: %s\n",first.message.c_str());CHECK(first.ok&&backups==2&&history_timing_disk().commits==1&&first.message.find("unprotected")!=std::string::npos&&first.message.find("captured-timing.json")!=std::string::npos);Command undo;undo.operation=Command::Operation::timings_undo;CHECK(c->execute(undo).ok&&backups==2);const auto count=h.attempts;CHECK(c->execute(preview).ok&&c->execute(apply).ok&&backups==2&&h.attempts==count+1);CHECK(c->execute(undo).ok);preview.timing_value=20;apply=preview;apply.operation=Command::Operation::timings_apply;const auto before_noop=h.attempts;CHECK(c->execute(preview).ok&&c->execute(apply).ok&&backups==2&&h.attempts==before_noop);CHECK(c->execute(select).ok);preview.timing_value=25;apply=preview;apply.operation=Command::Operation::timings_apply;CHECK(c->execute(preview).ok&&c->execute(apply).ok&&backups==3);c->close();CHECK(SetEnvironmentVariableW(history_state_variable,prior_size?prior:nullptr));CHECK(DeleteFileW(path));}unsigned history_hold_clears=0,history_legacy_holds=0,history_legacy_releases=0;bool history_legacy_owned=false;
dc_status DC_CALL history_hold_clear(dc_gpu* gpu,int32_t a,int64_t b,int32_t c,int64_t d,dc_outcome* out){++history_hold_clears;return tuning_vf_clear(gpu,a,b,c,d,out);}
dc_status DC_CALL history_legacy_supported(dc_gpu*,int32_t* out){*out=1;return DC_OK;}
dc_status DC_CALL history_legacy_owner(dc_gpu*,int32_t* out){*out=history_legacy_owned;return DC_OK;}
dc_status DC_CALL history_legacy_hold(dc_gpu*,dc_outcome* out){++history_legacy_holds;history_legacy_owned=true;out->ok=1;return DC_OK;}
dc_status DC_CALL history_legacy_release(dc_gpu*,dc_outcome* out){++history_legacy_releases;history_legacy_owned=false;out->ok=1;return DC_OK;}
void history_handover_failure_test(){history_reset();test_vf_held=false;test_foreign_clock=false;history_hold_clears=history_legacy_holds=history_legacy_releases=0;history_legacy_owned=false;HistoryRecorder h;auto a=history_api(h);a.tuning.lock=lock_gpu;a.tuning.unlock=unlock_gpu;a.tuning.identity=identity;a.tuning.vf_status=tuning_vf_status;a.tuning.clock_status=tuning_clock_status;a.tuning.vf_set=tuning_vf_set;a.tuning.vf_clear=history_hold_clear;a.tuning.recovery_pending=tuning_recovery;a.tuning.recover=tuning_recover;a.tuning.headroom_record=tuning_record;a.frequency.lock=lock_gpu;a.frequency.unlock=unlock_gpu;a.frequency.identity=identity;a.frequency.architecture=freq_arch;a.frequency.legacy_supported=history_legacy_supported;a.frequency.legacy_owned=history_legacy_owner;a.frequency.legacy_hold=history_legacy_hold;a.frequency.legacy_release=history_legacy_release;auto c=create_core_backend_for_test(a);std::string why;CHECK(c->open("0000:02:00.0",why));const auto live=c->read(true);Command hold;hold.operation=Command::Operation::hold_curve_point;hold.expected_curve=live.curve;hold.expected_curve_freq_div=live.curve_freq_div;hold.hold_point_index=3;hold.hold_headroom=false;const auto held=c->execute(hold);if(!held.ok)std::fprintf(stderr,"Owned history handover setup: %s\n",held.message.c_str());CHECK(held.ok&&test_vf_held&&c->tuning_state()&&c->tuning_state()->owned);h.fail=true;Command p0;p0.operation=Command::Operation::frequency_legacy_p0_max_fan;const auto result=c->execute(p0);CHECK(!result.ok&&h.attempts==1&&test_vf_held&&c->tuning_state()->owned&&fan_level==40&&history_hold_clears==0&&history_legacy_holds==0&&history_legacy_releases==0);c->close();}
void history_mixed_fan_tests(){for(bool file_load:{false,true}){history_reset();fan_mode=1;HistoryRecorder h;auto c=history_client(h);auto document=history_daily_doc(40,10);document["controls"]={{"fan",{{"mode","manual"},{"value",60},{"unit","%"}}}};Command load;wchar_t directory[MAX_PATH]{},path[MAX_PATH]{};if(file_load){CHECK(GetTempPathW(MAX_PATH,directory)&&GetTempFileNameW(directory,L"dmf",0,path));write_profile(path,document);load.operation=Command::Operation::load_profile;load.profile_path=path;}else{load.operation=Command::Operation::apply_catalog_profile;load.catalog_profile=std::make_shared<const ProfileJson>(document);}const auto applied=c->execute(load);if(file_load)DeleteFileW(path);if(!applied.ok)std::fprintf(stderr,"Mixed fan history: %s\n",applied.message.c_str());CHECK(applied.ok&&fan_mode==0&&fan_level==60&&h.records.size()==1);if(h.records.empty())continue;const auto saved=parse_fan_profile(h.records[0].second);CHECK(saved.requests.count==2&&saved.requests.fans[0].level==40&&saved.requests.fans[1].level==41);Command undo;undo.operation=Command::Operation::undo;CHECK(c->execute(undo).ok&&fan_mode==1&&fan_level==40&&h.records.size()==1);Command uniform;uniform.operation=Command::Operation::apply_catalog_profile;uniform.catalog_profile=std::make_shared<const ProfileJson>(document);CHECK(c->execute(uniform).ok&&fan_mode==0&&fan_level==60);Command reverse;reverse.operation=Command::Operation::apply_catalog_profile;reverse.catalog_profile=std::make_shared<const ProfileJson>(h.records[0].second);CHECK(c->execute(reverse).ok&&fan_mode==1&&fan_level==40);}}
power_saving_test::Fake* history_saving_fake=nullptr;
dc_status DC_CALL history_saving_open(const char*,dc_gpu** out){*out=history_saving_fake->gpu();return DC_OK;}
// The driver reports no earlier adaptive power request: its first change goes ahead and says
// that disk Undo does not cover it. Later ones are saved like every other family.
void history_saving_families_test(){
 history_reset();power_saving_test::Fake fake;history_saving_fake=&fake;HistoryRecorder h;auto a=history_api(h);a.open=history_saving_open;a.identity=power_saving_test::identity;a.power_saving=power_saving_test::api();
 auto c=create_core_backend_for_test(a);std::string why;CHECK(c->open(fake.identity.slot,why));Command read;read.operation=Command::Operation::power_saving_read;CHECK(c->execute(read).ok);
 const auto writable=[&](PowerSavingFamily family){const auto data=c->read(false).power_saving;const auto row=std::find_if(data->rows.begin(),data->rows.end(),[&](const auto& r){return r.key.family==family&&r.writable;});CHECK(row!=data->rows.end());return *row;};
 const auto apply=[&](PowerSavingFamily family,uint32_t value){const auto row=writable(family);Command cmd;cmd.operation=Command::Operation::power_saving_apply;cmd.power_saving_requests=std::make_shared<const std::vector<PowerSavingRequest>>(std::vector<PowerSavingRequest>{{row.key,value,row.binding,row.value}});return c->execute(cmd);};
 const auto adaptive=PowerSavingFamily::adaptive;const auto index=writable(adaptive).key.index;
 auto sets=fake.sets;auto result=apply(adaptive,0);CHECK(result.ok&&fake.sets==sets+1&&!fake.adaptive[index]&&h.records.empty());CHECK(result.message.find("does not report an earlier adaptive power request")!=std::string::npos);
 result=apply(adaptive,1);CHECK(result.ok&&fake.adaptive[index]&&h.records.size()==1&&h.records[0].second["requests"][0]["value"]==0&&result.message.find("disk Undo")==std::string::npos);
 h.fail=true;sets=fake.sets;CHECK(!apply(adaptive,0).ok&&fake.sets==sets&&fake.adaptive[index]);h.fail=false;
 CHECK(c->execute(read).ok);size_t saved=h.records.size();
 for(const auto& [family,value]:{std::pair{PowerSavingFamily::idle_threshold,777u},{PowerSavingFamily::difr,1u},{PowerSavingFamily::gr_elpg,1u}}){const auto r=apply(family,value);if(!r.ok)std::fprintf(stderr,"Family %d: %s\n",int(family),r.message.c_str());CHECK(r.ok);CHECK(h.records.size()==++saved);}
 c->close();
}
// Before Pascal the core offset is one request without a curve, and the board limit can be NVML's alone.
void history_legacy_profile_tests(){
 const auto load=[](CoreApi a,HistoryRecorder& h,ControlId control,double value,const char* key){
  auto c=create_core_backend_for_test(a);std::string why;CHECK(c->open("0000:02:00.0",why));c->read(true);Command apply;apply.operation=Command::Operation::apply;apply.control=control;apply.value=value;
  const auto direct=c->execute(apply);if(!direct.ok)std::fprintf(stderr,"Legacy apply: %s\n",direct.message.c_str());CHECK(direct.ok);h.records.clear();
  wchar_t root[MAX_PATH]{},path[MAX_PATH]{};CHECK(GetTempPathW(MAX_PATH,root)&&GetTempFileNameW(root,L"dhl",0,path));Command save;save.operation=Command::Operation::save_profile;save.profile_path=path;CHECK(c->execute(save).ok);
  const auto saved=read_profile(path);CHECK(saved["controls"].contains(key));Command undo;undo.operation=Command::Operation::undo;CHECK(c->execute(undo).ok);
  for(bool file:{true,false}){Command cmd;if(file){cmd.operation=Command::Operation::load_profile;cmd.profile_path=path;}else{cmd.operation=Command::Operation::apply_catalog_profile;cmd.catalog_profile=std::make_shared<const ProfileJson>(saved);}
   h.records.clear();const auto loaded=c->execute(cmd);if(!loaded.ok)std::fprintf(stderr,"Legacy load: %s\n",loaded.message.c_str());
   CHECK(loaded.ok&&h.records.size()==1&&inspect_profile(h.records[0].second).valid);CHECK(c->execute(undo).ok);}
  DeleteFileW(path);c->close();};
 const auto before=legacy_test_arch;
 {history_reset();HistoryRecorder h;auto a=history_api(h);legacy_test_arch=3;a.frequency.architecture=legacy_arch;a.i2c.architecture=legacy_arch;a.curve_layout=nullptr;a.curve=nullptr;a.snapshot=nullptr;a.apply_deltas=nullptr;load(a,h,ControlId::core,60,"core");}
 legacy_test_arch=before;
 {history_reset();HistoryRecorder h;auto a=history_api(h);pin_present=false;a.policy_read=no_private_table;a.power_set_nvml=nominal_nvml_set;const auto kind=nominal_error_kind;nominal_error_kind=DC_ERR_UNSUPPORTED;load(a,h,ControlId::power,250,"power");nominal_error_kind=kind;}
 // A way back to stock stays open when the disk does not take the snapshot.
 {history_reset();HistoryRecorder h;auto c=history_client(h);Command gate;gate.operation=Command::Operation::set_rail_mode;gate.enabled=true;CHECK(c->execute(gate).ok);
  Command rail;rail.operation=Command::Operation::apply;rail.rail=RailId{0,0};rail.value=0.2;CHECK(c->execute(rail).ok&&raw_limits[0][0]==200);h.fail=true;rail.value=0.3;CHECK(!c->execute(rail).ok&&raw_limits[0][0]==200);
  rail.operation=Command::Operation::stock;const auto back=c->execute(rail);CHECK(back.ok&&raw_limits[0][0]==100&&back.message.find("unprotected")!=std::string::npos);c->close();}
}
// The panels' Restore initial, sent as main.cpp sends it: an empty request list beside the selection.
void history_restore_initial_test(){
 history_reset();power_saving_test::Fake fake;history_saving_fake=&fake;HistoryRecorder h;auto a=history_api(h);a.open=history_saving_open;a.identity=power_saving_test::identity;a.power_saving=power_saving_test::api();
 auto c=create_core_backend_for_test(a);std::string why;CHECK(c->open(fake.identity.slot,why));Command read;read.operation=Command::Operation::power_saving_read;const auto opened=c->execute(read);CHECK(opened.ok&&!opened.message.empty());
 const auto data=c->read(false).power_saving;const auto row=std::find_if(data->rows.begin(),data->rows.end(),[](const auto& r){return r.key.family==PowerSavingFamily::idle_threshold&&r.writable;});CHECK(row!=data->rows.end());
 const auto initial=fake.raw[row->key.index];Command apply;apply.operation=Command::Operation::power_saving_apply;apply.power_saving_requests=std::make_shared<const std::vector<PowerSavingRequest>>(std::vector<PowerSavingRequest>{{row->key,777,row->binding,row->value}});
 CHECK(c->execute(apply).ok&&fake.raw[row->key.index]==777);Command restore;restore.operation=Command::Operation::power_saving_restore;restore.power_saving_requests=std::make_shared<const std::vector<PowerSavingRequest>>();
 restore.power_saving_selection=std::make_shared<const std::vector<PowerSavingKey>>(std::vector<PowerSavingKey>{row->key});CHECK(c->execute(restore).ok&&fake.raw[row->key.index]==initial&&h.records.size()==2);c->close();
}
void history_saving_release_test(){history_reset();power_saving_test::Fake fake;history_saving_fake=&fake;HistoryRecorder h;auto a=history_api(h);a.open=history_saving_open;a.identity=power_saving_test::identity;a.power_saving=power_saving_test::api();auto c=create_core_backend_for_test(a);std::string why;CHECK(c->open(fake.identity.slot,why));Command read;read.operation=Command::Operation::power_saving_read;CHECK(c->execute(read).ok);const PowerSavingKey key{PowerSavingFamily::individual,0};auto request=[&](uint32_t value){auto data=c->read(false).power_saving;CHECK(data!=nullptr);const auto row=std::find_if(data->rows.begin(),data->rows.end(),[&](const auto& r){return r.key==key;});CHECK(row!=data->rows.end());return PowerSavingRequest{key,value,row->binding,row->value};};Command apply;apply.operation=Command::Operation::power_saving_apply;apply.power_saving_requests=std::make_shared<const std::vector<PowerSavingRequest>>(std::vector<PowerSavingRequest>{request(1)});CHECK(c->execute(apply).ok&&fake.reasons[0]==1&&h.records.size()==1);h.fail=true;apply.saving_lifecycle_release=true;apply.power_saving_requests=std::make_shared<const std::vector<PowerSavingRequest>>(std::vector<PowerSavingRequest>{request(0)});const auto released=c->execute(apply);CHECK(released.ok&&fake.reasons[0]==0&&released.message.find("unprotected")!=std::string::npos);h.fail=false;apply.saving_lifecycle_release=false;apply.power_saving_requests=std::make_shared<const std::vector<PowerSavingRequest>>(std::vector<PowerSavingRequest>{request(1)});CHECK(c->execute(apply).ok&&fake.reasons[0]==1);h.fail=true;const auto sets=fake.sets;apply.power_saving_requests=std::make_shared<const std::vector<PowerSavingRequest>>(std::vector<PowerSavingRequest>{request(0)});CHECK(!c->execute(apply).ok&&fake.reasons[0]==1&&fake.sets==sets);c->close();}void history_max_reset_tests(){history_reset();test_vf_held=false;test_foreign_clock=false;reset_step_failure=false;reset_api_failure=false;reset_calls=0;HistoryRecorder h;auto a=history_api(h);a.max_rise=model_rise;a.planner.ramp=test_ramp;a.planner.predict=test_predict;a.reset_all=test_reset;a.tuning.lock=lock_gpu;a.tuning.unlock=unlock_gpu;a.tuning.identity=identity;a.tuning.vf_status=tuning_vf_status;a.tuning.clock_status=tuning_clock_status;a.tuning.vf_set=tuning_vf_set;a.tuning.vf_clear=tuning_vf_clear;a.tuning.recovery_pending=tuning_recovery;a.tuning.recover=tuning_recover;a.tuning.headroom_record=tuning_record;auto c=create_core_backend_for_test(a);std::string error;CHECK(c->open("0000:02:00.0",error));auto live=c->read(true);Command max;max.operation=Command::Operation::max_it;max.expected_curve=live.curve;max.expected_curve_freq_div=live.curve_freq_div;max.curve_floor_mv=800;max.curve_cap_mv=850;max.hold_headroom=false;CHECK(!c->execute(max).ok&&h.attempts==0);max.curve_cap_mv=950;fan_refuse=true;auto partial=c->execute(max);CHECK(!partial.ok&&h.attempts==1&&h.records.size()==1&&h.records[0].second["schema"]==2);fan_refuse=false;Command undo;undo.operation=Command::Operation::undo;(void)c->execute(undo);CHECK(h.attempts==1);Command reset;reset.operation=Command::Operation::reset_controls;h.fail=true;auto result=c->execute(reset);CHECK(reset_calls==1&&h.attempts==2&&result.message.find("unprotected")!=std::string::npos);}void history_curve_warning_tests(){history_reset();HistoryRecorder h;h.fail=true;auto c=history_client(h);const auto live=c->read(true);Command curve;curve.operation=Command::Operation::apply_curve;curve.expected_curve=live.curve;curve.expected_curve_freq_div=live.curve_freq_div;curve.expected_curve_layout=std::make_shared<const dc_vf_layout>(live.curve_layout);curve.curve_deltas={{3,5000}};auto result=c->execute(curve);CHECK(result.ok&&curve_writes==1&&h.attempts==1&&result.message.find("unprotected")!=std::string::npos);Command undo;undo.operation=Command::Operation::undo;CHECK(c->execute(undo).ok&&h.attempts==1);
}
}
void history_curve_with_unavailable_power() {
    history_reset();
    HistoryRecorder history;
    auto client = history_client(history);
    table_fail = true;
    const auto live = client->read(true);
    Command curve;
    curve.operation = Command::Operation::apply_curve;
    curve.expected_curve = live.curve;
    curve.expected_curve_freq_div = live.curve_freq_div;
    curve.expected_curve_layout = std::make_shared<const dc_vf_layout>(live.curve_layout);
    curve.curve_deltas = {{3, 5000}};
    const auto result = client->execute(curve);
    CHECK(result.ok && delta == 5000 && delta2 == 456);
    CHECK(result.message.find("unprotected") == std::string::npos);
    CHECK(history.records.size() == 1 && history.attempts == 1);
    if (history.records.empty()) return;
    const auto& [action, reverse] = history.records.front();
    CHECK(action == "vf-curve" && reverse.at("format") == "druta-native-curve");
    CHECK(inspect_profile(reverse).valid);
    Command restore;
    restore.operation = Command::Operation::apply_catalog_profile;
    restore.catalog_profile = std::make_shared<const ProfileJson>(reverse);
    CHECK(client->execute(restore).ok && delta == 123 && delta2 == 456);
}

// Disk Undo records of the named current the driver derived above its maximum, with the core's
// semantics (core_client_test.cpp fixtures).
void history_derived_current_tests() {
    history_reset();
    HistoryRecorder history;
    auto api = history_api(history);
    api.cpc_live_read = cpc_live;
    api.current_limits = derived_currents;
    with_effect_fixture(api); // a full record also restores the clock-domain offset, verified at P0
    api.rails.identity = api.identity;
    core_semantics = derived_test = true; mutable_bounds = false; callback_matches = true; derived_established = false; pin_reapply_fails = false; derived_index = 1;
    pin_present = false; board = 200000; peer = 700;
    auto client = create_core_backend_for_test(api);
    std::string why;
    CHECK(client->open("0000:02:00.0", why));
    confirm_offset(*client, 1);
    (void)client->read(true);
    Command restore;
    restore.operation = Command::Operation::apply_catalog_profile;
    // A slider record holds the derived request; restoring it writes nothing to that row.
    Command slider;
    slider.operation = Command::Operation::apply;
    slider.control = ControlId::power;
    slider.power_policy = 1;
    slider.value = 0.4;
    CHECK(client->execute(slider).ok && peer == 400 && pin_present && history.records.size() == 1);
    if (!history.records.empty()) {
        const int policies_before = policy_writes, power_before = power_writes;
        restore.catalog_profile = std::make_shared<const ProfileJson>(history.records.back().second);
        const auto restored = client->execute(restore);
        if (!restored.ok) std::fprintf(stderr, "Derived slider record: %s\n", restored.message.c_str());
        CHECK(restored.ok && peer == 400 && !pin_present && board == 200000);
        CHECK(policy_writes == policies_before && power_writes == power_before);
    }
    // A full record taken at an extended board request omits the derived current. Restoring it
    // sends that board request, which derives the current again.
    xoc_flag = 1; xoc_live = true; board = 1999000; peer = 700; history.records.clear();
    for (const uint32_t domain : {2u, 5u}) confirm_offset(*client, domain); // verified under XOC
    Command rail_gate;
    rail_gate.operation = Command::Operation::set_rail_mode;
    rail_gate.enabled = true;
    CHECK(client->execute(rail_gate).ok); // a full record also restores the rail requests
    Command core{Command::Operation::apply, ControlId::core, 50};
    const auto applied = client->execute(core);
    if (!applied.ok) std::fprintf(stderr, "Derived core offset: %s\n", applied.message.c_str());
    CHECK(applied.ok && core_value == 50 && !history.records.empty());
    if (!history.records.empty()) {
        const auto record = history.records.back().second;
        CHECK(history.records.back().first == "core-offset" && record.at("power_limit_mw") == 1999000);
        CHECK(!record.at("current_limits_ma").contains("1"));
        board = 200000; peer = 100;
        const int policies_before = policy_writes;
        restore.catalog_profile = std::make_shared<const ProfileJson>(record);
        const auto restored = client->execute(restore);
        if (!restored.ok) std::fprintf(stderr, "Derived full record: %s\n", restored.message.c_str());
        CHECK(restored.ok && board == 1999000 && peer == 700 && policy_writes == policies_before);
    }
    xoc_flag = 0; xoc_live = false; core_semantics = derived_test = false; callback_matches = true;
}

int wmain(int argc,wchar_t** argv){if(argc>1)return history_helper(argc,argv);wchar_t self[32768]{};CHECK(GetModuleFileNameW(nullptr,self,32768));history_direct_tests();history_group_tests();history_direct_load_test();history_power_advanced_tests();history_curve_warning_tests();history_curve_with_unavailable_power();history_max_reset_tests();history_handover_failure_test();history_mixed_fan_tests();history_saving_release_test();history_saving_families_test();history_legacy_profile_tests();history_restore_initial_test();history_derived_current_tests();history_timing_backup_test(self);std::printf("Core history: %d checks, %d failures\n",checks,failures);return failures?1:0;}
