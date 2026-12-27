// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "power_saving_fake.h"
#include <cstdlib>
#include <stdexcept>
using namespace power_saving_test;
static int checks=0;
#define CHECK(x) do{++checks;if(!(x)){std::fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#x);std::abort();}}while(false)
template<class F>static void profile_rejects(F f){bool rejected=false;try{f();}catch(const std::exception&){rejected=true;}CHECK(rejected);}
static ProfileJson python_lowpower(const Fake& f,const char* kind,const char* mode,ProfileJson index=nullptr){return {{"schema",2},{"scope","lowpower_requests"},{"saved_at","2026-11-13"},{"saved_ts",1},{"device",{{"name","alternate"},{"vbios",nullptr},{"driver",nullptr},{"uuid",f.identity.uuid},{"slot",f.identity.slot}}},{"incomplete",ProfileJson::array()},{"lowpower_requests",{{"kind",kind},{"index",index},{"mode",mode},{"identity",{{"slot",f.identity.slot},{"architecture",7},{"device_id",f.identity.nvapi_devid},{"subsystem_id",f.identity.nvapi_subsys}}}}}};}
struct CoupledFake:Fake {
    std::vector<std::string> events;
    bool fail_adaptive=false,fail_idle=false,block_idle=false;
    int fail_idle_reads=0,fail_idle_reads_on_effect=0;
};
static dc_status DC_CALL coupled_escape(dc_gpu* gpu,uint8_t* bytes,size_t size,const dc_escape_fields* fields,int32_t* nt,dc_error* error){
    auto& x=static_cast<CoupledFake&>(power_saving_test::f(gpu));auto* packet=reinterpret_cast<uint32_t*>(bytes);const auto command=packet[14];
    const bool attribute=command==0x2080A801||command==0x2080E802;
    const auto group=attribute?half(bytes+68,4):0,index=attribute?half(bytes+68,6):0,attr=attribute?half(bytes+68,8):0;
    if(command==0x2080A801&&group==3&&x.fail_idle_reads>0){--x.fail_idle_reads;*nt=-1;return DC_OK;}
    if(command==0x2080E802&&group==3&&attr==0x3A&&x.block_idle){error->kind=DC_ERR_UNSUPPORTED;return DC_E_UNAVAILABLE;}
    const auto status=escape(gpu,bytes,size,fields,nt,error);
    if(command==0x2080E802&&group==4){x.events.push_back("adaptive");
        x.raw[0]=static_cast<uint32_t>(uint64_t(x.adaptive[index]?1000:2000)*x.factor/1000);
        x.raw[4]=static_cast<uint32_t>(uint64_t(x.adaptive[index]?1500:2500)*x.factor/1000);
        x.second[0]=static_cast<uint32_t>(uint64_t(x.adaptive[index]?3500:3000)*x.factor/1000);x.fail_idle_reads=x.fail_idle_reads_on_effect;
        if(x.fail_adaptive)*nt=-1;
    }else if(command==0x2080E802&&group==3&&attr==0x3A){x.events.push_back("idle:"+std::to_string(index));if(x.fail_idle)*nt=-1;}
    return status;
}
static PowerSavingApi coupled_api(){auto a=api();a.transport.escape=coupled_escape;return a;}
// Refuses a request in full (RM status, nothing changed), or loses the reads after a DIFR request.
static int refuse_difr=0,refuse_idle=0,refuse_adaptive=0,refuse_hold=0,refuse_release=0,refuse_allocation=0,lose_reads_after_difr=0,lost_reads=0;
static dc_status DC_CALL refusing_escape(dc_gpu* gpu,uint8_t* bytes,size_t size,const dc_escape_fields* fields,int32_t* nt,dc_error* error){
    auto* packet=reinterpret_cast<uint32_t*>(bytes);const auto refused=[&](size_t status){packet[11]=1;packet[status]=27;*nt=0;return DC_OK;};
    if(packet[4]==0x0500002A&&refuse_allocation)return refused(19);
    const bool difr=packet[14]==0x20802801&&packet[17]!=3;
    if(difr&&refuse_difr)return refused(16);
    if(packet[14]==0x2080E802&&half(bytes+68,8)==0x3A&&refuse_idle)return refused(16);
    if((packet[14]==0x2080E802&&half(bytes+68,4)==4&&refuse_adaptive)||(packet[14]==0xB0CC0301&&refuse_hold)||(packet[14]==0xB0CC0302&&refuse_release))return refused(16);
    if(lost_reads&&packet[14]==0x2080A801){--lost_reads;*nt=-1;return DC_OK;}
    const auto status=escape(gpu,bytes,size,fields,nt,error);if(difr)lost_reads=lose_reads_after_difr;return status;
}
static void refused_requests(){
    auto a=api();a.transport.escape=refusing_escape;
    {   // The driver refuses DIFR: the other controls and their Undo stay usable.
        Fake f;PowerSavingService s(a,f.gpu(),f.identity);s.read();CHECK(s.apply(request(s,PowerSavingFamily::idle_threshold,0,3000)).ok);
        const auto plan=s.preview({request(s,PowerSavingFamily::idle_threshold,0,4000),request(s,PowerSavingFamily::individual,0,1),request(s,PowerSavingFamily::difr,0,1)});
        PowerSavingReceipt receipt;refuse_difr=1;CHECK(plan.ok&&!s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&f.raw[0]==4000&&f.reasons[0]==1);
        CHECK(s.undo().ok&&f.raw[0]==3000&&f.reasons[0]==0&&s.verify(receipt,true).ok&&!s.state().recovery_pending);
        CHECK(s.undo().ok&&f.raw[0]==2000&&!s.has_owned_requests());
        s.read();const auto single=s.apply(request(s,PowerSavingFamily::difr,0,1));CHECK(!single.ok&&!single.may_have_changed&&!s.state().recovery_pending&&!s.has_owned_requests());
        CHECK(s.apply(request(s,PowerSavingFamily::idle_threshold,0,5000)).ok&&s.release_owned().ok);
        refuse_difr=0;s.read();CHECK(s.apply(request(s,PowerSavingFamily::difr,0,1)).ok&&f.other[9]==0x81&&s.release_owned().ok&&f.other[9]==0x80);
        refuse_idle=1;CHECK(!s.apply(request(s,PowerSavingFamily::idle_threshold,0,6000)).ok&&f.raw[0]==5000&&!s.state().recovery_pending);refuse_idle=0;
    }
    {   // The driver accepted DIFR and the reading failed: a later reading settles what is held.
        Fake f;PowerSavingService s(a,f.gpu(),f.identity);s.read();
        const auto plan=s.preview({request(s,PowerSavingFamily::idle_threshold,0,4000),request(s,PowerSavingFamily::difr,0,1)});PowerSavingReceipt receipt;
        lose_reads_after_difr=1000;CHECK(plan.ok&&!s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&s.state().recovery_pending&&f.other[9]==0x81);
        CHECK(!s.restore(receipt).ok&&f.other[9]==0x81);lose_reads_after_difr=lost_reads=0;
        CHECK(s.restore(receipt).ok&&f.raw[0]==2000&&f.other[9]==0x80&&s.verify(receipt,true).ok&&!s.has_owned_requests());
        s.read();lose_reads_after_difr=1000;CHECK(!s.apply(request(s,PowerSavingFamily::difr,0,1)).ok&&f.other[9]==0x81);lose_reads_after_difr=lost_reads=0;
        f.other[9]=0x80;auto sets=f.sets;CHECK(!s.recover().ok&&f.sets==sets); // no reading shows whose request this was
        f.other[9]=0x81;CHECK(s.recover().ok&&f.other[9]==0x80&&!s.has_owned_requests()&&!s.state().recovery_pending);
        s.read();CHECK(s.apply(request(s,PowerSavingFamily::difr,0,1)).ok);refuse_difr=1;sets=f.sets;CHECK(!s.apply(request(s,PowerSavingFamily::difr,0,0)).ok);
        refuse_difr=0;CHECK(!s.recover().ok&&f.sets==sets&&s.has_owned_requests()); // a counted release is never sent twice
    }
    {   // A refused adaptive request locks nothing, and leaves an older uncertain one as it was.
        Fake f;PowerSavingService s(a,f.gpu(),f.identity);s.read();refuse_adaptive=1;const auto refused=s.apply(request(s,PowerSavingFamily::adaptive,0,0));
        CHECK(!refused.ok&&!refused.may_have_changed&&!s.state().recovery_pending&&s.apply(request(s,PowerSavingFamily::idle_threshold,0,5000)).ok);refuse_adaptive=0;s.read();
        f.fail_set=true;CHECK(!s.apply(request(s,PowerSavingFamily::adaptive,0,0)).ok&&s.state().recovery_pending);f.fail_set=false;
        refuse_adaptive=1;CHECK(!s.apply(request(s,PowerSavingFamily::adaptive,0,1)).ok&&s.state().recovery_pending&&row(s,PowerSavingFamily::adaptive).uncertain);refuse_adaptive=0;
    }
    {   // The profiler object is freed when its hold is refused, and also when only the release is.
        Fake f;PowerSavingService s(a,f.gpu(),f.identity);s.read();refuse_hold=refuse_release=1;
        CHECK(!s.apply(request(s,PowerSavingFamily::gr_elpg,0,1)).ok&&f.handle==0&&!s.state().recovery_pending&&!s.has_owned_requests());refuse_hold=0;
        s.read();CHECK(s.apply(request(s,PowerSavingFamily::gr_elpg,0,1)).ok&&f.handle);CHECK(s.release_owned().ok&&f.handle==0&&!s.has_owned_requests());
        for(auto& reasons:f.reasons)reasons&=~1u; // the driver drops them with the object
        s.read();CHECK(s.apply(request(s,PowerSavingFamily::gr_elpg,0,1)).ok&&!s.apply(request(s,PowerSavingFamily::gr_elpg,0,0)).ok&&s.state().recovery_pending);
        CHECK(s.recover().ok&&f.handle==0&&!s.state().recovery_pending);refuse_release=0;
    }
    {   // No object exists after a refused allocation, so it can be tried again.
        Fake f;PowerSavingService s(a,f.gpu(),f.identity);s.read();refuse_allocation=1;const auto refused=s.apply(request(s,PowerSavingFamily::gr_elpg,0,1));
        CHECK(!refused.ok&&!refused.may_have_changed&&!s.has_owned_requests()&&!s.state().recovery_pending&&s.release_owned().ok);
        refuse_allocation=0;s.read();CHECK(s.apply(request(s,PowerSavingFamily::gr_elpg,0,1)).ok&&s.release_owned().ok&&f.handle==0);
    }
}
static void coupled_transactions(){
    for(uint32_t factor:{1000u,2000u}){CoupledFake f;f.factor=factor;PowerSavingService s(coupled_api(),f.gpu(),f.identity);s.read();
        CHECK(s.apply(request(s,PowerSavingFamily::adaptive,0,0)).ok);CHECK(s.apply(request(s,PowerSavingFamily::idle_threshold,0,5000)).ok);f.events.clear();
        auto plan=s.preview({request(s,PowerSavingFamily::idle_threshold,0,7000),request(s,PowerSavingFamily::adaptive,0,1)});PowerSavingReceipt receipt;const auto original=f.raw[0];bool before_effect=false;
        if(!plan.ok)std::fprintf(stderr,"Coupled preview factor=%u: %s\n",factor,plan.message.c_str());CHECK(plan.ok);
        const auto applied=s.apply_profile(plan,[&](const auto& r){receipt=r;if(f.events.empty()){CHECK(f.raw[0]==original);before_effect=true;}});
        if(!applied.ok)std::fprintf(stderr,"Coupled Apply factor=%u: %s\n",factor,applied.message.c_str());CHECK(applied.ok);
        CHECK(before_effect&&f.events==std::vector<std::string>({"adaptive","idle:0"})&&f.raw[0]==7u*factor&&f.second[0]==7u*factor/2u&&s.verify(plan).ok);
        f.events.clear();const auto restored=s.restore(receipt);if(!restored.ok)std::fprintf(stderr,"Coupled Undo factor=%u: %s\n",factor,restored.message.c_str());CHECK(restored.ok&&f.events==std::vector<std::string>({"adaptive","idle:0"})&&f.raw[0]==original&&f.second[0]==3u*factor&&s.verify(receipt,true).ok);
        CHECK(s.undo().ok&&f.raw[0]==2u*factor); // Prior standalone Undo survived the coupled transaction.
    }
    {CoupledFake f;PowerSavingService s(coupled_api(),f.gpu(),f.identity);s.read();CHECK(s.apply(request(s,PowerSavingFamily::adaptive,0,0)).ok&&s.apply(request(s,PowerSavingFamily::idle_threshold,0,5000)).ok);
        auto plan=s.preview({request(s,PowerSavingFamily::idle_threshold,0,1000),request(s,PowerSavingFamily::adaptive,0,1)});PowerSavingReceipt receipt;f.events.clear();
        CHECK(plan.ok&&s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&f.events==std::vector<std::string>({"adaptive"})); // Effect already satisfies selected idle; original still journaled.
        CHECK(s.restore(receipt).ok&&f.raw[0]==5000&&s.verify(receipt,true).ok);
    }
    {CoupledFake f;PowerSavingService s(coupled_api(),f.gpu(),f.identity);s.read();CHECK(s.apply(request(s,PowerSavingFamily::adaptive,0,0)).ok&&s.apply(request(s,PowerSavingFamily::idle_threshold,0,5000)).ok);
        auto plan=s.preview({request(s,PowerSavingFamily::adaptive,0,1),request(s,PowerSavingFamily::idle_threshold,0,5000)});PowerSavingReceipt receipt;f.events.clear();
        CHECK(plan.ok&&s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&f.events==std::vector<std::string>({"adaptive","idle:0"})); // Initial no-op needs reassertion after adaptive effect.
        CHECK(s.restore(receipt).ok&&f.raw[0]==5000);
    }
    for(bool idle_failure:{false,true}){CoupledFake f;PowerSavingService s(coupled_api(),f.gpu(),f.identity);s.read();CHECK(s.apply(request(s,PowerSavingFamily::adaptive,0,0)).ok&&s.apply(request(s,PowerSavingFamily::idle_threshold,0,5000)).ok);
        const auto plan=s.preview({request(s,PowerSavingFamily::adaptive,0,1),request(s,PowerSavingFamily::idle_threshold,0,7000)});PowerSavingReceipt receipt;f.fail_adaptive=!idle_failure;f.fail_idle=idle_failure;
        const auto result=s.apply_profile(plan,[&](const auto& r){receipt=r;});CHECK(!result.ok&&result.may_have_changed&&s.state().recovery_pending&&f.raw[0]==(idle_failure?7000u:1000u));
        f.fail_adaptive=f.fail_idle=false;CHECK(s.recover().ok&&f.raw[0]==5000&&!f.adaptive[0]&&s.verify(receipt,true).ok);
    }
    {CoupledFake f;PowerSavingService s(coupled_api(),f.gpu(),f.identity);s.read();CHECK(s.apply(request(s,PowerSavingFamily::adaptive,0,0)).ok&&s.apply(request(s,PowerSavingFamily::idle_threshold,0,5000)).ok);
        auto plan=s.preview({request(s,PowerSavingFamily::adaptive,0,1),request(s,PowerSavingFamily::idle_threshold,0,7000)});PowerSavingReceipt receipt;f.block_idle=true;
        CHECK(!s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&f.raw[0]==1000&&s.state().recovery_pending);f.block_idle=false;
        CHECK(s.recover().ok&&f.raw[0]==5000); // Only indirect threshold effect occurred, yet complete originals survive.
    }
    {CoupledFake f;PowerSavingService s(coupled_api(),f.gpu(),f.identity);s.read();CHECK(s.apply(request(s,PowerSavingFamily::adaptive,0,0)).ok&&s.apply(request(s,PowerSavingFamily::idle_threshold,0,5000)).ok);
        auto plan=s.preview({request(s,PowerSavingFamily::adaptive,0,1),request(s,PowerSavingFamily::idle_threshold,0,7000)});PowerSavingReceipt receipt;f.fail_idle_reads_on_effect=1;
        CHECK(s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&f.reset_count>0);f.fail_idle_reads_on_effect=0;f.raw[0]=9999;const auto sets=f.sets;
        CHECK(!s.restore(receipt).ok&&f.sets==sets&&f.raw[0]==9999); // An unrelated later raw value is never a new authorized baseline.
    }
    {CoupledFake f;PowerSavingService s(coupled_api(),f.gpu(),f.identity);s.read();CHECK(s.apply(request(s,PowerSavingFamily::adaptive,0,0)).ok&&s.apply(request(s,PowerSavingFamily::idle_threshold,0,5000)).ok);
        auto plan=s.preview({request(s,PowerSavingFamily::adaptive,0,1),request(s,PowerSavingFamily::idle_threshold,0,7000)});PowerSavingReceipt receipt;f.fail_idle_reads_on_effect=1000;
        CHECK(!s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&s.state().recovery_pending);f.fail_idle_reads=f.fail_idle_reads_on_effect=0;const auto sets=f.sets;
        CHECK(!s.recover().ok&&f.sets==sets);f.raw[0]=5000;CHECK(s.recover().ok&&f.raw[0]==5000); // Unobserved effect cannot authorize an arbitrary replacement.
    }
    {CoupledFake f;PowerSavingService s(coupled_api(),f.gpu(),f.identity);s.read();const auto plan=s.preview({request(s,PowerSavingFamily::idle_threshold,0,7000),request(s,PowerSavingFamily::adaptive,0,1)});
        CHECK(!plan.ok&&plan.message.find("known prior")!=std::string::npos&&f.sets==0);
    }
    for(auto family:{PowerSavingFamily::individual,PowerSavingFamily::difr})for(bool start_gr:{false,true}){
        Fake f;f.supported.fill(false);f.supported[family==PowerSavingFamily::difr?9:0]=true;PowerSavingService s(api(),f.gpu(),f.identity);s.read();
        CHECK(s.apply(request(s,start_gr?PowerSavingFamily::gr_elpg:family,0,1)).ok);PowerSavingReceipt receipt;
        const auto plan=s.preview({request(s,PowerSavingFamily::gr_elpg,0,start_gr?0u:1u),request(s,family,0,start_gr?1u:0u)});
        CHECK(plan.ok&&s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&s.verify(plan).ok);
        CHECK(row(s,PowerSavingFamily::gr_elpg).value==(start_gr?0u:1u)&&row(s,family).value==(start_gr?1u:0u));
        CHECK(s.restore(receipt).ok&&s.verify(receipt,true).ok&&row(s,PowerSavingFamily::gr_elpg).value==(start_gr?1u:0u)&&row(s,family).value==(start_gr?0u:1u));
        CHECK(s.undo().ok&&!s.has_owned_requests());
    }
    for(auto family:{PowerSavingFamily::individual,PowerSavingFamily::difr}){Fake f;auto a=api();a.transport.escape=[](dc_gpu* gpu,uint8_t* bytes,size_t size,const dc_escape_fields* fields,int32_t* nt,dc_error* error)->dc_status{
            const auto* packet=reinterpret_cast<uint32_t*>(bytes);const bool acquire=(packet[14]==0x2080E802&&half(bytes+68,8)==0x37&&packet[20]==0)||(packet[14]==0x20802801&&packet[17]==1);
            const auto status=escape(gpu,bytes,size,fields,nt,error);if(acquire)*nt=-1;return status;};
        PowerSavingService s(a,f.gpu(),f.identity);s.read();CHECK(s.apply(request(s,PowerSavingFamily::gr_elpg,0,1)).ok);
        const auto plan=s.preview({request(s,PowerSavingFamily::gr_elpg,0,0),request(s,family,0,1)});PowerSavingReceipt receipt;CHECK(plan.ok&&!s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&f.handle==0&&s.state().recovery_pending);
        if(family==PowerSavingFamily::individual)CHECK(s.recover().ok&&s.verify(receipt,true).ok&&f.handle&&f.reasons[0]==1);
        else{const auto sets=f.sets,frees=f.frees;CHECK(!s.recover().ok&&f.sets==sets&&f.frees==frees&&f.handle==0);} // Uncertain shared DIFR count is never guessed or decremented.
    }
    {Fake f;static int count_writes=0;count_writes=0;auto a=api();a.transport.escape=[](dc_gpu* gpu,uint8_t* bytes,size_t size,const dc_escape_fields* fields,int32_t* nt,dc_error* error)->dc_status{
            const auto command=reinterpret_cast<uint32_t*>(bytes)[14];if(command==0x2080E802&&half(bytes+68,8)==0x37)++count_writes;
            const auto status=escape(gpu,bytes,size,fields,nt,error);if(command==0xB0CC0302)power_saving_test::f(gpu).reasons[0]|=1;return status;};
        PowerSavingService s(a,f.gpu(),f.identity);s.read();CHECK(s.apply(request(s,PowerSavingFamily::gr_elpg,0,1)).ok);
        const auto plan=s.preview({request(s,PowerSavingFamily::gr_elpg,0,0),request(s,PowerSavingFamily::individual,0,1)});PowerSavingReceipt receipt;
        CHECK(plan.ok&&!s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&count_writes==0);CHECK(s.recover().ok&&count_writes==0);
        CHECK(s.release_owned().ok&&f.reasons[0]==1&&count_writes==0); // Masked foreign count survives; failed GR release proof cannot authorize a count acquisition.
    }
}
static void catalog_transactions(){
    // A request put back in its own panel is already undone; the rest of the profile still can be.
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read();const auto plan=s.preview({request(s,PowerSavingFamily::individual,0,1),request(s,PowerSavingFamily::idle_threshold,0,6000)});
        PowerSavingReceipt receipt;CHECK(s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok);CHECK(s.apply(request(s,PowerSavingFamily::individual,0,0)).ok&&f.reasons[0]==0);
        CHECK(s.restore(receipt).ok&&s.verify(receipt,true).ok&&f.reasons[0]==0&&f.raw[0]==2000&&!s.has_owned_requests());}
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read();const auto plan=s.preview({request(s,PowerSavingFamily::idle_threshold,0,6000)});PowerSavingReceipt receipt;
        CHECK(s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&s.apply(request(s,PowerSavingFamily::idle_threshold,0,7000)).ok);const auto sets=f.sets;CHECK(!s.restore(receipt).ok&&f.sets==sets&&f.raw[0]==7000);
        CHECK(s.restore_initial({PowerSavingFamily::idle_threshold,0}).ok&&f.raw[0]==2000);CHECK(s.verify(receipt,true).ok&&s.restore(receipt).ok&&f.raw[0]==2000);}
    // An edit its own panel undid leaves what the profile wrote, which the profile's Undo can still put back.
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read();const auto plan=s.preview({request(s,PowerSavingFamily::idle_threshold,0,6000)});PowerSavingReceipt receipt;
        CHECK(s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&s.apply(request(s,PowerSavingFamily::idle_threshold,0,7000)).ok);
        CHECK(s.undo().ok&&f.raw[0]==6000);CHECK(s.verify(receipt).ok&&s.restore(receipt).ok&&f.raw[0]==2000);}
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read();CHECK(s.apply(request(s,PowerSavingFamily::idle_threshold,12,8000)).ok);
        const auto plan=s.preview({request(s,PowerSavingFamily::individual,0,1),request(s,PowerSavingFamily::idle_threshold,0,6000),request(s,PowerSavingFamily::idle_threshold,4,2000)});CHECK(plan.ok&&f.sets==1);
        PowerSavingReceipt receipt;int journals=0;CHECK(s.apply_profile(plan,[&](const auto& r){receipt=r;++journals;CHECK(f.sets==journals);}).ok);CHECK(journals==2&&s.verify(plan).ok&&s.verify(receipt).ok);
        f.raw[4]=3333;CHECK(!s.verify(plan).ok&&s.verify(receipt).ok);CHECK(s.restore(receipt).ok&&s.verify(receipt,true).ok&&f.raw[0]==2000&&f.raw[4]==3333&&f.reasons[0]==0&&f.other[0]==0x80);
        CHECK(s.undo().ok&&f.raw[12]==2000);CHECK(f.lock_depth==0);
        const auto noop=s.preview({request(s,PowerSavingFamily::idle_threshold,0,2000)});const auto sets=f.sets;CHECK(noop.ok&&s.apply_profile(noop,[&](const auto&){CHECK(false);}).ok&&f.sets==sets);
        f.raw[0]=4000;CHECK(!s.apply_profile(noop,{}).ok&&f.sets==sets&&row(s,PowerSavingFamily::idle_threshold).value==4000&&!row(s,PowerSavingFamily::idle_threshold).stale);
    }
    {Fake f;f.supported[12]=false;PowerSavingService s(api(),f.gpu(),f.identity);s.read();CHECK(!s.preview({request(s,PowerSavingFamily::individual,0,1),request(s,PowerSavingFamily::individual,12,1)}).ok&&f.sets==0);
        CHECK(s.preview({request(s,PowerSavingFamily::individual,4,1)}).ok);CHECK(!s.preview({request(s,PowerSavingFamily::adaptive,0,0)}).ok);
        CHECK(s.apply(request(s,PowerSavingFamily::adaptive,0,0)).ok);const auto sets=f.sets;
        CHECK(s.preview({request(s,PowerSavingFamily::adaptive,0,1),request(s,PowerSavingFamily::idle_threshold,0,6000)}).ok&&f.sets==sets);
        CHECK(!s.preview({request(s,PowerSavingFamily::gr_elpg,0,1),request(s,PowerSavingFamily::individual,0,1)}).ok&&f.allocations==0&&f.sets==sets);
        CHECK(!s.preview({request(s,PowerSavingFamily::gr_elpg,0,1),request(s,PowerSavingFamily::difr,0,1)}).ok&&f.allocations==0);
        auto plan=s.preview({request(s,PowerSavingFamily::adaptive,0,1)});PowerSavingReceipt receipt;CHECK(plan.ok&&s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&s.verify(plan).ok&&s.restore(receipt).ok&&!f.adaptive[0]);
    }
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read(2);const auto plan=s.preview({request(s,PowerSavingFamily::individual,4,1)});CHECK(plan.ok);
        Fake other;PowerSavingService foreign(api(),other.gpu(),other.identity);CHECK(!foreign.apply_profile(plan,{}).ok&&other.sets==0);
        f.fail_gets=1;CHECK(s.preview({request(s,PowerSavingFamily::individual,4,1)}).ok&&f.reset_count>0);f.fail_gets=1000;CHECK(!s.preview({request(s,PowerSavingFamily::individual,4,1)}).ok&&row(s,PowerSavingFamily::individual,4).stale);
        f.fail_gets=0;s.read(2);f.foreign_read=true;CHECK(!s.apply_profile(plan,{}).ok&&f.sets==0&&row(s,PowerSavingFamily::individual,4).availability==VoltagePolicyAvailability::invalid);
    }
    {Fake f;auto a=api();a.transport.escape=[](dc_gpu* gpu,uint8_t* bytes,size_t size,const dc_escape_fields* fields,int32_t* nt,dc_error* error)->dc_status{
            if(reinterpret_cast<uint32_t*>(bytes)[14]==0x2080E802&&power_saving_test::f(gpu).sets==1)power_saving_test::f(gpu).fail_set=true;return escape(gpu,bytes,size,fields,nt,error);};
        PowerSavingService s(a,f.gpu(),f.identity);s.read();const auto plan=s.preview({request(s,PowerSavingFamily::individual,0,1),request(s,PowerSavingFamily::idle_threshold,0,6000),request(s,PowerSavingFamily::individual,4,1)});PowerSavingReceipt receipt;
        const auto result=s.apply_profile(plan,[&](const auto& r){receipt=r;});CHECK(!result.ok&&result.may_have_changed&&f.sets==2&&f.reasons[0]==1&&f.raw[0]==6000&&f.reasons[4]==0&&s.state().recovery_pending);
        CHECK(!s.preview({request(s,PowerSavingFamily::individual,4,1)}).ok);f.fail_set=false;CHECK(s.restore(receipt).ok&&s.verify(receipt,true).ok&&f.raw[0]==2000&&f.reasons[0]==0);
    }
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read();auto plan=s.preview({request(s,PowerSavingFamily::difr,0,1)});PowerSavingReceipt receipt;f.fail_set=true;
        CHECK(!s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok);const auto sets=f.sets;f.fail_set=false;CHECK(!s.restore(receipt).ok&&f.sets==sets&&s.state().recovery_pending);CHECK(!s.release_owned().ok&&f.sets==sets);
    }
    {Fake f;auto a=api();a.transport.escape=[](dc_gpu* gpu,uint8_t* bytes,size_t size,const dc_escape_fields* fields,int32_t* nt,dc_error* error)->dc_status{
            if(reinterpret_cast<uint32_t*>(bytes)[14]==0xB0CC0301){error->kind=DC_ERR_UNSUPPORTED;return DC_E_UNAVAILABLE;}return escape(gpu,bytes,size,fields,nt,error);};
        PowerSavingService s(a,f.gpu(),f.identity);s.read(1);const auto plan=s.preview({request(s,PowerSavingFamily::gr_elpg,0,1)});PowerSavingReceipt receipt;bool allocation_journal=false;
        const auto result=s.apply_profile(plan,[&](const auto& r){receipt=r;if(f.allocations==0)allocation_journal=true;});CHECK(!result.ok&&result.may_have_changed&&allocation_journal&&f.allocations==1&&f.sets==0&&s.has_owned_requests());
        CHECK(!f.profiler_request);const auto restored=s.restore(receipt);
        if(!restored.ok)std::fprintf(stderr,"Confirmed orphan restore: %s\n",restored.message.c_str());
        CHECK(restored.ok&&f.handle==0&&f.frees==1&&f.sets==0&&!s.has_owned_requests()&&s.verify(receipt,true).ok);
    }
    {Fake f;auto a=api();a.transport.escape=[](dc_gpu* gpu,uint8_t* bytes,size_t size,const dc_escape_fields* fields,int32_t* nt,dc_error* error)->dc_status{
            const bool allocate=reinterpret_cast<uint32_t*>(bytes)[4]==0x0500002A;const auto status=escape(gpu,bytes,size,fields,nt,error);if(allocate)*nt=-1;return status;};
        PowerSavingService s(a,f.gpu(),f.identity);s.read(1);const auto plan=s.preview({request(s,PowerSavingFamily::gr_elpg,0,1)});PowerSavingReceipt receipt;CHECK(!s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&f.allocations==1&&s.state().recovery_pending);
        CHECK(!s.restore(receipt).ok&&!s.release_owned().ok&&f.frees==0); // Unknown allocation cannot authorize FREE.
    }
    {Fake f;auto a=api();a.transport.escape=[](dc_gpu* gpu,uint8_t* bytes,size_t size,const dc_escape_fields* fields,int32_t* nt,dc_error* error)->dc_status{
            const bool free=reinterpret_cast<uint32_t*>(bytes)[4]==0x0500000C;const auto status=escape(gpu,bytes,size,fields,nt,error);if(free)*nt=-1;return status;};
        PowerSavingService s(a,f.gpu(),f.identity);s.read(1);const auto plan=s.preview({request(s,PowerSavingFamily::gr_elpg,0,1)});PowerSavingReceipt receipt;CHECK(s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok);
        CHECK(!s.restore(receipt).ok&&f.frees==1&&s.state().recovery_pending);const auto sets=f.sets;CHECK(!s.restore(receipt).ok&&f.frees==1&&f.sets==sets); // An uncertain FREE is never repeated.
    }
    for(int variant=0;variant<3;++variant){Fake f;static int malformed_allocation=0;malformed_allocation=variant;auto a=api();a.transport.escape=[](dc_gpu* gpu,uint8_t* bytes,size_t size,const dc_escape_fields* fields,int32_t* nt,dc_error* error)->dc_status{
            auto* packet=reinterpret_cast<uint32_t*>(bytes);const bool allocate=packet[4]==0x0500002A;const auto status=escape(gpu,bytes,size,fields,nt,error);
            if(allocate){if(malformed_allocation==0)packet[6]^=1;else if(malformed_allocation==1)packet[-1]^=1;else power_saving_test::f(gpu).foreign_read=true;}return status;};
        PowerSavingService s(a,f.gpu(),f.identity);s.read(1);const auto plan=s.preview({request(s,PowerSavingFamily::gr_elpg,0,1)});PowerSavingReceipt receipt;
        CHECK(!s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&f.allocations==1&&f.handle&&f.sets==0&&s.state().recovery_pending&&s.has_owned_requests());
        CHECK(!s.restore(receipt).ok&&!s.release_owned().ok&&f.frees==0&&f.sets==0); // Guard/envelope/target failure never authorizes candidate adoption or FREE.
    }
    {Fake f;auto a=api();a.transport.escape=[](dc_gpu* gpu,uint8_t* bytes,size_t size,const dc_escape_fields* fields,int32_t* nt,dc_error* error)->dc_status{
            auto* packet=reinterpret_cast<uint32_t*>(bytes);const bool free=packet[4]==0x0500000C;const auto status=escape(gpu,bytes,size,fields,nt,error);if(free)packet[6]^=1;return status;};
        PowerSavingService s(a,f.gpu(),f.identity);s.read(1);const auto plan=s.preview({request(s,PowerSavingFamily::gr_elpg,0,1)});PowerSavingReceipt receipt;CHECK(s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok);
        CHECK(!s.restore(receipt).ok&&f.handle==0&&f.frees==1&&s.state().recovery_pending&&s.has_owned_requests());const auto sets=f.sets;
        CHECK(!s.restore(receipt).ok&&!s.release_owned().ok&&f.frees==1&&f.sets==sets); // Malformed accepted deletion retains unresolved lifecycle, never retries a numeric handle.
    }
    for(const auto family:{PowerSavingFamily::individual,PowerSavingFamily::gr_elpg}){
        Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read();const auto plan=s.preview({request(s,family,0,1)});PowerSavingReceipt receipt;CHECK(s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok);
        CHECK(s.apply(request(s,family,0,0)).ok&&s.apply(request(s,family,0,1)).ok);const auto sets=f.sets,frees=f.frees;
        CHECK(!s.restore(receipt).ok&&!s.verify(plan).ok&&f.sets==sets&&f.frees==frees);
        const auto replacement=s.preview({request(s,family,0,0)});PowerSavingReceipt replacement_receipt;CHECK(s.apply_profile(replacement,[&](const auto& r){replacement_receipt=r;}).ok&&s.restore(replacement_receipt).ok);
        const auto after_sets=f.sets,after_frees=f.frees;CHECK(!s.restore(receipt).ok&&f.sets==after_sets&&f.frees==after_frees);CHECK(s.release_owned().ok);
    }
    for(const auto family:{PowerSavingFamily::individual,PowerSavingFamily::gr_elpg}){
        Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read();CHECK(s.apply(request(s,PowerSavingFamily::idle_threshold,12,8000)).ok);PowerSavingReceipt first,second;
        auto plan=s.preview({request(s,family,0,1)});CHECK(s.apply_profile(plan,[&](const auto& r){first=r;}).ok);plan=s.preview({request(s,family,0,0)});CHECK(s.apply_profile(plan,[&](const auto& r){second=r;}).ok);
        CHECK(s.restore(second).ok&&s.verify(first).ok&&s.restore(first).ok&&s.undo().ok&&f.raw[12]==2000&&!s.has_owned_requests());
    }
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read(2);const auto plan=s.preview({request(s,PowerSavingFamily::individual,0,1)});PowerSavingReceipt receipt;
        CHECK(!s.apply_profile(plan,[&](const auto& r){receipt=r;throw std::runtime_error("journal failed");}).ok&&f.sets==0&&!s.state().recovery_pending);CHECK(!s.restore(receipt).ok);
    }
    {Fake f;auto a=api();a.transport.escape=[](dc_gpu* gpu,uint8_t* bytes,size_t size,const dc_escape_fields* fields,int32_t* nt,dc_error* error)->dc_status{
            const bool set=reinterpret_cast<uint32_t*>(bytes)[14]==0x2080E802;const auto status=escape(gpu,bytes,size,fields,nt,error);if(set&&power_saving_test::f(gpu).sets==1)throw std::runtime_error("accepted then raised");return status;};
        PowerSavingService s(a,f.gpu(),f.identity);s.read(2);const auto plan=s.preview({request(s,PowerSavingFamily::individual,0,1)});PowerSavingReceipt receipt;CHECK(!s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&s.state().recovery_pending&&f.sets==1);CHECK(s.restore(receipt).ok&&f.reasons[0]==0&&f.sets==2);
    }
    {Fake f;auto a=api();a.transport.escape=[](dc_gpu* gpu,uint8_t* bytes,size_t size,const dc_escape_fields* fields,int32_t* nt,dc_error* error)->dc_status{
            const bool set=reinterpret_cast<uint32_t*>(bytes)[14]==0x2080E802;const auto status=escape(gpu,bytes,size,fields,nt,error);if(set&&power_saving_test::f(gpu).sets==3)power_saving_test::f(gpu).raw[0]=7777;return status;};
        PowerSavingService s(a,f.gpu(),f.identity);s.read(4);const auto plan=s.preview({request(s,PowerSavingFamily::idle_threshold,0,6000),request(s,PowerSavingFamily::idle_threshold,4,7000)});PowerSavingReceipt receipt;CHECK(s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok);
        CHECK(!s.restore(receipt).ok&&f.sets==3&&f.raw[0]==7777&&f.raw[4]==2000);CHECK(!s.restore(receipt).ok&&f.sets==3); // Per-step conflict never authorizes a new selected value.
    }
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read();auto plan=s.preview({request(s,PowerSavingFamily::individual,0,1),request(s,PowerSavingFamily::idle_threshold,0,6000)});PowerSavingReceipt receipt;CHECK(s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok);CHECK(s.release_owned().ok&&f.raw[0]==6000&&f.reasons[0]==0);}
    {Fake f;static bool fail_restore_read=false;static int support_reads=0;auto a=api();a.transport.escape=[](dc_gpu* gpu,uint8_t* bytes,size_t size,const dc_escape_fields* fields,int32_t* nt,dc_error* error)->dc_status{
            if(fail_restore_read&&reinterpret_cast<uint32_t*>(bytes)[14]==0x2080A801&&half(bytes+68,4)==4&&half(bytes+68,6)==0&&half(bytes+68,8)==9&&++support_reads>=3){*nt=-1;return DC_OK;}return escape(gpu,bytes,size,fields,nt,error);};
        PowerSavingService s(a,f.gpu(),f.identity);s.read(8);CHECK(s.apply(request(s,PowerSavingFamily::adaptive,0,0)).ok);const auto plan=s.preview({request(s,PowerSavingFamily::adaptive,0,1)});PowerSavingReceipt receipt;f.fail_set=true;
        CHECK(!s.apply_profile(plan,[&](const auto& r){receipt=r;}).ok&&s.state().recovery_pending&&f.adaptive[0]);f.fail_set=false;fail_restore_read=true;support_reads=0;
        CHECK(!s.restore(receipt).ok&&s.state().recovery_pending&&f.sets==2&&f.adaptive[0]);fail_restore_read=false;
        CHECK(s.restore(receipt).ok&&f.sets==3&&!f.adaptive[0]&&s.verify(receipt,true).ok); // Cached prior intent cannot prove an uncertain SET undone.
    }
}
static void standalone_history(){
 {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);unsigned captures=0;s.set_history_callback([&]{++captures;CHECK(f.sets==0&&!s.state().recovery_pending);});s.read(4);
  CHECK(s.apply(request(s,PowerSavingFamily::idle_threshold,0,2000)).ok&&captures==0);CHECK(!s.apply(request(s,PowerSavingFamily::idle_threshold,0,0)).ok&&captures==0);
  CHECK(s.apply(request(s,PowerSavingFamily::idle_threshold,0,6000)).ok&&captures==1&&f.raw[0]==6000);
  s.set_history_callback([&]{++captures;CHECK(f.sets==1&&f.raw[0]==6000);});CHECK(s.restore_initial({PowerSavingFamily::idle_threshold,0}).ok&&captures==2&&f.raw[0]==2000);
  const auto writes=f.sets;
  s.set_history_callback([&]{++captures;throw std::runtime_error("History storage failed");});CHECK(!s.apply(request(s,PowerSavingFamily::idle_threshold,0,7000)).ok&&captures==3&&f.sets==writes&&!s.state().recovery_pending);
  CHECK(s.undo().ok&&captures==3&&f.raw[0]==6000);
 }
 {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read(1);unsigned captures=0;s.set_history_callback([&]{++captures;CHECK(f.allocations==0&&f.handle==0&&!s.has_owned_requests());throw std::runtime_error("Required snapshot failed");});
  CHECK(!s.apply(request(s,PowerSavingFamily::gr_elpg,0,1)).ok&&captures==1&&f.allocations==0&&f.sets==0&&!s.has_owned_requests()&&!s.state().recovery_pending);
  s.set_history_callback([&]{++captures;CHECK(f.allocations==0&&f.sets==0&&!s.has_owned_requests());});CHECK(s.apply(request(s,PowerSavingFamily::gr_elpg,0,1)).ok&&captures==2&&f.allocations==1);
  CHECK(s.apply(request(s,PowerSavingFamily::gr_elpg,0,1)).ok&&captures==2);CHECK(s.release_owned().ok&&captures==2&&!s.has_owned_requests());
 }
}
int main(){
    standalone_history();
    coupled_transactions();refused_requests();
    catalog_transactions();
    {Fake f;f.supported[12]=false;PowerSavingService s(api(),f.gpu(),f.identity);s.read();auto python=python_lowpower(f,"individual","disabled",4);const auto description=describe_power_saving_profile(python);CHECK(description.targets==std::vector<std::string>{"saving:1:4"});auto requests=stage_power_saving_profile(python,s.state());CHECK(requests.size()==1&&requests[0].key.index==4&&requests[0].value==1&&requests[0].expected==0&&f.sets==0&&f.allocations==0);CHECK(select_power_saving_profile(python,{"saving:1:4"})==python);
        auto wrong=python;wrong["lowpower_requests"]["identity"]["architecture"]=8;profile_rejects([&]{stage_power_saving_profile(wrong,s.state());});wrong=python;wrong["lowpower_requests"]["index"]=3;profile_rejects([&]{describe_power_saving_profile(wrong);});wrong=python;wrong["lowpower_requests"]["mode"]="enabled";profile_rejects([&]{describe_power_saving_profile(wrong);});wrong=python;wrong["incomplete"].push_back("failed");profile_rejects([&]{split_saving_profile(wrong);});
        auto native=capture_power_saving_profile(s.state(),{{PowerSavingFamily::gr_elpg,0},{PowerSavingFamily::individual,4}});CHECK(describe_power_saving_profile(native).targets.size()==2);auto subset=select_power_saving_profile(native,{"saving:1:4"});CHECK(subset["requests"].size()==1&&stage_power_saving_profile(subset,s.state()).size()==1);native["requests"][0]["value"]=-1;profile_rejects([&]{select_power_saving_profile(native,{"saving:1:4"});});
        auto clock=python_lowpower(f,"elcg","disabled");ProfileJson combined={{"schema",2},{"scope","combined"},{"saved_at","today"},{"saved_ts",2},{"components",ProfileJson::array({{{"name","saving"},{"state",python}},{{"name","clock"},{"state",clock}}})}};auto split=split_saving_profile(combined);CHECK(split.power_saving.size()==1&&split.clock_gating.size()==1);profile_rejects([&]{stage_power_saving_profile(combined,s.state());});combined["components"][1]["state"]["lowpower_requests"]["mode"]="invalid";profile_rejects([&]{split_saving_profile(combined);});combined["components"][1]["state"]=python;profile_rejects([&]{split_saving_profile(combined);});
        auto released=python;released["lowpower_requests"]["mode"]="released";auto aggregate=s.state();for(auto& r:aggregate.rows)if(r.key==PowerSavingKey{PowerSavingFamily::individual,4})r.aggregate_enabled=false;const auto release_requests=stage_power_saving_profile(released,aggregate);CHECK(release_requests[0].value==0&&release_requests[0].expected==0);
        auto stale=s.state();for(auto& r:stale.rows)if(r.key==PowerSavingKey{PowerSavingFamily::individual,4})r.stale=true;profile_rejects([&]{stage_power_saving_profile(python,stale);});CHECK(f.sets==0&&f.allocations==0);
    }
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read();CHECK(f.sets==0&&f.allocations==0);CHECK(row(s,PowerSavingFamily::idle_threshold).writable);CHECK(row(s,PowerSavingFamily::idle_threshold).scale==1000);CHECK(!row(s,PowerSavingFamily::adaptive).value&&!row(s,PowerSavingFamily::adaptive).initial);CHECK(row(s,PowerSavingFamily::adaptive,4).label=="Adaptive power: NVDEC"&&row(s,PowerSavingFamily::individual,4).label=="Individual power gating: Memory subsystem (MS)");
        CHECK(s.apply(request(s,PowerSavingFamily::individual,0,1)).ok);CHECK(f.reasons[0]==1&&f.other[0]==0x80&&s.has_owned_requests());CHECK(s.undo().ok&&f.reasons[0]==0&&!s.has_owned_requests());CHECK(f.lock_depth==0);
        CHECK(s.apply(request(s,PowerSavingFamily::idle_threshold,0,4000)).ok);CHECK(f.raw[0]==4000&&f.second[0]==3000);CHECK(s.undo().ok&&f.raw[0]==2000);CHECK(s.apply(request(s,PowerSavingFamily::idle_threshold,0,5000)).ok);CHECK(s.restore_initial({PowerSavingFamily::idle_threshold,0}).ok&&f.raw[0]==2000);}
    {Fake f;f.native_arch=0x170;f.implementation=4;f.supported[12]=false;PowerSavingService s(api(),f.gpu(),f.identity);s.read();CHECK(row(s,PowerSavingFamily::individual,4).writable);CHECK(!row(s,PowerSavingFamily::individual,12).writable);CHECK(!row(s,PowerSavingFamily::idle_threshold).writable&&!row(s,PowerSavingFamily::idle_threshold).stale&&row(s,PowerSavingFamily::idle_threshold).availability==VoltagePolicyAvailability::unsupported);CHECK(!row(s,PowerSavingFamily::adaptive).stale&&row(s,PowerSavingFamily::adaptive).availability==VoltagePolicyAvailability::unsupported);CHECK(row(s,PowerSavingFamily::individual,4).label=="Individual power gating: Memory subsystem (MS)");CHECK(row(s,PowerSavingFamily::difr).writable);CHECK(s.apply(request(s,PowerSavingFamily::individual,4,1)).ok);CHECK(s.release_owned().ok);}
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);f.fail_gets=1;s.read(2);CHECK(row(s,PowerSavingFamily::individual).writable&&f.reset_count==1);f.fail_gets=1000;s.read(2);CHECK(row(s,PowerSavingFamily::individual).stale&&!row(s,PowerSavingFamily::individual).writable);f.fail_gets=0;s.read(2);CHECK(!row(s,PowerSavingFamily::individual).stale);const int resets=f.reset_count;f.malformed=true;s.read(2);CHECK(f.reset_count==resets);}
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read(2);f.fail_set=true;CHECK(!s.apply(request(s,PowerSavingFamily::individual,0,1)).ok);CHECK(s.state().recovery_pending&&row(s,PowerSavingFamily::individual).owned);const int writes=f.sets;CHECK(!s.apply(request(s,PowerSavingFamily::individual,0,1)).ok&&f.sets==writes);f.fail_set=false;CHECK(s.recover().ok&&f.reasons[0]==0);}
    // An earlier finished release does not count against a new acquire whose completion was lost.
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read(2);CHECK(s.apply(request(s,PowerSavingFamily::individual,0,1)).ok);CHECK(s.apply(request(s,PowerSavingFamily::individual,0,0)).ok);f.fail_set=true;CHECK(!s.apply(request(s,PowerSavingFamily::individual,0,1)).ok&&f.reasons[0]==1);f.fail_set=false;CHECK(s.recover().ok&&f.reasons[0]==0&&!s.has_owned_requests()&&!s.state().recovery_pending);}
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read(2);CHECK(s.apply(request(s,PowerSavingFamily::individual,0,1)).ok);f.fail_set=true;CHECK(!s.apply(request(s,PowerSavingFamily::individual,0,0)).ok);const int writes=f.sets;f.fail_set=false;CHECK(s.recover().ok&&f.sets==writes);}
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read(16);CHECK(s.apply(request(s,PowerSavingFamily::difr,0,1)).ok);CHECK(f.other[9]==0x81);CHECK(s.apply(request(s,PowerSavingFamily::difr,0,0)).ok&&f.other[9]==0x80);f.fail_set=true;CHECK(!s.apply(request(s,PowerSavingFamily::difr,0,1)).ok);const int writes=f.sets;CHECK(!s.recover().ok&&f.sets==writes);CHECK(!s.release_owned().ok&&f.sets==writes);}
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read(1);CHECK(s.apply(request(s,PowerSavingFamily::gr_elpg,0,1)).ok);CHECK(f.allocations==1&&f.handle&&s.has_owned_requests());CHECK(s.release_owned().ok);CHECK(f.handle==0&&f.frees==1&&!s.has_owned_requests());}
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read(8);CHECK(s.apply(request(s,PowerSavingFamily::adaptive,0,0)).ok);CHECK(!row(s,PowerSavingFamily::adaptive).initial&&!s.state().undo_available);CHECK(s.apply(request(s,PowerSavingFamily::adaptive,0,1)).ok&&s.state().undo_available);CHECK(s.undo().ok&&!f.adaptive[0]);}
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read(4);f.fail_set=true;CHECK(!s.apply(request(s,PowerSavingFamily::idle_threshold,0,6000)).ok);f.fail_set=false;CHECK(s.recover().ok&&f.raw[0]==2000);CHECK(s.apply(request(s,PowerSavingFamily::idle_threshold,0,7000)).ok);f.raw[0]=9000;const int writes=f.sets;CHECK(!s.undo().ok&&f.sets==writes);}
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read(4);f.skip_raw=true;s.read(4);CHECK(row(s,PowerSavingFamily::idle_threshold).stale);}
    {Fake f;f.identity.uuid[0]=0;PowerSavingService s(api(),f.gpu(),f.identity);s.read(2);CHECK(s.apply(request(s,PowerSavingFamily::individual,0,1)).ok);std::strcpy(f.identity.uuid,"GPU-appeared");const int writes=f.sets;CHECK(!s.apply(request(s,PowerSavingFamily::individual,0,0)).ok&&f.sets==writes);}
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read(2);f.no_dispatch=true;CHECK(!s.apply(request(s,PowerSavingFamily::individual,0,1)).ok&&!s.state().recovery_pending);CHECK(f.sets==0);}
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read();const std::vector<PowerSavingKey> keys{{PowerSavingFamily::individual,0},{PowerSavingFamily::idle_threshold,0}};auto document=capture_power_saving_profile(s.state(),keys);auto requests=stage_power_saving_profile(document,s.state());CHECK(requests.size()==2&&f.sets==0);f.implementation=5;s.read();bool refused=false;try{stage_power_saving_profile(document,s.state());}catch(...){refused=true;}CHECK(refused);}
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read(4);f.fail_set=true;CHECK(!s.apply(request(s,PowerSavingFamily::idle_threshold,0,6000)).ok);CHECK(s.state().recovery_pending&&!s.has_owned_requests());const int writes=f.sets;CHECK(s.release_owned().ok&&f.sets==writes&&f.raw[0]==6000);}
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read(8);f.fail_set=true;CHECK(!s.apply(request(s,PowerSavingFamily::adaptive,0,0)).ok);CHECK(s.state().recovery_pending&&!s.has_owned_requests());const int writes=f.sets;CHECK(s.release_owned().ok&&f.sets==writes&&!f.adaptive[0]);}
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read(8);CHECK(s.apply(request(s,PowerSavingFamily::adaptive,0,0)).ok);f.implementation=5;s.read(8);CHECK(!row(s,PowerSavingFamily::adaptive).value&&!row(s,PowerSavingFamily::adaptive).initial);}
    {Fake f;f.factor=2000;f.raw[0]=3;f.second[0]=3000000;PowerSavingService s(api(),f.gpu(),f.identity);s.read(4);CHECK(row(s,PowerSavingFamily::idle_threshold).writable&&!row(s,PowerSavingFamily::idle_threshold).initial);CHECK(s.apply(request(s,PowerSavingFamily::idle_threshold,0,1000)).ok);CHECK(!row(s,PowerSavingFamily::idle_threshold).initial&&!s.state().undo_available);CHECK(!s.restore_initial({PowerSavingFamily::idle_threshold,0}).ok);}
    {Fake f;PowerSavingService s(api(),f.gpu(),f.identity);s.read(2);CHECK(s.apply(request(s,PowerSavingFamily::individual,0,1)).ok);f.fail_set=true;CHECK(!s.apply(request(s,PowerSavingFamily::individual,4,1)).ok);f.fail_set=false;CHECK(s.release_owned().ok&&!s.has_owned_requests()&&f.reasons[0]==0&&f.reasons[4]==0);}
    {   // Readback detail for the released panels comes from the same read: every GR controller's
        // support and predicate, the controllers this instance's hold changed, and DIFR's two support readbacks.
        Fake f;f.supported[3]=false;PowerSavingService s(api(),f.gpu(),f.identity);s.read();const auto sets=f.sets;
        const auto& gr=row(s,PowerSavingFamily::gr_elpg);
        CHECK(gr.controllers.size()==22&&gr.controllers[3].index==3&&gr.controllers[3].available&&!gr.controllers[3].supported&&gr.controllers[0].supported&&gr.controllers[0].enabled&&gr.observed.empty());
        CHECK(row(s,PowerSavingFamily::difr).request_support==true&&row(s,PowerSavingFamily::difr).control_present==true&&f.sets==sets);
        CHECK(s.apply(request(s,PowerSavingFamily::gr_elpg,0,1)).ok);
        const auto& held=row(s,PowerSavingFamily::gr_elpg).observed;
        CHECK(held.size()==21&&std::find(held.begin(),held.end(),3u)==held.end()&&held.front()==0);
        CHECK(s.apply(request(s,PowerSavingFamily::gr_elpg,0,0)).ok&&row(s,PowerSavingFamily::gr_elpg).observed.empty());
        f.difr_supported=false;s.read(16);
        CHECK(row(s,PowerSavingFamily::difr).request_support==false&&row(s,PowerSavingFamily::difr).control_present==true&&!row(s,PowerSavingFamily::difr).supported);
    }
    {   // An idle controller's support attribute tells "unsupported" from "unavailable", as
        // gr_idle_threshold_live.py's status does; the same read, no extra transport call.
        Fake f;f.supported[12]=false;PowerSavingService s(api(),f.gpu(),f.identity);s.read(4);
        CHECK(row(s,PowerSavingFamily::idle_threshold,12).control_present==false&&!row(s,PowerSavingFamily::idle_threshold,12).supported
            &&row(s,PowerSavingFamily::idle_threshold,0).control_present==true&&!row(s,PowerSavingFamily::individual,0).control_present);
    }
    std::printf("Power-saving service: %d checks\n",checks);return 0;
}
