// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "profile_startup.h"
#include "profile_catalog.h"
#include "policy_workspace.h"
#include "refresh_policy.h"
#include "session.h"
#include <windows.h>
#include <taskschd.h>
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <cmath>
#include <limits>

using namespace druta::ui;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"line %d: %s\n",__LINE__,#x); std::abort(); } } while(false)

static StartupProfile daily() {
    return {"library/Daily","Everyday & Quiet","gpu-a","slot-a", {
        {"format","druta-native-daily"},{"version",1},{"target",{{"uuid","gpu-a"},{"slot","slot-a"}}},
        {"controls",{{"core",{{"value",15},{"unit","MHz"}}}}}
    }};
}

struct FakeBackend : IBackend {
    std::atomic<unsigned> reads{0}, actions{0};
    bool accept = true;
    std::atomic<int> failed_opens{0}, failed_reads{0};
    std::atomic<bool> xoc{false}, rails{false}, refuse_rails{false};
    std::string slot = "slot-a";
    ProfileJson expected = daily().document;
    HANDLE entered = CreateEventW(nullptr,TRUE,FALSE,nullptr);
    HANDLE proceed = CreateEventW(nullptr,TRUE,FALSE,nullptr);
    ~FakeBackend() { CloseHandle(entered); CloseHandle(proceed); }
    std::vector<Device> enumerate() override { return {{slot,"GPU","gpu-a"}}; }
    bool open(const std::string& wanted, std::string&) override { return failed_opens-- <= 0 && wanted == slot; }
    void close() override {}
    LiveData read(bool) override {
        ++reads;
        if (failed_reads-- > 0) throw std::runtime_error("not ready");
        LiveData data;
        data.xoc_known = true;
        data.xoc_enabled = xoc;
        data.rail_mode_known = true;
        data.rail_mode_enabled = rails;
        data.connected = data.telemetry_valid = true;
        data.identity.nvapi_ok = 1;
        strcpy_s(data.identity.uuid,"gpu-a");
        strcpy_s(data.identity.slot,slot.c_str());
        return data;
    }
    ActionResult execute(const Command& c) override {
        if (c.operation == Command::Operation::set_xoc) {
            xoc = c.enabled;
            ActionResult done;
            done.ok = true;
            return done;
        }
        if (c.operation == Command::Operation::set_rail_mode) {
            ActionResult done;
            done.ok = !refuse_rails;
            rails = c.enabled && done.ok;
            return done;
        }
        CHECK(c.operation == Command::Operation::apply_catalog_profile);
        CHECK(c.catalog_profile && *c.catalog_profile == expected && c.unattended && c.annotation_snapshot);
        ++actions;
        SetEvent(entered);
        CHECK(WaitForSingleObject(proceed,3000) == WAIT_OBJECT_0);
        ActionResult result;
        result.ok = accept;
        result.message = accept ? "Verified requested fields" : "Fresh preflight refused the request";
        return result;
    }
};

template<class F> static void until(F f) {
    const auto started = GetTickCount64();
    while (!f() && GetTickCount64() - started < 3000) Sleep(1);
    CHECK(f());
}
static void startup_session(bool accepted, bool restore_early, bool matching) {
    auto backend = std::make_unique<FakeBackend>();
    auto raw = backend.get();
    raw->accept = accepted;
    Session session(std::move(backend),[]{});
    auto p = daily();
    if (!matching) p.uuid = "other";
    session.start(p.slot,p.uuid);
    StartupProfileLaunch launch;
    launch.start(session,p,true);
    PolicyAnnotations notes;
    until([&]{ return !session.snapshot()->opening; });
    auto result = launch.tick(session,true,notes,0,true);
    if (matching) {
        CHECK(!result);
        CHECK(WaitForSingleObject(raw->entered,3000) == WAIT_OBJECT_0);
        CHECK(!launch.tick(session,true,notes,0,true) && !session.snapshot()->paused);
        if (restore_early) StartupProfileLaunch::resume(session);
        SetEvent(raw->proceed);
        until([&]{return !session.snapshot()->busy;});
        result = launch.tick(session,!restore_early,notes,0,true);
    }
    CHECK(result && result->ok == (accepted && matching));
    CHECK(!launch.pending() && !launch.tick(session,true,notes,0,true));
    CHECK(raw->actions == (matching ? 1u : 0u));
    CHECK(session.snapshot()->paused == !restore_early);
    if (!restore_early && matching) {
        const auto reads = raw->reads.load();
        session.request_poll();
        Sleep(30);
        CHECK(raw->reads == reads);
        StartupProfileLaunch::resume(session);
        until([&]{return raw->reads > reads;});
        CHECK(!session.snapshot()->paused);
        CHECK(session.reconnect());
        until([&]{return !session.snapshot()->opening;});
        CHECK(!launch.tick(session,false,notes,0,true) && raw->actions == 1);
    }
}

