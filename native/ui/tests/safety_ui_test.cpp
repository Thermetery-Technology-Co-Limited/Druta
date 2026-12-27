// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// What the user sees and what profiles take of limits another session or window raised.
#include "clock_monitor_model.h"
#include "core_client.h"
#include "imgui_internal.h"
#include "implot.h"
#include "nct3933_board.h"
#include "policy_workspace.h"
#include "profile_library.h"
#include "profile_startup.h"
#include "safety_fixture.h"
#include "safety_log.h"
#include "ui_view.h"
#include <atomic>
using namespace safety;
using State = HeadroomMarkerStatus::State;
namespace {
bool has(const std::string& text, const char* value) { return text.find(value) != std::string::npos; }
HeadroomRaise raise() {
    HeadroomRaise r;
    r.hold_mv = 1093.75; r.written_uv[2] = 31000; r.prior_uv[2] = 6000;
    return r;
}

std::string frame(ViewState& view) {
    ImGui::GetIO().DisplaySize = {1700, 1100};
    ImGui::NewFrame(); ImGui::LogToBuffer(0); draw(view);
    std::string text = ImGui::GetCurrentContext()->LogBuffer.c_str();
    ImGui::LogFinish(); ImGui::Render();
    return text;
}
void click(ViewState& view, const char* label) {
    auto& stack = ImGui::GetCurrentContext()->OpenPopupStack;
    CHECK(!stack.empty() && stack.back().Window);
    ImGui::ActivateItemByID(stack.back().Window->GetID(label));
    frame(view); frame(view);
}
void dialog(Presentation presentation) {
    auto live = std::make_shared<SessionSnapshot>();
    live->generation = 3; live->selected_slot = "0000:03:00.0"; live->data.connected = true;
    strcpy_s(live->data.identity.slot, "0000:03:00.0"); strcpy_s(live->data.identity.uuid, "GPU-any");
    live->data.tuning.marker.raise = raise();
    ViewState view;
    view.preview = false; view.live = live; view.presentation = presentation; view.app_actions.administrator = true;
    std::optional<unsigned> others = 2;
    view.app_actions.count_other_windows = [&] { return others; };
    for (auto state : {State::clear, State::unjudged, State::foreign, State::unreadable, State::kept}) {
        live->data.tuning.marker.state = state;
        frame(view);
        CHECK(!has(frame(view), "ended without restoring"));
    }
    live->data.tuning.marker.state = State::raised;
    view.app_actions.waiting_startup_profile = "Everyday";
    frame(view);
    auto text = frame(view);
    CHECK(has(text, "while holding 1093.75 mV (overvoltage)") && has(text, "'Everyday' is waiting") && has(text, "2 other Druta window(s)"));
    ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true); frame(view);
    ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false); frame(view);
    CHECK(has(frame(view), "ended without restoring"));
    // Counted again at the click, not from what the text says.
    click(view, "Restart GPU device (PnP)");
    CHECK(!view.app_actions.restart_device);
    others = 0;
    click(view, "Restart GPU device (PnP)");
    CHECK(view.app_actions.restart_device && view.app_actions.restart_device->slot == "0000:03:00.0" && view.commands.empty());
    view.app_actions.restart_device.reset();
    others.reset();
    click(view, "Restart GPU device (PnP)");
    CHECK(view.app_actions.restart_device && has(frame(view), "Close any other Druta window before restarting."));
    view.app_actions.restart_device.reset();
    view.app_actions.administrator = false;
    click(view, "Restart GPU device (PnP)");
    CHECK(!view.app_actions.restart_device);
    click(view, "Keep them for now");
    CHECK(!view.commands.empty() && view.commands[0].operation == Command::Operation::keep_raised_limits);
    live->data.tuning.marker.state = State::kept;
    frame(view);
    CHECK(!has(frame(view), "ended without restoring") && ImGui::GetCurrentContext()->OpenPopupStack.empty());
}

