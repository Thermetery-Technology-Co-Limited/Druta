// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "session.h"
#include <windows.h>
#include <cstdlib>
#include <cstdio>
#include <atomic>
#include <algorithm>
#include <functional>
#include <memory>
#include <string>
#include <vector>
using namespace druta::ui;
static unsigned checks = 0;
#define CHECK(expr) do { ++checks; if (!(expr)) { std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); std::abort(); } } while (false)

struct Fake : IBackend {
    HANDLE entered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE release = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    HANDLE maintenance_entered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE maintenance_release = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    CRITICAL_SECTION lock{};
    std::vector<std::string> calls;
    std::atomic<bool> partial{false}, disconnected{false}, hold_read{false}, hold_action{false};
    std::atomic<bool> telemetry_failure{false}, throw_action{false}, undo_available{false};
    std::atomic<bool> throw_reads{false}, throw_after_action{false}, fail_gate{false};
    std::atomic<bool> i2c_owned{false}, fail_cleanup{false}, missing_i2c_state{false};
    std::atomic<bool> frequency_owned{false}, missing_frequency{false}, throw_frequency_getter{false};
    std::atomic<bool> tuning_owned{false}, missing_tuning{false}, maintenance_fail{false}, hold_maintenance{false}, timing_pending{false}, hold_lost{false};
    std::atomic<bool> missing_identity{false}, mismatched_identity{false}, identity_no_api{false};
    std::atomic<bool> empty_enumeration{false}, replacement_uuid{false};
    std::string opened_slot;
    std::atomic<int> maintenance_count{0}, total_reads{0}, detail_reads{0}, board_w{200}, core_ma{100};
    std::atomic<int> fan_mode{0}, readout_hint{-1}, hinted_reads{0}, policy_hint{-1};
    std::atomic<int> rediscoveries{0};
    std::atomic<int> locks{0};  // 1: both locks held, 2: none, 3: the lock table does not answer
    bool xoc = false, rails = false;
    void set_live_readouts(bool shown) override { readout_hint = shown ? 1 : 0; ++hinted_reads; }
    void set_policy_readouts(bool open) override { policy_hint = open ? 1 : 0; }
    Fake() { InitializeCriticalSection(&lock); }
    ~Fake() override { CloseHandle(entered); CloseHandle(release); CloseHandle(maintenance_entered); CloseHandle(maintenance_release); DeleteCriticalSection(&lock); }
    void record(const std::string& s) { EnterCriticalSection(&lock); calls.push_back(s); LeaveCriticalSection(&lock); }
    void block() { SetEvent(entered); WaitForSingleObject(release, INFINITE); }
    void stall_read() { ResetEvent(entered); ResetEvent(release); hold_read = true; }
    void stall_action() { ResetEvent(entered); ResetEvent(release); hold_action = true; }
    std::vector<Device> enumerate() override { record("enumerate"); if (empty_enumeration.load()) return {};
        return {{"a", "A", replacement_uuid.load()?"replacement":"1"}, {"b", "B", "2"}}; }
    bool open(const std::string& s, std::string&) override { record("open:" + s); opened_slot=s; return true; }
    void close() override { record("close"); }
    ActionResult prepare_close() override {
        record("prepare_close"); ActionResult r; r.ok=!fail_cleanup.load();
        r.message=r.ok ? "released" : "recovery required";
        if (r.ok) { i2c_owned=false; frequency_owned=false; } return r;
    }
    // Like the core client, a pending timing helper or CUDA worker exit needs maintenance.
    bool maintenance_needed() const override { return tuning_owned.load() || timing_pending.load(); }
    bool timing_exit_pending() const override { return timing_pending.load(); }
    std::optional<TuningState> tuning_state() const override {
        if (missing_tuning.load()) return {}; TuningState state; state.owned=tuning_owned.load(); return state;
    }
    ActionResult maintain() override {
        ++maintenance_count;
        if (hold_maintenance.exchange(false)) { SetEvent(maintenance_entered); WaitForSingleObject(maintenance_release, INFINITE); }
        ActionResult r; r.ok=!maintenance_fail.load(); r.message=r.ok ? "" : "hold needs attention";
        if (hold_lost.exchange(false)) { tuning_owned=false; r.ok=true; r.message="hold is gone"; }
        return r;
    }
    std::optional<FrequencyLockData> frequency_state() const override {
        if (throw_frequency_getter.load()) throw 1;
        if (missing_frequency.load()) return {};
        FrequencyLockData d; if (frequency_owned.load()) { d.ownership.mode=FrequencyLockMode::nvml; d.ownership.confirmed=true; }
        return d;
    }
    std::optional<I2cViewData> i2c_state() const override {
        if (missing_i2c_state.load()) return {};
        I2cViewData d; d.clock_owned=i2c_owned.load(); return d;
    }
    LiveData rediscover_capabilities() override { ++rediscoveries; return read(true); }
    LiveData read(bool details) override {
        record(details ? "details" : "read"); ++total_reads; if (details) ++detail_reads;
        if (hold_read.exchange(false)) block();
        if (throw_reads.load()) throw 1;
        const bool is_partial = partial.load();
        LiveData d; d.connected = !disconnected.load(); d.telemetry_valid = !telemetry_failure.load(); d.status = "ok";
        if (!missing_identity.load()) {
            d.identity.nvapi_ok=identity_no_api.load()?0:1;
            std::snprintf(d.identity.slot,sizeof(d.identity.slot),"%s",opened_slot.c_str());
            std::snprintf(d.identity.uuid,sizeof(d.identity.uuid),"%s",mismatched_identity.load()?"wrong":opened_slot=="a"?"1":"2");
        }
        d.undo_available = undo_available.load(); d.i2c.clock_owned = i2c_owned.load();
        d.tuning.owned=tuning_owned.load(); d.controls[2].current=board_w.load();
        PowerPolicy policy; policy.id=3; policy.state.current=core_ma.load(); d.power_policies.push_back(policy);
        d.xoc_known = d.rail_mode_known = true; d.xoc_enabled = xoc; d.rail_mode_enabled = rails;
        if (d.telemetry_valid) { d.telemetry.fan_count = 1; d.telemetry.fans[0].has_duty = 1; d.telemetry.fans[0].duty = 40; }
        d.telemetry.present = DC_T_CORE | (is_partial ? 0 : DC_T_POWER_W);
        d.telemetry.core = 100; d.telemetry.power_w = 80;
        if (const int held = locks.load(); held == 1 || held == 2) {
            d.telemetry.present |= DC_T_VF_LOCKED;
            if (held == 1) {
                d.telemetry.present |= DC_T_VF_LOCK_MV | DC_T_CLK_LOCK; d.telemetry.vf_locked_count = 1;
                d.telemetry.vf_lock_mv = 900; d.telemetry.clk_lock_min_mhz = d.telemetry.clk_lock_max_mhz = 1500;
            }
        }
        const int fans=fan_mode.load();
        if(fans){
            std::fill(std::begin(d.telemetry.fans),std::end(d.telemetry.fans),dc_fan_reading{});
            d.telemetry.fan_count=0;
            if(fans==1){
                d.telemetry.present|=DC_T_NUM_FANS;d.telemetry.num_fans=d.telemetry.fan_count=2;
                d.telemetry.fans[0]={1,45,1,1000};d.telemetry.fans[1]={1,60,1,2000};
            }else if(fans==2){
                d.telemetry.present|=DC_T_NUM_FANS;d.telemetry.num_fans=d.telemetry.fan_count=2;
                d.telemetry.fans[0]={1,0,0,0};d.telemetry.fans[1]={0,0,1,2100};
            }else if(fans==3){d.telemetry.fan_count=1;d.telemetry.fans[0]={0,0,1,1100};}
            else if(fans==4){
                d.telemetry.present|=DC_T_NUM_FANS;d.telemetry.num_fans=d.telemetry.fan_count=1;
                d.telemetry.fans[0]={1,50,1,1300};
            }else if(fans==5){d.telemetry.present|=DC_T_NUM_FANS;d.telemetry.num_fans=0;}
            // Mode 6: no count or field reading, while unrelated telemetry works.
        }
        auto& c = d.controls[0];
        c.availability = is_partial ? Availability::transient : Availability::available;
        c.writable = !is_partial; c.current = is_partial ? std::optional<double>{} : 12;
        AdvancedControl advanced;
        advanced.id = {AdvancedKind::clock_domain, 7}; advanced.label = "Alternate domain";
        advanced.state = c; d.advanced_controls.push_back(advanced);
        if (details) d.curve.resize(1);
        return d;
    }
    ActionResult execute(const Command& cmd) override {
        record("execute"); if (hold_action.exchange(false)) block();
        if (cmd.operation == Command::Operation::i2c_zero_nct_outputs) i2c_owned=true;
        if (cmd.operation == Command::Operation::frequency_lock_apply || cmd.operation == Command::Operation::frequency_lock_max ||
            cmd.operation == Command::Operation::frequency_legacy_p0_max_fan) frequency_owned=true;
        if (cmd.operation == Command::Operation::frequency_lock_release) frequency_owned=false;
        if (throw_action.exchange(false)) { undo_available = true; throw 1; }
        if (cmd.operation == Command::Operation::hold_curve_point) tuning_owned=true;
        if (cmd.operation == Command::Operation::release_hold) tuning_owned=false;
        if (cmd.operation == Command::Operation::apply && cmd.control == ControlId::power) {board_w=199;core_ma=87;}
        if (cmd.operation == Command::Operation::i2c_apply) i2c_owned=true;
        if (cmd.operation == Command::Operation::i2c_release) i2c_owned=false;
        if (cmd.operation == Command::Operation::set_xoc) xoc = cmd.enabled;
        if (cmd.operation == Command::Operation::set_rail_mode) rails = cmd.enabled;
        if (throw_after_action.load()) throw_reads = true;
        ActionResult r; r.ok = !fail_gate.load(); r.message = "done";
        if (cmd.return_captured_profile) { r.captured_profile = std::make_shared<const ProfileJson>(
            ProfileJson{{"test_gpu", opened_slot}}); r.omitted_derived_currents = {{1, "Core current"}}; }
        r.requested = result_requested; r.readback = result_readback; r.may_have_changed = result_changed; return r;
    }
    // Set before a submit; the session's lock orders it before the worker reads it.
    std::optional<double> result_requested, result_readback; bool result_changed = false;
};
static bool until(const std::function<bool()>& condition) {
    for (int i = 0; i < 500; ++i) { if (condition()) return true; Sleep(5); }
    return false;
}
static void disconnected_integral_policy_recovery() {
    auto owner=std::make_unique<Fake>();auto* fake=owner.get();Session session(std::move(owner),[]{});
    Command cmd;cmd.operation=Command::Operation::power_integral_undo;
    CHECK(!session.submit(cmd,0)); // closed/unstarted
    fake->stall_read();session.start("a");CHECK(WaitForSingleObject(fake->entered,2500)==WAIT_OBJECT_0);
    auto generation=session.snapshot()->generation;CHECK(session.snapshot()->opening && !session.submit(cmd,generation));
    SetEvent(fake->release);CHECK(until([&]{auto s=session.snapshot();return !s->opening&&s->data.connected;}));
    fake->disconnected=true;session.request_poll(true);CHECK(until([&]{return !session.snapshot()->data.connected;}));
    using Op=Command::Operation;
    const Op recoveries[]={Op::power_integral_undo,Op::power_integral_restore,Op::power_integral_undo_profile,
        Op::power_integral_recover_profile,Op::voltage_policy_undo,Op::voltage_policy_recover,Op::voltage_policy_restore};
    for(const auto op:recoveries){const auto before=session.snapshot()->completed_actions;cmd.operation=op;
        CHECK(session.submit(cmd,generation));CHECK(until([&]{auto s=session.snapshot();return !s->busy&&s->completed_actions>before;}));
        CHECK(session.snapshot()->last_action_operation==op && session.snapshot()->last_action_ok);
    }
    for(const auto op:{Op::power_integral_apply,Op::power_integral_apply_profile,Op::voltage_policy_apply}){cmd.operation=op;CHECK(!session.submit(cmd,generation));}
    cmd.operation=Op::voltage_policy_undo;CHECK(!session.submit(cmd,generation+1));
    fake->stall_action();CHECK(session.submit(cmd,generation));CHECK(WaitForSingleObject(fake->entered,2500)==WAIT_OBJECT_0);
    CHECK(!session.submit(cmd,generation));SetEvent(fake->release);CHECK(until([&]{return !session.snapshot()->busy;}));
    session.begin_shutdown();CHECK(until([&]{return session.finished();}));CHECK(!session.submit(cmd,generation));
}
// A UI note is a log line only; the readout hint reaches the backend before every read.
static void notes_and_readout_hint() {
    auto owner=std::make_unique<Fake>();auto* fake=owner.get();Session session(std::move(owner),[]{});
    session.note(true,"before start");CHECK(session.snapshot()->log.empty()); // no session yet
    session.start("a");CHECK(until([&]{auto s=session.snapshot();return !s->opening&&s->data.connected;}));
    CHECK(fake->readout_hint==0 && fake->hinted_reads==fake->total_reads); // Focused by default
    const auto before=session.snapshot()->completed_actions;CHECK(session.submit({},session.snapshot()->generation));
    CHECK(until([&]{auto s=session.snapshot();return !s->busy&&s->completed_actions>before;}));
    const auto acted=session.snapshot();const auto action_id=acted->last_action_log_id;
    EnterCriticalSection(&fake->lock);const auto executes=std::count(fake->calls.begin(),fake->calls.end(),"execute");LeaveCriticalSection(&fake->lock);
    CHECK(action_id!=0);
    session.note(true,"rail ceilings linked: limits move together");
    auto noted=session.snapshot();
    CHECK(noted->log.back().message=="rail ceilings linked: limits move together" && noted->log.back().ok && noted->log.back().id>action_id);
    CHECK(noted->last_action_log_id==action_id && noted->last_action_operation==acted->last_action_operation && noted->last_action_ok==acted->last_action_ok);
    CHECK(!noted->busy && noted->completed_actions==acted->completed_actions && noted->revision>acted->revision);
    session.note(false,"rail ceilings unlinked");CHECK(!session.snapshot()->log.back().ok);
    Sleep(40);EnterCriticalSection(&fake->lock);const auto executes_after=std::count(fake->calls.begin(),fake->calls.end(),"execute");LeaveCriticalSection(&fake->lock);
    CHECK(executes_after==executes); // no backend command
    session.set_live_readouts(true);const auto reads=session.snapshot()->completed_reads;session.request_poll();
    CHECK(until([&]{return session.snapshot()->completed_reads>reads;}));CHECK(fake->readout_hint==1);
    session.set_live_readouts(false);const auto hidden=session.snapshot()->completed_reads;session.request_poll(true);
    CHECK(until([&]{return session.snapshot()->completed_reads>hidden;}));CHECK(fake->readout_hint==0);
    // Classic's open Power policies section reaches the backend before the next read.
    CHECK(fake->policy_hint==0);
    session.set_policy_readouts(true);const auto open=session.snapshot()->completed_reads;session.request_poll();
    CHECK(until([&]{return session.snapshot()->completed_reads>open;}));CHECK(fake->policy_hint==1);
    session.set_policy_readouts(false);const auto closed=session.snapshot()->completed_reads;session.request_poll();
    CHECK(until([&]{return session.snapshot()->completed_reads>closed;}));CHECK(fake->policy_hint==0);
    CHECK(fake->rediscoveries == 0);
    // Coalescing telemetry and details with a pending manual retry must
    // preserve exactly one discovery on this worker and GPU.
    fake->stall_read(); session.request_poll();
    CHECK(WaitForSingleObject(fake->entered, 2000) == WAIT_OBJECT_0);
    session.request_poll(PollKind::capabilities);
    session.request_poll(true); session.request_poll(PollKind::capabilities);
    const int details_before = fake->detail_reads;
    SetEvent(fake->release);
    CHECK(until([&]{return fake->detail_reads > details_before;}));
    CHECK(fake->rediscoveries == 1);
    session.set_paused(true); session.request_poll(PollKind::capabilities);
    session.set_paused(false); session.request_poll();
    CHECK(until([&]{return session.snapshot()->completed_reads >= closed + 4;}));
    CHECK(fake->rediscoveries == 1);
    session.begin_shutdown();CHECK(until([&]{return session.finished();}));
    const auto entries=session.snapshot()->log.size();session.note(true,"after shutdown");CHECK(session.snapshot()->log.size()==entries);
}
// An action's log entry names its operation and whether the host submitted it on
// its own; the snapshot carries the result's request, readback and dispatch, and
// a GPU switch clears them. A UI note names no operation.
static void action_entries_name_their_result() {
    auto owner=std::make_unique<Fake>();auto* fake=owner.get();Session session(std::move(owner),[]{});
    session.start("a");CHECK(until([&]{auto s=session.snapshot();return !s->opening&&s->data.connected;}));
    const auto run=[&](const Command& cmd,bool automatic){
        const auto before=session.snapshot()->completed_actions;CHECK(session.submit(cmd,session.snapshot()->generation,automatic));
        CHECK(until([&]{auto s=session.snapshot();return !s->busy&&s->completed_actions>before;}));return session.snapshot();
    };
    Command power;power.operation=Command::Operation::apply;power.control=ControlId::power;power.value=950;
    fake->result_requested=950;fake->result_readback=850;fake->result_changed=true;
    auto s=run(power,false);
    const auto entry=std::find_if(s->log.begin(),s->log.end(),[&](const LogEntry& e){return e.id==s->last_action_log_id;});
    CHECK(entry!=s->log.end()&&entry->operation==Command::Operation::apply&&!entry->automatic);
    CHECK(s->last_action_requested==950.0&&s->last_action_readback==850.0&&s->last_action_may_have_changed);
    fake->result_requested.reset();fake->result_readback.reset();fake->result_changed=false;
    Command select;select.operation=Command::Operation::timings_select_helper;
    s=run(select,true);
    CHECK(s->log.back().id==s->last_action_log_id&&s->log.back().operation==Command::Operation::timings_select_helper&&s->log.back().automatic);
    CHECK(!s->last_action_requested&&!s->last_action_readback&&!s->last_action_may_have_changed);
    // A panel's queued line ends with its own command, gives that command's result when asked
    // to, and never replaces a text the panel has shown since.
    std::string cleared="queued",shown="queued",changed="queued";std::vector<QueuedNote> notes;
    const auto queue=[&](std::string& status,bool result){notes.push_back({&status,status,s->generation,s->completed_actions,result});};
    queue(cleared,false);queue(shown,true);queue(changed,true);changed="Profile staged";
    settle_queued_notes(notes,*s);CHECK(notes.size()==3&&cleared=="queued"&&shown=="queued");
    s=run(select,false);settle_queued_notes(notes,*s);
    CHECK(notes.empty()&&cleared.empty()&&shown==s->log.back().message&&changed=="Profile staged");
    session.note(true,"fixture UI line");s=session.snapshot();
    CHECK(s->log.back().message=="fixture UI line"&&!s->log.back().operation&&!s->log.back().automatic);
    fake->result_requested=950;fake->result_readback=950;fake->result_changed=true;run(power,false);
    CHECK(session.select_device("b"));
    CHECK(until([&]{auto now=session.snapshot();return !now->opening&&now->data.connected;}));
    s=session.snapshot();CHECK(!s->last_action_requested&&!s->last_action_readback&&!s->last_action_may_have_changed);
    session.begin_shutdown();CHECK(until([&]{return session.finished();}));
}
static void profile_capture_completion() {
    auto fixture = std::make_unique<Fake>();
    auto* fake = fixture.get();
    Session session(std::move(fixture), [] {});
    session.start("a");
    CHECK(until([&]{const auto s=session.snapshot(); return !s->opening && s->data.connected;}));
    const auto generation = session.snapshot()->generation;
    Command capture;
    capture.operation = Command::Operation::save_profile;
    capture.return_captured_profile = true;
    CHECK(session.submit(capture,generation));
    CHECK(until([&]{const auto s=session.snapshot(); return !s->busy && s->profile_capture;}));
    const auto first = session.snapshot()->profile_capture;
    CHECK(first && first->document && first->document->at("test_gpu") == "a");
    const std::vector<std::pair<uint32_t, std::string>> omitted{{1, "Core current"}};
    CHECK(first && first->omitted_derived_currents == omitted);
    CHECK(session.submit({},generation,true));
    CHECK(until([&]{return !session.snapshot()->busy;}));
    const auto after = session.snapshot()->profile_capture;
    CHECK(first && after && after->action == first->action && after->document == first->document);
    fake->fail_gate = true;
    CHECK(session.submit(capture,generation));
    CHECK(until([&]{return !session.snapshot()->busy;}));
    const auto failure = session.snapshot()->profile_capture;
    CHECK(failure && first && failure->action > first->action && !failure->document && !failure->message.empty() && failure->omitted_derived_currents.empty());
    CHECK(session.select_device("b") && !session.snapshot()->profile_capture);
    session.begin_shutdown();
    CHECK(until([&]{return session.finished();}));
}
// A pending timing helper or CUDA worker exit keeps maintenance running and
// blocks a GPU switch, but it is not V/F hold ownership uncertainty. Each of
// the read, action and maintenance paths would have reported it as uncertain.
static void timing_exit_is_not_hold_uncertainty() {
    auto owner=std::make_unique<Fake>();auto* fake=owner.get();Session session(std::move(owner),[]{});
    session.start("a");CHECK(until([&]{auto s=session.snapshot();return !s->opening&&s->data.connected;}));
    fake->timing_pending=true;const auto reads=session.snapshot()->completed_reads;session.request_poll();
    CHECK(until([&]{return session.snapshot()->completed_reads>reads;}));
    auto s=session.snapshot();
    CHECK(s->timing_exit_pending&&!s->tuning_ownership_uncertain&&!s->data.tuning.maintenance_needed());
    CHECK(!session.select_device("b")&&session.snapshot()->selected_slot=="a");
    const auto actions=s->completed_actions;fake->stall_read();
    Command timing_read;timing_read.operation=Command::Operation::timings_read;
    CHECK(session.submit(timing_read,s->generation));
    // The action's own result is published and its follow-up read is held, so
    // no maintenance pass is in flight: only the timing exit refuses the switch.
    CHECK(WaitForSingleObject(fake->entered,2000)==WAIT_OBJECT_0);
    s=session.snapshot();CHECK(s->completed_actions>actions&&s->timing_exit_pending&&!s->tuning_ownership_uncertain);
    CHECK(!session.select_device("b"));
    SetEvent(fake->release);CHECK(until([&]{return !session.snapshot()->busy;}));
    // The worker is serial: entry into the second pass proves the first one finished.
    const int passes=fake->maintenance_count.load();
    CHECK(until([&]{return fake->maintenance_count.load()>=passes+2;}));
    s=session.snapshot();CHECK(s->timing_exit_pending&&!s->tuning_ownership_uncertain&&!session.select_device("b"));
    // Maintenance observes the exit; nothing remains, so the timer stops and the switch is accepted.
    fake->timing_pending=false;
    CHECK(until([&]{return !session.snapshot()->timing_exit_pending;}));
    CHECK(!session.snapshot()->tuning_ownership_uncertain&&session.select_device("b"));
    CHECK(until([&]{auto now=session.snapshot();return now->selected_slot=="b"&&!now->opening&&now->data.connected;}));
    session.begin_shutdown();CHECK(until([&]{return session.finished();}));
}
int main() {
    profile_capture_completion();
    timing_exit_is_not_hold_uncertainty();
    disconnected_integral_policy_recovery();
    notes_and_readout_hint();
    action_entries_name_their_result();
    // Startup UUID binding checks enumeration before open and every fresh read.
    for (const auto& request : {std::pair<std::string,std::string>{"a","2"}, {"", "1"}, {"missing", "1"}}) {
        auto absent=std::make_unique<Fake>(); auto* fake=absent.get();
        Session constrained(std::move(absent), [] {}); constrained.start(request.first,request.second);
        CHECK(until([&] { auto p=constrained.snapshot(); return !p->opening && !p->status.empty(); }));
        EnterCriticalSection(&fake->lock); auto calls=fake->calls; LeaveCriticalSection(&fake->lock);
        CHECK(std::find_if(calls.begin(),calls.end(),[](const auto& call){return call.rfind("open:",0)==0;})==calls.end());
        CHECK(!constrained.snapshot()->data.connected && constrained.snapshot()->history.empty());
        constrained.begin_shutdown(); CHECK(until([&] {return constrained.finished();}));
    }
    auto retry_owned=std::make_unique<Fake>(); auto* retry_fake=retry_owned.get(); retry_fake->empty_enumeration=true;
    Session retry_session(std::move(retry_owned), [] {}); retry_session.start("a","1");
    CHECK(until([&] { auto p=retry_session.snapshot(); return !p->opening && !p->status.empty(); }));
    CHECK(!retry_session.snapshot()->data.connected);
    retry_fake->empty_enumeration=false; retry_session.request_poll(true);
    CHECK(until([&] {return retry_session.snapshot()->data.connected;}));
    retry_session.begin_shutdown(); CHECK(until([&] {return retry_session.finished();}));
    auto bound_fake=std::make_unique<Fake>(); auto* bound=bound_fake.get(); bound->missing_identity=true;
    Session constrained(std::move(bound_fake), [] {}); constrained.start("a","1");
    CHECK(until([&] { return constrained.snapshot()->completed_reads>=4; }));
    CHECK(!constrained.snapshot()->data.connected && !constrained.submit({},constrained.snapshot()->generation));
    bound->missing_identity=false; constrained.request_poll(true);
    CHECK(until([&] { return constrained.snapshot()->data.connected; }));
    CHECK(constrained.snapshot()->data.controls[0].writable);
    bound->mismatched_identity=true; constrained.request_poll(true);
    CHECK(until([&] { auto p=constrained.snapshot(); return !p->data.connected && p->status.find("does not match")!=std::string::npos; }));
    CHECK(!constrained.snapshot()->data.controls[0].writable && !constrained.submit({},constrained.snapshot()->generation));
    bound->mismatched_identity=false; bound->identity_no_api=true; constrained.request_poll(true);
    CHECK(until([&] { return constrained.snapshot()->status.find("unavailable")!=std::string::npos; }));
    Command unsafe_release{}; unsafe_release.operation=Command::Operation::i2c_release;
    CHECK(!constrained.submit(unsafe_release,constrained.snapshot()->generation));
    const auto reads_before_missing=constrained.snapshot()->completed_reads;
    bound->identity_no_api=false; bound->missing_identity=true; constrained.request_poll(true);
    CHECK(until([&] { auto p=constrained.snapshot(); return p->completed_reads>reads_before_missing && !p->data.connected; }));
    CHECK(!constrained.submit(unsafe_release,constrained.snapshot()->generation));
    bound->missing_identity=false; constrained.request_poll(true);
    CHECK(until([&] { return constrained.snapshot()->data.connected; }));
    EnterCriticalSection(&bound->lock); auto before_reconnect=bound->calls; LeaveCriticalSection(&bound->lock);
    const auto open_before=std::count(before_reconnect.begin(),before_reconnect.end(),"open:a");
    bound->replacement_uuid=true; CHECK(constrained.reconnect());
    CHECK(until([&] { auto p=constrained.snapshot(); return !p->opening && p->status.find("not found")!=std::string::npos; }));
    EnterCriticalSection(&bound->lock); auto after_reconnect=bound->calls; LeaveCriticalSection(&bound->lock);
    CHECK(std::count(after_reconnect.begin(),after_reconnect.end(),"open:a")==open_before && !constrained.snapshot()->data.connected);
    bound->replacement_uuid=false; CHECK(constrained.reconnect());
    CHECK(until([&] {return constrained.snapshot()->data.connected;}));
    CHECK(constrained.select_device("b"));
    CHECK(until([&] { auto p=constrained.snapshot(); return p->selected_slot=="b" && p->data.connected; }));
    constrained.begin_shutdown(); CHECK(until([&] { return constrained.finished(); }));
    auto owned = std::make_unique<Fake>(); auto* f = owned.get();
    f->stall_read();
    Session s(std::move(owned), [] {}); s.start("a");
    CHECK(WaitForSingleObject(f->entered, 2000) == WAIT_OBJECT_0);
    CHECK(s.snapshot()->opening);
    CHECK(!s.submit({}, s.snapshot()->generation));
    SetEvent(f->release);
    CHECK(until([&] { return !s.snapshot()->history.empty(); }));
    auto initial = s.snapshot(); CHECK(initial->selected_slot == "a");
    CHECK(initial->data.controls[0].writable);
    CHECK(initial->data.advanced_controls.size() == 1 && initial->data.advanced_controls[0].state.writable);
    CHECK(initial->data.curve.size() == 1); // initial read requested details
    CHECK(initial->data.telemetry.fan_count == 1 && !initial->fan_readings_stale);
    f->partial = true; s.request_poll();
    CHECK(until([&] { return s.snapshot()->history.size() == 2; }));
    auto partial = s.snapshot();
    CHECK((partial->telemetry_stale_mask & DC_T_POWER_W) != 0);
    CHECK(partial->data.telemetry.power_w == 80);
    CHECK(!partial->history.back().power_w);
    CHECK(partial->data.controls[0].writable && partial->data.controls[0].current == 12);
    CHECK(partial->data.controls[0].availability == Availability::transient);
    CHECK(partial->data.advanced_controls[0].id.domain == 7);
    CHECK(partial->data.advanced_controls[0].state.availability == Availability::transient);
    CHECK(!partial->data.advanced_controls[0].state.writable && partial->data.advanced_controls[0].state.current == 12);
    s.request_poll();
    CHECK(until([&] { return s.snapshot()->history.size() == 3; }));
    CHECK(s.snapshot()->data.controls[0].detail == partial->data.controls[0].detail);
    {   // An unreadable lock table keeps the last lock, marked stale; a readable one without it has released it.
        auto lock_owned = std::make_unique<Fake>(); auto* reading = lock_owned.get(); reading->locks = 1;
        Session lock_session(std::move(lock_owned), [] {}); lock_session.start("a");
        const auto tick = [&](int next) {
            const auto had = lock_session.snapshot()->history.size(); reading->locks = next; lock_session.request_poll();
            CHECK(until([&] { return lock_session.snapshot()->history.size() == had + 1; })); return lock_session.snapshot();
        };
        CHECK(until([&] { return !lock_session.snapshot()->history.empty(); }));
        constexpr auto both = DC_T_VF_LOCK_MV | DC_T_CLK_LOCK;
        const auto unread = tick(3);
        CHECK((unread->telemetry_stale_mask & both) == both && unread->data.telemetry.clk_lock_max_mhz == 1500);
        const auto released = tick(2);
        CHECK(!(released->telemetry_stale_mask & both) && !(released->data.telemetry.present & both));
    }
    CHECK(initial->history.size() == 1); // immutable prior publication
    s.set_paused(true); auto revision = s.snapshot()->revision; s.request_poll(true); Sleep(40);
    CHECK(s.snapshot()->revision == revision);
    s.set_paused(false);
    CHECK((s.snapshot()->telemetry_stale_mask & DC_T_CORE) != 0);
    CHECK(s.snapshot()->fan_readings_stale);
    f->stall_read(); s.request_poll(); CHECK(WaitForSingleObject(f->entered, 2000) == WAIT_OBJECT_0);
    s.request_poll(); s.request_poll(true); s.request_poll();
    SetEvent(f->release);
    CHECK(until([&] { return s.snapshot()->history.size() == 5; }));
    Sleep(40); CHECK(s.snapshot()->history.size() == 5); // coalesced into one detail poll
    f->stall_read(); s.request_poll(); CHECK(WaitForSingleObject(f->entered, 2000) == WAIT_OBJECT_0);
    s.request_poll(true); s.set_paused(true); SetEvent(f->release);
    CHECK(until([&] { return s.snapshot()->history.size() == 6; }));
    Sleep(40); CHECK(s.snapshot()->history.size() == 6);
    s.set_paused(false);
    f->throw_action = true; f->stall_read();
    CHECK(s.submit({}, s.snapshot()->generation));
    CHECK(WaitForSingleObject(f->entered, 2000) == WAIT_OBJECT_0);
    CHECK(s.snapshot()->busy);
    CHECK(!s.submit({}, s.snapshot()->generation));
    SetEvent(f->release);
    CHECK(until([&] { auto p = s.snapshot(); return !p->busy && !p->log.empty(); }));
    auto after_uncertain = s.snapshot();
    CHECK(std::any_of(after_uncertain->log.begin(), after_uncertain->log.end(), [](const auto& entry) {
        return entry.message.find("state is uncertain") != std::string::npos;
    }));
    CHECK(after_uncertain->log.back().message == "Action not queued: Another operation is still running");
    const auto action_log=std::find_if(after_uncertain->log.begin(),after_uncertain->log.end(),[&](const auto& entry) {
        return entry.id==after_uncertain->last_action_log_id;
    });
    CHECK(after_uncertain->last_action_log_id!=0 && action_log!=after_uncertain->log.end()
        && action_log->message.find("state is uncertain")!=std::string::npos
        && action_log->id!=after_uncertain->log.back().id);
    CHECK(s.snapshot()->data.undo_available);
    f->undo_available = false;
    f->stall_action(); auto generation = s.snapshot()->generation;
    CHECK(s.submit({}, generation)); CHECK(WaitForSingleObject(f->entered, 2000) == WAIT_OBJECT_0);
    CHECK(!s.submit({}, generation));
    CHECK(s.select_device("b")); CHECK(s.snapshot()->last_action_log_id==0); CHECK(!s.submit({}, generation));
    SetEvent(f->release);
    CHECK(until([&] { auto p = s.snapshot(); return p->selected_slot == "b" && !p->opening && !p->history.empty(); }));
    auto after_switch = s.snapshot();
    CHECK(std::any_of(after_switch->log.begin(), after_switch->log.end(), [](const auto& entry) {
        return entry.message == "Action not queued: Selected GPU session changed";
    }));
    CHECK(s.snapshot()->log.back().message.find("GPU a (session ") == 0);
    EnterCriticalSection(&f->lock); auto calls = f->calls; LeaveCriticalSection(&f->lock);
    auto action = std::find(calls.begin(), calls.end(), "execute");
    auto second = std::find(calls.begin(), calls.end(), "open:b");
    CHECK(action != calls.end() && second != calls.end() && action < second && std::find(action, second, "close") != second);
    f->stall_read(); s.request_poll(); CHECK(WaitForSingleObject(f->entered, 2000) == WAIT_OBJECT_0);
    auto old_generation = s.snapshot()->generation;
    CHECK(s.select_device("a"));
    SetEvent(f->release);
    CHECK(until([&] { auto p = s.snapshot(); return p->generation > old_generation && p->selected_slot == "a" && !p->opening && !p->history.empty(); }));
    CHECK(s.snapshot()->history.size() == 1); // the late old-device read was discarded
    f->telemetry_failure = true;
    auto before_telemetry_failure = s.snapshot()->history.size();
    s.request_poll();
    CHECK(until([&] { return s.snapshot()->history.size() == before_telemetry_failure + 1; }));
    CHECK(s.snapshot()->fan_readings_stale);
    CHECK(s.snapshot()->data.telemetry.fan_count == 1 && s.snapshot()->data.telemetry.fans[0].duty == 40);
    f->telemetry_failure = false; s.request_poll();
    CHECK(until([&] { return !s.snapshot()->fan_readings_stale; }));
    f->disconnected = true;
    auto before_failure = s.snapshot()->history.size();
    s.request_poll();
    CHECK(until([&] { return s.snapshot()->history.size() == before_failure + 4; }));
    CHECK((s.snapshot()->telemetry_stale_mask & DC_T_CORE) != 0);
    CHECK(!s.snapshot()->history.back().core_mhz);
    CHECK(s.snapshot()->data.advanced_controls[0].state.availability == Availability::transient);
    Sleep(50); s.request_poll(); Sleep(50);
    CHECK(s.snapshot()->history.size() == before_failure + 4);
    f->disconnected = false;
    CHECK(s.select_device(""));
    CHECK(until([&] { auto p = s.snapshot(); return !p->opening && p->selected_slot == "a" && !p->history.empty(); }));
    CHECK(s.snapshot()->data.connected);
    f->stall_read(); s.request_poll(); CHECK(WaitForSingleObject(f->entered, 2000) == WAIT_OBJECT_0);
    s.begin_shutdown(); CHECK(!s.finished()); SetEvent(f->release);
    CHECK(until([&] { return s.finished(); }));
    for (const auto operation : {Command::Operation::set_xoc, Command::Operation::set_rail_mode}) {
        for (const bool uncertain : {false, true}) {
            auto owned_gate = std::make_unique<Fake>(); auto* gate_fake = owned_gate.get();
            Session gates(std::move(owned_gate), [] {}); gates.start("a");
            CHECK(until([&] { return !gates.snapshot()->opening && gates.snapshot()->data.connected; }));
            gate_fake->throw_after_action = true; gate_fake->fail_gate = uncertain;
            Command enable; enable.operation = operation; enable.enabled = true;
            CHECK(gates.submit(enable, gates.snapshot()->generation));
            CHECK(until([&] { return !gates.snapshot()->busy && gates.snapshot()->completed_reads >= 5; }));
            const auto gate_snapshot = gates.snapshot(); const auto& data = gate_snapshot->data;
            if (operation == Command::Operation::set_xoc) {
                CHECK(data.xoc_known == !uncertain); CHECK(uncertain || data.xoc_enabled);
            } else { CHECK(data.rail_mode_known == !uncertain); CHECK(uncertain || data.rail_mode_enabled); }
            gates.begin_shutdown(); CHECK(until([&] { return gates.finished(); }));
        }
    }
    auto second_owned=std::make_unique<Fake>(); auto* second_backend=second_owned.get();
    Session protected_session(std::move(second_owned), [] {}); protected_session.start("a");
    CHECK(until([&] { return !protected_session.snapshot()->history.empty(); }));
    second_backend->stall_action(); Command i2c{}; i2c.operation=Command::Operation::i2c_apply;
    CHECK(protected_session.submit(i2c,protected_session.snapshot()->generation));
    CHECK(WaitForSingleObject(second_backend->entered,2000)==WAIT_OBJECT_0);
    CHECK(!protected_session.select_device("b")); // in-flight controller operation
    SetEvent(second_backend->release);
    CHECK(until([&] { auto p=protected_session.snapshot(); return !p->busy && p->data.i2c.clock_owned; }));
    CHECK(!protected_session.select_device("b")); // owned rail/clock cannot be abandoned
    second_backend->fail_cleanup=true;
    EnterCriticalSection(&second_backend->lock); auto prior=second_backend->calls; LeaveCriticalSection(&second_backend->lock);
    const auto close_count=std::count(prior.begin(),prior.end(),"close");
    protected_session.begin_shutdown();
    CHECK(until([&] { return protected_session.snapshot()->close_refused; }));
    CHECK(!protected_session.finished() && protected_session.snapshot()->data.connected && protected_session.snapshot()->data.i2c.clock_owned);
    EnterCriticalSection(&second_backend->lock); auto failed_close=second_backend->calls; LeaveCriticalSection(&second_backend->lock);
    CHECK(std::count(failed_close.begin(),failed_close.end(),"close")==close_count);
    second_backend->fail_cleanup=false; protected_session.begin_shutdown();
    // The host leaves its closing state when it still sees the earlier refusal.
    CHECK(!protected_session.snapshot()->close_refused);
    CHECK(until([&] { return protected_session.finished(); }));
    EnterCriticalSection(&second_backend->lock); auto completed_close=second_backend->calls; LeaveCriticalSection(&second_backend->lock);
    CHECK(std::count(completed_close.begin(),completed_close.end(),"close")==close_count+1);    auto third_owned=std::make_unique<Fake>(); auto* third=third_owned.get();
    Session recovery(std::move(third_owned), [] {}); recovery.start("a");
    CHECK(until([&] { return !recovery.snapshot()->history.empty(); }));
    third->throw_after_action=true; Command apply_i2c{}; apply_i2c.operation=Command::Operation::i2c_apply;
    CHECK(recovery.submit(apply_i2c,recovery.snapshot()->generation));
    CHECK(until([&] { auto p=recovery.snapshot(); return !p->busy && !p->data.connected && p->data.i2c.clock_owned; }));
    CHECK(!recovery.select_device("b"));
    Command release_i2c{}; release_i2c.operation=Command::Operation::i2c_release;
    CHECK(recovery.submit(release_i2c,recovery.snapshot()->generation));
    CHECK(until([&] { auto p=recovery.snapshot(); return !p->busy && !p->data.i2c.clock_owned; }));
    third->throw_after_action=false; third->throw_reads=false; recovery.request_poll(true);
    CHECK(until([&] { return recovery.snapshot()->data.connected; }));
    third->missing_i2c_state=true; Command verify_i2c{}; verify_i2c.operation=Command::Operation::i2c_verify;
    CHECK(recovery.submit(verify_i2c,recovery.snapshot()->generation));
    CHECK(until([&] { auto p=recovery.snapshot(); return !p->busy && p->i2c_ownership_uncertain; }));
    CHECK(!recovery.select_device("b"));
    third->missing_i2c_state=false; CHECK(recovery.submit(release_i2c,recovery.snapshot()->generation));
    CHECK(until([&] { auto p=recovery.snapshot(); return !p->busy && !p->i2c_ownership_uncertain; }));
    recovery.begin_shutdown(); CHECK(until([&] { return recovery.finished(); }));
    auto zero_owned=std::make_unique<Fake>(); auto* zero_fake=zero_owned.get();
    Session zero_session(std::move(zero_owned), [] {}); zero_session.start("a");
    CHECK(until([&] { return !zero_session.snapshot()->history.empty(); }));
    Command zero_outputs{}; zero_outputs.operation=Command::Operation::i2c_zero_nct_outputs;
    zero_fake->stall_action(); CHECK(zero_session.submit(zero_outputs,zero_session.snapshot()->generation));
    CHECK(WaitForSingleObject(zero_fake->entered,2000)==WAIT_OBJECT_0);
    CHECK(!zero_session.select_device("b")); // Batch intent is I2C work while in flight.
    SetEvent(zero_fake->release);
    CHECK(until([&] { auto p=zero_session.snapshot(); return !p->busy && p->last_action_operation==zero_outputs.operation && p->data.i2c.clock_owned; }));
    CHECK(!zero_session.snapshot()->i2c_ownership_uncertain && !zero_session.select_device("b"));
    CHECK(zero_session.submit(release_i2c,zero_session.snapshot()->generation));
    CHECK(until([&] { auto p=zero_session.snapshot(); return !p->busy && !p->data.i2c.clock_owned; }));
    // An exception after a possible write and unavailable ownership readback
    // must retain the uncertainty gate until explicit recovery succeeds.
    zero_fake->missing_i2c_state=true; zero_fake->throw_action=true;
    CHECK(zero_session.submit(zero_outputs,zero_session.snapshot()->generation));
    CHECK(until([&] { auto p=zero_session.snapshot(); return !p->busy && p->last_action_operation==zero_outputs.operation && !p->last_action_ok && p->i2c_ownership_uncertain; }));
    CHECK(!zero_session.select_device("b"));
    zero_fake->missing_i2c_state=false;
    CHECK(zero_session.submit(release_i2c,zero_session.snapshot()->generation));
    CHECK(until([&] { auto p=zero_session.snapshot(); return !p->busy && !p->i2c_ownership_uncertain && !p->data.i2c.clock_owned; }));
    zero_session.begin_shutdown(); CHECK(until([&] { return zero_session.finished(); }));
    // General frequency ownership is independent of V/F hold maintenance.
    auto frequency_fake_owned=std::make_unique<Fake>(); auto* frequency_fake=frequency_fake_owned.get();
    Session frequency_session(std::move(frequency_fake_owned), [] {}); frequency_session.start("a");
    CHECK(until([&] { return !frequency_session.snapshot()->history.empty(); }));
    frequency_session.set_paused(true);
    Command frequency_apply{}; frequency_apply.operation=Command::Operation::frequency_lock_apply;
    frequency_fake->stall_action(); CHECK(frequency_session.submit(frequency_apply,frequency_session.snapshot()->generation));
    CHECK(WaitForSingleObject(frequency_fake->entered,2000)==WAIT_OBJECT_0);
    CHECK(!frequency_session.select_device("b"));
    SetEvent(frequency_fake->release);
    CHECK(until([&] {auto p=frequency_session.snapshot();return !p->busy && p->data.frequency.ownership.needs_cleanup();}));
    CHECK(!frequency_session.snapshot()->frequency_ownership_uncertain && !frequency_session.select_device("b"));
    const int frequency_reads=frequency_fake->total_reads.load(), frequency_maintenance=frequency_fake->maintenance_count.load();
    Sleep(1100);
    CHECK(frequency_fake->total_reads.load()==frequency_reads && frequency_fake->maintenance_count.load()==frequency_maintenance);
    Command frequency_release{}; frequency_release.operation=Command::Operation::frequency_lock_release;
    CHECK(frequency_session.submit(frequency_release,frequency_session.snapshot()->generation));
    CHECK(until([&] {auto p=frequency_session.snapshot();return !p->busy && !p->data.frequency.ownership.needs_cleanup();}));
    // A throw after acquisition and a failing telemetry read still publish the
    // independent frequency owner; a missing getter must not erase it.
    frequency_fake->throw_action=true; frequency_fake->throw_reads=true;
    CHECK(frequency_session.submit(frequency_apply,frequency_session.snapshot()->generation));
    CHECK(until([&] {auto p=frequency_session.snapshot();return !p->busy && !p->data.connected && p->data.frequency.ownership.needs_cleanup();}));
    CHECK(!frequency_session.select_device("b"));
    frequency_fake->throw_frequency_getter=true;
    CHECK(frequency_session.submit(frequency_release,frequency_session.snapshot()->generation));
    CHECK(until([&] {auto p=frequency_session.snapshot();return !p->busy && p->frequency_ownership_uncertain;}));
    CHECK(frequency_session.snapshot()->data.frequency.ownership.needs_cleanup() && !frequency_session.select_device("b"));
    frequency_fake->throw_frequency_getter=false;
    CHECK(frequency_session.submit(frequency_release,frequency_session.snapshot()->generation));
    CHECK(until([&] {auto p=frequency_session.snapshot();return !p->busy && !p->frequency_ownership_uncertain && !p->data.frequency.ownership.needs_cleanup();}));
    frequency_fake->throw_reads=false; frequency_session.begin_shutdown(); CHECK(until([&] {return frequency_session.finished();}));
    auto fourth_owned=std::make_unique<Fake>(); auto* fourth=fourth_owned.get();
    Session maintained(std::move(fourth_owned), [] {}); maintained.start("a");
    CHECK(until([&] { return !maintained.snapshot()->history.empty(); }));
    maintained.set_paused(true);
    const int initial_maintenance=fourth->maintenance_count.load(); Sleep(1100);
    CHECK(fourth->maintenance_count.load()==initial_maintenance); // no owned state, no timer work
    const int before_power_reads=fourth->total_reads.load(), before_power_details=fourth->detail_reads.load();
    Command power{}; power.control=ControlId::power; power.operation=Command::Operation::apply;
    CHECK(maintained.submit(power,maintained.snapshot()->generation));
    CHECK(until([&] { auto p=maintained.snapshot(); return !p->busy && p->data.controls[2].current==199; }));
    CHECK(fourth->total_reads.load()==before_power_reads+1 && fourth->detail_reads.load()==before_power_details+1);
    CHECK(maintained.snapshot()->data.power_policies.size()==1 && maintained.snapshot()->data.power_policies[0].state.current==87);
    fourth->maintenance_fail=true; fourth->throw_after_action=true;
    ResetEvent(fourth->maintenance_release); fourth->hold_maintenance=true;
    Command hold{}; hold.operation=Command::Operation::hold_curve_point;
    CHECK(maintained.submit(hold,maintained.snapshot()->generation));
    CHECK(until([&] { auto p=maintained.snapshot(); return !p->busy && !p->data.connected && p->data.tuning.owned; }));
    CHECK(!maintained.select_device("b"));
    const int reads_after_hold=fourth->total_reads.load();
    CHECK(WaitForSingleObject(fourth->maintenance_entered, 2000)==WAIT_OBJECT_0);
    const auto has_maintenance_error = [](const auto& snapshot) {
        return std::any_of(snapshot->log.begin(), snapshot->log.end(), [](const auto& entry) {
            return entry.message == "hold needs attention";
        });
    };
    CHECK(fourth->maintenance_count.load()==1 && !has_maintenance_error(maintained.snapshot()));
    SetEvent(fourth->maintenance_release);
    CHECK(until([&] { return has_maintenance_error(maintained.snapshot()); }));
    const auto log_size=maintained.snapshot()->log.size();
    // The worker is serial: entry into the third pass proves the second pass
    // finished and had its opportunity to publish a duplicate error.
    CHECK(until([&] { return fourth->maintenance_count.load()>=3; }));
    CHECK(fourth->total_reads.load()==reads_after_hold && maintained.snapshot()->log.size()==log_size);
    Command release_hold{}; release_hold.operation=Command::Operation::release_hold;
    CHECK(maintained.submit(release_hold,maintained.snapshot()->generation));
    CHECK(until([&] { auto p=maintained.snapshot(); return !p->busy && !p->data.tuning.owned; }));
    const int count_after_release=fourth->maintenance_count.load(); Sleep(1100);
    CHECK(fourth->maintenance_count.load()==count_after_release);
    maintained.begin_shutdown(); CHECK(until([&] {return maintained.finished();}));
    // A driver reset ends the hold without anyone pressing Release: one log line says so.
    auto lost_owned=std::make_unique<Fake>(); auto* lost=lost_owned.get();
    Session losing(std::move(lost_owned), [] {}); losing.start("a");
    CHECK(until([&] { return !losing.snapshot()->history.empty(); }));
    CHECK(losing.submit(hold,losing.snapshot()->generation));
    CHECK(until([&] { auto p=losing.snapshot(); return !p->busy && p->data.tuning.owned; }));
    const auto told_loss=[&] { const auto now=losing.snapshot(); return std::count_if(now->log.begin(),now->log.end(),[](const auto& e){ return e.message=="hold is gone" && !e.ok; }); };
    CHECK(until([&] { return lost->maintenance_count.load()>=2; }) && told_loss()==0);
    lost->hold_lost=true;
    CHECK(until([&] { return !losing.snapshot()->data.tuning.owned; }) && told_loss()==1);
    losing.begin_shutdown(); CHECK(until([&] {return losing.finished();}));
    auto fifth_owned=std::make_unique<Fake>(); auto* fifth=fifth_owned.get();
    Session uncertain(std::move(fifth_owned), [] {}); uncertain.start("a");
    CHECK(until([&] { return !uncertain.snapshot()->history.empty(); }));
    fifth->missing_tuning=true; fifth->throw_after_action=true;
    CHECK(uncertain.submit(hold,uncertain.snapshot()->generation));
    CHECK(until([&] { auto p=uncertain.snapshot(); return !p->busy && p->tuning_ownership_uncertain; }));
    CHECK(!uncertain.select_device("b"));
    CHECK(until([&] { return fifth->maintenance_count.load()>=1; }));
    CHECK(uncertain.submit(release_hold,uncertain.snapshot()->generation));
    CHECK(until([&] { return !uncertain.snapshot()->busy; }));
    CHECK(uncertain.snapshot()->tuning_ownership_uncertain && !uncertain.select_device("b"));
    fifth->missing_tuning=false;
    CHECK(uncertain.submit(release_hold,uncertain.snapshot()->generation));
    CHECK(until([&] { auto p=uncertain.snapshot(); return !p->busy && !p->tuning_ownership_uncertain; }));
    uncertain.begin_shutdown(); CHECK(until([&] { return uncertain.finished(); }));
    // Independent transient duty/RPM failures retain only previously observed
    // fields. Fresh fields, including a stopped fan's zero, remain current.
    auto fan_owned=std::make_unique<Fake>();auto* fan_fake=fan_owned.get();fan_fake->fan_mode=6;
    Session fans(std::move(fan_owned),[]{});fans.start("a");
    CHECK(until([&]{return !fans.snapshot()->opening&&fans.snapshot()->completed_reads>0;}));
    CHECK(fans.snapshot()->data.telemetry.fan_count==0&&!fans.snapshot()->fan_readings_stale);
    const auto fan_poll=[&](int mode){
        const auto before=fans.snapshot()->completed_reads;fan_fake->fan_mode=mode;fans.request_poll();
        CHECK(until([&]{return fans.snapshot()->completed_reads>before;}));return fans.snapshot();
    };
    auto fan_full=fan_poll(1);CHECK(fan_full->data.telemetry.fan_count==2&&!fan_full->fan_readings_stale);
    auto fan_partial=fan_poll(2);
    CHECK(fan_partial->fan_duty_stale_mask==2&&fan_partial->fan_rpm_stale_mask==1&&fan_partial->fan_readings_stale);
    CHECK(fan_partial->data.telemetry.fans[0].has_duty&&fan_partial->data.telemetry.fans[0].duty==0);
    CHECK(fan_partial->data.telemetry.fans[0].rpm==1000&&fan_partial->data.telemetry.fans[1].duty==60);
    CHECK(fan_partial->data.telemetry.fans[1].rpm==2100&&fan_partial->data.controls[0].writable);
    auto no_count=fan_poll(3);
    CHECK(no_count->data.telemetry.fan_count==2&&no_count->fan_duty_stale_mask==3&&no_count->fan_rpm_stale_mask==2);
    CHECK(no_count->data.telemetry.fans[0].duty==0&&no_count->data.telemetry.fans[0].rpm==1100);
    CHECK(no_count->data.telemetry.fans[1].rpm==2100);
    auto recovered=fan_poll(1);CHECK(!recovered->fan_readings_stale&&recovered->fan_duty_stale_mask==0&&recovered->fan_rpm_stale_mask==0);
    fan_fake->telemetry_failure=true;auto failed_fans=fan_poll(1);
    CHECK(failed_fans->fan_duty_stale_mask==3&&failed_fans->fan_rpm_stale_mask==3&&failed_fans->data.telemetry.fan_count==2);
    fan_fake->telemetry_failure=false;auto smaller=fan_poll(4);
    CHECK(smaller->data.telemetry.fan_count==1&&!smaller->fan_readings_stale&&!smaller->data.telemetry.fans[1].has_duty);
    fans.set_paused(true);fans.set_paused(false);
    CHECK(fans.snapshot()->fan_duty_stale_mask==1&&fans.snapshot()->fan_rpm_stale_mask==1);
    auto zero_fans=fan_poll(5);CHECK(zero_fans->data.telemetry.fan_count==0&&!zero_fans->fan_readings_stale);
    auto still_unknown=fan_poll(6);CHECK(still_unknown->data.telemetry.fan_count==0&&!still_unknown->fan_readings_stale);
    fan_poll(1);fan_fake->fan_mode=6;const auto old_fan_generation=fans.snapshot()->generation;
    CHECK(fans.select_device("b"));CHECK(until([&]{auto p=fans.snapshot();return !p->opening&&p->generation>old_fan_generation;}));
    CHECK(fans.snapshot()->data.telemetry.fan_count==0&&fans.snapshot()->fan_duty_stale_mask==0&&fans.snapshot()->fan_rpm_stale_mask==0);
    CHECK(fan_full->data.telemetry.fans[0].duty==45&&!fan_full->fan_readings_stale); // old publications immutable
    fans.begin_shutdown();CHECK(until([&]{return fans.finished();}));
    std::printf("session_test: %u checks passed\n", checks);
}
