// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#define main weight_receipt_fixture_main
#include "power_weights_service_test.cpp"
#undef main
#include "power_weight_receipt.h"
#include "power_weight_host.h"
#include "pascal_clock_fixture.h"
#include "maxwell_power_receipt_fixture.h"
#include "profile_io.h"
#include <windows.h>
#include <filesystem>
namespace {
unsigned receipt_checks=0;
void receipt_check(bool b,const char* message){++receipt_checks;if(!b)throw std::runtime_error(message);}
template<class F>void receipt_reject(F f,const char* message){bool rejected=false;try{f();}catch(const std::exception&){rejected=true;}receipt_check(rejected,message);}
// The serial keeps names unique when several Temps are made within one GetTickCount64 tick.
struct Temp {std::wstring path;Temp(){static unsigned serial=0;wchar_t base[MAX_PATH]{};receipt_check(GetTempPathW(MAX_PATH,base)!=0,"Temp directory available");path=(std::filesystem::path(base)/(L"druta-weight-receipt-test-"+std::to_wstring(GetCurrentProcessId())+L"-"+std::to_wstring(GetTickCount64())+L"-"+std::to_wstring(++serial))).wstring();receipt_check(std::filesystem::create_directory(path),"Exclusive test directory created");}~Temp(){std::error_code error;std::filesystem::remove_all(path,error);}};
void receipt_tests(){for(bool alternate:{false,true}){WeightFake fake(alternate);fake.current.registry=PowerWeightRegistrySnapshot{{L"EnableGpuFirmware",4,{0x11,0,0,0}}};auto r=make_weight_receipt(fake.current,{{0,1.25,4096},{31,0,6144}});auto derived=derive_weight_receipt(r);receipt_check(derived.plan.ok&&derived.plan.selected.size()==2&&derived.after.size()==3,"Selected semantic plan and owned names recomputed");const auto bytes=encode_weight_receipt(r);auto decoded=decode_weight_receipt(bytes);receipt_check(encode_weight_receipt(decoded)==bytes&&decoded.requests[1].expected_raw==6144,"Canonical roundtrip preserves exact raw bounds and complete evidence");receipt_check(bytes.find("nvapi_handle")==std::string::npos&&bytes.find("target")==std::string::npos,"No live API handles serialized");
 auto j=ProfileJson::parse(bytes);j["after"]=ProfileJson::array();receipt_reject([&]{decode_weight_receipt(j.dump());},"Arbitrary after-state rejected");j=ProfileJson::parse(bytes);j["requests"][0]["before_raw"]=4097;receipt_reject([&]{decode_weight_receipt(j.dump());},"Stale baseline rejected by actual planner");j=ProfileJson::parse(bytes);j["requests"].push_back(j["requests"][0]);receipt_reject([&]{decode_weight_receipt(j.dump());},"Duplicate selected relationship refused");j=ProfileJson::parse(bytes);j["windows"]["instance_id"]="PCI\\VEN_10DE&DEV_ffff&SUBSYS_12345678\\OTHER";receipt_reject([&]{decode_weight_receipt(j.dump());},"Windows target must match serialized device identity");j=ProfileJson::parse(bytes);j["layout"]["policy_stride"]=1;receipt_reject([&]{decode_weight_receipt(j.dump());},"Unsupported geometry cannot create a journal");
 r.issued_names={derived.after[1].name};r.phase="writing";r.uncertain=true;receipt_check(decode_weight_receipt(encode_weight_receipt(r)).issued_names==r.issued_names,"Partial possibly issued journal preserved");auto bad=r;bad.issued_names.push_back(L"EnableGpuFirmware");receipt_reject([&]{encode_weight_receipt(bad);},"Unrelated baseline name is never owned");bad=r;bad.issued_names.push_back(L"romOverrideFF");receipt_reject([&]{encode_weight_receipt(bad);},"Unplanned registry name cannot be journaled");
 Temp dir;receipt_check(!discover_weight_receipt(dir.path,r.identity.slot,r.uuid),"Empty store discovers no receipt");create_weight_receipt(dir.path,r);const auto active=discover_weight_receipt(dir.path,r.identity.slot,r.uuid);receipt_check(active&&active->id==r.id&&active->uncertain,"Durable active pointer discovers exact journal");auto second=make_weight_receipt(fake.current,{{0,1.5,4096}});receipt_reject([&]{create_weight_receipt(dir.path,second);},"Another active transaction cannot replace first");receipt_check(!std::filesystem::exists(power_weight_receipt_path(dir.path,second.id)),"Refused transaction has no journal or effects");auto wrong=second;wrong.phase="removed";receipt_reject([&]{clear_active_weight_receipt(dir.path,wrong);},"Another receipt cannot clear current active pointer");receipt_check(!discover_weight_receipt(dir.path,r.identity.slot,"GPU-other"),"Different UUID cannot adopt same slot journal");
 auto changed=r;changed.info.back()^=1;receipt_reject([&]{save_weight_receipt(dir.path,changed);},"Immutable complete INFO cannot be rebased in journal");receipt_check(encode_weight_receipt(read_weight_receipt(dir.path,r.id))==encode_weight_receipt(r),"Failed update retains previous durable journal");r.phase="remove_refresh_pending";r.refresh_requested=true;r.restoring=true;save_weight_receipt(dir.path,r);receipt_check(read_weight_receipt(dir.path,r.id).refresh_requested&&read_weight_receipt(dir.path,r.id).restoring,"Removal direction durably survives reload independently of failure phase");receipt_reject([&]{clear_active_weight_receipt(dir.path,r);},"Unverified active transaction cannot be cleared");r.phase="removed";r.uncertain=false;receipt_reject([&]{clear_active_weight_receipt(dir.path,r);},"Removal must be durably saved before clearing pointer");save_weight_receipt(dir.path,r);receipt_check(clear_active_weight_receipt(dir.path,r)&&!discover_weight_receipt(dir.path,r.identity.slot,r.uuid),"Verified removal clears matching pointer only");receipt_check(std::filesystem::exists(power_weight_receipt_path(dir.path,r.id)),"Removal retains durable receipt history");receipt_check(!clear_active_weight_receipt(dir.path,r),"Duplicate pointer clear is idempotent");
 receipt_reject([&]{power_weight_receipt_path(dir.path,"../outside");},"Receipt ids cannot escape direct-child directory");
 }
 WeightFake fake;fake.current.registry=PowerWeightRegistrySnapshot{{L"EnableGpuFirmware",99,std::vector<uint8_t>(600000,0x5a)}};auto large=make_weight_receipt(fake.current,{{0,1.5,4096}});const auto large_bytes=encode_weight_receipt(large);receipt_check(large_bytes.size()>profile_max_bytes&&decode_weight_receipt(large_bytes).before[0].bytes.size()==600000,"Independent receipt limit preserves unknown registry bytes above ordinary profile cap");
 Temp blocked;const auto blocked_path=power_weight_receipt_path(blocked.path,large.id);receipt_check(std::filesystem::create_directory(blocked_path),"Create a blocked journal destination");receipt_reject([&]{create_weight_receipt(blocked.path,large);},"Receipt commit failure refuses active publication");receipt_check(!discover_weight_receipt(blocked.path,large.identity.slot,large.uuid),"Failed durable journal never publishes active pointer");
 receipt_reject([&]{decode_weight_receipt("{\"id\":1,\"id\":2}");},"Duplicate JSON keys rejected");receipt_reject([&]{decode_weight_receipt(std::string(25,'[')+"0"+std::string(25,']'));},"Deep JSON rejected before schema processing");receipt_reject([&]{decode_weight_receipt(std::string(power_weight_receipt_max_bytes+1,' '));},"Oversize receipt refused independently of profile limits");fake.current.adapter.uuid[0]=0;receipt_reject([&]{make_weight_receipt(fake.current,{{0,1.5,4096}});},"Durable receipt requires UUID");
}

void clock_revision_receipt_tests() {
 WeightFake fake;
 auto& c=fake.current;
 c.adapter.nvapi_devid=c.adapter.nvml_devid=c.target.device_id=c.identity.device_id=0x1bbc;
 c.target.architecture=c.identity.architecture=4;
 c.windows->instance_id="PCI\\VEN_10DE&DEV_1BBC&SUBSYS_12345678\\CLOCK";
 c.image=test::pascal_clock_fixture();
 c.registry=PowerWeightRegistrySnapshot{{L"EnableGpuFirmware",4,{0x11,0,0,0}}};
 using D=PascalClockDomain;
 auto active=make_pascal_clock_receipt(c,{{D::gpc,0,3800,3300},{D::xbar,-1,95,105}});
 active.phase="active";
 active.refresh_requested=true;
 c.image=derive_weight_receipt(active).clock_plan.image;
 receipt_check(derive_weight_receipt(decode_weight_receipt(encode_weight_receipt(active))).clock_source_image.empty(),
               "Version 1 clock receipt has no separate pre-restart image");

 c.registry->front().name=L"ENABLEGPUFIRMWARE";
 const std::vector<PascalClockEdit> edits={{D::gpc,0,3300,3200},{D::sys,-1,90,100}};
 const auto successor=revise_pascal_clock_receipt(c,active,edits);
 const auto successor_bytes=encode_weight_receipt(successor);
 const auto decoded=decode_weight_receipt(successor_bytes);
 const auto derived=derive_weight_receipt(decoded);
 receipt_check(encode_weight_receipt(decoded)==successor_bytes&&decoded.image==active.image&&
               derived.clock_source_image==c.image&&
               derived.clock_plan.image==plan_pascal_clocks(c.image,edits).image&&decoded.clocks.size()==3,
               "Revision durably keeps original image, exact predecessor, and all current clock edits");
 auto malformed=ProfileJson::parse(successor_bytes);
 malformed["previous_requests"][0]["before_raw"]=3300;
 receipt_reject([&]{decode_weight_receipt(malformed.dump());},"Stale predecessor values are checked against the original image");
 receipt_reject([&]{revise_pascal_clock_receipt(c,active,{{D::gpc,0,3800,3200}});},"Stale slider value cannot be applied");
 auto changed=c;
 changed.image.back()^=1;
 receipt_reject([&]{revise_pascal_clock_receipt(changed,active,edits);},"Unrelated live ROM change blocks re-editing");
 changed=c;
 changed.registry->front().bytes[0]^=1;
 receipt_reject([&]{revise_pascal_clock_receipt(changed,active,edits);},"Persistent registry change blocks re-editing");
 changed=c;
 changed.windows->driver_key.back()='8';
 receipt_reject([&]{revise_pascal_clock_receipt(changed,active,edits);},"Windows rebinding blocks re-editing");
 const auto reset=revise_pascal_clock_receipt(c,active,{{D::gpc,0,3300,3800},{D::xbar,-1,105,95}});
 const auto reset_plan=derive_weight_receipt(reset);
 receipt_check(reset_plan.clock_plan.image==active.image&&reset_plan.after.size()==active.before.size(),
               "Returning all edits to original needs no temporary registry additions");

 Temp dir;
 receipt_reject([&]{create_weight_receipt(dir.path,successor);},"A clock revision cannot be replayed without its active predecessor");
 create_weight_receipt(dir.path,active);
 const auto still_active=[&]{return discover_weight_receipt(dir.path,active.identity.slot,active.uuid)->id==active.id;};
 const auto lock_path=power_weight_operation_lock_path(dir.path,active.id);
 const auto lock=CreateFileW(lock_path.c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL|FILE_FLAG_DELETE_ON_CLOSE,nullptr);
 receipt_check(lock!=INVALID_HANDLE_VALUE,"Simulated active helper lock acquired");
 receipt_reject([&]{replace_pascal_clock_receipt(dir.path,active,successor);},"Cannot replace while the prior helper is operating");
 CloseHandle(lock);
 receipt_check(still_active(),"Helper conflict leaves previous receipt active");
 auto stale=active;
 stale.message="Current durable state changed";
 save_weight_receipt(dir.path,stale);
 receipt_reject([&]{replace_pascal_clock_receipt(dir.path,active,successor);},"Same-ID journal change invalidates complete CAS");
 receipt_check(still_active(),"Stale revision leaves previous receipt active");

 const auto blocked_path=power_weight_receipt_path(dir.path,successor.id);
 receipt_check(std::filesystem::create_directory(blocked_path),"Create a blocked successor journal destination");
 receipt_reject([&]{replace_pascal_clock_receipt(dir.path,stale,successor);},"Cannot publish a successor whose journal failed to commit");
 receipt_check(still_active(),"Failed successor journal leaves previous receipt active");
 std::filesystem::remove(blocked_path);
 replace_pascal_clock_receipt(dir.path,stale,successor);
 receipt_check(discover_weight_receipt(dir.path,active.identity.slot,active.uuid)->id==successor.id&&
               read_weight_receipt(dir.path,active.id).message==stale.message,
               "Replacement publishes the new receipt while retaining the complete previous journal");
 receipt_reject([&]{replace_pascal_clock_receipt(dir.path,stale,reset);},"An older predecessor cannot replace the current revision");
 const auto slot_clocks=active_clock_receipts(dir.path,successor.identity.slot);
 receipt_check(slot_clocks.size()==1&&slot_clocks.front().id==successor.id,"Rescue discovery followed a retired receipt");
 receipt_check(active_clock_receipts(dir.path).size()==1&&active_clock_receipts(dir.path,"0000:ff:00.0").empty(),
               "Rescue discovery did not filter PCI slots");
 receipt_reject([&]{save_weight_receipt(dir.path,stale);},"An older helper cannot write after replacement");
 auto started=successor;started.phase="writing";
 save_weight_receipt(dir.path,started);
 receipt_reject([&]{abandon_prepared_clock_receipt(dir.path,successor);},"A stale cancel cannot retire a running trial");
 save_weight_receipt(dir.path,successor);
 abandon_prepared_clock_receipt(dir.path,successor);
 receipt_check(still_active()&&read_weight_receipt(dir.path,active.id).message==stale.message,
               "Canceling a revision returns to the verified predecessor");
 Temp first_dir;
 auto unused=active;unused.phase="prepared";unused.refresh_requested=false;
 create_weight_receipt(first_dir.path,unused);
 abandon_prepared_clock_receipt(first_dir.path,unused);
 receipt_check(!discover_weight_receipt(first_dir.path,unused.identity.slot,unused.uuid),
               "Canceling first Apply releases the sliders without a restart");

 // The supervised helper may lose P0 before its first hardware effect. Simulate
 // the actual timing receipt and the same operation lock held by a concurrent worker.
 Temp timing_dir;
 c.image=test::pascal_timing_fixture();
 c.timing_sample=PascalTimingSample{3504,0x2966c296,0x38aa};
 const auto timing=make_pascal_clock_receipt(c,{{D::tfaw,0,28,29,c.timing_sample}});
 create_weight_receipt(timing_dir.path,timing);
 with_clock_operation_lock(timing_dir.path,timing.id,[&]{
  receipt_reject([&]{cancel_unused_clock_preparation(timing,timing_dir.path);},"A losing launcher cannot cancel another worker's timing edit");
 });
 receipt_check(discover_weight_receipt(timing_dir.path,timing.identity.slot,timing.uuid).has_value(),
               "The writer keeps its timing receipt on contention");
 auto writing=timing;writing.phase="writing";
 save_weight_receipt(timing_dir.path,writing);
 auto at_risk=writing;at_risk.uncertain=true;
 at_risk.issued_names.push_back(derive_weight_receipt(writing).after.back().name);
 save_weight_receipt(timing_dir.path,at_risk);
 receipt_reject([&]{cancel_unused_clock_preparation(timing,timing_dir.path);},"An issued timing effect keeps the recovery journal");
 save_weight_receipt(timing_dir.path,writing);
 cancel_unused_clock_preparation(timing,timing_dir.path);
 cancel_unused_clock_preparation(timing,timing_dir.path);
 receipt_check(!discover_weight_receipt(timing_dir.path,timing.identity.slot,timing.uuid),
               "An unused first timing trial can be retired twice without a driver restart");

 // Upgrade a journal from the release that sampled just CONFIG1 and CONFIG3.
 const auto full=test::pascal_full_timing_sample();
 const PascalTimingSample old_sample{full.memory_mhz,full.config1,full.config3};
 c.image=test::pascal_timing_fixture();
 c.timing_sample=full;
 const int faw=pascal_timing_value(full,D::tfaw);
 auto old=make_pascal_clock_receipt(c,{{D::tfaw,0,faw,faw+1,old_sample}});
 const auto old_doc=ProfileJson::parse(encode_weight_receipt(old));
 receipt_check(old_doc["requests"][0]["p0"].size()==3&&old_doc["version"]==1,
               "Old tFAW receipt preserves its original serialized evidence");
 old=decode_weight_receipt(old_doc.dump());
 old.phase="active";
 c.image=derive_weight_receipt(old).clock_plan.image;
 const auto previous_p0=with_pascal_timing(full,D::tfaw,faw+1);
 c.timing_sample=previous_p0;
 const int rc=pascal_timing_value(full,D::trc),rfc=pascal_timing_value(full,D::trfc);
 auto revised=revise_pascal_clock_receipt(c,old,{{D::trc,0,rc,rc+1,previous_p0},{D::trfc,0,rfc,rfc+2,previous_p0}});
 const auto revised_doc=ProfileJson::parse(encode_weight_receipt(revised));
 revised=decode_weight_receipt(revised_doc.dump());
 const auto target=with_pascal_timing(with_pascal_timing(previous_p0,D::trc,rc+1),D::trfc,rfc+2);
 receipt_check(receipt_timing_sample(revised,PascalTimingPhase::original)==full&&
               receipt_timing_sample(revised,PascalTimingPhase::previous)==previous_p0&&
               receipt_timing_sample(revised,PascalTimingPhase::applied)==target,
               "Two additional fields sharing CONFIG0 keep the original timing and preceding tFAW proof");
 auto missing=revised_doc;
 missing["requests"][1]["p0"].erase("config0");
 receipt_reject([&]{decode_weight_receipt(missing.dump());},"An edit requires its own physical word");
 auto foreign=revised_doc;
 foreign["requests"][1]["domain"]="tcl";
 receipt_reject([&]{decode_weight_receipt(foreign.dump());},"A journal cannot enable a read-only timing field");
 auto extra=revised_doc;
 extra["requests"][1]["p0"]["unknown"]=1234;
 receipt_reject([&]{decode_weight_receipt(extra.dump());},"Unknown timing controller words are rejected");
 revised.phase="active";
 c.image=derive_weight_receipt(revised).clock_plan.image;
 c.timing_sample=target;
 auto restored=revise_pascal_clock_receipt(c,revised,{{D::trc,0,rc+1,rc,target}});
 receipt_check(restored.clocks.size()==2&&receipt_timing_sample(restored,PascalTimingPhase::applied)==
               with_pascal_timing(previous_p0,D::trfc,rfc+2),"One field can return to stock while its neighbor and tFAW stay selected");
 restored.phase="active";
 c.image=derive_weight_receipt(restored).clock_plan.image;
 c.timing_sample=receipt_timing_sample(restored,PascalTimingPhase::applied);
 auto stock=revise_pascal_clock_receipt(c,restored,{{D::tfaw,0,faw+1,faw,c.timing_sample},
                                                    {D::trfc,0,rfc+2,rfc,c.timing_sample}});
 receipt_check(derive_weight_receipt(stock).clock_plan.image==old.image&&receipt_timing_sample(stock,PascalTimingPhase::applied)==full,
               "Returning independent timing overrides to stock restores the complete original evidence");

}
void maxwell_power_receipt_tests() {
 auto capture=test::maxwell_power_receipt_capture();
 const auto original=capture.image;
 unsigned checksum=0;for(auto byte:original)checksum+=byte;
 receipt_check(original[0]==0x55&&original[1]==0xaa&&original.size()==4096&&
               (checksum&0xffu)==0,"Unwrapped Maxwell fixture has a valid complete legacy ROM checksum");
 auto receipt=make_maxwell_power_receipt(capture,{5,330000,350000});
 const auto derived=derive_weight_receipt(receipt);
 receipt_check(derived.maxwell_plan.patches.size()==1,"Maxwell maximum changes through one selected patch");
 constexpr size_t maximum_at=0x300+0x1f+5*0x2e + 10;
 const auto& patch=derived.maxwell_plan.patches.front();
 receipt_check(patch.offset==maximum_at&&patch.before==std::vector<uint8_t>(original.begin()+maximum_at,original.begin()+maximum_at+4)&&
               std::equal(patch.after.begin(),patch.after.end(),derived.maxwell_plan.expected_image.begin()+maximum_at),
               "Maxwell registry patch addresses the reviewed maximum in the unwrapped complete image");
 auto attached=capture;
 attached.image.assign(0x800+original.size(),0);
 std::copy_n("NVGI",4,attached.image.begin());
 std::copy(original.begin(),original.end(),attached.image.begin()+0x800);
 const auto read_only=inspect_maxwell_power_table(attached.image,3,capture.identity.device_id);
 receipt_check(read_only.ok&&read_only.rows.size()==1&&
               read_only.rows.front().row_offset==0x800+maximum_at-10,
               "Attached wrapped ROM remains available to read-only inspection with an absolute row offset");
 receipt_reject([&]{make_maxwell_power_receipt(attached,{5,330000,350000});},
                "Wrapped live image cannot enter Maxwell registry projection");
 receipt_check(receipt.is_maxwell_power()&&!receipt.is_pascal_clocks()&&receipt.info.empty()&&
               derived.maxwell_plan.ok&&derived.maxwell_plan.patches.size()==1&&
               derived.after.size()==receipt.before.size()+1&&
               derived.maxwell_plan.expected_image!=receipt.image&&capture.image==original,
               "Maxwell receipt retains original complete image and projects one owned registry addition without INFO");
 const auto bytes=encode_weight_receipt(receipt);
 const auto decoded=decode_weight_receipt(bytes);
 const auto document=ProfileJson::parse(bytes);
 receipt_check(encode_weight_receipt(decoded)==bytes&&decoded.maxwell_power&&
               decoded.maxwell_power->policy==5&&decoded.maxwell_power->expected_max_mw==330000&&
               decoded.maxwell_power->requested_max_mw==350000&&document["requests"].size()==1&&
               !document.contains("info")&&!document.contains("layout"),
               "Maxwell format roundtrips exactly one selected raw edit without an INFO dependency");
 auto changed=document;
 changed["requests"][0]["expected_max_mw"]=329999;
 receipt_reject([&]{decode_weight_receipt(changed.dump());},"Changed expected maximum cannot rebase a saved Maxwell edit");
 changed=document;changed["requests"].push_back(changed["requests"][0]);
 receipt_reject([&]{decode_weight_receipt(changed.dump());},"Maxwell receipt refuses a second edit");
 changed=document;changed["requests"][0]["unreviewed"]=1;
 receipt_reject([&]{decode_weight_receipt(changed.dump());},"Maxwell edit refuses unknown fields");
 changed=document;auto image_hex=changed["image"].get<std::string>();
 image_hex[0]=image_hex[0]=='0'?'1':'0';changed["image"]=image_hex;
 receipt_reject([&]{decode_weight_receipt(changed.dump());},"Tampered complete ROM cannot become the immutable baseline");
 changed=document;changed["info"]="00";
 receipt_reject([&]{decode_weight_receipt(changed.dump());},"Maxwell receipt cannot acquire INFO evidence");

 Temp directory;
 create_weight_receipt(directory.path,receipt);
 receipt_check(discover_weight_receipt(directory.path,receipt.identity.slot,receipt.uuid)->id==receipt.id,
               "Maxwell receipt publishes a discoverable recovery pointer");
 auto tampered=receipt;tampered.maxwell_power->requested_max_mw=351000;
 receipt_reject([&]{save_weight_receipt(directory.path,tampered);},"Requested maximum is immutable after journaling");
 tampered=receipt;tampered.image[0x250]++;tampered.image[0x200]--;
 receipt_reject([&]{save_weight_receipt(directory.path,tampered);},
                "Even a checksum-correct unrelated original image change cannot rebase the journal");
 tampered=receipt;tampered.before.front().bytes[0]^=1;
 receipt_reject([&]{save_weight_receipt(directory.path,tampered);},"Owned registry baseline is immutable after journaling");
 receipt.issued_names.push_back(derived.after.back().name);
 receipt.phase="writing";receipt.uncertain=true;
 save_weight_receipt(directory.path,receipt);
 receipt_check(read_weight_receipt(directory.path,receipt.id).issued_names==receipt.issued_names,
               "Maxwell recovery journal durably records an issued registry name");
 receipt.phase="removed";receipt.uncertain=false;receipt.restoring=true;
 save_weight_receipt(directory.path,receipt);
 receipt_check(clear_active_weight_receipt(directory.path,receipt)&&
               !discover_weight_receipt(directory.path,receipt.identity.slot,receipt.uuid),
               "Verified Maxwell removal retires only its matching active pointer");

 auto no_op=make_maxwell_power_receipt(capture,{5,330000,330000});
 const auto same=derive_weight_receipt(no_op);
 receipt_check(no_op.is_maxwell_power()&&same.maxwell_plan.ok&&same.maxwell_plan.patches.empty()&&
               same.maxwell_plan.expected_image==original&&same.after.size()==capture.registry->size(),
               "Same-value Maxwell edit has no patches or registry additions");
}
}
void original_range_receipt_tests() {
 Temp directory;
 const auto environment_size=GetEnvironmentVariableW(L"LOCALAPPDATA",nullptr,0);
 std::wstring previous(environment_size,L'\0');
 if(environment_size) previous.resize(GetEnvironmentVariableW(L"LOCALAPPDATA",previous.data(),environment_size));
 struct RestoreEnvironment {
  const std::wstring& value;
  ~RestoreEnvironment(){_wputenv_s(L"LOCALAPPDATA",value.c_str());}
 } restore{previous};
 receipt_check(_wputenv_s(L"LOCALAPPDATA",directory.path.c_str())==0,"Isolate receipt lookup");
 const auto capture=test::maxwell_power_receipt_capture();
 receipt_check(original_power_range_image(capture)==capture.image,"Verified absent returns selected current image");
 auto unknown=capture;
 unknown.registry->push_back({L"RomOverride00",3,{0}});
 receipt_reject([&]{original_power_range_image(unknown);},"Unowned override suppresses baseline");
 auto receipt=make_maxwell_power_receipt(capture,{5,330000,350000});
 const auto expected=derive_weight_receipt(receipt);
 create_weight_receipt({},receipt);
 receipt_reject([&]{original_power_range_image(capture);},"Pending native receipt suppresses baseline");
 receipt.phase="active";
 save_weight_receipt({},receipt);
 auto current=capture;
 current.image=expected.maxwell_plan.expected_image;
 current.registry=expected.after;
 receipt_check(original_power_range_image(current)==capture.image,"Verified native active returns original saved image");
 current.registry->back().bytes[0]^=1;
 receipt_reject([&]{original_power_range_image(current);},"Changed registry suppresses saved original");
 current.registry=expected.after;
 current.image.back()^=1;
 receipt_reject([&]{original_power_range_image(current);},"Changed running image suppresses saved original");
}
// The BIOS field editor keeps its receipts in a folder beside this store.
void registry_override_tests() {
 Temp dir;
 const auto store=(std::filesystem::path(dir.path)/L"power-weights").wstring();
 const auto overrides=std::filesystem::path(dir.path)/L"registry-overrides";
 const auto capture=test::maxwell_power_receipt_capture();
 const auto receipt=make_maxwell_power_receipt(capture,{5,330000,350000});
 auto shouting=capture.windows->instance_id;
 for(auto& c:shouting)if(c>='a'&&c<='z')c=static_cast<char>(c-'a'+'A');
 const auto pointer=registry_override_pointer_path(overrides.wstring(),shouting);
 const auto publish=[&](const std::wstring& path,const ProfileJson& value){write_profile(path,ProfileJson{{"receipt",value}});};
 const auto refusal=[&](const auto& action){try{action();}catch(const std::exception& e){return std::string(e.what());}return std::string();};
 receipt_check(active_registry_override(store,receipt).empty(),"No editor folder means no editor override");
 std::filesystem::create_directories(overrides);
 const auto saved=overrides/L"0123456789abcdef0123456789abcdef.json";
 write_profile(saved.wstring(),ProfileJson{{"schema",1},{"scaffold_changes",ProfileJson::object()}});
 publish(pointer,saved.u8string());
 auto message=refusal([&]{create_weight_receipt(store,receipt);});
 receipt_check(message.find("an override of the BIOS fields and driver settings")!=std::string::npos,"The refusal names the editor");
 receipt_check(!std::filesystem::exists(power_weight_receipt_path(store,receipt.id)) && active_weight_receipts(store).empty(),
               "A refused receipt leaves no journal and no pointer");
 write_profile(saved.wstring(),ProfileJson{{"schema",1},{"scaffold_changes",{{"voltage.0.REL.offset",0}}}});
 message=refusal([&]{create_weight_receipt(store,receipt);});
 receipt_check(message.find("the voltage offset definitions")!=std::string::npos,"The refusal names the offset definitions");
 std::filesystem::remove(saved); // the pointer alone still means that something is active
 receipt_check(!refusal([&]{create_weight_receipt(store,receipt);}).empty(),"An override whose receipt is missing still counts");

 publish(pointer,nullptr); // restored
 publish(registry_override_pointer_path(overrides.wstring(),shouting+"2"),"other.json");
 create_weight_receipt(store,receipt);
 receipt_check(active_weight_receipts(store,receipt.identity.slot).size()==1 && active_clock_receipts(store).empty(),
               "A restored override and the one of another device do not refuse; the receipt is listed with its kind");

 // A clock revision is a new receipt as well.
 Temp clock_dir;
 const auto clock_store=(std::filesystem::path(clock_dir.path)/L"power-weights").wstring();
 WeightFake fake;auto& c=fake.current;
 c.adapter.nvapi_devid=c.adapter.nvml_devid=c.target.device_id=c.identity.device_id=0x1bbc;
 c.target.architecture=c.identity.architecture=4;
 c.windows->instance_id="PCI\\VEN_10DE&DEV_1BBC&SUBSYS_12345678\\CLOCK";
 c.image=test::pascal_clock_fixture();
 c.registry=PowerWeightRegistrySnapshot{};
 auto active=make_pascal_clock_receipt(c,{{PascalClockDomain::gpc,0,3800,3300}});
 active.phase="active";
 create_weight_receipt(clock_store,active);
 c.image=derive_weight_receipt(active).clock_plan.image;
 const auto next=revise_pascal_clock_receipt(c,active,{{PascalClockDomain::gpc,0,3300,3200}});
 const auto folder=std::filesystem::path(clock_dir.path)/L"registry-overrides";
 std::filesystem::create_directories(folder);
 const auto clock_pointer=registry_override_pointer_path(folder.wstring(),c.windows->instance_id);
 publish(clock_pointer,"some.json");
 receipt_check(!refusal([&]{replace_pascal_clock_receipt(clock_store,active,next);}).empty() &&
               discover_weight_receipt(clock_store,active.identity.slot,active.uuid)->id==active.id,"A clock revision waits as well");
 publish(clock_pointer,nullptr);
 replace_pascal_clock_receipt(clock_store,active,next);
}
void moved_slot_tests() {
 WeightFake fake;fake.current.registry=PowerWeightRegistrySnapshot{{L"EnableGpuFirmware",4,{0x11,0,0,0}}};
 auto receipt=make_weight_receipt(fake.current,{{0,1.25,4096}});
 receipt.phase="active";
 const auto old_slot=receipt.identity.slot;
 auto now=receipt.windows;now.slot="0000:7f:00.0";
 Temp dir;
 receipt_check(!weight_receipt_elsewhere(dir.path,now.slot,receipt.uuid)&&!move_weight_receipt(dir.path,now,receipt.uuid),
               "An empty store has nothing to take over");
 create_weight_receipt(dir.path,receipt);
 receipt_check(!weight_receipt_elsewhere(dir.path,old_slot,receipt.uuid)&&!weight_receipt_elsewhere(dir.path,now.slot,"GPU-other")&&
               weight_receipt_elsewhere(dir.path,now.slot,receipt.uuid),"Only the same GPU at another slot is elsewhere");
 auto other=now;other.instance_id+="9";
 receipt_check(!move_weight_receipt(dir.path,other,receipt.uuid),"Another Windows device does not take the override over");
 other=now;other.driver_key.back()='9';
 receipt_check(!move_weight_receipt(dir.path,other,receipt.uuid)&&discover_weight_receipt(dir.path,old_slot,receipt.uuid)->id==receipt.id,
               "Another driver key does not either");
 const auto moved=move_weight_receipt(dir.path,now,receipt.uuid);
 const auto found=discover_weight_receipt(dir.path,now.slot,receipt.uuid);
 receipt_check(moved&&found&&encode_weight_receipt(*found)==encode_weight_receipt(*moved)&&found->id!=receipt.id&&
               found->identity.slot==now.slot&&found->windows.slot==now.slot,"The override is found at the new slot");
 receipt_check(!discover_weight_receipt(dir.path,old_slot,receipt.uuid)&&active_weight_receipts(dir.path).size()==1,
               "It is no longer found at the old one");
 auto same=receipt;same.id=found->id;same.identity.slot=same.windows.slot=now.slot;
 receipt_check(encode_weight_receipt(same)==encode_weight_receipt(*found),"What it wrote and what it restores stay the same");
 auto removed=*found;removed.phase="removed";
 save_weight_receipt(dir.path,removed);
 receipt_check(clear_active_weight_receipt(dir.path,removed)&&active_weight_receipts(dir.path).empty(),"It can be removed there");

 // The board power maximum also carries the slot in its evidence; the Maxwell table has none.
 board_ceiling_draft_checks();
 receipt_check(board_ceiling_receipt&&board_ceiling_receipt->board_ceiling,"A board power receipt is available");
 for(auto power:{*board_ceiling_receipt,make_maxwell_power_receipt(test::maxwell_power_receipt_capture(),{5,330000,350000})}) {
  Temp store;
  power.phase="active";
  create_weight_receipt(store.path,power);
  auto place=power.windows;place.slot=now.slot;
  const auto taken=move_weight_receipt(store.path,place,power.uuid);
  receipt_check(taken&&discover_weight_receipt(store.path,now.slot,power.uuid)->id==taken->id&&
                derive_weight_receipt(*taken).maxwell_plan.expected_image==derive_weight_receipt(power).maxwell_plan.expected_image,
                "A power maximum follows the card");
 }
}
int main(){moved_slot_tests();registry_override_tests();original_range_receipt_tests();receipt_tests();clock_revision_receipt_tests();maxwell_power_receipt_tests();std::printf("Power weight receipt: %u checks\n",receipt_checks);return 0;}