ClockReading reading(unsigned samples, double delta, const char* verdict) {
    ClockReading r;
    r.available = true; r.name = "GPC"; r.state = "judged"; r.verdict = verdict; r.samples = samples; r.a_mhz = 2055; r.window = {delta, delta, delta};
    return r;
}
void clock_gap() {
    ClockGapWatch watch;
    unsigned sample = 0;
    const auto feed = [&](double delta, const char* verdict) { return watch.feed(reading(++sample, delta, verdict), "HINT"); };
    for (int i = 0; i < 4; ++i) CHECK(feed(-30, "warn").empty());
    CHECK(watch.feed(reading(sample, -30, "warn"), "HINT").empty());  // redrawn, not measured again
    auto notes = feed(-30, "bad");
    CHECK(notes.size() == 1 && !notes[0].first &&
          notes[0].second == "clock check: the GPU runs about 30 MHz below the 2055 MHz it shows (measured counter, 5 readings at load). HINT");
    for (int i = 0; i < 10; ++i) CHECK(feed(-30, "bad").empty());
    for (int i = 0; i < 4; ++i) CHECK(feed(0, "ok").empty());
    CHECK(feed(0, "ok") == HeadroomNotes({{true, "clock check: the GPU runs the clock it shows again"}}));
    // A clock above the shown one, an interrupted run and an older card's doubled row say nothing.
    for (int i = 0; i < 10; ++i) CHECK(feed(30, "bad").empty());
    for (int i = 0; i < 12; ++i) CHECK((i % 4 == 3 ? feed(0, "ok") : feed(-30, "bad")).empty());
    for (int i = 0; i < 10; ++i) { auto r = reading(++sample, -30, "bad"); r.name = "GPC2CLK"; CHECK(watch.feed(r, "").empty()); }
    CHECK(has(clock_gap_hint({}, true), "could not be read") && has(clock_gap_hint(false, true), "cannot change this GPU generation"));
    CHECK(clock_gap_hint(true, true) != clock_gap_hint(true, false));

    SafetyLog log;
    SessionSnapshot s;
    s.generation = 1; s.opening = true; s.data.tuning.marker.state = State::raised;
    CHECK(log.update(s, true).empty());
    s.opening = false;
    CHECK(log.update(s, true).size() == 1 && log.update(s, true).empty());
    s.generation = 2;
    CHECK(log.update(s, true).size() == 1);  // the next card has its own question
}

void nct_display() {
    Folder folder;
    const auto file = folder.path / "nct3933-board.json";
    const Nct3933Board board{"GPU-a", 1, 0x15}, other{"GPU-a", 1, 0x14};
    CHECK(load_nct3933_display(file, board) == Nct3933Display::raw_ua && !std::filesystem::exists(file));
    CHECK(save_nct3933_display(file, board, Nct3933Display::board_mv));
    CHECK(load_nct3933_display(file, board) == Nct3933Display::board_mv && load_nct3933_display(file, other) == Nct3933Display::raw_ua);
    CHECK(!save_nct3933_display(file, {"", 1, 0x15}, Nct3933Display::raw_ua));
    CHECK(ProfileJson::parse(text(file)) == ProfileJson({{"version", 1}, {"modes", {{"[\"GPU-a\",\"NCT3933U\",1,21]", "GPU / memory / PEX-PLL (mV)"}}}}));
    for (const std::string bad : {"{}", R"({"version":2,"modes":{}})", R"({"version":1,"modes":{"x":"Raw outputs"}})"}) {
        put(file, bad);
        bool refused = false;
        try { save_nct3933_display(file, board, Nct3933Display::raw_ua); } catch (const std::runtime_error&) { refused = true; }
        CHECK(refused && text(file) == bad);
    }
}

