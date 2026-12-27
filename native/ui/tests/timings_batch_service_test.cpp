// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "timings_service.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <vector>
using namespace druta::ui;
static unsigned checks=0;
#define CHECK(x) do{++checks;if(!(x)){std::fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#x);std::abort();}}while(false)
namespace {
dc_gpu_identity gpu_id{};uint32_t mem=7000,ps=0;int32_t mem_off=0;bool foreign=false;
dc_status DC_CALL identity(const dc_gpu*,dc_gpu_identity* out){*out=gpu_id;if(foreign)out->nvapi_devid++;return DC_OK;}
dc_status DC_CALL lock(dc_gpu*){return DC_OK;}dc_status DC_CALL unlock(dc_gpu*){return DC_OK;}
dc_status DC_CALL telemetry(dc_gpu*,dc_telemetry* out){out->present=DC_T_MEM|DC_T_MEM_OFF|DC_T_PSTATE;out->mem=mem;out->mem_off=mem_off;out->pstate=ps;return DC_OK;}
dc_status DC_CALL caps(dc_gpu*,dc_capabilities* out){out->mem_clock_count=1;out->mem_clocks[0]=7000;return DC_OK;}
struct Mock:TimingTransport {
    uint32_t words[2]={0xA5A51234,0xCAFE3456};unsigned writes=0,reads=0,previews=0,saves=0;
    bool held=false,changed=false,process_pending=false,change_unknown=false,fail_dump=false,malformed_save=false;
    std::string fail_preview,fail_launch,fail_write,pending_field,throw_field,ignored;
    // Range warnings: any value below `typical_low` and any halving. `strict`
    // refuses a warned commit without --force, as nvtune 1.0.0 did.
    uint32_t typical_low=0;bool halving=false,lists_force=false,strict=false,preview_option=true;std::string other_warning;
    std::string force_field;uint32_t force_value=0;std::vector<std::string> commits;
    void force_next_commit(const std::string& f,uint32_t v)override{force_field=f;force_value=v;}
    std::string warnings(const std::string& f,uint32_t old,uint32_t value)const{std::string out;
        if(value<typical_low)out+="      ! "+f+"="+std::to_string(value)+" is outside the typical range "+std::to_string(typical_low)+"..90.\n";
        if(halving&&old&&value*2<old)out+="      ! "+f+" more than halved ("+std::to_string(old)+" -> "+std::to_string(value)+"); step in small increments instead.\n";
        return out;}
    bool pending()const override{return process_pending;}
    bool pin(std::string&)override{held=true;return true;}void unpin()override{held=false;}
    bool unchanged(std::string&)override{return held;}
    std::string token()const override{return changed?"helper-new":"helper-original";}
    TimingProcessResult run(TimingCommand op,const std::string& slot,const std::string& f,uint32_t value,bool commit,bool)override{
        TimingProcessResult r;r.launched=true;
        const bool forced=op==TimingCommand::commit&&force_field==f&&force_value==value;force_field.clear();
        if(op==TimingCommand::help)r.output="Everything defaults to a dry run\n--commit is required to touch hardware\n"+std::string(lists_force?"  --force      write despite warnings\n":"");
        if(op==TimingCommand::help&&!preview_option)r.output="nvtune - NVIDIA FBPA memory timing tool\n  set FIELD=VALUE... write fields\nA first write snapshots stock values\n"+std::string(lists_force?"  --force      write despite warnings\n":"");
        if(op==TimingCommand::help)return r;
        if(op==TimingCommand::fields)r.output="A REG0 [7:0] 255 First\nB REG0 [15:8] 255 Second\nC REG1 [7:0] 255 Third\nSTRUCT REG1 [31:24] 255 [structural] Mode\n";
        else if(op==TimingCommand::dump){++reads;CHECK(slot=="0000:09:00.0");if(fail_dump){r.exit_code=1;r.output="driver could not be opened";return r;}
            char text[512]{};std::snprintf(text,sizeof(text),"0000:09:00.0 GP102 (Pascal)\n [broadcast] base 0x001000\n REG0 @0x001000 = 0x%08X (DOCUMENTED)\n REG1 @0x001004 = 0x%08X (DOCUMENTED)\n",words[0],words[1]);r.output=text;
        }else if(op==TimingCommand::save){
            ++saves;CHECK(slot=="0000:09:00.0" && f.empty() && !commit);
            r.output=malformed_save?"{broken":"{\"slot\":\"0000:09:00.0\",\"codename\":\"GP102\",\"registers\":{\"broadcast\":{}}}";
        }else{
            CHECK(slot=="0000:09:00.0"&&(f=="A"||f=="B"||f=="C"));const unsigned index=f=="C"?1:0,shift=f=="B"?8:0;
            const uint32_t target=(words[index]&~(255u<<shift))|(value<<shift);
            const uint32_t old=(words[index]>>shift)&255;const auto warned=warnings(f,old,value);
            if(op==TimingCommand::preview){++previews;char text[512]{};
                std::snprintf(text,sizeof(text),"REG%u @0x%06X 0x%08X -> 0x%08X [would write]\n  %s %u -> %u\n%s",index,0x1000+4*index,words[index],target,f.c_str(),(words[index]>>shift)&255,value,f==fail_preview?"warning: refused\n":"");r.output=text+warned+other_warning;
            }else{CHECK(op==TimingCommand::commit&&commit==preview_option);commits.push_back(f+"="+std::to_string(value)+(forced?" --force":""));
                if(strict&&!warned.empty()&&!forced){r.exit_code=2;r.output="refused: warnings outstanding";return r;}
                if(f==fail_launch){r.launched=false;r.error="launch failed";return r;}
                ++writes;if(f!=ignored)words[index]=target;if(change_unknown)words[1]^=0x100000;
                if(f==throw_field)throw std::runtime_error("transport exception after dispatch");
                if(f==fail_write)r.exit_code=1;if(f==pending_field)process_pending=true;
            }
        }return r;
    }
};
}
int main(){
    gpu_id.nvapi_ok=gpu_id.nvapi_selected=1;gpu_id.nvapi_handle=7;
    std::snprintf(gpu_id.slot,sizeof(gpu_id.slot),"%s","0000:09:00.0");std::snprintf(gpu_id.uuid,sizeof(gpu_id.uuid),"%s","GPU-batch");
    TimingsApi api;api.identity=identity;api.telemetry=telemetry;api.capabilities=caps;api.lock=lock;api.unlock=unlock;
    Mock m;TimingsService service(api,reinterpret_cast<dc_gpu*>(1),gpu_id,m);
    const std::vector<TimingRequest> requests={{"B",25},{"C",80},{"A",60}};
    const auto initial=service.capture();CHECK(initial.ok&&initial.top_band&&service.initial_snapshot());
    CHECK(m.saves==1 && m.writes==0 && initial.diagnostic_evidence.partitions.empty());
    m.malformed_save=true;const auto partial=service.capture();CHECK(partial.ok && partial.broadcast.size()==2 && partial.diagnostic_evidence.partitions.empty() && m.writes==0);m.malformed_save=false;
    auto plan=service.preview(requests);CHECK(plan.ok&&plan.fields.size()==3&&plan.fields[0].field=="A");
    CHECK(plan.fields[1].prior_word==0xA5A5123C&&plan.fields[1].target_word==0xA5A5193C);
    unsigned captured=0;auto result=service.apply(plan,[&](const auto& undo){++captured;CHECK(undo.fields.size()==captured);});
    CHECK(result.ok&&result.undo&&captured==3&&m.writes==3&&result.launched_fields.size()==3);
    CHECK(m.words[0]==0xA5A5193C&&m.words[1]==0xCAFE3450);
    CHECK(service.restore(*result.undo).ok&&m.words[0]==0xA5A51234&&m.words[1]==0xCAFE3456);
    const auto before=m.writes;
    CHECK(!service.preview({{"A",1},{"A",2}}).ok&&!service.preview({{"STRUCT",2}}).ok&&!service.preview({{"A",256}}).ok&&m.writes==before);
    plan=service.preview(requests);m.fail_preview="C";CHECK(!service.apply(plan).ok&&m.writes==before);m.fail_preview.clear();
    // The backup and disk Undo run before the last check of each field: leaving the band meanwhile stops there.
    plan=service.preview(requests);auto left=service.apply(plan,[](const auto&){mem=405;});CHECK(!left.ok&&!left.undo&&!left.may_have_changed&&m.writes==before);mem=7000;
    left=service.apply(plan,[](const auto& undo){if(undo.fields.size()==2)mem=405;});CHECK(!left.ok&&left.undo&&left.undo->fields.size()==1&&m.writes==before+1);mem=7000;
    CHECK(service.restore(*left.undo).ok);
    plan=service.preview(requests);m.fail_launch="B";result=service.apply(plan);
    CHECK(!result.ok&&result.may_have_changed&&result.undo&&result.launched_fields==std::vector<std::string>{"A"}&&result.undo->fields.size()==1);
    CHECK(result.message.find("B: not sent. nvtune: helper could not start; launch failed. Landed: A")==0&&result.message.find("Undo timing write")!=std::string::npos);
    {Mock idle;TimingsService none(api,reinterpret_cast<dc_gpu*>(1),gpu_id,idle);none.capture();idle.fail_launch="A";const auto unsent=none.apply(none.preview(requests));
        CHECK(!unsent.ok&&!unsent.may_have_changed&&!unsent.undo&&unsent.message.find("Undo timing write")==std::string::npos);}
    m.fail_launch.clear();m.words[0]^=0x100000;const auto changed_unknown=m.words[0]&0xFFFF0000;
    CHECK(service.restore(*result.undo).ok&&(m.words[0]&0xFFFF0000)==changed_unknown&&(m.words[0]&255)==0x34);
    plan=service.preview(requests);m.fail_write="B";result=service.apply(plan);CHECK(!result.ok&&result.undo&&result.launched_fields.size()==2);
    m.fail_write.clear();CHECK(service.restore(*result.undo).ok);
    plan=service.preview(requests);m.throw_field="B";TimingBatchPlan recorded;
    result=service.apply(plan,[&](const auto& partial){recorded=partial;});
    CHECK(!result.ok&&result.may_have_changed&&result.undo&&result.launched_fields.size()==2&&recorded.fields.size()==2);
    CHECK(result.undo->fields.size()==2&&result.undo->fields.back().field=="B");m.throw_field.clear();
    m.words[0]=(m.words[0]&~255u)|99;const auto alien_writes=m.writes;
    CHECK(!service.restore(*result.undo).ok&&m.writes==alien_writes); // foreign selected request is preserved
    m.words[0]=(m.words[0]&~255u)|60;CHECK(service.restore(*result.undo).ok);
    plan=service.preview(requests);m.pending_field="A";result=service.apply(plan);CHECK(!result.ok&&result.undo&&service.pending());
    const auto pending_reads=m.reads;CHECK(!service.restore(*result.undo).ok&&m.reads==pending_reads);
    m.process_pending=false;m.pending_field.clear();CHECK(service.restore(*result.undo).ok);
    plan=service.preview(requests);m.change_unknown=true;result=service.apply(plan);
    CHECK(!result.ok&&result.undo&&result.message.find("Other register bits changed")!=std::string::npos);m.change_unknown=false;
    CHECK(service.restore(*result.undo).ok); // only selected fields restored; changed unknown bits stay
    plan=service.preview(requests);m.changed=true;const auto helper_writes=m.writes;CHECK(!service.apply(plan).ok&&m.writes==helper_writes);
    CHECK(!service.preview_initial().ok&&m.writes==helper_writes); // old initial cannot cross helper identity
    m.changed=false;service.capture();plan=service.preview(requests);foreign=true;CHECK(!service.apply(plan).ok);foreign=false;
    plan=service.preview(requests);mem=405;CHECK(!service.apply(plan).ok);mem=7000;
    m.fail_dump=true;const auto failed=service.capture();CHECK(!failed.ok&&failed.message.find("helper ran but the operation failed")!=std::string::npos);m.fail_dump=false;
    // Captured initial is a separate first-qualified baseline, not the most
    // recent Undo target or a guessed factory register image.
    Mock clean;TimingsService separate(api,reinterpret_cast<dc_gpu*>(1),gpu_id,clean);CHECK(separate.capture().ok);
    CHECK(separate.apply(separate.preview(requests)).ok);auto restore_initial=separate.preview_initial();CHECK(restore_initial.ok);
    CHECK(separate.restore_initial().ok&&clean.words[0]==0xA5A51234&&clean.words[1]==0xCAFE3456);
    // Going back needs the same card, layout and top band, not the same offset or P-state.
    {   Mock t;TimingsService s(api,reinterpret_cast<dc_gpu*>(1),gpu_id,t);CHECK(s.capture().ok);
        const auto done=s.apply(s.preview(requests));CHECK(done.ok&&done.undo);
        mem=7600;mem_off=1200;ps=2;
        CHECK(s.preview_initial().ok);CHECK(s.restore(*done.undo).ok&&t.words[0]==0xA5A51234&&t.words[1]==0xCAFE3456);
        CHECK(s.apply(s.preview(requests)).ok);CHECK(s.restore_initial().ok&&t.words[0]==0xA5A51234);
        const auto single=s.apply(s.preview("A",60));CHECK(single.ok&&single.undo);mem=7000;mem_off=0;ps=0;
        CHECK(s.restore(*single.undo).ok&&t.words[0]==0xA5A51234);
        const auto again=s.apply(s.preview(requests));CHECK(again.ok);const auto count=t.writes;
        mem=405;CHECK(!s.restore(*again.undo).ok&&!s.restore_initial().ok&&t.writes==count);mem=7000; // not the top band
        auto other=*again.undo;for(auto& f:other.fields)f.codename="TU102";CHECK(!s.restore(other).ok&&t.writes==count);
        // An edit itself still needs the exact clock it was previewed at.
        const auto plan2=s.preview({{"A",61}});mem=7600;mem_off=1200;CHECK(!s.apply(plan2).ok&&t.writes==count);mem=7000;mem_off=0;}
    // Successive edits share one record that keeps the earliest value of each field.
    {   Mock t;TimingsService s(api,reinterpret_cast<dc_gpu*>(1),gpu_id,t);std::optional<TimingBatchPlan> record;
        const auto edit=[&](std::vector<TimingRequest> r){const auto done=s.apply(s.preview(r));CHECK(done.ok&&done.undo);merge_timing_undo(record,*done.undo);};
        edit({{"A",60}});edit({{"A",61},{"C",80}});edit({{"C",70}});
        const auto one=s.apply(s.preview("B",25));CHECK(one.ok&&one.undo);merge_timing_undo(record,timing_undo_record(*one.undo));
        CHECK(record->fields.size()==3);
        t.words[0]=(t.words[0]&~255u)|60; // an earlier value of this session is still its own
        CHECK(s.restore(*record).ok&&t.words[0]==0xA5A51234&&t.words[1]==0xCAFE3456);
        t.words[0]=(t.words[0]&~255u)|99;const auto count=t.writes;CHECK(!s.restore(*record).ok&&t.writes==count);
        // unless another record of this session wrote it
        t.words[0]=(t.words[0]&~255u)|60;const auto elsewhere=s.apply(s.preview({{"A",99}}));CHECK(elsewhere.ok);note_timing_writes(*record,*elsewhere.undo);CHECK(s.restore(*record).ok&&t.words[0]==0xA5A51234);}
    // Range warnings stop an edit unless the user allowed exactly this target.
    {   Mock t;t.typical_low=20;t.halving=true;t.lists_force=true;t.strict=true;TimingsService s(api,reinterpret_cast<dc_gpu*>(1),gpu_id,t);
        auto refused=s.apply(s.preview({{"A",10}}));
        CHECK(!refused.ok&&!refused.may_have_changed&&t.commits.empty()&&refused.message.find("A=10 is outside the typical range 20..90.")!=std::string::npos&&refused.message.find("A more than halved (52 -> 10)")!=std::string::npos);
        const auto single=s.apply(s.preview("A",10));CHECK(!single.ok&&t.commits.empty()&&single.message.find("typical range")!=std::string::npos);
        const auto allowed=s.apply(s.preview({{"A",10},{"C",81}}),{},TimingRange::user_override);
        CHECK(allowed.ok&&t.commits==std::vector<std::string>({"A=10 --force","C=81"})); // only the warned field
        t.commits.clear();refused=s.apply(s.preview({{"A",11}}));CHECK(!refused.ok&&t.commits.empty()); // the permission does not last
        CHECK(s.restore(*allowed.undo).ok&&t.commits==std::vector<std::string>({"A=52","C=86"}));}
    for(const bool lists:{true,false}){Mock t;t.words[0]=0xA5A51208;t.typical_low=20;t.lists_force=t.strict=lists;
        TimingsService s(api,reinterpret_cast<dc_gpu*>(1),gpu_id,t);CHECK(s.capture().ok);const std::string force=lists?" --force":"";
        const auto up=s.apply(s.preview({{"A",60}}));CHECK(up.ok);t.commits.clear();
        CHECK(s.restore(*up.undo).ok&&t.commits==std::vector<std::string>{"A=8"+force}&&t.words[0]==0xA5A51208);
        CHECK(s.apply(s.preview({{"A",60}})).ok);t.commits.clear();
        CHECK(s.restore_initial().ok&&t.commits==std::vector<std::string>{"A=8"+force}&&t.words[0]==0xA5A51208);
        const auto one=s.apply(s.preview("A",60));CHECK(one.ok);t.commits.clear();
        CHECK(s.restore(*one.undo).ok&&t.commits==std::vector<std::string>{"A=8"+force});
        CHECK(s.apply(s.preview("A",9),{},TimingRange::user_override).ok&&t.commits.back()=="A=9"+force);
        // Any other warning stops the user's edit and the way back alike.
        const auto up2=s.apply(s.preview({{"A",60}}));CHECK(up2.ok);t.commits.clear();
        for(const char* text:{"      ! REG0 offset is INFERRED: from REG1\n","      ! A is a training/structural value, not a latency knob.\n","      ! C=8 is outside the typical range 20..90.\n","      ! something new\n"}){t.other_warning=text;
            CHECK(!s.restore(*up2.undo).ok&&!s.apply(s.preview({{"A",9}}),{},TimingRange::user_override).ok&&t.commits.empty());}
        t.other_warning.clear();CHECK(s.restore(*up2.undo).ok);}
    // A helper without a preview gets --force only from the user's own permission.
    {   Mock t;t.preview_option=false;t.lists_force=true;t.typical_low=20;t.strict=true;TimingsService s(api,reinterpret_cast<dc_gpu*>(1),gpu_id,t);
        CHECK(!s.apply(s.preview({{"A",10}})).ok&&t.commits==std::vector<std::string>{"A=10"}&&t.writes==0);
        CHECK(s.apply(s.preview({{"A",10}}),{},TimingRange::user_override).ok&&t.commits.back()=="A=10 --force");}
    // A failed write names the field, what was read back, and what became of the others.
    for(const std::string field:{"A","B","C"}){Mock t;t.ignored=field;TimingsService s(api,reinterpret_cast<dc_gpu*>(1),gpu_id,t);
        const auto r=s.apply(s.preview({{"A",60},{"B",25},{"C",80}}));const auto has=[&](const char* part){return r.message.find(part)!=std::string::npos;};
        CHECK(!r.ok&&r.undo&&has("Dropped: the hardware ignored the write")&&!has("selected/unselected"));
        if(field=="A")CHECK(has("A: asked 60, was 52, reads 52")&&!has("Landed")&&has("Not sent: B, C"));
        if(field=="B")CHECK(has("B: asked 25, was 18, reads 18")&&has("Landed: A.")&&has("Not sent: C"));
        if(field=="C")CHECK(has("Landed: A, B.")&&!has("Not sent"));
        t.ignored.clear();CHECK(s.restore(*r.undo).ok&&t.words[0]==0xA5A51234);}
    {Mock t;t.ignored="A";TimingsService s(api,reinterpret_cast<dc_gpu*>(1),gpu_id,t);const auto r=s.apply(s.preview("A",60));
        CHECK(!r.ok&&r.message.find("A: asked 60, was 52, reads 52. Dropped")!=std::string::npos);}
    std::printf("timings_batch_service_test: %u checks passed\n",checks);
}