// A driver that is not ready yet, a card in another slot, and a profile approved with XOC on.
static void startup_recovers(int failed_opens, int failed_reads, const char* slot, bool xoc) {
    auto backend = std::make_unique<FakeBackend>();
    auto raw = backend.get();
    raw->failed_opens = failed_opens;
    raw->failed_reads = failed_reads;
    raw->slot = slot;
    SetEvent(raw->proceed);
    // As the hidden window: the next tick comes from a session event or from the wait running out.
    HANDLE wake = CreateEventW(nullptr,FALSE,FALSE,nullptr);
    Session session(std::move(backend),[wake]{ SetEvent(wake); });
    auto p = daily();
    p.xoc = xoc;
    session.start(p.slot,p.uuid);
    StartupProfileLaunch launch;
    launch.start(session,p,true);
    PolicyAnnotations notes;
    std::optional<StartupResult> result;
    const auto started = GetTickCount64();
    while (!result && GetTickCount64() - started < 10000) {
        result = launch.tick(session,true,notes,0,true);
        if (result) break;
        const double wait = launch.wait_seconds(std::numeric_limits<double>::infinity());
        CHECK(std::isfinite(wait));
        WaitForSingleObject(wake,DWORD(wait*1000));
    }
    CHECK(result && result->ok && raw->actions == 1 && raw->xoc == xoc);
    CHECK(std::isinf(launch.wait_seconds(std::numeric_limits<double>::infinity())));
    session.begin_shutdown();
}
// A full tune with rail limits turns their mode on first, and does not apply without it.
static void startup_rail_limits(bool refused) {
    auto backend = std::make_unique<FakeBackend>();
    auto raw = backend.get();
    raw->refuse_rails = refused;
    SetEvent(raw->proceed);
    auto p = daily();
    p.xoc = true;
    p.document = raw->expected = {{"schema",2},{"saved_at","2026-12-27"},{"saved_ts",1.5},{"incomplete",ProfileJson::array()},
        {"device",{{"name","GPU"},{"vbios",nullptr},{"driver",nullptr},{"uuid","gpu-a"},{"slot","slot-a"}}},
        {"core_off_mhz",15},{"rail_limits_uv",{{"0",{{"reliability",0}}}}}};
    validate_startup_profile(p);
    Session session(std::move(backend),[]{});
    session.start(p.slot,p.uuid);
    StartupProfileLaunch launch;
    launch.start(session,p,true);
    PolicyAnnotations notes;
    std::optional<StartupResult> result;
    until([&]{ return result || (result = launch.tick(session,true,notes,0,true)); });
    CHECK(result->ok == !refused && raw->actions == (refused ? 0u : 1u) && raw->xoc && raw->rails == !refused);
    session.begin_shutdown();
}
static void startup_needs() {
    SessionSnapshot live;
    auto profile = [](const char* kind, int domain, int value) {
        return ProfileJson{{"format","druta-native-daily"},{"version",2},{"target",{{"uuid","gpu-a"},{"slot","slot-a"}}},
            {"controls",ProfileJson::object()},
            {"advanced",{{{"kind",kind},{"domain",domain},{"value",value},{"unit",std::string(kind) == "clock_domain" ? "kHz" : "uV"}}}}};
    };
    CHECK(!startup_xoc(daily().document,live) && !startup_xoc(profile("msvdd",5,0),live));
    CHECK(startup_xoc(profile("msvdd",5,25000),live));
    CHECK(!startup_xoc(profile("clock_domain",5,0),live));
    bool refused = false;
    try { startup_xoc(profile("clock_domain",5,15000),live); } catch (const std::exception&) { refused = true; }
    CHECK(refused);
    AdvancedControl row;
    row.id = {AdvancedKind::clock_domain,5};
    row.tested_pattern = true;
    live.data.advanced_controls.push_back(row);
    CHECK(!startup_xoc(profile("clock_domain",5,15000),live));
    live.data.xoc_known = live.data.xoc_enabled = true;
    CHECK(startup_xoc(daily().document,live));
}