// A session whose marker the test decides, and which counts what reached the card.
struct Gate { std::atomic<State> marker{State::unjudged}; std::atomic<bool> connected{true}; std::atomic<unsigned> applied{0}, reads{0}; };
struct Backend : IBackend {
    Gate& gate;
    explicit Backend(Gate& g) : gate(g) {}
    std::vector<Device> enumerate() override { return {{"slot-a", "GPU", "gpu-a"}}; }
    bool open(const std::string&, std::string&) override { return true; }
    void close() override {}
    std::optional<TuningState> tuning_state() const override { TuningState t; t.marker.state = gate.marker; return t; }
    LiveData read(bool) override {
        ++gate.reads;
        LiveData data;
        data.connected = data.telemetry_valid = gate.connected;
        data.identity.nvapi_ok = 1;
        strcpy_s(data.identity.uuid, "gpu-a"); strcpy_s(data.identity.slot, "slot-a");
        data.tuning = *tuning_state();
        return data;
    }
    ActionResult execute(const Command&) override { ++gate.applied; ActionResult r; r.ok = true; return r; }
};
template<class F> void until(F f) {
    const auto started = GetTickCount64();
    while (!f()) { CHECK(GetTickCount64() - started < 5000); Sleep(1); }
}
struct Launch {
    Gate gate;
    Session session{std::make_unique<Backend>(gate), [] {}};
    StartupProfileLaunch launch;
    PolicyAnnotations notes;
    Launch() {
        session.start("slot-a", "gpu-a");
        launch.start(session, StartupProfile{"library/Daily", "Daily", "gpu-a", "slot-a", ProfileJson::object()}, true);
        until([&] { return !session.snapshot()->opening; });
        CHECK(!tick() && launch.waiting() == "Daily" && !launch.pending() && !session.snapshot()->paused);
    }
    std::optional<StartupResult> tick() { return launch.tick(session, true, notes, 0, true); }
};
void held_startup() {
    {
        Launch a;
        // Judged only after further reads, which a hidden window asks for itself.
        const auto reads = a.gate.reads.load();
        until([&] { CHECK(!a.tick()); return a.gate.reads > reads; });
        a.gate.connected = false;  // one failed read does not drop it
        a.session.request_poll();
        until([&] { return !a.session.snapshot()->data.connected; });
        a.gate.marker = State::clear;
        until([&] { CHECK(!a.tick()); return a.session.snapshot()->data.tuning.marker.state == State::clear; });
        CHECK(!a.tick() && a.launch.waiting() == "Daily");
        a.gate.marker = State::raised;
        until([&] { CHECK(!a.tick()); return a.session.snapshot()->data.tuning.marker.state == State::raised; });
        a.gate.connected = true;
        until([&] { CHECK(!a.tick()); return a.session.snapshot()->data.connected; });
        CHECK(a.gate.applied == 0);
        a.gate.marker = State::kept;
        std::optional<StartupResult> result;
        until([&] { return bool(result = a.tick()); });
        CHECK(result->ok && a.gate.applied == 1 && a.launch.waiting().empty() && !a.launch.pending());
        const auto log = a.session.snapshot()->log;
        CHECK(std::count_if(log.begin(), log.end(), [](const auto& line) { return has(line.message, "startup profile held"); }) == 1);
    }
    {
        Launch by_hand;
        Command load;
        load.operation = Command::Operation::apply_catalog_profile;
        CHECK(by_hand.session.submit(load, by_hand.session.snapshot()->generation));
        std::optional<StartupResult> result;
        until([&] { return bool(result = by_hand.tick()); });
        CHECK(has(result->message, "a profile was loaded by hand"));
        by_hand.gate.marker = State::clear;
        by_hand.session.request_poll();
        until([&] { return by_hand.session.snapshot()->data.tuning.marker.state == State::clear; });
        CHECK(!by_hand.tick() && by_hand.gate.applied == 1);
    }
    {
        Launch switched;
        CHECK(switched.session.reconnect());
        until([&] { return !switched.session.snapshot()->opening; });
        const auto result = switched.tick();
        CHECK(result && !result->ok && switched.gate.applied == 0 && switched.launch.waiting().empty());
    }
}

// The rest of a full profile is unavailable on this card; its rail limits are read as raised.
dc_gpu_identity identity{};
CoreApi core(std::shared_ptr<HeadroomMarkers> markers) {
    CoreApi a;
    a.abi_version = [] () -> uint32_t { return DC_ABI_VERSION; };
    a.enumerate = [](dc_gpu_entry* rows, size_t capacity, size_t* count) -> dc_status {
        *count = 1;
        if (!rows || !capacity) return DC_E_BUFFER;
        rows[0] = {}; rows[0].size = sizeof(rows[0]); strcpy_s(rows[0].slot, identity.slot); strcpy_s(rows[0].uuid, identity.uuid);
        rows[0].has_nvapi = 1;
        return DC_OK; };
    a.open = [](const char*, dc_gpu** out) -> dc_status { *out = reinterpret_cast<dc_gpu*>(1); return DC_OK; };
    a.close = [](dc_gpu*) {};
    a.identity = [](const dc_gpu*, dc_gpu_identity* out) -> dc_status { *out = identity; return DC_OK; };
    a.lock = [](dc_gpu*) -> dc_status { return DC_OK; };
    a.unlock = a.lock;
    a.rails.fields = [](dc_gpu*, int32_t rail, uint32_t* count) -> dc_status { *count = rail ? 0 : 4; return DC_OK; };
    a.rails.limits = [](dc_gpu*, dc_rails_limit_set* out) -> dc_status {
        out->present = 1; out->rails[0].has_base = 1; out->rails[0].fields[0] = 31; out->rails[0].fields[2] = 31;
        for (auto& base : out->rails[0].base) base = 1100;
        return DC_OK; };
    a.tuning.lock = a.lock; a.tuning.unlock = a.unlock; a.tuning.identity = a.identity; a.tuning.limits = a.rails.limits;
    a.tuning.markers = std::move(markers);
    return a;
}
void captures() {
    Folder folder;
    Processes processes;
    processes.run(10, 5000); processes.run(20, 6000);
    identity.size = sizeof(identity); identity.nvapi_ok = identity.nvapi_selected = 1;
    strcpy_s(identity.slot, "0000:02:00.0"); strcpy_s(identity.uuid, "GPU-capture");
    const auto saved_overvoltage = [&](std::shared_ptr<HeadroomMarkers> markers) {
        auto backend = create_core_backend_for_test(core(std::move(markers)));
        std::string why;
        CHECK(backend->open(identity.slot, why));
        Command c;
        c.operation = Command::Operation::save_full_profile; c.profile_path = (folder.path / "full.json").wstring();
        CHECK(backend->execute(c).ok);
        const auto limits = read_profile(c.profile_path)["rail_limits_uv"]["0"];
        CHECK(limits["reliability"] == 31000);  // the same value where nobody raised it
        return limits["overvoltage"].get<int>();
    };
    const auto directory = folder.path / "active";
    CHECK(HeadroomMarkers(directory, processes.as(20)).mark(identity.uuid, raise()).ok);
    const auto mine = [&] { return std::make_shared<HeadroomMarkers>(directory, processes.as(10)); };
    CHECK(saved_overvoltage(mine()) == 6000);  // a running window's
    processes.end(20);
    CHECK(saved_overvoltage(mine()) == 6000);  // a crashed session's, not answered yet
    CHECK(saved_overvoltage(nullptr) == 31000);
    std::filesystem::remove_all(directory);
    CHECK(saved_overvoltage(mine()) == 31000);
}

void earlier_versions() {
    Folder folder;
    std::filesystem::create_directories(folder.path / "app" / "_internal" / "profiles");
    const auto found = discover_profile_directories({(folder.path / "app" / "Druta.exe").wstring(), (folder.path / "local").wstring()});
    CHECK(found.size() == 2 && !found[1].writable && std::filesystem::path(found[1].path).parent_path().filename() == "_internal");
    CHECK(retire_python_startup_task([] { return false; }).empty());
    CHECK(has(retire_python_startup_task([] { return true; }), "was removed"));
    const auto refused = retire_python_startup_task([]() -> bool { throw std::runtime_error("Access denied"); });
    CHECK(has(refused, "could not be removed") && has(refused, "Access denied") && has(refused, "Task Scheduler"));
}

// The user's own voltage ceiling leaves out what another session raised, from the first read on.
std::int32_t raised_uv = 31000;
void raised_ceiling() {
    Folder folder; Processes processes;
    processes.run(10, 5000); processes.run(20, 6000);
    identity.size = sizeof(identity); identity.nvapi_ok = identity.nvapi_selected = 1;
    strcpy_s(identity.slot, "0000:02:00.0"); strcpy_s(identity.uuid, "GPU-capture");
    const auto directory = folder.path / "active";
    auto all = raise();
    for (int i = 0; i < 3; ++i) { all.written_uv[i] = 31000; all.prior_uv[i] = 6000; }
    const auto open = [&] {
        auto api = core(std::make_shared<HeadroomMarkers>(directory, processes.as(10)));
        api.rails.limits = [](dc_gpu*, dc_rails_limit_set* out) -> dc_status {
            out->present = 1; out->rails[0].has_base = 1; out->rails[0].type = 0;
            for (int i = 0; i < 3; ++i) { out->rails[0].fields[i] = raised_uv / 1000.0; out->rails[0].base[i] = 1093.75; }
            out->rails[0].base[3] = 800; return DC_OK; };
        api.tuning.limits = api.rails.limits; api.rails.lock = api.lock; api.rails.unlock = api.unlock; api.rails.identity = api.identity;
        api.rails.hold = [](dc_gpu*, dc_rails_hold_record* out) -> dc_status { out->present = 0; return DC_OK; };
        auto backend = create_core_backend_for_test(api); std::string why;
        CHECK(backend->open(identity.slot, why)); return backend; };
    const auto ceiling = [](IBackend& backend) { const auto live = backend.read(true); CHECK(live.nvvdd_ceiling); return live.nvvdd_ceiling->mv; };
    CHECK(HeadroomMarkers(directory, processes.as(20)).mark(identity.uuid, all).ok);
    CHECK(ceiling(*open()) == 1099.75);  // the other window is still open
    processes.end(20);
    CHECK(ceiling(*open()) == 1099.75);  // it ended without restoring
    std::filesystem::remove_all(directory); raised_uv = 6000; processes.run(20, 7000);
    const auto backend = open(); CHECK(ceiling(*backend) == 1099.75);
    raised_uv = 31000; CHECK(HeadroomMarkers(directory, processes.as(20)).mark(identity.uuid, all).ok);
    CHECK(ceiling(*backend) == 1099.75);  // raised while this one is open
}
}
int main() {
    clock_gap(); nct_display(); held_startup(); captures(); earlier_versions(); raised_ceiling();
    ImGui::CreateContext(); ImPlot::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr; io.DeltaTime = 1.0f / 60;
    unsigned char* pixels; int width, height;
    io.Fonts->AddFontDefault(); io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height); apply_theme(1);
    dialog(Presentation::classic); dialog(Presentation::focused);
    ImPlot::DestroyContext(); ImGui::DestroyContext();
    std::puts("safety ui: ok");
}