// Parse the actual production task, then read back the approved profile from
// the in-memory definition. No call registers a task or launches its action.
static void validate_task_xml() {
    CHECK(SUCCEEDED(CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED)));
    ITaskService* scheduler = nullptr;
    CHECK(SUCCEEDED(CoCreateInstance(CLSID_TaskScheduler,nullptr,CLSCTX_INPROC_SERVER,IID_ITaskService,
                                      reinterpret_cast<void**>(&scheduler))));
    VARIANT empty{};
    CHECK(SUCCEEDED(scheduler->Connect(empty,empty,empty,empty)));
    ITaskDefinition* definition = nullptr;
    CHECK(SUCCEEDED(scheduler->NewTask(0,&definition)));
    const auto xml = startup_task_xml(daily(),L"C:\\Druta & Tests\\Druta.exe",L"S-1-5-21-123-456-789-1001");
    CHECK(xml.find(L"<Arguments>--startup-profile</Arguments>") != std::wstring::npos);
    BSTR text = SysAllocString(xml.c_str());
    const HRESULT parsed = definition->put_XmlText(text);
    if (FAILED(parsed)) std::fprintf(stderr,"Task XML HRESULT %08lX\n",static_cast<unsigned long>(parsed));
    CHECK(SUCCEEDED(parsed));
    SysFreeString(text);
    IRegistrationInfo* info = nullptr;
    CHECK(SUCCEEDED(definition->get_RegistrationInfo(&info)));
    BSTR doc = nullptr;
    CHECK(SUCCEEDED(info->get_Documentation(&doc)) && doc);
    std::wstring wide(doc);
    std::string bytes;
    for (wchar_t c : wide) bytes.push_back(static_cast<char>(c));
    const auto profile = ProfileJson::parse(bytes);
    CHECK(profile["profile"] == daily().document && profile["name"] == daily().name);
    SysFreeString(doc);
    info->Release();
    IPrincipal* principal = nullptr;
    CHECK(SUCCEEDED(definition->get_Principal(&principal)));
    TASK_RUNLEVEL_TYPE level;
    CHECK(SUCCEEDED(principal->get_RunLevel(&level)) && level == TASK_RUNLEVEL_HIGHEST);
    principal->Release();
    definition->Release();
    scheduler->Release();
    CoUninitialize();
}
int main() {
    auto description = inspect_profile(daily().document);
    CHECK(startup_profile_reason(description,"gpu-a","slot-a").empty() && startup_profile_reason(description,"gpu-a","slot-b").empty());
    CHECK(!startup_profile_reason(description,"gpu-b","slot-a").empty());
    {   // Rail limits alone are applied by hand; a full tune of any card that reports them contains them.
        auto full = description;
        full.scope = ProfileScope::python_full_tune;
        full.targets.push_back("rail:0:0");
        CHECK(startup_profile_reason(full,"gpu-a","slot-a").empty());
        full.targets.push_back("i2c:controller");
        CHECK(!startup_profile_reason(full,"gpu-a","slot-a").empty());
    }
    for (auto target : {"clock-gating:3","i2c:controller","rail:0:0"}) {
        auto restricted = description;
        restricted.targets.push_back(target);
        CHECK(!startup_profile_reason(restricted,"gpu-a","slot-a").empty());
    }
    {
        auto partial = description;
        partial.incomplete = {"fan policy"};
        CHECK(!startup_profile_reason(partial,"gpu-a","slot-a").empty());
    }
    ProfileJson journal = ProfileJson::object();
    CHECK(!claim_startup_boot(journal,{"one",false}).empty());
    CHECK(!claim_startup_boot(journal,{"one",true}).empty());
    CHECK(claim_startup_boot(journal,{"two",true}).empty());
    CHECK(!claim_startup_boot(journal,{"two",true}).empty() && journal["in_progress"] == true);
    CHECK(!claim_startup_boot(journal,{"three",true}).empty() && journal["in_progress"] == false);
    CHECK(claim_startup_boot(journal,{"four",true}).empty());
    startup_session(true,false,true);
    startup_session(false,false,true);
    startup_session(true,true,true);
    startup_session(true,false,false);
    startup_recovers(1,0,"slot-a",false);
    startup_recovers(2,0,"slot-a",false);
    startup_recovers(0,1,"slot-a",false);
    startup_recovers(0,0,"slot-b",false);
    startup_recovers(0,0,"slot-a",true);
    startup_rail_limits(false);
    startup_rail_limits(true);
    startup_needs();
    validate_task_xml();
    std::puts("Startup profile session, boot journal, validation and task schema passed.");
}
