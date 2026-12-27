// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
// Render thread owns windows and presentation; Session owns all backend calls.
#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <d3d9.h>
#include "imgui.h"
#include "implot.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx9.h"
#include "imgui_internal.h"
#include "imgui_freetype.h"
#include "refresh_policy.h"
#include "renderer_recovery.h"
#include "ui_view.h"
#include "bug_report.h"
#include "crash_reporter.h"
#include "device_recovery.h"
#include "console_commands.h"
#include "launch_options.h"
#include "timing_cuda_process.h"
#include "overrides/editor_view.h"
#include "overrides/host.h"
#include "overrides/voltage_scaffold.h"
#include "power_weight_host.h"
#include <future>
#include <fstream>
#include "timing_capture.h"
#include "classic_layout.h"
#include "window_placement.h"
#include "session.h"
#include "session_journal.h"
#include "safety_log.h"
#include "i2c_view.h"
#include "session_mode_restore.h"
#include "curve_profile.h"
#include "policy_annotation_profile.h"
#include "profile_capture_request.h"
#include "expert_download.h"
#include "profile_startup.h"
#include "timing_setup_host.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <stdexcept>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace {
constexpr int restore_hotkey = 1;
constexpr UINT session_update_message = WM_APP + 1;
constexpr UINT tray_message = WM_APP + 2;
constexpr UINT_PTR tray_retry = 2;
const UINT taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
// Only delivered by newer Windows; do not raise the Vista API import floor.
constexpr UINT dpi_changed_message = 0x02e0;
const wchar_t* const window_class = druta::ui::druta_window_class;
druta::ui::ProfileJson read_card_profile(const std::wstring& path, const druta::ui::Session& session) {
    auto document = druta::ui::read_profile(path);
    const auto current = session.snapshot();
    return druta::ui::follow_card(std::move(document), current->data.identity.uuid, current->selected_slot);
}
double now_seconds() {
    static const double frequency = [] { LARGE_INTEGER n{}; QueryPerformanceFrequency(&n); return double(n.QuadPart); }();
    LARGE_INTEGER n{}; QueryPerformanceCounter(&n); return double(n.QuadPart) / frequency;
}
std::string windows_version() {
    OSVERSIONINFOW version{}; version.dwOSVersionInfoSize = sizeof(version);
    const auto ntdll = GetModuleHandleW(L"ntdll.dll");
    using RtlGetVersion = LONG (WINAPI*)(OSVERSIONINFOW*);
    const auto read = ntdll ? reinterpret_cast<RtlGetVersion>(GetProcAddress(ntdll, "RtlGetVersion")) : nullptr;
    if (!read || read(&version) != 0) return "unavailable";
    return std::to_string(version.dwMajorVersion) + "." + std::to_string(version.dwMinorVersion)
        + "." + std::to_string(version.dwBuildNumber);
}
bool active_administrator_token() {
    SID_IDENTIFIER_AUTHORITY authority=SECURITY_NT_AUTHORITY;
    PSID group=nullptr;BOOL member=FALSE;
    if(!AllocateAndInitializeSid(&authority,2,SECURITY_BUILTIN_DOMAIN_RID,DOMAIN_ALIAS_RID_ADMINS,
                                 0,0,0,0,0,0,&group))return false;
    const bool active=CheckTokenMembership(nullptr,group,&member)!=FALSE && member!=FALSE;
    FreeSid(group);return active;
}
std::wstring current_executable() {
    std::vector<wchar_t> path(32768);
    const DWORD length=GetModuleFileNameW(nullptr,path.data(),static_cast<DWORD>(path.size()));
    return length && length<path.size()?std::wstring(path.data(),length):std::wstring{};
}
std::wstring dialog_text(const char* english) {
    const auto* text = druta::ui::tr(english);
    const int count = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    std::wstring wide(static_cast<size_t>(count), L'\0');
    if (count) {
        MultiByteToWideChar(CP_UTF8, 0, text, -1, wide.data(), count);
        wide.pop_back();
    }
    return wide;
}
std::filesystem::path appearance_path() {
    return std::filesystem::path(druta::ui::quick_profile_settings_path()).parent_path() / L"appearance.json";
}
bool relaunch_elevated(const std::wstring& executable,const std::vector<std::wstring>& arguments,DWORD& error) {
    if(executable.empty()){error=ERROR_FILE_NOT_FOUND;return false;}
    const auto parameters=druta::ui::elevated_relaunch_parameters(arguments);
    const auto slash=executable.find_last_of(L"\\/");
    const auto directory=slash==std::wstring::npos?std::wstring{}:executable.substr(0,slash);
    SHELLEXECUTEINFOW launch{};launch.cbSize=sizeof(launch);launch.fMask=SEE_MASK_NOCLOSEPROCESS;
    launch.lpVerb=L"runas";launch.lpFile=executable.c_str();launch.lpParameters=parameters.c_str();
    launch.lpDirectory=directory.empty()?nullptr:directory.c_str();launch.nShow=SW_SHOWNORMAL;
    if(!ShellExecuteExW(&launch)){error=GetLastError();return false;}
    if(launch.hProcess)CloseHandle(launch.hProcess);
    error=ERROR_SUCCESS;return true;
}
double process_seconds() {
    FILETIME created{}, exited{}, kernel{}, user{};
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    const auto seconds = [](FILETIME t) {
        return (double(t.dwHighDateTime) * 4294967296.0 + t.dwLowDateTime) / 10000000.0;
    };
    return seconds(kernel) + seconds(user);
}
bool write_bytes(const std::wstring& path, const void* data, DWORD size) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool ok = WriteFile(f, data, size, &written, nullptr) && written == size;
    CloseHandle(f); return ok;
}
class MessageWait {
    HANDLE timer_ = nullptr;
public:
    MessageWait() {
        // Probe the high-resolution timer capability, without version gates or
        // timeBeginPeriod's process/system-wide timer-resolution side effects.
        using CreateTimer = HANDLE (WINAPI*)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
        const auto create = reinterpret_cast<CreateTimer>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "CreateWaitableTimerExW"));
        if (create) timer_ = create(nullptr, nullptr, 0x00000002, TIMER_MODIFY_STATE | SYNCHRONIZE);
        if (!timer_) timer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }
    ~MessageWait() { if (timer_) { CancelWaitableTimer(timer_); CloseHandle(timer_); } }
    void wait(double seconds) {
        // Use the precise timer only for interactive frame deadlines. Quiet
        // windows retain ordinary coarse waits; Pause cancels recurring work.
        if (timer_ && std::isfinite(seconds) && seconds <= druta::ui::RefreshPolicy::active_interval) {
            LARGE_INTEGER due{};
            due.QuadPart = -LONGLONG(std::max(1.0, std::ceil(seconds * 10000000.0)));
            if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
                MsgWaitForMultipleObjectsEx(1, &timer_, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
                CancelWaitableTimer(timer_); return;
            }
        }
        if (timer_) CancelWaitableTimer(timer_);
        const DWORD timeout = std::isfinite(seconds)
            ? DWORD(std::min(60000.0, std::max(1.0, std::ceil(seconds*1000)))) : INFINITE;
        MsgWaitForMultipleObjectsEx(0, nullptr, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
};
struct App {
    HWND window = nullptr;
    IDirect3D9* d3d = nullptr;
    IDirect3DDevice9* device = nullptr;
    D3DPRESENT_PARAMETERS present{};
    druta::ui::RefreshPolicy policy{now_seconds()};
    druta::ui::ViewState view;
    std::unique_ptr<druta::ui::Session> session;
    std::wstring app_executable, app_directory;
    bool closing = false, startup_hidden = false, tray_present = false;
    druta::ui::StartupProfileLaunch startup_launch;
    // Unset for previews, captures and smoke tests: they leave the user's state files alone.
    std::filesystem::path state_directory;
    std::optional<druta::ui::SessionJournal> journal;
    druta::ui::SafetyLog safety_log;
    druta::ui::HeadroomSetting saved_headroom;
    bool restart_shutdown = false, windows_ending = false;
    unsigned refused_closes = 0;
    void follow_safety() {
        for (const auto& [ok, message] : safety_log.update(*view.live, view.presentation == druta::ui::Presentation::classic))
            session->note(ok, message);
        view.app_actions.waiting_startup_profile = startup_launch.waiting();
        if (closing) return;
        // Only the user can answer it.
        if (startup_hidden && view.live->data.tuning.marker.state == druta::ui::HeadroomMarkerStatus::State::raised) restore();
        const druta::ui::HeadroomSetting setting{view.hold_headroom, druta::ui::clamp_headroom_margin_mv(view.headroom_margin_mv)};
        if (state_directory.empty() || setting == saved_headroom || ImGui::IsAnyItemActive()) return;
        saved_headroom = setting;
        try { druta::ui::save_headroom_setting(state_directory / L"vf-headroom.json", setting); }
        catch (const std::exception& e) { session->note(false, std::string("could not save the headroom setting: ") + e.what()); }
    }
    void end_windows_session(bool confirmed, std::uint32_t flags) {
        if (journal) journal->end_session(confirmed, flags, !session || druta::ui::session_idle(*session->snapshot()));
        if (!confirmed) return;
        // Windows may not let the loop end. A profile still waiting has changed nothing.
        if (!startup_launch.waiting().empty()) try { druta::ui::finish_profile_startup(); } catch (const std::exception&) {}
        windows_ending = true;
        if (!closing) request_close();
    }
    // A driver that no longer answers would refuse every close, so the second refusal in a row asks.
    void close_refused() {
        closing=false;
        SetWindowTextW(window,L"Druta - recovery required before closing");
        if (++refused_closes < 2 || windows_ending) return;
        const auto question=dialog_text("Druta could not hand its settings back to the driver:")+L"\n\n"+dialog_text(view.live->status.c_str())+L"\n\n"+
            dialog_text("Close anyway? What Druta still holds stays on the card until the graphics driver or the PC restarts.");
        if (MessageBoxW(window,question.c_str(),L"Druta",MB_YESNO|MB_ICONWARNING|MB_DEFBUTTON2)==IDYES) request_close(true);
    }
    // After the window loop. The core's own close has taken back what the session held; a close
    // for a device restart leaves that to the restart.
    void end_journal() {
        if (!session || !session->finished() || (restart_shutdown && !druta::ui::session_idle(*session->snapshot()))) return;
        try { druta::ui::finish_profile_startup(); } catch (const std::exception&) {}
        if (journal) journal->close(true);
    }
    void show_startup_binding(const std::optional<druta::ui::StartupProfile>& binding) {
        view.startup_profile_id = binding ? binding->id : std::string{};
        view.startup_profile_uuid = binding ? binding->uuid : std::string{};
        view.startup_profile_slot = binding ? binding->slot : std::string{};
    }
    void configure_startup() {
        if (!view.startup_profile_request) return;
        const bool enable = *view.startup_profile_request;
        view.startup_profile_request.reset();
        try {
            if (enable) {
                const auto& selected = view.classic_profile_bar.selected;
                auto current = session->snapshot();
                if (!selected || selected->generation != current->generation || view.select_slot ||
                    !current->data.connected || current->opening || current->busy ||
                    (!selected->metadata_only && !view.controls_unlocked))
                    throw std::runtime_error("Select a profile on the current GPU and unlock its controls");
                druta::ui::StartupProfile binding{selected->id, selected->name, current->data.identity.uuid,
                                                 current->selected_slot, selected->document};
                binding.xoc = druta::ui::startup_xoc(binding.document, *current);
                const auto earlier = druta::ui::register_startup_profile(binding);
                show_startup_binding(binding);
                view.startup_profile_status = binding.name + " will load at Windows sign-in." + earlier;
            } else {
                // Another window may have chosen another profile since; its task is not this window's to remove.
                const auto registered = druta::ui::registered_startup_profile();
                if (registered && (registered->id != view.startup_profile_id || registered->uuid != view.startup_profile_uuid)) {
                    show_startup_binding(registered);
                    throw std::runtime_error("Another Druta window made '" + registered->name + "' the sign-in profile. Nothing was changed.");
                }
                const auto earlier = druta::ui::unregister_startup_profile();
                show_startup_binding({});
                view.startup_profile_status = "Windows sign-in loading turned off." + earlier;
            }
            session->note(true,view.startup_profile_status);
        } catch (const std::exception& e) {
            view.startup_profile_status = e.what();
            session->note(false,view.startup_profile_status);
        }
    }
    bool set_tray_icon(bool add) {
        NOTIFYICONDATAW icon{};
        icon.cbSize = sizeof(icon);
        icon.hWnd = window;
        icon.uID = 1;
        icon.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        icon.uCallbackMessage = tray_message;
        icon.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        wcscpy_s(icon.szTip,L"Druta – Open profile controls");
        if (!add) {
            KillTimer(window,tray_retry);
            if (tray_present) Shell_NotifyIconW(NIM_DELETE,&icon);
            tray_present = false;
            return true;
        }
        tray_present = Shell_NotifyIconW(NIM_ADD,&icon) != FALSE;
        if (tray_present) KillTimer(window,tray_retry);
        else SetTimer(window,tray_retry,3000,nullptr);
        return tray_present;
    }
    void on_tray_message(LPARAM event) {
        if (event == WM_LBUTTONUP || event == WM_LBUTTONDBLCLK) { restore(); return; }
        if (event != WM_RBUTTONUP && event != WM_CONTEXTMENU) return;
        POINT point{};
        GetCursorPos(&point);
        HMENU menu = CreatePopupMenu();
        if (!menu) return;
        AppendMenuW(menu,MF_STRING,1,L"Open Druta");
        AppendMenuW(menu,MF_STRING,2,L"Exit");
        SetForegroundWindow(window);
        const auto selected = TrackPopupMenu(menu,TPM_RETURNCMD|TPM_RIGHTBUTTON,
                                             point.x,point.y,0,window,nullptr);
        DestroyMenu(menu);
        PostMessageW(window,WM_NULL,0,0);
        if (selected == 1) restore();
        if (selected == 2) request_close();
    }
    void tick_startup_profile() {
        if (!session || closing) return;
        auto result = startup_launch.tick(*session,startup_hidden,view.policy_annotations,annotation_action_log,annotation_action_ok);
        if (!result) return;
        try { druta::ui::finish_profile_startup(); }
        catch (const std::exception& e) { result->message += " "; result->message += e.what(); result->ok = false; }
        view.startup_profile_status = result->message;
        session->note(result->ok,result->message);
    }
    std::future<druta::ui::DeviceRecoveryRequest> recovery_preparation;
    std::optional<druta::ui::AppTarget> recovery_target;
    UINT width = 1280, height = 800;
    bool resize_pending = false, device_lost = false, initialized = false, quit = false;
    bool was_classic = false;
    float pending_scale = 0, scale = 1, scale_override = 0;
    double device_retry_at = 0;
    druta::ui::RendererRecovery renderer_recovery;
    HRESULT device_status = S_OK; // last TestCooperativeLevel, Reset or Present result
    std::optional<bool> noted_replacement; // outcome already in the log since the last presented frame
    unsigned long long frames = 0, presents = 0, fixture_sample_ticks = 0, resets = 0, replacements = 0;
    bool i2c_save_waiting = false;
    uint64_t i2c_save_generation = 0, i2c_save_selection = 0, i2c_save_action = 0;
    struct CatalogPending {
        uint64_t generation=0,actions=0;
        druta::ui::Command::Operation operation;
        druta::ui::ProfileJson document;
        bool from_toolbar=false;
        std::shared_ptr<const druta::ui::ExpertRequest> expert;
    };
    std::optional<CatalogPending> catalog_pending;
    std::optional<CatalogPending> capture_pending;
    struct ToolbarCapture {
        druta::ui::ToolbarProfileSaveRequest request;
        uint64_t previous_actions;
        druta::ui::Command::Operation operation;
        std::string uuid, pci_slot;
    };
    std::optional<ToolbarCapture> toolbar_capture;
    bool refresh_after_library_read = false;
    std::optional<druta::ui::Command> capture_after_prepare;
    std::future<std::vector<druta::ui::ProfileLibraryEntry>> library_read;
    std::future<std::vector<druta::ui::ExpertProfile>> expert_read;
    std::optional<uint64_t> history_stage_generation;
    bool library_read_for_history=false;
    druta::ui::TimingSetupHost timing_setup;
    struct OverridePreparation {
        uint64_t generation, actions;
        druta::ui::Command::Operation operation;
        bool front, classic, arm_safe_mode;
        std::shared_ptr<const druta::ui::FirmwareFeedbackEdit> feedback;
    };
    std::optional<OverridePreparation> weight_prepare_pending;
    std::optional<druta::ui::AppTarget> canceled_clock_refresh;
    std::string weight_initial_receipt,weight_expected_slot,weight_expected_uuid;
    druta::ui::Page weight_reopen_page = druta::ui::Page::advanced;
    std::optional<druta::ui::ModeRestore> mode_restore;
    // After the override's result is shown, turn the recorded gates back on.
    void consume_mode_restore() {
        if(!session||closing||!weight_initial_receipt.empty())return;
        const auto current=session->snapshot();
        if(const auto command=mode_restore->next(*current); command&&session->submit(*command,current->generation,true))
            mode_restore->submitted(*current);
        for(const auto& [ok,message]:mode_restore->take_notes())session->note(ok,message);
        if(mode_restore->finished())mode_restore.reset();
    }
    druta::ui::PolicyAnnotationCommits annotation_commits;
    uint64_t annotation_generation=0,annotation_action_log=0;
    std::string annotation_status;
    bool annotation_action_ok=true;
    bool submit_command(druta::ui::Command command,uint64_t generation) {
        if(!command.annotation_snapshot)
            command.annotation_snapshot=std::make_shared<const druta::ui::PolicyAnnotations>(view.policy_annotations);
        return session&&session->submit(std::move(command),generation);
    }
    std::vector<druta::ui::QueuedNote> queued_notes;
    void queue_note(std::string& status,const char* text,const druta::ui::SessionSnapshot& before,bool show_result) {
        status=text;queued_notes.push_back({&status,status,before.generation,before.completed_actions,show_result});
    }
    void consume_annotation_completions() {
        using namespace druta::ui;
        if(!session)return;const auto current=session->snapshot();
        if(annotation_generation!=current->generation){annotation_commits={};annotation_generation=current->generation;annotation_action_log=0;annotation_status.clear();}
        for(const auto& event:current->annotation_completions){
            if(event.generation!=current->generation)continue;
            annotation_action_ok=true;
            try {
                if(!event.effect||!event.effect->plan||event.effect->plan->target.uuid!=current->data.identity.uuid||event.effect->plan->target.slot!=current->selected_slot)
                    throw std::runtime_error("Power labels belong to another adapter; no notes changed");
                const auto committed=commit_policy_annotation_effect(*event.effect,view.policy_annotations,annotation_commits);
                annotation_status=committed.message;
                if(committed.changed){view.save_policy_annotations=true;view.policy_workspace.annotations_dirty=true;}
            }catch(const std::exception& e){annotation_action_ok=false;annotation_status=std::string("Power label update not committed: ")+e.what();}
            annotation_action_log=event.action_log_id;
            view.policy_workspace.status=annotation_status;view.profile_catalog_view.status=annotation_status;
            session->acknowledge_annotation_completion(event.generation,event.event_id);
        }
    }
    // Released 1.9.1 run()/select_gpu(): one read-only timing capture per
    // adapter once a helper is known, so the tab opens filled. Read only: no
    // hold, no load, no write; nothing is submitted without a helper. Classic
    // only: Focused keeps its explicit Read timings.
    druta::ui::TimingStartupRead timing_startup;
    void consume_timing_startup_read() {
        using namespace druta::ui;
        if(!session||closing)return;
        const auto snapshot=session->snapshot();
        if(!want_timing_startup_read(timing_startup,snapshot->generation,snapshot->busy,snapshot->opening,snapshot->data.connected,snapshot->data.timings.get(),
                                     view.presentation==Presentation::classic))return;
        Command command;command.operation=Command::Operation::timings_read;
        if(!submit_command(command,snapshot->generation))timing_startup.done=false;
        else timing_reads.queued(snapshot->generation,snapshot->completed_actions);
    }
    // Released 1.9.1 _tim_busy is set by every timing read, not only the held
    // capture: a Re-read, the startup read or an automatic read in flight
    // consumes a P0 entry in Classic.
    druta::ui::TimingReadFlight timing_reads;
    // Released 1.9.1 poll_timing_profile: once the session's save finishes,
    // Classic names the file it wrote, or the error, on the profile line.
    struct TimingSaveWait{uint64_t generation=0,completed=0;std::string path;};
    std::optional<TimingSaveWait> timing_save_wait;
    void consume_timing_profile_save() {
        using namespace druta::ui;
        if(!timing_save_wait||!session)return;
        const auto snapshot=session->snapshot();const auto wait=*timing_save_wait;
        const auto outcome=timing_setup_action_state(*snapshot,wait.generation,wait.completed,Command::Operation::timings_save_profile);
        if(outcome==TimingSetupActionState::waiting)return;
        timing_save_wait.reset();
        // Focused keeps its operation-log sentence; a stale or superseded result is not claimed.
        if(view.presentation!=Presentation::classic||outcome==TimingSetupActionState::stale)return;
        // Classic still shows 'Choose a timing profile file...' here; an outcome
        // another action overtook is pointed at, not claimed.
        if(outcome==TimingSetupActionState::superseded){
            if(view.timings_view.profile_status=="Choose a timing profile file...")
                note_timing_profile(view.timings_view,"Timing profile save finished; its result is in the operation log.",true);
            return;
        }
        std::string error;
        if(outcome==TimingSetupActionState::rejected){
            const auto found=std::find_if(snapshot->log.begin(),snapshot->log.end(),[&](const LogEntry& e){return e.id==snapshot->last_action_log_id;});
            error=found!=snapshot->log.end()?found->message:std::string("Timing profile save failed.");
        }
        note_timing_profile_saved(view.timings_view,outcome==TimingSetupActionState::accepted,wait.path,error);
    }
    // Released 1.9.1 _timings_worker files every stable capture whatever
    // tab is shown; reads finishing on another page still reach the comparison.
    // Classic only: Focused syncs while its Timings page is drawn, as before.
    // Classic also counts completed timing actions: a later one ends what
    // 'Revert edits' cleared from tw_result (released 1.9.1 tw_clear).
    uint64_t timing_actions_seen=0;
    void consume_timing_captures() {
        if(!session||view.presentation!=druta::ui::Presentation::classic)return;
        const auto snapshot=session->snapshot();
        druta::ui::sync_timings_view(view.timings_view,snapshot->data.timings.get(),snapshot->generation);
        if(snapshot->completed_actions!=timing_actions_seen){timing_actions_seen=snapshot->completed_actions;
            if(snapshot->last_action_operation&&druta::ui::is_timing_operation(*snapshot->last_action_operation))++view.timings_view.timing_actions;}
    }
    druta::ui::TimingAutoCapture timing_auto;
    uint64_t timing_auto_read=0,timing_auto_generation=0;
    void consume_timing_auto() {
        using namespace druta::ui;
        if(!session||closing)return;
        const auto snapshot=session->snapshot();
        // Re-read was queued while drawing, after the previous tick.
        if(view.timings_view.read_requested){view.timings_view.read_requested=false;timing_reads.queued_since_observed();}
        const bool reading=timing_reads.observe(snapshot->generation,snapshot->completed_actions,snapshot->busy);
        // Released 1.9.1 tim_busy: '  reading…' while a plain capture runs.
        view.timings_view.read_in_flight=reading;
        const bool enabled=timing_auto_capture_armed(view.timings_view,view.presentation==Presentation::classic) && view.timings_view.generation==snapshot->generation;
        const bool paused=!policy.telemetry_enabled()||snapshot->paused;
        if(!enabled||paused){timing_auto.observe(enabled,paused,{});return;}
        // Classic follows released 1.9.1 timings_p0_watch: a P0 entry seen
        // while a timing read runs is consumed (another command only
        // defers it), and auto_wanted skips a clock that already
        // has a top-band capture or a read within AUTO_MIN_GAP. Focused keeps
        // its own gating.
        const bool classic=view.presentation==Presentation::classic;
        const auto& live_timings=snapshot->data.timings;
        const auto busy=timing_auto_busy(classic,snapshot->busy,reading||
            (live_timings&&(live_timings->capture_running||live_timings->capture_hold_pending||live_timings->capture_workload_pending)));
        if(busy==TimingAutoBusy::defer||snapshot->opening||!snapshot->data.connected)return;
        // These read the result of the last finished action; a new action now would take its place.
        if(catalog_pending||capture_pending||i2c_save_waiting||weight_prepare_pending)return;
        if(timing_auto_generation==snapshot->generation && timing_auto_read==snapshot->completed_reads)return;
        timing_auto_generation=snapshot->generation;timing_auto_read=snapshot->completed_reads;
        std::optional<TimingBandObservation> observation;
        const auto& data=snapshot->data;const auto& timings=data.timings;
        constexpr auto required=DC_T_MEM|DC_T_PSTATE|DC_T_MEM_OFF;
        if(timings&&!timings->helper_token.empty()&&data.telemetry_valid&&
           (data.telemetry.present&required)==required&&!(snapshot->telemetry_stale_mask&required)) {
            TimingBandObservation sample;sample.target={snapshot->generation,data.identity.uuid,data.identity.slot,timings->helper_token};
            sample.pstate=data.telemetry.pstate;sample.memory_mhz=data.telemetry.mem;
            sample.memory_offset_raw=data.telemetry.mem_off;sample.top_memory_mhz=data.timing_top_memory_mhz;observation=sample;
        }
        TimingAutoGate gate;gate.busy=busy==TimingAutoBusy::consume;
        gate.captured_top_band=[this](uint32_t mem){const auto& caps=view.timings_view.captures;
            return std::any_of(caps.begin(),caps.end(),[&](const TimingCapture& c){return c.memory_mhz==mem&&c.top_band;});};
        // This adapter's enumerated memory states, as the last read listed them.
        if(timings)gate.exit_below_mhz=timing_auto_exit_below(timings->snapshot.memory_states);
        if(timing_auto.observe(enabled,false,observation,classic?&gate:nullptr)) {
            Command command;command.operation=Command::Operation::timings_read;
            if(!submit_command(command,snapshot->generation))timing_auto.reset();
            else{
                timing_reads.queued(snapshot->generation,snapshot->completed_actions);
                // Released 1.9.1 timings_p0_watch logs a receipt, for a user who walked away.
                if(classic&&observation&&observation->memory_mhz){
                    const auto& log=snapshot->log;
                    view.classic_log_lines.push_back({log.empty()?0:log.back().id,timing_auto_capture_receipt(*observation->memory_mhz,observation->top_memory_mhz),true});
                    if(view.classic_log_lines.size()>200)view.classic_log_lines.erase(view.classic_log_lines.begin());
                }
            }
        }
    }
    static std::string path_utf8(const std::wstring& path) {
        const int length=WideCharToMultiByte(CP_UTF8,0,path.data(),static_cast<int>(path.size()),nullptr,0,nullptr,nullptr);
        std::string text(static_cast<size_t>(std::max(0,length)),'\0');
        if(length) WideCharToMultiByte(CP_UTF8,0,path.data(),static_cast<int>(path.size()),text.data(),length,nullptr,nullptr);
        return text;
    }
    std::wstring policy_notes_path;
    void save_policy_notes() {
        if(!view.save_policy_annotations)return;
        view.save_policy_annotations=false;view.policy_workspace.annotations_dirty=true;
        try {
            if(policy_notes_path.empty())throw std::runtime_error("No settings folder is available");
            druta::ui::save_policy_annotations(policy_notes_path,view.policy_annotations);
            view.policy_workspace.annotations_dirty=false;view.policy_workspace.annotations_save_failed=false;
            view.policy_workspace.status="Policy labels saved; tuning requests are unchanged.";
        }catch(const std::exception& e){view.policy_workspace.annotations_save_failed=true;view.policy_workspace.status=std::string("Labels are visible but unsaved. Retry saving labels: ")+e.what();}
    }
    void initialize_policy_notes() {
        const auto& config=view.shunt.config.path;
        if(config.empty())return;
        policy_notes_path=config.substr(0,config.find_last_of(L"\\/"))+L"\\policy-annotations-native.json";
        if(GetFileAttributesW(policy_notes_path.c_str())==INVALID_FILE_ATTRIBUTES)return;
        // A save reads the file again and leaves one it cannot read alone.
        try {view.policy_annotations=druta::ui::PolicyAnnotations(druta::ui::read_profile(policy_notes_path));}
        catch(const std::exception& e){view.policy_workspace.status=std::string("Existing annotations preserved; could not load: ")+e.what();}
    }
    void voltage_profile_or_command(druta::ui::Command command,bool tables,bool save,bool load) {
        using namespace druta::ui;
        auto& status=tables ? view.voltage_tables_view.status : view.voltage_limits_view.status;
        const auto before=session->snapshot();
        try {
            if(save||load) {
                wchar_t path[32768]{};OPENFILENAMEW dialog{};dialog.lStructSize=sizeof(dialog);dialog.hwndOwner=window;
                dialog.lpstrFile=path;dialog.nMaxFile=static_cast<DWORD>(std::size(path));
                dialog.lpstrFilter=L"Druta voltage profile (*.json)\0*.json\0\0";dialog.lpstrDefExt=L"json";
                const auto dialog_title = dialog_text(save ? "Save selected voltage requests" : "Load voltage requests into draft");
                dialog.lpstrTitle = dialog_title.c_str();
                dialog.Flags=OFN_EXPLORER|OFN_NOCHANGEDIR|OFN_PATHMUSTEXIST|(save?OFN_OVERWRITEPROMPT:OFN_FILEMUSTEXIST);
                const BOOL chosen=save?GetSaveFileNameW(&dialog):GetOpenFileNameW(&dialog);
                policy.note_activity(now_seconds());
                if(!chosen){if(CommDlgExtendedError())throw std::runtime_error("Voltage profile file dialog failed");return;}
                auto current=session->snapshot();
                if(current->generation!=before->generation)throw std::runtime_error("Adapter changed while selecting the voltage profile");
                if(load) {
                    const auto document=read_card_profile(path, *session);current=session->snapshot();
                    if(current->generation!=before->generation)throw std::runtime_error("Adapter changed while reading the voltage profile");
                    if(tables) {
                        if(!current->data.voltage_tables)throw std::runtime_error("Read voltage request tables first");
                        stage_voltage_tables_document(view.voltage_tables_view,document,*current->data.voltage_tables);
                    }else{
                        if(!current->data.voltage_limits)throw std::runtime_error("Read voltage definitions first");
                        stage_voltage_limits_document(view.voltage_limits_view,document,*current->data.voltage_limits);
                    }
                    return;
                }
                command.profile_path=path;
            }
            if(!submit_command(command,before->generation))throw std::runtime_error("Session is busy or changed; retry the voltage operation");
            queue_note(status,save?"Capturing selected requests; save result appears in the operation log.":"Operation queued; see the operation log.",*before,save);
        }catch(const std::exception& e){status=e.what();}
    }
    void saving_profile_or_command(druta::ui::Command command,bool power,bool save,bool load){
        using namespace druta::ui;auto& status=power?view.power_saving_view.status:view.clock_gating_view.status;const auto before=session->snapshot();
        try{
            if(save||load){
                wchar_t path[32768]{};OPENFILENAMEW dialog{};dialog.lStructSize=sizeof(dialog);dialog.hwndOwner=window;dialog.lpstrFile=path;dialog.nMaxFile=static_cast<DWORD>(std::size(path));
                dialog.lpstrFilter=L"Druta request profile (*.json)\0*.json\0\0";dialog.lpstrDefExt=L"json";
                const auto dialog_title = dialog_text(save?"Save selected requests":"Load requests into draft");
                dialog.lpstrTitle = dialog_title.c_str();
                dialog.Flags=OFN_EXPLORER|OFN_NOCHANGEDIR|OFN_PATHMUSTEXIST|(save?OFN_OVERWRITEPROMPT:OFN_FILEMUSTEXIST);
                const bool chosen=(save?GetSaveFileNameW(&dialog):GetOpenFileNameW(&dialog))!=FALSE;policy.note_activity(now_seconds());
                if(!chosen){if(CommDlgExtendedError())throw std::runtime_error("Profile file dialog failed");return;}
                auto current=session->snapshot();if(current->generation!=before->generation)throw std::runtime_error("Adapter changed while choosing profile");
                if(load){
                    const auto document=read_card_profile(path, *session);current=session->snapshot();if(current->generation!=before->generation)throw std::runtime_error("Adapter changed while reading profile");
                    if(power){if(!current->data.power_saving)throw std::runtime_error("Read power saving controls first");stage_power_saving_document(view.power_saving_view,document,*current->data.power_saving);}
                    else{if(!current->data.clock_gating)throw std::runtime_error("Read clock gating controls first");stage_clock_gating_document(view.clock_gating_view,document,*current->data.clock_gating);}
                    return;
                }command.profile_path=path;
            }
            if(!submit_command(command,before->generation))throw std::runtime_error("Session busy or changed; retry the operation");
            queue_note(status,"Operation queued; see operation log.",*before,save);
        }catch(const std::exception& e){status=e.what();}
    }
    bool selected_profile_path(bool save,uint64_t generation,std::wstring& result){
        wchar_t path[32768]{};OPENFILENAMEW dialog{};dialog.lStructSize=sizeof(dialog);dialog.hwndOwner=window;
        dialog.lpstrFile=path;dialog.nMaxFile=static_cast<DWORD>(std::size(path));dialog.lpstrFilter=L"Druta profile (*.json)\0*.json\0\0";dialog.lpstrDefExt=L"json";
        const auto dialog_title = dialog_text(save?"Save configured requests":"Load requests into draft");
        dialog.lpstrTitle = dialog_title.c_str();
        dialog.Flags=OFN_EXPLORER|OFN_NOCHANGEDIR|OFN_PATHMUSTEXIST|(save?OFN_OVERWRITEPROMPT:OFN_FILEMUSTEXIST);
        const bool chosen=(save?GetSaveFileNameW(&dialog):GetOpenFileNameW(&dialog))!=FALSE;policy.note_activity(now_seconds());
        if(!chosen){if(CommDlgExtendedError())throw std::runtime_error("Profile dialog failed");return false;}
        if(session->snapshot()->generation!=generation)throw std::runtime_error("Adapter changed while choosing a profile");result=path;return true;
    }
    void consume_policy_profiles(){
        using namespace druta::ui;
        auto policies=std::move(view.voltage_policy_profile_intents);view.voltage_policy_profile_intents.clear();
        for(const auto& intent:policies){auto& status=view.voltage_policy_view.status;const auto before=session->snapshot();try{
            if(view.voltage_policy_view.generation!=before->generation)throw std::runtime_error("Selected adapter changed");
            const bool save=intent.operation==VoltagePolicyIntent::Operation::save_profile;std::wstring path;
            if(!selected_profile_path(save,before->generation,path))continue;
            if(save){Command c;c.operation=Command::Operation::voltage_policy_save;c.profile_path=path;c.voltage_policy=std::make_shared<const VoltagePolicyRequest>(intent.request);
                if(!submit_command(c,before->generation))throw std::runtime_error("Session changed or busy");queue_note(status,"Capturing selected requests; see operation log.",*before,true);
            }else{const auto document=read_card_profile(path, *session);const auto current=session->snapshot();
                if(current->generation!=before->generation||!current->data.voltage_policies)throw std::runtime_error("Session changed or policy readings unavailable");
                stage_voltage_policy_document(view.voltage_policy_view,document,*current->data.voltage_policies);
            }
        }catch(const std::exception& e){status=e.what();}}
        auto integrals=std::move(view.power_integral_profile_intents);view.power_integral_profile_intents.clear();
        for(const auto& intent:integrals){auto& status=view.power_integral_view.status;const auto before=session->snapshot();try{
            if(intent.generation!=before->generation||intent.slot!=before->selected_slot||intent.uuid!=before->data.identity.uuid)throw std::runtime_error("Selected adapter changed");
            Command c;c.integral_requests=std::make_shared<const std::vector<PowerIntegralRequest>>(intent.requests);c.integral_selection=std::make_shared<const std::vector<PowerIntegralKey>>(intent.selection);
            switch(intent.action){
            case PowerIntegralAction::save_profile:case PowerIntegralAction::load_profile:{
                const bool save=intent.action==PowerIntegralAction::save_profile;std::wstring path;if(!selected_profile_path(save,before->generation,path))continue;
                if(save){c.operation=Command::Operation::power_integral_save;c.profile_path=path;}
                else{const auto document=read_card_profile(path, *session);const auto current=session->snapshot();if(current->generation!=before->generation||!current->data.power_integral)throw std::runtime_error("Session changed or feedback readings unavailable");stage_power_integral_document(view.power_integral_view,document,*current->data.power_integral);continue;}break;
            }
            case PowerIntegralAction::preview_profile:c.operation=Command::Operation::power_integral_preview_profile;break;
            case PowerIntegralAction::apply_profile:c.operation=Command::Operation::power_integral_apply_profile;break;
            case PowerIntegralAction::undo_profile:c.operation=Command::Operation::power_integral_undo_profile;break;
            case PowerIntegralAction::recover_profile:c.operation=Command::Operation::power_integral_recover_profile;break;
            default:throw std::runtime_error("Unknown feedback profile action");
            }
            if(!submit_command(c,before->generation))throw std::runtime_error("Session changed or busy");queue_note(status,"Operation queued; see operation log.",*before,c.operation==Command::Operation::power_integral_save);
        }catch(const std::exception& e){status=e.what();}}
    }
    void consume_saving_controls(){
        using namespace druta::ui;
        const auto saving=std::move(view.power_saving_intents);view.power_saving_intents.clear();
        for(const auto& intent:saving){
            Command command;command.saving_families=intent.families;command.saving_lifecycle_release=intent.lifecycle_release;command.power_saving_requests=std::make_shared<const std::vector<PowerSavingRequest>>(intent.requests);command.power_saving_selection=std::make_shared<const std::vector<PowerSavingKey>>(intent.selection);bool save=false,load=false;
            switch(intent.operation){
            case PowerSavingIntent::Operation::read:command.operation=Command::Operation::power_saving_read;break;
            case PowerSavingIntent::Operation::apply:command.operation=Command::Operation::power_saving_apply;break;
            case PowerSavingIntent::Operation::restore_initial:command.operation=Command::Operation::power_saving_restore;break;
            case PowerSavingIntent::Operation::undo:command.operation=Command::Operation::power_saving_undo;break;
            case PowerSavingIntent::Operation::recover:command.operation=Command::Operation::power_saving_recover;break;
            case PowerSavingIntent::Operation::release_owned:command.operation=Command::Operation::power_saving_release;break;
            case PowerSavingIntent::Operation::save_profile:save=true;command.operation=Command::Operation::power_saving_save;break;
            case PowerSavingIntent::Operation::load_profile:load=true;break;
            }saving_profile_or_command(std::move(command),true,save,load);
        }
        const auto clocks=std::move(view.clock_gating_intents);view.clock_gating_intents.clear();
        for(const auto& intent:clocks){
            Command command;command.clock_families=intent.families;command.clock_gating_requests=std::make_shared<const std::vector<ClockGatingRequest>>(intent.requests);
            auto selection=intent.selection;if(selection.empty())selection.push_back(intent.family);command.clock_gating_selection=std::make_shared<const std::vector<ClockGatingFamily>>(selection);bool save=false,load=false;
            switch(intent.operation){
            case ClockGatingIntent::Operation::read:command.operation=Command::Operation::clock_gating_read;break;
            case ClockGatingIntent::Operation::apply:command.operation=Command::Operation::clock_gating_apply;break;
            case ClockGatingIntent::Operation::restore_initial:command.operation=Command::Operation::clock_gating_restore;break;
            case ClockGatingIntent::Operation::undo:command.operation=Command::Operation::clock_gating_undo;break;
            case ClockGatingIntent::Operation::recover:command.operation=Command::Operation::clock_gating_recover;break;
            case ClockGatingIntent::Operation::release:command.operation=Command::Operation::clock_gating_release;break;
            case ClockGatingIntent::Operation::save_profile:save=true;command.operation=Command::Operation::clock_gating_save;break;
            case ClockGatingIntent::Operation::load_profile:load=true;break;
            }saving_profile_or_command(std::move(command),false,save,load);
        }
    }
    void consume_voltage_controls() {
        using namespace druta::ui;
        const auto tables=std::move(view.voltage_tables_intents);view.voltage_tables_intents.clear();
        for(const auto& intent:tables) {
            if(intent.operation==VoltageTablesIntent::Operation::install_definitions){install_definitions();continue;}
            if(intent.operation==VoltageTablesIntent::Operation::remove_definitions){remove_definitions();continue;}
            definitions_wanted|=intent.operation==VoltageTablesIntent::Operation::read&&(intent.families&2);
            Command command;command.voltage_families=intent.families;
            command.voltage_table_requests=std::make_shared<const std::vector<VoltageTableRequest>>(intent.requests);
            command.voltage_table_selection=std::make_shared<const std::vector<VoltageTableKey>>(intent.selection);
            bool save=false,load=false;
            switch(intent.operation) {
            case VoltageTablesIntent::Operation::read:command.operation=Command::Operation::voltage_tables_read;break;
            case VoltageTablesIntent::Operation::apply:command.operation=Command::Operation::voltage_tables_apply;break;
            case VoltageTablesIntent::Operation::restore_initial:command.operation=Command::Operation::voltage_tables_restore;break;
            case VoltageTablesIntent::Operation::undo:command.operation=Command::Operation::voltage_tables_undo;break;
            case VoltageTablesIntent::Operation::recover:command.operation=Command::Operation::voltage_tables_recover;break;
            case VoltageTablesIntent::Operation::save_profile:save=true;command.operation=Command::Operation::voltage_tables_save;break;
            case VoltageTablesIntent::Operation::load_profile:load=true;break;
            default:continue;
            }
            voltage_profile_or_command(std::move(command),true,save,load);
        }
        const auto limits=std::move(view.voltage_limits_intents);view.voltage_limits_intents.clear();
        for(const auto& intent:limits) {
            Command command;command.voltage_families=intent.families;
            command.voltage_limit_requests=std::make_shared<const std::vector<VoltageLimitRequest>>(intent.requests);
            command.voltage_limit_selection=std::make_shared<const std::vector<VoltageLimitKey>>(intent.selection);
            bool save=false,load=false;
            switch(intent.operation) {
            case VoltageLimitsIntent::Operation::read:command.operation=Command::Operation::voltage_limits_read;break;
            case VoltageLimitsIntent::Operation::apply:command.operation=Command::Operation::voltage_limits_apply;break;
            case VoltageLimitsIntent::Operation::restore_initial:command.operation=Command::Operation::voltage_limits_restore;break;
            case VoltageLimitsIntent::Operation::undo:command.operation=Command::Operation::voltage_limits_undo;break;
            case VoltageLimitsIntent::Operation::recover:command.operation=Command::Operation::voltage_limits_recover;break;
            case VoltageLimitsIntent::Operation::restore_rom:command.operation=Command::Operation::voltage_limits_rom;break;
            case VoltageLimitsIntent::Operation::save_profile:save=true;command.operation=Command::Operation::voltage_limits_save;break;
            case VoltageLimitsIntent::Operation::load_profile:load=true;break;
            }
            voltage_profile_or_command(std::move(command),false,save,load);
        }
    }
    void refresh_profile_library(bool after_save = false) {
        if (library_read.valid()) {
            refresh_after_library_read |= after_save;
            return;
        }
        view.profile_catalog_view.library_loading=true;
        library_read_for_history=history_stage_generation.has_value();
        const HWND notify=window;
        library_read=std::async(std::launch::async,[notify]{
            try {auto entries=druta::ui::list_profile_library(druta::ui::discover_profile_directories());PostMessageW(notify,WM_NULL,0,0);return entries;}
            catch(...){PostMessageW(notify,WM_NULL,0,0);throw;}
        });
    }
    void consume_toolbar_save() {
        using namespace druta::ui;
        if (!view.toolbar_save_request) return;
        auto request = std::move(*view.toolbar_save_request);
        view.toolbar_save_request.reset();
        try {
            const auto live = session->snapshot();
            if (view.select_slot || live->opening || request.generation != live->generation ||
                live->selected_slot != live->data.identity.slot || !live->data.identity.uuid[0])
                throw std::runtime_error("Choose the current GPU again before saving");
            if (toolbar_capture || capture_pending || catalog_pending)
                throw std::runtime_error("Wait for the current profile operation");
            if (request.scope != ProfileScope::daily && request.scope != ProfileScope::curve && request.scope != ProfileScope::full_tune)
                throw std::runtime_error("Choose a supported capture scope");
            auto command = profile_capture_request(request.scope, view, *live);
            command.return_captured_profile = true;
            const auto operation = command.operation;
            if (!submit_command(std::move(command), request.generation))
                throw std::runtime_error("The GPU session changed or is busy. Try saving again.");
            toolbar_capture.emplace(ToolbarCapture{std::move(request), live->completed_actions, operation,
                live->data.identity.uuid, live->selected_slot});
            view.toolbar_save_pending = true;
            view.toolbar_save_status = "Capturing current settings...";
        } catch (const std::exception& e) { view.toolbar_save_status = e.what(); }
    }
    void consume_toolbar_save_preferences() {
        const auto change = view.toolbar_save_preference_change;
        if (!change.scope && !change.destination_changed) return;
        view.toolbar_save_preference_change = {};
        try {
            view.quick_profiles = druta::ui::remember_toolbar_save_preferences(druta::ui::quick_profile_settings_path(), change);
        } catch (const std::exception& e) {
            view.toolbar_save_status = std::string("Could not remember the Save selection: ") + e.what();
        }
    }
    void poll_toolbar_save() {
        using namespace druta::ui;
        if (!toolbar_capture || !session) return;
        const auto live = session->snapshot();
        const auto& pending = *toolbar_capture;
        try {
            if (closing || view.select_slot || pending.request.generation != live->generation ||
                pending.pci_slot != live->selected_slot || pending.uuid != live->data.identity.uuid)
                throw std::runtime_error("The selected GPU changed during capture. Choose Save again.");
            const auto& capture = live->profile_capture;
            if (!capture || capture->action <= pending.previous_actions) return;
            if (capture->operation != pending.operation || !capture->document)
                throw std::runtime_error(capture->message.empty() ? "Profile capture failed" : capture->message);
            const auto result = save_toolbar_profile(discover_profile_directories().front(), quick_profile_settings_path(),
                pending.request, *capture->document, pending.uuid, pending.pci_slot, capture->omitted_derived_currents);
            auto& bar = view.classic_profile_bar;
            bar.selected = ViewState::ClassicProfileBar::Selection{live->generation, result.entry.id,
                result.entry.name, *result.entry.document, result.entry.description.targets == std::vector<std::string>{"annotation:power"}};
            bar.apply = ViewState::ClassicProfileBar::ApplyState::idle;
            bar.status.clear();
            if (result.slots) view.quick_profiles = *result.slots;
            view.toolbar_save_status = "Saved " + result.entry.name;
            if (result.slots && pending.request.slot) view.toolbar_save_status += " to slot " + std::to_string(*pending.request.slot + 1);
            if (!result.notice.empty()) view.toolbar_save_status += "; " + result.notice;
            if (!result.settings_error.empty()) {
                view.toolbar_save_status += pending.request.slot ? ". Slot assignment failed: " : ". Could not remember the Save selection: ";
                view.toolbar_save_status += result.settings_error;
            }
            session->note(result.settings_error.empty(), view.toolbar_save_status);
            refresh_profile_library(true);
        } catch (const std::exception& e) {
            view.toolbar_save_status = e.what();
            session->note(false, view.toolbar_save_status);
            if (!closing) refresh_profile_library(true);
        }
        toolbar_capture.reset();
        view.toolbar_save_pending = false;
    }
    void consume_quick_profile_assignment() {
        if (!view.quick_profile_assignment) return;
        const auto [slot, id] = std::move(*view.quick_profile_assignment);
        view.quick_profile_assignment.reset();
        try {
            view.quick_profiles = druta::ui::assign_quick_profile(druta::ui::quick_profile_settings_path(),
                view.profile_catalog_view.library, slot, id);
            view.quick_profile_status.clear();
        } catch (const std::exception& e) { view.quick_profile_status = e.what(); }
    }
    bool reload_quick_settings = true;
    void poll_profile_library() {
        using namespace druta::ui;
        if (reload_quick_settings && !startup_hidden) {
            reload_quick_settings = false;
            try {
                // Read preferences before the first frame and when returning from another GPU window.
                auto settings = load_quick_profiles(quick_profile_settings_path(), {});
                const bool slots_changed = view.quick_profiles.ids != settings.ids;
                view.quick_profiles = std::move(settings);
                if (slots_changed && view.quick_library_requested) refresh_profile_library(true);
            } catch (const std::exception& e) { view.quick_profile_status = e.what(); }
        }
        if(library_read.valid()&&library_read.wait_for(std::chrono::seconds(0))==std::future_status::ready){
            try{
                record_profile_library(view.profile_catalog_view,library_read.get());
                try {
                    view.quick_profiles = load_quick_profiles(quick_profile_settings_path(), view.profile_catalog_view.library);
                    view.quick_profile_status.clear();
                } catch (const std::exception& e) { view.quick_profile_status = e.what(); }
                if(library_read_for_history&&history_stage_generation){
                    const auto expected=*history_stage_generation;history_stage_generation.reset();
                    if(session&&session->snapshot()->generation==expected)
                        stage_newest_profile_history(view.profile_catalog_view,session->snapshot()->data.identity.uuid);
                    else view.profile_catalog_view.status="Adapter changed while reading history; choose Undo from history again.";
                }
            }
            catch(const std::exception& e){
                view.profile_catalog_view.library_loading=false;view.profile_catalog_view.library_status=e.what();
                if(library_read_for_history){history_stage_generation.reset();view.profile_catalog_view.status=std::string("History could not be read: ")+e.what();}
            }
            library_read_for_history=false;
            // A history click during an older library refresh needs its own fresh
            // listing, so a snapshot created since that read is not missed.
            if (history_stage_generation || refresh_after_library_read) {
                refresh_after_library_read = false;
                refresh_profile_library();
            }
            policy.note_activity(now_seconds());
        }
        poll_toolbar_save();
        if(!capture_pending||!session)return;
        const auto snapshot=session->snapshot();
        if(snapshot->generation!=capture_pending->generation){capture_pending.reset();capture_after_prepare.reset();view.profile_catalog_view.status="Adapter changed during capture; inspect the operation log before using the saved file";return;}
        if(snapshot->busy||snapshot->completed_actions<=capture_pending->actions)return;
        const auto op=capture_pending->operation;capture_pending.reset();
        if(capture_after_prepare){
            auto command=std::move(*capture_after_prepare);capture_after_prepare.reset();
            if(snapshot->last_action_operation==Command::Operation::i2c_prepare_profile&&snapshot->last_action_ok&&
               command.i2c_selection_revision==snapshot->data.i2c.selection_revision){
                command.i2c_preset_revision=snapshot->data.i2c.prepared_preset_revision;
                if(submit_command(command,snapshot->generation)){capture_pending=CatalogPending{snapshot->generation,snapshot->completed_actions,command.operation,{}};return;}
            }
            view.profile_catalog_view.status="iCX capture did not complete; no named file saved. See operation log.";return;
        }
        view.profile_catalog_view.status="Capture completed; see the operation log";
        if(snapshot->last_action_operation==op){
            const auto entry=std::find_if(snapshot->log.begin(),snapshot->log.end(),[&](const auto& x){return x.id==snapshot->last_action_log_id;});
            if(entry!=snapshot->log.end())view.profile_catalog_view.status=entry->message;
        }
        refresh_profile_library();
    }
    void consume_expert_library() {
        using namespace druta::ui;
        auto& e = view.experts;
        if (!e.accepted) return;
        if (e.save_acceptance) {
            e.save_acceptance = false;
            try { save_expert_acceptance(expert_terms_path()); }
            catch (const std::exception&) {
                e.storage_warning = "Could not save your choice. Druta will ask again next time.";
            }
        }
        try {
            if (e.refresh_requested && !expert_read.valid()) {
                e.refresh_requested = false;
                e.source_status.clear();
                expert_read = std::async(std::launch::async, download_expert_profiles);
                e.loading = true;
            }
            if (expert_read.valid() && expert_read.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                e.loading = false;
                e.replace_catalog(expert_read.get(), view);
            }
        } catch (const std::exception& error) {
            e.loading = false;
            e.source_status = std::string(error.what()) + (e.downloaded.empty() ?
                tr(" Using the bundled profiles.") : tr(" Keeping the last successful update."));
        }
    }
    void consume_profile_catalog() {
        using namespace druta::ui;
        auto& workspace=view.profile_catalog_view;
        auto& bar=view.classic_profile_bar;
        using ApplyState=ViewState::ClassicProfileBar::ApplyState;
        const auto snapshot=session->snapshot();
        sync_profile_catalog_generation(workspace,snapshot->generation);
        if(catalog_pending) {
            if(snapshot->generation!=catalog_pending->generation) catalog_pending.reset();
            else if(!snapshot->busy && snapshot->completed_actions>catalog_pending->actions) {
                const auto pending=*catalog_pending; catalog_pending.reset();
                std::string message="Profile result unavailable. See the operation log.";
                bool ok=false;
                if(snapshot->last_action_operation==pending.operation) {
                    ok=snapshot->last_action_ok;
                    const auto log=std::find_if(snapshot->log.begin(),snapshot->log.end(),[&](const auto& entry){return entry.id==snapshot->last_action_log_id;});
                    if(log!=snapshot->log.end()) message=log->message;
                    if(annotation_action_log==snapshot->last_action_log_id&&!annotation_status.empty()) {
                        message+="\n"+annotation_status;
                        ok=ok&&annotation_action_ok;
                    }
                }
                if (pending.expert) {
                    auto& e = view.experts;
                    if (e.staged == pending.expert) {
                        const auto& capture = snapshot->profile_capture;
                        if (pending.operation == Command::Operation::apply_catalog_profile) e.clear_load();
                        else if (ok && capture && capture->action == pending.actions + 1 &&
                                 capture->operation == pending.operation && capture->document)
                            e.checked = capture->document;
                        else e.checked.reset();
                        e.status = std::move(message);
                    }
                } else if(pending.from_toolbar) {
                    bar.apply=ok?ApplyState::applied:ApplyState::failed;
                    bar.status=std::move(message);
                } else record_profile_catalog_preflight(workspace,pending.generation,pending.document,
                    pending.operation==Command::Operation::preflight_catalog_profile && ok,message);
                if(pending.operation==Command::Operation::apply_catalog_profile)refresh_profile_library();
            }
        }
        const auto intents=std::move(view.profile_catalog_intents); view.profile_catalog_intents.clear();
        for(const auto& intent:intents) try {
            if(intent.operation==ProfileCatalogIntent::Operation::stage_newest_history){
                workspace.open=true;workspace.staged.reset();workspace.preflight_ok=false;
                history_stage_generation=snapshot->generation;
                // Each click asks for a listing started after that click, including
                // when an earlier history request is already being read.
                if(library_read.valid())library_read_for_history=false;
                workspace.status="Reading newest Undo snapshot; no settings applied";
                refresh_profile_library();continue;
            }
            if(intent.operation==ProfileCatalogIntent::Operation::refresh_library){refresh_profile_library();continue;}
            if(intent.operation==ProfileCatalogIntent::Operation::save_named||
               (intent.operation==ProfileCatalogIntent::Operation::save_capture&&intent.scope==ProfileScope::full_tune)){
                if(capture_pending || toolbar_capture)throw std::runtime_error("A profile capture is still running");
                auto command=profile_capture_request(intent.scope,view,*snapshot);
                if(intent.operation==ProfileCatalogIntent::Operation::save_named){
                    const auto directories=discover_profile_directories();const auto destination=std::find_if(directories.begin(),directories.end(),[](const auto& d){return d.writable;});
                    if(destination==directories.end())throw std::runtime_error("Native profile storage unavailable");
                    command.profile_path=profile_library_named_path(*destination,intent.name);
                }else if(!selected_profile_path(true,snapshot->generation,command.profile_path))continue;
                auto queued=command;
                if(command.operation==Command::Operation::i2c_save_profile)queued.operation=Command::Operation::i2c_prepare_profile;
                if(!submit_command(queued,snapshot->generation))throw std::runtime_error("Session changed or busy; capture was not queued");
                if(command.operation==Command::Operation::i2c_save_profile)capture_after_prepare=command;
                capture_pending=CatalogPending{snapshot->generation,snapshot->completed_actions,queued.operation,{}};
                workspace.status="Capturing configured requests; no tuning applied";continue;
            }
            if(intent.operation==ProfileCatalogIntent::Operation::save_capture) {
                switch(intent.scope) {
                case ProfileScope::daily:view.save_profile_requested=true;break;
                case ProfileScope::curve:view.save_curve_profile_requested=true;break;
                case ProfileScope::scoped:{
                    view.scoped_profile_view.open=true;
                    Command command;command.operation=Command::Operation::prepare_scoped_profile;
                    if(!submit_command(command,snapshot->generation)) throw std::runtime_error("Session is busy; retry capture.");
                    workspace.status="Choose fields in Rail/power profiles, then Save selected requests.";break;
                }
                case ProfileScope::voltage_policy:view.page=Page::advanced;view.open_voltage_policy_requested=true;workspace.open=false;break;
                case ProfileScope::power_integral:view.page=Page::advanced;view.open_power_integral_requested=true;workspace.open=false;break;
                case ProfileScope::voltage_tables:view.page=Page::advanced;view.open_voltage_tables_requested=true;workspace.open=false;break;
                case ProfileScope::voltage_limits:view.page=Page::advanced;view.open_voltage_limits_requested=true;workspace.open=false;break;
                case ProfileScope::power_saving:view.page=Page::advanced;view.open_power_saving_requested=true;workspace.open=false;break;
                case ProfileScope::clock_gating:view.page=Page::advanced;view.open_clock_gating_requested=true;workspace.open=false;break;
                case ProfileScope::timing:view.timing_save_profile_requested=true;break;
                case ProfileScope::icx:view.i2c_save_profile_requested=true;break;
                case ProfileScope::fan:{std::wstring path;if(!selected_profile_path(true,snapshot->generation,path))break;
                    Command c;c.operation=Command::Operation::save_fan_profile;c.profile_path=path;if(!submit_command(c,snapshot->generation))throw std::runtime_error("Session changed or busy");queue_note(workspace.status,"Capturing individual fan requests; see operation log.",*snapshot,true);break;}
                default:throw std::runtime_error("Choose a supported capture scope.");
                }
                continue;
            }
            if(intent.operation==ProfileCatalogIntent::Operation::preflight || intent.operation==ProfileCatalogIntent::Operation::apply) {
                if(catalog_pending) throw std::runtime_error("A profile operation is still running.");
                const bool applying=intent.operation==ProfileCatalogIntent::Operation::apply;
                const bool from_toolbar=intent.toolbar_generation.has_value();
                const auto before=session->snapshot();
                if(from_toolbar) {
                    if(view.select_slot || *intent.toolbar_generation!=before->generation || !bar.selected
                        || bar.selected->generation!=before->generation)
                        throw std::runtime_error("GPU session changed. Choose the profile again.");
                    if(!view.controls_unlocked && !bar.selected->metadata_only)
                        throw std::runtime_error("Unlock controls to apply this profile.");
                }
                Command command;
                command.operation=applying?Command::Operation::apply_catalog_profile:Command::Operation::preflight_catalog_profile;
                if (intent.expert) {
                    auto& e = view.experts;
                    if (view.select_slot || view.reconnect_requested || !e.can_submit(*before, *intent.expert))
                        throw std::runtime_error("The target GPU or profile changed. Load the profile again.");
                    if (applying && (!view.controls_unlocked || !e.checked || *e.checked != intent.document))
                        throw std::runtime_error("Unlock tuning controls and preflight the profile again.");
                    command.expert = intent.expert;
                    command.return_captured_profile = !applying;
                    if (applying) command.catalog_profile = e.checked;
                } else command.catalog_profile=std::make_shared<const ProfileJson>(intent.document);
                command.annotation_snapshot=std::make_shared<const PolicyAnnotations>(view.policy_annotations);
                if(before->generation!=workspace.generation || !submit_command(command,before->generation))
                    throw std::runtime_error("GPU session changed or is busy. Try again.");
                catalog_pending=CatalogPending{before->generation,before->completed_actions,command.operation,intent.document,from_toolbar,intent.expert};
                if(applying) mark_catalog_profile_apply(view,intent.document);
                if (intent.expert) {
                    view.experts.checked.reset();
                    view.experts.status = applying ? "Applying expert profile..." : "Checking this GPU...";
                    if (applying) workspace.preflight_ok = false;
                    continue;
                }
                if(!from_toolbar) workspace.status=applying?"Applying profile...":"Checking profile...";
                else if(workspace.preflight_ok) workspace.status="Run preflight again after applying a saved profile.";
                workspace.preflight_ok=false;
                continue;
            }
            const bool save=intent.operation==ProfileCatalogIntent::Operation::save_composed;
            std::vector<wchar_t> buffer(32768,0); OPENFILENAMEW dialog{};dialog.lStructSize=sizeof(dialog);
            dialog.hwndOwner=window;dialog.lpstrFile=buffer.data();dialog.nMaxFile=static_cast<DWORD>(buffer.size());
            dialog.lpstrFilter=L"Druta profiles (*.json)\0*.json\0\0";dialog.lpstrDefExt=L"json";
            const auto dialog_title = dialog_text(save ? "Save composed profile" : "Add profile files to catalog");
            dialog.lpstrTitle = dialog_title.c_str();
            dialog.Flags=OFN_EXPLORER|OFN_NOCHANGEDIR|OFN_PATHMUSTEXIST|(save?OFN_OVERWRITEPROMPT:OFN_FILEMUSTEXIST|OFN_ALLOWMULTISELECT);
            const BOOL chosen=save?GetSaveFileNameW(&dialog):GetOpenFileNameW(&dialog);
            policy.note_activity(now_seconds());
            if(!chosen) { if(CommDlgExtendedError()) throw std::runtime_error("Profile file dialog failed.");continue; }
            if(session->snapshot()->generation!=snapshot->generation) throw std::runtime_error("Adapter changed while choosing profile files.");
            if(save) { write_profile(buffer.data(),intent.document);workspace.status="Composed profile saved. No settings applied.";continue; }
            const std::wstring first(buffer.data());const wchar_t* next=buffer.data()+first.size()+1;
            std::vector<std::wstring> paths;
            if(!*next) paths.push_back(first);
            else while(*next) { const std::wstring name(next);paths.push_back(first+L"\\"+name);next+=name.size()+1; }
            std::string errors;
            for(const auto& path:paths) try {
                const auto document=read_card_profile(path, *session);const auto name=path_utf8(path.substr(path.find_last_of(L"\\/")+1));
                add_profile_catalog_item(workspace,path_utf8(path),name,document);
            } catch(const std::exception& error) {if(!errors.empty())errors+="; ";errors+=path_utf8(path)+": "+error.what();}
            workspace.status=errors.empty()?"Files loaded. Choose included controls and compose to stage.":errors;
        } catch(const std::exception& error) {
            if(intent.expert) {view.experts.checked.reset();view.experts.status=error.what();}
            else if(intent.toolbar_generation) {bar.apply=ApplyState::failed;bar.status=error.what();}
            else {workspace.preflight_ok=false;workspace.status=error.what();}
        }
    }

    void i2c_profile_dialog(bool save, const druta::ui::SessionSnapshot& snapshot) {
        const auto& data=snapshot.data.i2c;
        wchar_t path[32768]{}; OPENFILENAMEW dialog{}; dialog.lStructSize=sizeof(dialog);
        dialog.hwndOwner=window;dialog.lpstrFile=path;dialog.nMaxFile=static_cast<DWORD>(std::size(path));
        dialog.lpstrFilter=L"Druta iCX preset (*.json)\0*.json\0All files\0*.*\0\0";dialog.lpstrDefExt=L"json";
        const auto dialog_title = dialog_text(save?"Save captured iCX settings":"Stage iCX preset");
        dialog.lpstrTitle = dialog_title.c_str();
        dialog.Flags=OFN_EXPLORER|OFN_NOCHANGEDIR|OFN_PATHMUSTEXIST|(save?OFN_OVERWRITEPROMPT:OFN_FILEMUSTEXIST);
        const BOOL selected=save?GetSaveFileNameW(&dialog):GetOpenFileNameW(&dialog);
        if(selected) {
            druta::ui::Command c;c.operation=save?druta::ui::Command::Operation::i2c_save_profile:druta::ui::Command::Operation::i2c_load_profile;
            c.profile_path=path;c.i2c_route=data.selected;c.i2c_family=data.family;
            c.i2c_selection_revision=data.selection_revision;c.i2c_preset_revision=data.prepared_preset_revision;
            submit_command(c,snapshot.generation);
        } else if(const auto error=CommDlgExtendedError()) {
            const auto message=L"The iCX preset dialog could not open (Windows error "+std::to_wstring(error)+L").";
            MessageBoxW(window,message.c_str(),L"Druta",MB_OK|MB_ICONERROR);
        }
        policy.note_activity(now_seconds());
    }

    void pause() {
        policy.set_explicit_pause(true, now_seconds());
        if (session) session->set_paused(true);
        ShowWindow(window, SW_MINIMIZE);
    }
    void restore() {
        if (startup_hidden) {
            startup_hidden = false;
            set_tray_icon(false);
            ShowWindow(window,SW_SHOW);
        }
        if (IsIconic(window)) ShowWindow(window, SW_RESTORE);
        policy.set_minimized(false, now_seconds());
        policy.set_explicit_pause(false, now_seconds());
        policy.note_activity(now_seconds());
        if (session) druta::ui::StartupProfileLaunch::resume(*session);
        SetForegroundWindow(window);
    }
    void request_close(bool for_device_restart=false) {
        // Another click on the close button does not undo a close that leaves the settings on the card.
        restart_shutdown = for_device_restart || (closing && restart_shutdown);
        closing = true;
        if (session) {if(for_device_restart)session->begin_device_restart_shutdown();else session->begin_shutdown();}
        else quit = true;
        SetWindowTextW(window, L"Druta - finishing current operation and closing");
        policy.note_activity(now_seconds());
    }
    void consume_app_actions() {
        auto& actions=view.app_actions;
        if(closing) {druta::ui::cancel_pending_app_actions(actions);return;}
        if(actions.notices.empty()) {
            std::vector<wchar_t> path(32768);
            const DWORD length=GetModuleFileNameW(nullptr,path.data(),static_cast<DWORD>(path.size()));
            app_executable=length && length<path.size()?std::wstring(path.data(),length):std::wstring{};
            const auto separator=app_executable.find_last_of(L"\\/");
            app_directory=separator==std::wstring::npos?std::wstring{}:app_executable.substr(0,separator);
            actions.notices=druta::ui::load_bundled_notices(app_directory);
        }
        if(actions.elevation_requested){
            actions.elevation_requested=false;
            if(actions.administrator)actions.status="Druta already has an active administrator token.";
            else if(startup_hidden || !session)actions.status="Wait for the current GPU session before relaunching.";
            else {
                const auto fresh=session->snapshot();
                if(fresh->busy||fresh->opening)actions.status="Wait for the current GPU operation before relaunching.";
                else if(MessageBoxW(window,dialog_text("Restart Druta with administrator rights? Staged edits in this window will be discarded. Session-owned requests will be released when this window closes.").c_str(),
                                    dialog_text("Druta administrator access").c_str(),MB_YESNO|MB_ICONQUESTION)==IDYES){
                    std::vector<std::wstring> arguments;
                    const auto& identity=fresh->data.identity;
                    const auto* uuid_end=static_cast<const char*>(std::memchr(identity.uuid,0,sizeof(identity.uuid)));
                    if(!view.select_slot && fresh->data.connected && fresh->selected_slot==identity.slot &&
                       uuid_end && identity.uuid[0] && !identity.pairing_error[0]){
                        arguments.insert(arguments.end(),{L"--gpu",std::wstring(fresh->selected_slot.begin(),fresh->selected_slot.end()),
                            L"--expect-uuid",std::wstring(identity.uuid,uuid_end)});
                    }
                    arguments.push_back(view.presentation==druta::ui::Presentation::classic?L"--classic":L"--focused");
                    const wchar_t* page=L"daily";
                    switch(view.page){
                    case druta::ui::Page::advanced:page=L"advanced";break;
                    case druta::ui::Page::monitor:page=L"monitor";break;
                    case druta::ui::Page::curve:page=L"curve";break;
                    case druta::ui::Page::timings:page=L"timings";break;
                    case druta::ui::Page::rails:page=L"rails";break;
                    case druta::ui::Page::i2c:page=L"i2c";break;
                    default:break;
                    }
                    arguments.insert(arguments.end(),{L"--page",page});
                    DWORD error=ERROR_SUCCESS;
                    if(relaunch_elevated(app_executable,arguments,error)){request_close();return;}
                    actions.status=error==ERROR_CANCELLED?"Administrator approval was declined; this session remains open.":
                        "Administrator relaunch failed (Windows error "+std::to_string(error)+"); this session remains open.";
                    session->note(false,actions.status);
                }
            }
        }
        if (view.pascal_clock_view.view_recovery_script_requested) {
            view.pascal_clock_view.view_recovery_script_requested = false;
            const auto script = app_directory + L"\\Druta-Recovery-Boot.cmd";
            wchar_t system[MAX_PATH]{};
            const UINT length = GetSystemDirectoryW(system, MAX_PATH);
            const DWORD attrs = app_directory.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(script.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
                view.power_weights_view.status = "Druta-Recovery-Boot.cmd is missing from the application folder.";
            } else if (!length || length >= MAX_PATH) {
                view.power_weights_view.status = "Could not locate Windows Notepad.";
            } else {
                const auto notepad = std::wstring(system) + L"\\notepad.exe";
                auto args = druta::ui::quote_windows_argument(notepad) + L" " + druta::ui::quote_windows_argument(script);
                STARTUPINFOW startup{};
                startup.cb = sizeof(startup);
                PROCESS_INFORMATION process{};
                if (CreateProcessW(notepad.c_str(), args.data(), nullptr, nullptr, FALSE, 0, nullptr,
                                   app_directory.c_str(), &startup, &process)) {
                    CloseHandle(process.hThread);
                    CloseHandle(process.hProcess);
                } else {
                    view.power_weights_view.status = "Could not open the recovery script in Notepad (Windows error " +
                                                     std::to_string(GetLastError()) + ").";
                }
            }
        }
        if(recovery_preparation.valid()&&recovery_preparation.wait_for(std::chrono::seconds(0))==std::future_status::ready){
            actions.recovery_preparing=false;
            try{
                auto request=recovery_preparation.get();const auto fresh=session?session->snapshot():view.live;std::string why;
                if(!recovery_target||!fresh||view.select_slot||!druta::ui::app_target_matches(*recovery_target,*fresh)||!druta::ui::restart_device_target(*fresh,why,actions.administrator))throw std::runtime_error("Recovery cancelled because the selected session changed or became busy");
                if(!druta::ui::launch_device_recovery_helper(request,why))throw std::runtime_error(why);
                recovery_target.reset();request_close(true);return;
            }catch(const std::exception& e){recovery_target.reset();actions.status=e.what();}
        }
        if(actions.restart_device){
            const auto target=*actions.restart_device;actions.restart_device.reset();
            try{
                if(recovery_preparation.valid())throw std::runtime_error("Recovery target verification is already in progress");
                const auto fresh=session?session->snapshot():view.live;std::string why;
                if(!fresh||view.select_slot||!druta::ui::app_target_matches(target,*fresh)||!druta::ui::restart_device_target(*fresh,why,actions.administrator))throw std::runtime_error("Selected GPU changed or is busy. "+why);
                recovery_target=target;actions.recovery_preparing=true;
                recovery_preparation=std::async(std::launch::async,[target,exe=app_executable,hwnd=window]{
                    struct Notify{HWND hwnd;~Notify(){PostMessageW(hwnd,session_update_message,0,0);}} notify{hwnd};
                    druta::ui::DeviceRecoveryRequest request;request.target=druta::ui::resolve_restart_target(target.slot,druta::ui::enumerate_restart_targets());
                    request.uuid=target.uuid;request.parent_pid=GetCurrentProcessId();request.executable=exe;
                    const auto directory=druta::ui::device_recovery_directory();request.receipt=druta::ui::create_device_recovery_receipt(directory);
                    std::string why;if(!druta::ui::valid_device_recovery_request(request,directory,why))throw std::runtime_error(why);return request;
                });
                actions.status="Verifying the selected PnP device for recovery...";
            }catch(const std::exception& e){actions.recovery_preparing=false;actions.status=e.what();}
        }
        if(actions.exit_requested) {actions.exit_requested=false;request_close();return;}
        if(actions.save_report_requested) {
            actions.save_report_requested=false;
            const auto report=actions.report;
            const auto before=session?session->snapshot():view.live;
            if(!report || !before || view.select_slot || !druta::ui::app_target_matches(report->target,*before))
                actions.status="Selected adapter changed; capture its report again before saving.";
            else {
                wchar_t filename[32768]=L"Druta-device-report.txt";OPENFILENAMEW dialog{};dialog.lStructSize=sizeof(dialog);
                dialog.hwndOwner=window;dialog.lpstrFile=filename;dialog.nMaxFile=static_cast<DWORD>(std::size(filename));
                dialog.lpstrFilter=L"Device report (*.txt)\0*.txt\0All files\0*.*\0\0";dialog.lpstrDefExt=L"txt";
                const auto dialog_title = dialog_text("Save selected-device report");
                dialog.lpstrTitle = dialog_title.c_str();
                dialog.Flags=OFN_EXPLORER|OFN_NOCHANGEDIR|OFN_PATHMUSTEXIST|OFN_OVERWRITEPROMPT;
                if(GetSaveFileNameW(&dialog)) {
                    const auto after=session?session->snapshot():view.live;
                    if(!after || view.select_slot || !druta::ui::app_target_matches(report->target,*after))
                        actions.status="Adapter/session changed during the dialog; no report file was written.";
                    else if(report->text.size()<(UINT64_C(1)<<32) && write_bytes(filename,report->text.data(),static_cast<DWORD>(report->text.size())))
                        actions.status="Captured selected-device report saved.";
                    else actions.status="Could not write the selected report file.";
                } else if(CommDlgExtendedError())actions.status="The report save dialog could not open.";
                policy.note_activity(now_seconds());
            }
        }
        if(actions.save_bug_report_requested) {
            actions.save_bug_report_requested=false;
            const auto before=session?session->snapshot():view.live;
            if(!before || view.preview || view.select_slot)
                actions.status="No selected GPU session is available for a bug report.";
            else try {
                const auto report=druta::ui::capture_bug_report(*before,windows_version());
                wchar_t filename[32768]=L"Druta-bug-report.zip";
                OPENFILENAMEW dialog{};dialog.lStructSize=sizeof(dialog);dialog.hwndOwner=window;
                dialog.lpstrFile=filename;dialog.nMaxFile=static_cast<DWORD>(std::size(filename));
                dialog.lpstrFilter=L"Bug report ZIP (*.zip)\0*.zip\0\0";dialog.lpstrDefExt=L"zip";
                const auto dialog_title = dialog_text("Save Druta bug report for GitHub");
                dialog.lpstrTitle = dialog_title.c_str();
                dialog.Flags=OFN_EXPLORER|OFN_NOCHANGEDIR|OFN_PATHMUSTEXIST|OFN_OVERWRITEPROMPT;
                if(GetSaveFileNameW(&dialog)) {
                    const auto after=session?session->snapshot():view.live;
                    if(!after || view.select_slot || !druta::ui::app_target_matches(report.target,*after))
                        actions.status="Adapter/session changed during the dialog; no bug report was saved.";
                    else {
                        const auto zip=druta::ui::encode_bug_report_zip(report);
                        if(write_bytes(filename,zip.data(),static_cast<DWORD>(zip.size())))
                            actions.status="Bug report ZIP saved locally. Review its files before attaching it to GitHub.";
                        else actions.status="Could not write the bug report ZIP.";
                    }
                } else if(CommDlgExtendedError())actions.status="The bug report save dialog could not open.";
                policy.note_activity(now_seconds());
            } catch(const std::exception& error) { actions.status=std::string("Could not create bug report: ")+error.what(); }
        }
        if(actions.second_window) {
            const auto target=*actions.second_window;actions.second_window.reset();
            const auto fresh=session?session->snapshot():view.live;std::string why;
            if(!fresh || view.select_slot || !druta::ui::second_window_launchable(target,*fresh,why))
                actions.status="Second window cancelled: selected adapter changed or its slot/UUID is unverified. "+why;
            else {
                try {
                    auto command=druta::ui::second_window_command(app_executable,target,
                        view.presentation==druta::ui::Presentation::classic);
                    std::vector<wchar_t> buffer(command.begin(),command.end());buffer.push_back(0);
                    STARTUPINFOW startup{};startup.cb=sizeof(startup);PROCESS_INFORMATION process{};
                    if(CreateProcessW(app_executable.c_str(),buffer.data(),nullptr,nullptr,FALSE,0,nullptr,app_directory.c_str(),&startup,&process)) {
                        CloseHandle(process.hThread);CloseHandle(process.hProcess);
                        actions.status="Second window launched for the explicit PCI slot and expected UUID; no tuning was passed.";
                    } else actions.status="Could not launch the selected GPU window (Windows error "+std::to_string(GetLastError())+").";
                } catch(const std::exception& error) {actions.status=error.what();}
            }
        }
    }
    void handoff_power_weights(const druta::ui::PowerWeightReceipt& receipt,druta::ui::PowerWeightOperation operation,
                               bool clock_front, bool classic, bool arm_safe_mode = false, const druta::ui::PowerWeightsIntent* saved_action=nullptr) {
        using namespace druta::ui;
        const auto current=session?session->snapshot():nullptr;
        std::string why;
        if(!current||current->busy||current->opening||current->identity_mismatch||view.select_slot||receipt.identity.slot!=current->selected_slot||(current->data.identity.uuid[0]&&receipt.uuid!=current->data.identity.uuid))
            why="Selected adapter changed or is busy; inspect the saved override again";
        else if(saved_action&&!saved_action->matches_receipt(receipt,current->generation))
            why="The displayed override changed. Inspect the saved override again.";
        else if(receipt.is_maxwell_power()&&!current->data.connected&&
                (operation!=PowerWeightOperation::remove||!saved_action))
            why="Connect the selected GPU before applying or verifying its ceiling override";
        else if(receipt.is_maxwell_power()&&current->data.connected&&receipt.uuid!=current->data.identity.uuid)
            why="The live GPU identity differs from the saved ceiling override";
        else if(receipt.is_pascal_clocks() && operation!=PowerWeightOperation::verify)
            restart_device_target(*current,why,view.app_actions.administrator);
        const bool clock_apply=receipt.is_pascal_clocks() && operation==PowerWeightOperation::apply;
        if(!why.empty()) {
            if(clock_apply) {
                try{cancel_unused_clock_preparation(receipt);}
                catch(const std::exception& e){why+=". ";why+=e.what();}
                if(current && current->selected_slot==receipt.identity.slot && current->data.identity.uuid==receipt.uuid)
                    canceled_clock_refresh=app_target(*current);
            }
            throw std::runtime_error(why);
        }
        PowerWeightHostRequest request;request.receipt_id=receipt.id;request.operation=operation;
        request.parent_pid=GetCurrentProcessId();request.executable=app_executable;
        request.classic=classic;
        request.daily=receipt.is_pascal_clocks()&&clock_front;
        request.arm_safe_mode=arm_safe_mode;
        request.modes={current->data.xoc_known&&current->data.xoc_enabled,
                       current->data.rail_mode_known&&current->data.rail_mode_enabled,current->data.i2c.gate};
        // Gates this window has not yet turned back on stay wanted for the same adapter.
        if(mode_restore&&mode_restore->targets(receipt.identity.slot,receipt.uuid))
            request.modes=request.modes|mode_restore->pending();
        if(!launch_power_weight_host(request,why)) {
            if(clock_apply)canceled_clock_refresh=app_target(*current);
            throw std::runtime_error(why);
        }
        view.power_weights_view.status="Finishing the session; the selected override helper will continue after Druta closes";
        request_close(true);
    }
    // The reads of the BIOS and driver setting editor and of the voltage offset definitions run on
    // the backend thread and leave their result in a job, which the rendering thread collects.
    struct OverrideJob {
        uint64_t completed_actions = 0;
        std::function<void()> deliver;
        std::function<void(const std::string&)> fail;
    };
    druta::ui::overrides::Editor overrides;
    druta::ui::overrides::EditorActions override_actions;
    std::shared_ptr<OverrideJob> override_job;
    uint64_t override_generation = 0;
    std::shared_ptr<OverrideJob> definitions_job;
    uint64_t definitions_generation = 0;
    bool definitions_wanted = false;

    std::shared_ptr<OverrideJob> begin_job(std::function<void(const std::string&)> fail, const char* done,
                                           std::function<void(OverrideJob&, dc_gpu*)> work) {
        using namespace druta::ui;
        const auto current = session ? session->snapshot() : nullptr;
        auto job = std::make_shared<OverrideJob>();
        job->fail = fail;
        Command command;
        command.operation = Command::Operation::gpu_task;
        command.task = std::make_shared<const GpuTask>([job, done, work = std::move(work)](dc_gpu* gpu) -> std::string {
            try {
                work(*job, gpu);
                return done;
            } catch (const std::exception& error) {
                const std::string message = overrides::readable(error);
                job->deliver = [fail = job->fail, message] { fail(message); };
                throw std::runtime_error(message);
            }
        });
        if (current) job->completed_actions = current->completed_actions;
        if (!current || closing || !session->submit(std::move(command), current->generation)) {
            fail("Wait for the selected GPU, then try again.");
            return nullptr;
        }
        return job;
    }
    void collect_job(std::shared_ptr<OverrideJob>& pending) {
        const auto current = session ? session->snapshot() : nullptr;
        // The full read after the action must end too: the helper is not started while the session is busy.
        if (!pending || !current || current->busy || current->completed_actions <= pending->completed_actions) return;
        const auto job = std::move(pending);
        pending.reset();
        if (job->deliver) job->deliver();
        else job->fail("The read did not finish. Try again.");
    }
    void begin_override_job(std::function<void(OverrideJob&, dc_gpu*)> work) {
        if (auto job = begin_job([this](const std::string& message) { overrides.set_error(message); },
                                 "BIOS and driver setting overrides read.", std::move(work)))
            override_job = std::move(job);
    }
    // Closes Druta; the helper changes the registry, restarts the GPU and opens Druta again.
    void launch_override(const druta::ui::overrides::Json& receipt, bool restore, uint64_t generation,
                         const std::function<void(const std::string&)>& fail) {
        using namespace druta::ui;
        try {
            const auto current = session ? session->snapshot() : nullptr;
            std::string why;
            if (!current || closing || view.select_slot || generation != current->generation ||
                overrides::target_of(receipt).slot != current->selected_slot)
                throw std::runtime_error("The selected GPU changed. Read its settings again.");
            if (!restart_device_target(*current, why, view.app_actions.administrator)) throw std::runtime_error(why);
            std::vector<std::wstring> relaunch{view.presentation == Presentation::classic ? L"--classic" : L"--focused",
                                               L"--page", L"advanced"};
            SessionModes modes{current->data.xoc_known && current->data.xoc_enabled,
                               current->data.rail_mode_known && current->data.rail_mode_enabled, current->data.i2c.gate};
            if (mode_restore && mode_restore->targets(current->selected_slot, current->data.identity.uuid))
                modes = modes | mode_restore->pending();
            // The modes return only to a card that can be recognised again.
            if (const std::string& uuid = current->data.identity.uuid; !uuid.empty()) {
                if (modes.xoc) relaunch.push_back(L"--restore-xoc");
                if (modes.rail_limits) relaunch.push_back(L"--restore-rail-limits");
                if (modes.i2c_rail) relaunch.push_back(L"--restore-i2c-rail");
                relaunch.insert(relaunch.end(), {L"--expect-uuid", std::wstring(uuid.begin(), uuid.end())});
            }
            overrides::launch_helper(receipt, restore, relaunch);
            request_close();
        } catch (const std::exception& error) { fail(overrides::readable(error)); }
    }
    // The voltage policy offset definitions: a change of the override engine with its controls
    // beside the offsets.
    void begin_definitions_job(const char* done, std::function<void(OverrideJob&, dc_gpu*)> work) {
        view.voltage_tables_view.status.clear();
        auto job = begin_job([this](const std::string& message) { view.voltage_tables_view.status = message; },
                             done, std::move(work));
        if (job) definitions_job = std::move(job);
    }
    void show_definitions(const druta::ui::overrides::ScaffoldStatus& status) {
        using druta::ui::VoltageDefinitions;
        using Found = druta::ui::overrides::ScaffoldStatus::State;
        view.voltage_tables_view.definitions = {
            status.state == Found::installed ? VoltageDefinitions::State::installed :
            status.state == Found::available ? VoltageDefinitions::State::available : VoltageDefinitions::State::unavailable,
            !status.receipt.is_null(), status.message};
    }
    void install_definitions() {
        using namespace druta::ui;
        begin_definitions_job("Voltage offset definitions prepared.", [this](OverrideJob& job, dc_gpu* gpu) {
            overrides::WindowsHost host;
            overrides::Json edit;
            edit[overrides::kScaffoldChanges] = "all";
            const overrides::Json receipt = overrides::prepare(gpu, edit, host);
            job.deliver = [this, fail = job.fail, receipt] { launch_override(receipt, false, definitions_generation, fail); };
        });
    }
    void remove_definitions() {
        using namespace druta::ui;
        begin_definitions_job("Voltage offset definitions checked.", [this](OverrideJob& job, dc_gpu* gpu) {
            overrides::WindowsHost host;
            const auto status = overrides::scaffold_status(gpu, host);
            job.deliver = [this, fail = job.fail, status] {
                show_definitions(status);
                if (status.receipt.is_null()) fail("The offset definitions cannot be removed now.");
                else launch_override(status.receipt, true, definitions_generation, fail);
            };
        });
    }
    void update_definitions() {
        using namespace druta::ui;
        const auto current = session->snapshot();
        if (definitions_generation != current->generation) {
            definitions_generation = current->generation;
            definitions_job.reset();
            definitions_wanted = false;
        }
        collect_job(definitions_job);
        if (!definitions_wanted || definitions_job || current->busy || current->opening || !current->data.connected) return;
        definitions_wanted = false;
        begin_definitions_job("Voltage offset definitions checked.", [this](OverrideJob& job, dc_gpu* gpu) {
            overrides::WindowsHost host;
            job.deliver = [this, status = overrides::scaffold_status(gpu, host)] { show_definitions(status); };
        });
    }
    void draw_overrides() {
        using namespace druta::ui;
        const auto current = session ? session->snapshot() : nullptr;
        const uint64_t generation = current ? current->generation : 0;
        const bool ready = current && current->data.connected && !current->opening && !closing && !view.select_slot;
        if (override_generation != generation) {
            overrides = overrides::Editor{};
            override_job.reset();
            override_generation = 0;
            if (ready && !current->busy) { // find what Restore would undo
                override_generation = generation;
                overrides.begin(overrides::Editor::State::reading);
                begin_override_job([this](OverrideJob& job, dc_gpu* gpu) {
                    overrides::WindowsHost host;
                    auto data = std::make_shared<overrides::EditorData>(overrides::read_recovery(gpu, host));
                    job.deliver = [this, data] { overrides.set_data(std::move(*data)); };
                });
            }
        }
        collect_job(override_job);
        override_actions.administrator = view.app_actions.administrator;
        override_actions.unlocked = view.controls_unlocked;
        override_actions.busy = !ready || current->busy;
        overrides::draw_editor(overrides, override_actions);
    }
    void connect_overrides() {
        using namespace druta::ui;
        override_actions.refresh = [this] {
            begin_override_job([this](OverrideJob& job, dc_gpu* gpu) {
                overrides::WindowsHost host;
                auto data = std::make_shared<overrides::EditorData>(overrides::read_editor(gpu, host));
                job.deliver = [this, data] { overrides.set_data(std::move(*data)); };
            });
        };
        override_actions.prepare = [this](overrides::Json edit) {
            begin_override_job([this, edit = std::move(edit)](OverrideJob& job, dc_gpu* gpu) {
                overrides::WindowsHost host;
                auto receipt = std::make_shared<overrides::Json>(overrides::prepare(gpu, edit, host));
                job.deliver = [this, receipt] { overrides.set_prepared(std::move(*receipt)); };
            });
        };
        const auto launch = [this](const overrides::Json& receipt, bool restore) {
            launch_override(receipt, restore, override_generation,
                            [this](const std::string& message) { overrides.set_error(message); });
        };
        override_actions.apply = [launch](overrides::Json receipt) { launch(receipt, false); };
        override_actions.restore = [launch](overrides::Json receipt) { launch(receipt, true); };
        view.draw_overrides = [this] { draw_overrides(); };
    }
    void consume_power_weights() {
        using namespace druta::ui;
        if(!session||closing){view.power_weights_intents.clear();return;}
        const auto current=session->snapshot();
        if(canceled_clock_refresh) {
            if(!app_target_matches(*canceled_clock_refresh,*current))canceled_clock_refresh.reset();
            else if(!current->busy&&!current->opening&&!view.select_slot) {
                Command read;read.operation=view.page==Page::timings?Command::Operation::pascal_timing_read:Command::Operation::pascal_clock_read;
                if(session->submit(read,current->generation,true)) {
                    view.power_weights_saved.reset();
                    canceled_clock_refresh.reset();
                }
            }
        }
        auto selected_receipt=current->data.power_weights?current->data.power_weights->receipt:std::shared_ptr<const PowerWeightReceipt>{};
        if(!selected_receipt&&view.power_weights_saved)selected_receipt=view.power_weights_saved->receipt;
        if(selected_receipt&&(current->identity_mismatch||selected_receipt->identity.slot!=current->selected_slot||(current->data.identity.uuid[0]&&selected_receipt->uuid!=current->data.identity.uuid)))selected_receipt.reset();
        if(!weight_initial_receipt.empty()&&!current->opening&&!current->busy){
            sync_power_weights_view(view.power_weights_view,current->data.power_weights.get(),current->generation);
            const auto id=std::move(weight_initial_receipt);weight_initial_receipt.clear();
            bool clock_result=false,timing_result=false,feedback_result=false,ceiling_result=false;
            view.returned_feedback.reset();
            try{auto receipt=read_weight_receipt({},id);if(receipt.identity.slot!=weight_expected_slot||receipt.uuid!=weight_expected_uuid)throw std::runtime_error("Saved override belongs to another startup target");
                clock_result=receipt.is_pascal_clocks();
                feedback_result=receipt.feedback_edit.has_value();
                ceiling_result=receipt.is_maxwell_power();
                timing_result=clock_result && weight_reopen_page!=Page::daily && receipt_timing_sample(receipt,PascalTimingPhase::applied).has_value();
                auto data=std::make_shared<PowerWeightsData>();
                if(clock_result){
                    auto active=discover_weight_receipt({},receipt.identity.slot,receipt.uuid);
                    data->receipt_from_active_pointer=active.has_value();
                    if((!active || active->id!=receipt.id) && unused_clock_preparation(receipt))
                        view.power_weights_view.status=receipt.message.empty()?"Clock changes were canceled before activation":receipt.message;
                    if(active) data->receipt=std::make_shared<const PowerWeightReceipt>(std::move(*active));
                    else if(receipt.phase=="removed") data->receipt=std::make_shared<const PowerWeightReceipt>(std::move(receipt));
                }else if(feedback_result&&receipt.phase!="removed"){
                    const auto active=discover_weight_receipt({},weight_expected_slot,weight_expected_uuid);
                    if(!active||active->id!=id||!active->feedback_edit||active->uuid!=weight_expected_uuid||
                       active->identity.slot!=weight_expected_slot||active->windows.slot!=weight_expected_slot||
                       active->windows.instance_id.empty()||active->windows.driver_key.empty()||
                       active->windows.instance_id!=receipt.windows.instance_id||active->windows.driver_key!=receipt.windows.driver_key)
                        throw std::runtime_error("Returned feedback receipt is no longer active for this Windows device");
                    data->receipt=std::make_shared<const PowerWeightReceipt>(*active);
                    data->receipt_from_active_pointer=true;
                    view.returned_feedback=data->receipt;
                } else {
                    data->receipt=std::make_shared<const PowerWeightReceipt>(std::move(receipt));
                }
                if(data->receipt) data->receipt_message=data->receipt->phase+": "+data->receipt->message;
                view.power_weights_saved=std::move(data);
            }catch(const std::exception& e){view.power_weights_view.status=e.what();}
            view.page=timing_result?Page::timings:clock_result?weight_reopen_page:Page::advanced;
            view.open_board_maximum_requested=ceiling_result;
            view.open_power_weights_requested=!clock_result&&!feedback_result&&!ceiling_result;view.open_pascal_clocks_requested=clock_result&&!timing_result;
            if(feedback_result){
                view.open_power_integral_requested=true;
                if(current->data.connected&&current->selected_slot==weight_expected_slot&&current->data.identity.uuid==weight_expected_uuid){
                    Command read;read.operation=Command::Operation::power_integral_read;
                    session->submit(read,current->generation,true);
                }
            }
            if(clock_result && current->data.connected && !current->busy &&
               current->selected_slot==weight_expected_slot && current->data.identity.uuid==weight_expected_uuid){
                Command read;
                read.operation=Command::Operation::pascal_clock_read;
                view.pascal_clock_view.sync(current->generation);
                if (session->submit(read,current->generation,true)) ++view.pascal_clock_view.automatic_reads;
            }
        }
        if(weight_prepare_pending){
            const auto pending=*weight_prepare_pending;
            if(current->generation!=pending.generation){weight_prepare_pending.reset();(pending.feedback?view.power_integral_view.status:view.power_weights_view.status)="Adapter changed; saved override was not activated";}
            else if(!current->busy&&current->completed_actions>pending.actions){
                weight_prepare_pending.reset();
                try{if(current->last_action_operation!=pending.operation||!current->last_action_ok||!current->data.power_weights||!current->data.power_weights->receipt)
                    throw std::runtime_error("Activation preparation did not complete; inspect the saved override for details");
                    const auto& saved=current->data.power_weights->receipt->feedback_edit;
                    if(pending.feedback&&!view.controls_unlocked)
                        throw std::runtime_error("Controls were locked. The prepared feedback override is available for inspection.");
                    if(bool(saved)!=bool(pending.feedback)||(saved&&(saved->policy!=pending.feedback->policy||
                       saved->expected_raw!=pending.feedback->expected_raw||saved->requested_raw!=pending.feedback->requested_raw||
                       saved->lower!=pending.feedback->lower)))
                        throw std::runtime_error("Prepared feedback edit differs from the reviewed request");
                    handoff_power_weights(*current->data.power_weights->receipt,PowerWeightOperation::apply,
                                          pending.front,pending.classic,pending.arm_safe_mode);
                }catch(const std::exception& e){(pending.feedback?view.power_integral_view.status:view.power_weights_view.status)=e.what();}
            }
        }
        auto intents=std::move(view.power_weights_intents);view.power_weights_intents.clear();
        for(auto& intent:intents)try{
            if(closing||weight_prepare_pending||current->busy||view.select_slot)throw std::runtime_error("Wait for the current operation");
            const bool clock_request = intent.operation == PowerWeightsIntent::Operation::read_clocks || intent.operation == PowerWeightsIntent::Operation::read_firmware_timings ||
                intent.operation == PowerWeightsIntent::Operation::prepare_clocks;
            if (clock_request && (!view.live || view.live->generation != current->generation))
                throw std::runtime_error("Selected GPU session changed. Read the clock table again.");
            view.power_weights_view.status.clear();Command command;
            switch(intent.operation){
            case PowerWeightsIntent::Operation::feedback:{
                if(!intent.feedback)throw std::runtime_error("Missing feedback action");
                const auto& action=*intent.feedback;
                if(action.action==PowerIntegralAction::firmware_undo&&!current->data.connected){
                    PowerIntegralViewContext recovery;
                    recovery.generation=current->generation;recovery.slot=current->selected_slot;
                    recovery.uuid=current->data.identity.uuid;recovery.busy=current->busy||current->opening;
                    recovery.identity_mismatch=current->identity_mismatch;
                    recovery.unlocked=view.controls_unlocked;recovery.returned_feedback=view.returned_feedback.get();
                    if(!can_undo_disconnected_feedback(action,recovery,selected_receipt.get()))
                        throw std::runtime_error("Disconnected recovery requires the feedback receipt returned for this GPU");
                    const auto active=discover_weight_receipt({},recovery.slot,view.returned_feedback->uuid);
                    if(!active||!can_undo_disconnected_feedback(action,recovery,&*active))
                        throw std::runtime_error("The active Windows feedback receipt changed before Undo");
                    handoff_power_weights(*active,PowerWeightOperation::remove,false,view.presentation==Presentation::classic);
                    continue;
                }
                if(action.generation!=current->generation||action.slot!=current->selected_slot||action.uuid.empty()||
                   action.uuid!=current->data.identity.uuid||!current->data.connected)
                    throw std::runtime_error("Selected GPU changed. Read the feedback table again.");
                view.power_integral_view.status.clear();
                if(action.action==PowerIntegralAction::firmware_inspect){
                    view.power_weights_saved.reset();
                    command.operation=Command::Operation::power_weights_inspect;
                    break;
                }
                if(action.action==PowerIntegralAction::firmware_undo||action.action==PowerIntegralAction::firmware_resume){
                    if(!view.controls_unlocked||!selected_receipt||!selected_receipt->feedback_edit||
                       selected_receipt->id!=action.receipt_id||selected_receipt->phase=="removed")
                        throw std::runtime_error("Read the selected GPU's saved feedback override again");
                    const bool resume=action.action==PowerIntegralAction::firmware_resume;
                    if(resume&&(selected_receipt->phase!="prepared"||selected_receipt->uncertain||!selected_receipt->issued_names.empty()))
                        throw std::runtime_error("This saved feedback override cannot be activated");
                    handoff_power_weights(*selected_receipt,resume?PowerWeightOperation::apply:PowerWeightOperation::remove,
                                          false,view.presentation==Presentation::classic);
                    continue;
                }
                const auto& table=current->data.power_integral;
                if(!table||!table->current||(selected_receipt&&selected_receipt->phase!="removed"))
                    throw std::runtime_error("Read current feedback defaults and inspect the saved override");
                const auto row=std::find_if(table->rows.begin(),table->rows.end(),[&](const auto& r){return r.policy==action.policy;});
                const bool lower=action.field==PowerIntegralField::lower;
                if(row==table->rows.end()||!row->compact_defaults||row->type||row->channel||row->unit||
                   row->binding!=action.firmware_binding||(lower?row->reported_lower:row->reported_upper)!=action.expected||
                   action.raw==action.expected||action.raw<row->reported_lower||action.raw>row->reported_upper||(!lower&&!action.raw))
                    throw std::runtime_error("The selected board feedback default changed. Read and preview again.");
                command.firmware_feedback_edit=std::make_shared<const FirmwareFeedbackEdit>(
                    FirmwareFeedbackEdit{action.policy,action.expected,uint16_t(action.raw),lower});
                if(action.action==PowerIntegralAction::firmware_preview){
                    command.operation=Command::Operation::firmware_feedback_preview;break;
                }
                if(action.action!=PowerIntegralAction::firmware_apply||!view.controls_unlocked)
                    throw std::runtime_error("Unlock controls before applying the feedback override");
                const auto preview=current->data.power_weights?current->data.power_weights->preview:nullptr;
                if(!preview||!preview->ok||preview->no_change||!preview->feedback_edit||action.preview_sha256.empty()||
                   preview->expected_image_sha256!=action.preview_sha256||preview->feedback_edit->policy!=action.policy||
                   preview->feedback_edit->expected_raw!=action.expected||preview->feedback_edit->requested_raw!=action.raw||
                   preview->feedback_edit->lower!=lower)
                    throw std::runtime_error("Feedback preview changed. Review the new image before applying.");
                command.operation=Command::Operation::power_weights_prepare;command.enabled=true;
                command.feedback_preview_sha256=action.preview_sha256;
                break;
            }
            case PowerWeightsIntent::Operation::read_firmware_timings:
                view.power_weights_saved.reset();
                command.operation=Command::Operation::pascal_timing_read;break;
            case PowerWeightsIntent::Operation::read_clocks:
                view.power_weights_saved.reset();
                command.operation=Command::Operation::pascal_clock_read;break;
            case PowerWeightsIntent::Operation::prepare_clocks:{
                std::string why;
                if(!restart_device_target(*current,why,view.app_actions.administrator))throw std::runtime_error(why);
                command.operation=Command::Operation::pascal_clock_prepare;
                command.enabled=view.controls_unlocked;
                command.pascal_clock_edits=std::make_shared<const std::vector<PascalClockEdit>>(std::move(intent.clock_edits));break;}
            case PowerWeightsIntent::Operation::read:command.operation=Command::Operation::power_weights_read;break;
            case PowerWeightsIntent::Operation::maxwell_read:command.operation=Command::Operation::maxwell_power_read;break;
            case PowerWeightsIntent::Operation::maxwell_preview:
                if(!intent.maxwell_edit)throw std::runtime_error("Read and select a Maxwell power-table maximum first");
                command.operation=Command::Operation::maxwell_power_preview;
                command.maxwell_power_edit=std::make_shared<const MaxwellPowerEdit>(*intent.maxwell_edit);break;
            case PowerWeightsIntent::Operation::preview:command.operation=Command::Operation::power_weights_preview;command.power_weight_requests=std::make_shared<const std::vector<PowerWeightRequest>>(std::move(intent.requests));break;
            case PowerWeightsIntent::Operation::inspect:
                if(!current->data.connected&&selected_receipt){const auto found=discover_weight_receipt({},selected_receipt->identity.slot,selected_receipt->uuid);auto data=std::make_shared<PowerWeightsData>();
                    data->receipt=found?std::make_shared<const PowerWeightReceipt>(*found):nullptr;data->receipt_from_active_pointer=found.has_value();data->receipt_message=found?found->phase+": "+found->message:"No active override remains";view.power_weights_view.status=data->receipt_message;view.power_weights_saved=std::move(data);continue;}
                view.power_weights_saved.reset();command.operation=Command::Operation::power_weights_inspect;break;
            case PowerWeightsIntent::Operation::prepare:command.operation=Command::Operation::power_weights_prepare;command.enabled=view.controls_unlocked;break;
            default:
                if(!selected_receipt||!intent.matches_receipt(*selected_receipt,current->generation))throw std::runtime_error("The displayed override changed. Inspect the saved override again.");
                if(intent.operation==PowerWeightsIntent::Operation::verify&&selected_receipt->is_maxwell_power()&&!current->data.connected)
                    throw std::runtime_error("Connect the selected GPU before verifying its saved ceiling override");
                if(intent.operation==PowerWeightsIntent::Operation::activate_saved&&!current->data.connected)throw std::runtime_error("Connect the selected GPU before activation");
                if(selected_receipt->feedback_edit)throw std::runtime_error("Use the feedback panel for this firmware override");
                if(intent.operation!=PowerWeightsIntent::Operation::verify&&!view.controls_unlocked)throw std::runtime_error("Unlock controls before activation or removal");
                handoff_power_weights(*selected_receipt,intent.operation==PowerWeightsIntent::Operation::remove?PowerWeightOperation::remove:intent.operation==PowerWeightsIntent::Operation::verify?PowerWeightOperation::verify:PowerWeightOperation::apply,
                                      intent.clock_front,view.presentation==Presentation::classic,false,&intent);continue;
            }
            if(!submit_command(command,current->generation))throw std::runtime_error("Session changed before the request was queued");
            if(command.operation==Command::Operation::power_weights_prepare||command.operation==Command::Operation::pascal_clock_prepare){
                weight_prepare_pending=OverridePreparation{current->generation,current->completed_actions,command.operation,
                    intent.clock_front,view.presentation==Presentation::classic,
                    command.operation==Command::Operation::pascal_clock_prepare && intent.arm_safe_mode,command.firmware_feedback_edit};
                (intent.feedback?view.power_integral_view.status:view.power_weights_view.status)="Saving the recovery record before activation...";}
        }catch(const std::exception& e){(intent.feedback?view.power_integral_view.status:view.power_weights_view.status)=e.what();}
    }
    void consume_appearance() {
        using namespace druta::ui;
        auto& prefs = view.appearance;
        if (prefs.choose_skin) {
            prefs.choose_skin = false;
            std::vector<wchar_t> path(32768);
            OPENFILENAMEW dialog{};
            dialog.lStructSize = sizeof(dialog);
            dialog.hwndOwner = window;
            dialog.lpstrFile = path.data();
            dialog.nMaxFile = static_cast<DWORD>(path.size());
            const auto folder = std::filesystem::path(current_executable()).parent_path();
            dialog.lpstrInitialDir = folder.c_str();
            dialog.lpstrFilter = L"Druta (*.druta-theme)\0*.druta-theme\0*.*\0*.*\0\0";
            const auto title = dialog_text("Load custom skin...");
            dialog.lpstrTitle = title.c_str();
            dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
            if (GetOpenFileNameW(&dialog)) {
                if (prefs.load(path.data())) prefs.changed = true;
            } else if (CommDlgExtendedError()) prefs.error = "Could not open the file picker.";
            policy.note_activity(now_seconds());
        }
        if (prefs.guide != Appearance::Guide::none) {
            const auto file = prefs.guide == Appearance::Guide::themes ? L"THEMES.md" : L"TRANSLATIONS.md";
            prefs.guide = Appearance::Guide::none;
            const auto path = std::filesystem::path(current_executable()).parent_path() / file;
            if (reinterpret_cast<INT_PTR>(ShellExecuteW(window, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
                prefs.error = "Open the Markdown guide in the folder with druta-ui.exe.";
        }
        if (prefs.changed) {
            prefs.changed = false;
            if (!view.preview) {
                try { prefs.save(appearance_path()); }
                catch (const std::exception&) { prefs.error = "Could not save appearance settings."; }
            }
        }
    }
    void consume_actions() {
        consume_appearance();
        consume_app_actions();
        if (!closing) consume_expert_library();
        if (!session || closing) { view.commands.clear(); return; }
        consume_quick_profile_assignment();
        consume_toolbar_save_preferences();
        consume_toolbar_save();
        configure_startup();
        consume_profile_catalog();
        consume_voltage_controls();update_definitions();consume_saving_controls();consume_policy_profiles();consume_power_weights();
        // Python logs the rail Link toggle as "[ok] rail ceilings ...": a log line only.
        for(const auto& note:view.advanced_view.log_notes)session->note(true,note);
        view.advanced_view.log_notes.clear();
        if(view.import_policy_annotations){
            view.import_policy_annotations=false;
            try{
                const auto before=session->snapshot();wchar_t path[32768]{};OPENFILENAMEW dialog{};dialog.lStructSize=sizeof(dialog);dialog.hwndOwner=window;
                dialog.lpstrFile=path;dialog.nMaxFile=static_cast<DWORD>(std::size(path));dialog.lpstrFilter=L"Python policy labels (*.json)\0*.json\0\0";
                const auto dialog_title = dialog_text("Import Python display labels");
                dialog.lpstrTitle = dialog_title.c_str();dialog.Flags=OFN_EXPLORER|OFN_NOCHANGEDIR|OFN_PATHMUSTEXIST|OFN_FILEMUSTEXIST;
                if(GetOpenFileNameW(&dialog)){
                    const auto document=read_card_profile(path, *session);const auto current=session->snapshot();
                    if(before->generation!=current->generation||!current->data.scoped_profiles)throw std::runtime_error("Refresh policies for the selected GPU before importing labels");
                    const auto count=druta::ui::import_python_policy_names(document,*current->data.scoped_profiles,view.policy_annotations);
                    view.save_policy_annotations=count!=0;view.policy_workspace.status=std::to_string(count)+" matching policy labels imported";
                }else if(CommDlgExtendedError())throw std::runtime_error("Policy label file dialog failed");
                policy.note_activity(now_seconds());
            }catch(const std::exception& e){view.policy_workspace.status=e.what();}
        }
        save_policy_notes();
        if(druta::ui::take_shunt_save_request(view.shunt)) {
            try {
                view.shunt.config.save();view.shunt.dirty=false;
                view.shunt.status="Shunt display configuration saved; board-power requests are unchanged.";
            } catch(const std::exception& error) { view.shunt.status=error.what(); }
        }
        if (view.select_slot) {
            druta::ui::crash_reporter_selection(*view.select_slot);
            session->select_device(*view.select_slot);
            view.select_slot.reset();
        }
        if (view.reconnect_requested) {
            view.reconnect_requested = false;
            session->reconnect();
        }
        if (view.capability_refresh_requested || view.refresh_requested) {
            session->request_poll(view.capability_refresh_requested ? druta::ui::PollKind::capabilities : druta::ui::PollKind::details);
            view.capability_refresh_requested = view.refresh_requested = false;
        }
        if (view.i2c_cancel_requested) {
            view.i2c_cancel_requested=false;
            if (view.live) session->cancel_i2c_discovery(view.live->generation);
        }
        if(i2c_save_waiting) {
            const auto snap=session->snapshot();
            if(snap->generation!=i2c_save_generation || snap->data.i2c.selection_revision!=i2c_save_selection) i2c_save_waiting=false;
            else if(!snap->busy && snap->completed_actions>i2c_save_action) {
                i2c_save_waiting=false;
                if(snap->last_action_operation==druta::ui::Command::Operation::i2c_prepare_profile && snap->last_action_ok)
                    i2c_profile_dialog(true,*snap);
            }
        }
        if(view.i2c_save_profile_requested || view.i2c_load_profile_requested) {
            const bool save=view.i2c_save_profile_requested;
            view.i2c_save_profile_requested=view.i2c_load_profile_requested=false;
            if(view.live && !i2c_save_waiting) {
                if(save) {
                    const auto& snap=*view.live;druta::ui::Command c;c.operation=druta::ui::Command::Operation::i2c_prepare_profile;
                    c.i2c_route=snap.data.i2c.selected;c.i2c_family=snap.data.i2c.family;c.i2c_selection_revision=snap.data.i2c.selection_revision;
                    i2c_save_generation=snap.generation;i2c_save_selection=c.i2c_selection_revision;i2c_save_action=snap.completed_actions;
                    i2c_save_waiting=submit_command(c,snap.generation);
                } else i2c_profile_dialog(false,*view.live);
            }
        }
        timing_setup.consume(*session,view,window);
        if (view.timing_save_profile_requested || view.timing_load_profile_requested) {
            const bool save=view.timing_save_profile_requested;
            view.timing_save_profile_requested=view.timing_load_profile_requested=false;
            const auto before=session->snapshot(); const auto staged=view.timings_view.staged;
            const bool classic=view.presentation==druta::ui::Presentation::classic;
            wchar_t path[32768]{}; OPENFILENAMEW dialog{}; dialog.lStructSize=sizeof(dialog);
            dialog.hwndOwner=window; dialog.lpstrFile=path; dialog.nMaxFile=static_cast<DWORD>(std::size(path));
            dialog.lpstrFilter=L"Druta timing profile (*.json)\0*.json\0\0"; dialog.lpstrDefExt=L"json";
            const auto dialog_title = dialog_text(save ? "Save captured timings with staged fields" : "Load timing fields into draft");
            dialog.lpstrTitle = dialog_title.c_str();
            dialog.Flags=OFN_EXPLORER|OFN_NOCHANGEDIR|OFN_PATHMUSTEXIST|(save?OFN_OVERWRITEPROMPT:OFN_FILEMUSTEXIST);
            // Released 1.9.1 open_timing_profile: Classic refuses before the
            // picker, then opens it in the profile library's timings folder
            // with its own title, filter and default name.
            std::string refusal; druta::ui::TimingProfileDialog picker;
            if (classic) {
                refusal=druta::ui::classic_timing_profile_refusal(view.timings_view,before->data.timings.get(),save);
                if (refusal.empty()) try {
                    const auto directories=druta::ui::discover_profile_directories();
                    const auto library=std::find_if(directories.begin(),directories.end(),[](const auto& d){return d.writable;});
                    if (library==directories.end()) throw std::runtime_error("no writable profile library");
                    picker=druta::ui::classic_timing_profile_dialog(save,library->path);
                } catch (const std::exception& error) { refusal=std::string("Cannot open the timing profile folder: ")+error.what(); }
                if (refusal.empty()) {
                    wcscpy_s(path,picker.file.c_str()); dialog.lpstrInitialDir=picker.folder.c_str(); dialog.lpstrTitle=picker.title.c_str();
                    dialog.lpstrFilter=L"Timing profiles (*.json)\0*.json\0\0";
                    druta::ui::note_timing_profile(view.timings_view,"Choose a timing profile file...",true);
                }
            }
            const BOOL selected=refusal.empty()&&(save?GetSaveFileNameW(&dialog):GetOpenFileNameW(&dialog));
            if (!refusal.empty()) druta::ui::note_timing_profile(view.timings_view,refusal,false);
            else if (selected) {
                try {
                    const auto current=session->snapshot();
                    if (current->generation!=before->generation || !before->data.timings || !current->data.timings ||
                        current->data.timings->helper_path!=before->data.timings->helper_path ||
                        current->data.timings->helper_token!=before->data.timings->helper_token)
                        throw std::runtime_error("Timing helper or adapter changed while choosing the profile");
                    if (save) {
                        auto request=std::make_shared<druta::ui::TimingEditorRequest>(); request->fields=staged;
                        druta::ui::Command command; command.operation=druta::ui::Command::Operation::timings_save_profile;
                        command.profile_path=path; command.timing_editor=std::move(request);
                        if (!submit_command(command,before->generation)) throw std::runtime_error("Session is busy; timings were not saved");
                        // Classic keeps released 1.9.1's line until the save reports (consume_timing_profile_save).
                        if (!classic) druta::ui::note_timing_profile(view.timings_view,"Capturing timings; save result appears in the operation log.",true);
                        timing_save_wait=TimingSaveWait{current->generation,current->completed_actions,path_utf8(path)};
                    } else {
                        const auto document=read_card_profile(path, *session);
                        const auto fresh=session->snapshot();
                        if (fresh->generation!=before->generation || !fresh->data.timings)
                            throw std::runtime_error("Selected session changed while loading timings");
                        druta::ui::stage_timing_profile(document,*fresh->data.timings,view.timings_view,classic,path_utf8(path));
                    }
                } catch (const std::exception& error) { druta::ui::note_timing_profile(view.timings_view,error.what(),false); }
            } else if (const auto error=CommDlgExtendedError()) druta::ui::note_timing_profile(view.timings_view,"Timing profile dialog failed (Windows error "+std::to_string(error)+").",false);
            // Released 1.9.1 poll_timing_profile says a cancelled picker; Focused said nothing.
            else if (classic) druta::ui::note_timing_profile(view.timings_view,"File selection cancelled.",true);
            policy.note_activity(now_seconds());
        }
        if (view.save_profile_requested || view.load_profile_requested) {
            const bool save = view.save_profile_requested;
            view.save_profile_requested = view.load_profile_requested = false;
            wchar_t path[32768]{};
            OPENFILENAMEW dialog{}; dialog.lStructSize = sizeof(dialog);
            dialog.hwndOwner = window; dialog.lpstrFile = path;
            dialog.nMaxFile = static_cast<DWORD>(std::size(path));
            dialog.lpstrFilter = L"Druta daily settings (*.json)\0*.json\0All files\0*.*\0\0";
            dialog.lpstrDefExt = L"json";
            const auto dialog_title = dialog_text(save ? "Save current daily settings" : "Apply saved daily settings");
            dialog.lpstrTitle = dialog_title.c_str();
            dialog.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST |
                (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
            const BOOL selected = save ? GetSaveFileNameW(&dialog) : GetOpenFileNameW(&dialog);
            if (selected && view.live) {
                druta::ui::Command command;
                command.operation = save ? druta::ui::Command::Operation::save_profile
                                         : druta::ui::Command::Operation::load_profile;
                command.profile_path = path;
                submit_command(command, view.live->generation);
            } else if (const auto error = CommDlgExtendedError()) {
                const std::wstring message = L"The profile dialog could not open (Windows error " + std::to_wstring(error) + L").";
                MessageBoxW(window, message.c_str(), L"Druta", MB_OK | MB_ICONERROR);
            }
            policy.note_activity(now_seconds());
        }
        if (view.scoped_profile_view.save_requested || view.scoped_profile_view.load_requested) {
            auto& workspace = view.scoped_profile_view;
            const bool save = workspace.save_requested;
            workspace.save_requested = workspace.load_requested = false;
            const auto before = session->snapshot();
            const auto selection = workspace.selection;
            wchar_t path[32768]{}; OPENFILENAMEW dialog{}; dialog.lStructSize = sizeof(dialog);
            dialog.hwndOwner = window; dialog.lpstrFile = path; dialog.nMaxFile = static_cast<DWORD>(std::size(path));
            dialog.lpstrFilter = L"Druta selected rail/power requests (*.json)\0*.json\0\0"; dialog.lpstrDefExt = L"json";
            const auto dialog_title = dialog_text(save ? "Save selected configured requests" : "Preview selected rail/power requests");
            dialog.lpstrTitle = dialog_title.c_str();
            dialog.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST | (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
            const BOOL selected = save ? GetSaveFileNameW(&dialog) : GetOpenFileNameW(&dialog);
            if (selected) {
                try {
                    if (session->snapshot()->generation != before->generation) throw std::runtime_error("Selected adapter changed while choosing the profile");
                    if (save) {
                        auto request = std::make_shared<druta::ui::ScopedProfileRequest>(); request->selection = selection;
                        druta::ui::Command command; command.operation = druta::ui::Command::Operation::save_scoped_profile;
                        command.profile_path = path; command.scoped_profile = std::move(request);
                        const auto action_baseline = session->snapshot();
                        if (!submit_command(command, before->generation)) throw std::runtime_error("Session is busy; profile was not saved");
                        druta::ui::mark_scoped_profile_pending(workspace, *action_baseline, command.operation, true);
                        workspace.status = "Capturing selected requests; save result appears in the operation log.";
                    } else {
                        const auto document = read_card_profile(path, *session);
                        const auto current = session->snapshot();
                        if (current->generation != before->generation) throw std::runtime_error("Selected adapter changed while reading the profile");
                        druta::ui::sync_scoped_profile_view(workspace, current->generation);
                        if (current->data.scoped_profiles) druta::ui::stage_scoped_profile(document, *current->data.scoped_profiles, workspace);
                        else { workspace.loaded_document = document; workspace.plan.reset(); workspace.status = "Refresh requests to preview this profile."; }
                    }
                } catch (const std::exception& error) { workspace.status = error.what(); }
            } else if (const auto error = CommDlgExtendedError()) workspace.status = "Profile dialog failed (Windows error " + std::to_string(error) + ").";
            policy.note_activity(now_seconds());
        }
        if (view.save_curve_profile_requested || view.load_curve_profile_requested) {
            const bool save = view.save_curve_profile_requested;
            view.save_curve_profile_requested = view.load_curve_profile_requested = false;
            const auto generation = view.live ? view.live->generation : 0;
            wchar_t path[32768]{}; OPENFILENAMEW dialog{}; dialog.lStructSize = sizeof(dialog);
            dialog.hwndOwner = window; dialog.lpstrFile = path; dialog.nMaxFile = static_cast<DWORD>(std::size(path));
            dialog.lpstrFilter = L"Druta V/F curve (*.json)\0*.json\0\0"; dialog.lpstrDefExt = L"json";
            const auto dialog_title = dialog_text(save ? "Save configured V/F curve" : "Load V/F curve into draft");
            dialog.lpstrTitle = dialog_title.c_str();
            dialog.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST | (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
            const BOOL selected = save ? GetSaveFileNameW(&dialog) : GetOpenFileNameW(&dialog);
            if (selected) {
                try {
                    const auto current = session->snapshot();
                    if (current->generation != generation) throw std::runtime_error("Adapter changed while selecting the curve profile");
                    if (save) {
                        druta::ui::Command command; command.operation = druta::ui::Command::Operation::save_curve_profile;
                        command.profile_path = path;
                        if (!submit_command(command, generation)) throw std::runtime_error("Session is busy; curve profile was not saved");
                        queue_note(view.curve_profile_status, "Capturing configured curve; outcome appears in the operation log.", *current, true);
                    } else {
                        if (view.curve_entry_dirty) throw std::runtime_error("Finish or revert the current numeric curve edit before loading");
                        const auto document = read_card_profile(path, *session);
                        const auto loaded_snapshot = session->snapshot();
                        if (loaded_snapshot->generation != generation) throw std::runtime_error("Adapter changed while reading the curve profile");
                        druta::ui::stage_curve_profile(document, *loaded_snapshot, view.curve_draft);
                        view.curve_profile_status = "Profile staged locally. Review the curve and consequences, then Apply; Undo edit restores the prior draft.";
                        view.curve_entry_dirty = false; view.curve_entry_editing = false; view.curve_fit_requested = true;
                        const auto& points = view.curve_draft.draft();
                        const auto point = std::find_if(points.begin(), points.end(), [&](const auto& p) { return p.idx == view.selected_curve_point; });
                        if (point != points.end()) {
                            view.curve_frequency_mhz = point->freq_mhz;
                            view.curve_delta_mhz = static_cast<double>(point->delta_khz) / (1000.0 * view.curve_draft.freq_div());
                        }
                    }
                } catch (const std::exception& error) { view.curve_profile_status = error.what(); }
            } else if (const auto error = CommDlgExtendedError()) {
                view.curve_profile_status = "Curve profile dialog failed (Windows error " + std::to_string(error) + ").";
            }
            policy.note_activity(now_seconds());
        }
        if(view.timing_capture_cancel_requested){
            view.timing_capture_cancel_requested=false;
            if(view.live)session->cancel_timing_capture(view.live->generation);
        }
        if (view.clock_checks_cancel_requested) {
            view.clock_checks_cancel_requested = false;
            if (view.live) session->cancel_clock_checks(view.live->generation);
        }
        if (view.live) for (const auto& command : view.commands) {
            const auto baseline = session->snapshot();
            if (submit_command(command, view.live->generation) &&
                (command.operation == druta::ui::Command::Operation::prepare_scoped_profile || command.operation == druta::ui::Command::Operation::apply_scoped_profile))
                druta::ui::mark_scoped_profile_pending(view.scoped_profile_view, *baseline, command.operation, true);
        }
        view.commands.clear();
        if (view.automatic_clock_read && !closing) {
            const auto current = session->snapshot();
            if (!current->busy && !current->opening && current->data.connected &&
                current->generation == *view.automatic_clock_read && !current->data.pascal_clock_fresh) {
                druta::ui::Command read;
                read.operation = druta::ui::Command::Operation::pascal_clock_read;
                if (session->submit(read, current->generation, true)) ++view.pascal_clock_view.automatic_reads;
            }
        }
    }
    RECT work_area() const {
        MONITORINFO monitor{sizeof(monitor)};
        if (GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor))
            return monitor.rcWork;
        return {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    int frame_width() const {
        RECT outer{}, client{};
        if (!GetWindowRect(window, &outer) || !GetClientRect(window, &client)) return 0;
        return outer.right - outer.left - client.right;
    }
    float layout_scale() const { return pending_scale > 0 ? pending_scale : scale; }
    void client_size(int w, int h, bool fit_width = false, bool fit_height = false) {
        RECT outer{}, client{};
        if (!GetWindowRect(window, &outer) || !GetClientRect(window, &client)) return;
        auto rect = druta::ui::client_window_rect(outer, {client.right, client.bottom}, {w, h});
        if (fit_width || fit_height)
            rect = druta::ui::fit_window_to_work_area(rect, work_area(), fit_width, fit_height);
        if (EqualRect(&rect, &outer)) return;
        SetWindowPos(window, nullptr, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
    // A new Direct3D object and device for the window; on failure neither is kept
    // and the present parameters are unchanged.
    HRESULT make_device(IDirect3D9*& made_d3d, IDirect3DDevice9*& made_device) {
        made_device = nullptr;
        made_d3d = Direct3DCreate9(D3D_SDK_VERSION);
        if (!made_d3d) return E_FAIL;
        D3DPRESENT_PARAMETERS params{};
        const auto create = [&](DWORD vertex_processing) {
            params = present;
            params.Windowed = TRUE; params.SwapEffect = D3DSWAPEFFECT_DISCARD;
            params.BackBufferFormat = D3DFMT_UNKNOWN;
            params.BackBufferWidth = width; params.BackBufferHeight = height;
            // One pacing owner: the policy sleeps after completed frames.
            params.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
            return made_d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
                vertex_processing, &params, &made_device);
        };
        // Only vertex processing falls back; do not silently substitute a CPU renderer.
        HRESULT hr = create(D3DCREATE_HARDWARE_VERTEXPROCESSING);
        if (FAILED(hr)) hr = create(D3DCREATE_SOFTWARE_VERTEXPROCESSING);
        if (FAILED(hr)) { made_d3d->Release(); made_d3d = nullptr; made_device = nullptr; return hr; }
        present = params; return hr;
    }
    bool create_device() { return SUCCEEDED(make_device(d3d, device)); }
    // The device did not come back (see RendererRecovery). Swap in a new one only
    // once it exists; otherwise keep the old one and let Reset keep trying.
    bool replace_device(double now) {
        renderer_recovery.replaced(now);
        IDirect3D9* made_d3d = nullptr; IDirect3DDevice9* made_device = nullptr;
        const HRESULT made = make_device(made_d3d, made_device);
        if (SUCCEEDED(made)) {
            ImGui_ImplDX9_Shutdown();
            device->Release(); d3d->Release();
            d3d = made_d3d; device = made_device;
            ImGui_ImplDX9_Init(device);
            device_lost = resize_pending = false; ++replacements;
        }
        if (session && noted_replacement != SUCCEEDED(made)) {
            char text[220];
            snprintf(text, sizeof(text), SUCCEEDED(made)
                ? "Drawing stopped: the window's Direct3D 9 device did not recover (last result 0x%08lX). It now draws on a new device."
                : "Drawing stopped: the window's Direct3D 9 device did not recover (last result 0x%08lX), and a new device failed (0x%08lX). Retrying.",
                static_cast<unsigned long>(device_status), static_cast<unsigned long>(made));
            session->note(SUCCEEDED(made), text);
            noted_replacement = SUCCEEDED(made);
        }
        return SUCCEEDED(made);
    }
    bool recover_device(double now) {
        if (now < device_retry_at) return false;
        const HRESULT status = device_status = device->TestCooperativeLevel();
        if (status == D3DERR_DEVICELOST) { device_retry_at = now + 0.25; return false; }
        if (FAILED(status) && status != D3DERR_DEVICENOTRESET) {
            device_retry_at = now + 0.25; return false;
        }
        ImGui_ImplDX9_InvalidateDeviceObjects();
        present.BackBufferWidth = width; present.BackBufferHeight = height;
        if (FAILED(device_status = device->Reset(&present))) { device_retry_at = now + 0.25; return false; }
        if (!ImGui_ImplDX9_CreateDeviceObjects()) { device_retry_at = now + 0.25; return false; }
        device_lost = resize_pending = false; ++resets; return true;
    }
    bool capture(const std::wstring& path) {
        IDirect3DSurface9* back = nullptr; IDirect3DSurface9* copy = nullptr;
        if (FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back))) return false;
        D3DSURFACE_DESC desc{}; back->GetDesc(&desc);
        bool ok = (desc.Format == D3DFMT_X8R8G8B8 || desc.Format == D3DFMT_A8R8G8B8)
            && SUCCEEDED(device->CreateOffscreenPlainSurface(desc.Width, desc.Height, desc.Format,
                    D3DPOOL_SYSTEMMEM, &copy, nullptr));
        if (ok) ok = SUCCEEDED(device->GetRenderTargetData(back, copy));
        D3DLOCKED_RECT lock{};
        if (ok) ok = SUCCEEDED(copy->LockRect(&lock, nullptr, D3DLOCK_READONLY));
        if (ok) {
            const DWORD pixels = desc.Width * desc.Height * 4;
            BITMAPFILEHEADER file{}; BITMAPINFOHEADER info{};
            file.bfType = 0x4d42; file.bfOffBits = sizeof(file) + sizeof(info);
            file.bfSize = file.bfOffBits + pixels;
            info.biSize = sizeof(info); info.biWidth = LONG(desc.Width); info.biHeight = -LONG(desc.Height);
            info.biPlanes = 1; info.biBitCount = 32; info.biCompression = BI_RGB;
            std::vector<unsigned char> bytes(file.bfSize);
            memcpy(bytes.data(), &file, sizeof(file)); memcpy(bytes.data()+sizeof(file), &info, sizeof(info));
            for (UINT y = 0; y < desc.Height; ++y)
                memcpy(bytes.data()+file.bfOffBits+y*desc.Width*4,
                       static_cast<unsigned char*>(lock.pBits)+y*lock.Pitch, desc.Width*4);
            copy->UnlockRect();
            ok = write_bytes(path, bytes.data(), DWORD(bytes.size()));
        }
        if (copy) copy->Release(); back->Release(); return ok;
    }
    bool render(const std::wstring& capture_path = {}) {
        // Windows checks the tracking limit during a drag. Switching layouts
        // or restoring a previously narrow window also needs to grow the client.
        const bool classic = view.presentation == druta::ui::Presentation::classic;
        if (classic && (!was_classic || resize_pending || pending_scale > 0) && !IsIconic(window) && !IsZoomed(window)) {
            const int minimum = druta::ui::classic_minimum_client_width(layout_scale());
            if (int(width) < minimum) client_size(minimum, height, true);
        }
        was_classic = classic;
        if (device_lost || resize_pending) {
            const double now = now_seconds();
            if (renderer_recovery.replacement_due(now)) replace_device(now);
            if ((device_lost || resize_pending) && !recover_device(now)) { renderer_recovery.failed(now); return false; }
        }
        if (pending_scale > 0) {
            scale = pending_scale; pending_scale = 0;
            druta::ui::apply_theme(scale); ImGui::GetStyle().FontScaleDpi = scale;
        }
        ImGui_ImplDX9_NewFrame(); ImGui_ImplWin32_NewFrame();
        // The Win32 backend reports zero client size when minimized. Always refresh
        // deliberately renders the last full viewport, preserving its draft/layout.
        ImGui::GetIO().DisplaySize = ImVec2(float(width), float(height));
        ImGui::NewFrame(); druta::ui::draw(view); timing_setup.draw(); ImGui::Render();
        policy.set_always_refresh(view.always_refresh, now_seconds());
        if (session) session->set_paused(!policy.telemetry_enabled());
        consume_actions();
        if (view.pause_requested) {
            view.pause_requested = false; pause(); return false;
        }
        device->SetRenderState(D3DRS_ZENABLE, FALSE);
        device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        device->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_XRGB(12,16,22), 1, 0);
        if (const HRESULT scene = device->BeginScene(); FAILED(scene)) {
            device_status = scene; device_lost = true; device_retry_at = now_seconds()+0.25;
            renderer_recovery.failed(now_seconds()); return false;
        }
        ImGui_ImplDX9_RenderDrawData(ImGui::GetDrawData()); device->EndScene();
        ++frames;
        const bool captured = capture_path.empty() || capture(capture_path);
        const HRESULT result = device->Present(nullptr, nullptr, nullptr, nullptr);
        if (SUCCEEDED(result)) { ++presents; renderer_recovery.presented(); noted_replacement.reset(); }
        else {
            device_status = result; device_lost = true; device_retry_at = now_seconds() + 0.25;
            renderer_recovery.failed(now_seconds());
        }
        return captured;
    }
};
App* active = nullptr;

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    App* app = active;
    if (app) {
        if ((message >= WM_MOUSEFIRST && message <= WM_MOUSELAST)
            || (message >= WM_KEYFIRST && message <= WM_KEYLAST)) app->policy.note_activity(now_seconds());
        if (taskbar_created && message == taskbar_created && app->startup_hidden) {
            app->set_tray_icon(true);
            return 0;
        }
        switch (message) {
        case WM_ACTIVATEAPP:
            if (wparam) app->reload_quick_settings = true;
            break;
        case WM_TIMER:
            if (wparam == tray_retry && app->startup_hidden) { app->set_tray_icon(true); return 0; }
            break;
        case tray_message: app->on_tray_message(lparam); return 0;
        case WM_SIZE:
            if (app->startup_hidden) return 0;
            app->policy.set_minimized(wparam == SIZE_MINIMIZED, now_seconds());
            if (app->session) app->session->set_paused(!app->policy.telemetry_enabled());
            if (wparam != SIZE_MINIMIZED && LOWORD(lparam) && HIWORD(lparam)) {
                app->width = LOWORD(lparam); app->height = HIWORD(lparam);
                app->resize_pending = app->device != nullptr;
            }
            return 0;
        case dpi_changed_message: {
            if (!app->scale_override) app->pending_scale = float(HIWORD(wparam)) / 96.0f;
            RECT rect = *reinterpret_cast<const RECT*>(lparam);
            if (!IsZoomed(window) && !IsIconic(window)) {
                MONITORINFO monitor{sizeof(monitor)};
                if (GetMonitorInfoW(MonitorFromRect(&rect, MONITOR_DEFAULTTONEAREST), &monitor))
                    rect = druta::ui::fit_window_to_work_area(rect, monitor.rcWork);
            }
            SetWindowPos(window, nullptr, rect.left, rect.top, rect.right - rect.left,
                rect.bottom - rect.top, SWP_NOZORDER | SWP_NOACTIVATE);
            app->policy.note_activity(now_seconds());
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto* bounds = reinterpret_cast<MINMAXINFO*>(lparam);
            bounds->ptMinTrackSize = POINT{640, 480};
            if (app->window && app->view.presentation == druta::ui::Presentation::classic) {
                const RECT work = app->work_area();
                bounds->ptMinTrackSize.x = druta::ui::classic_minimum_window_width(
                    app->layout_scale(), app->frame_width(), work.right - work.left);
            }
            return 0;
        }
        case WM_HOTKEY:
            if (wparam == restore_hotkey) { app->restore(); return 0; }
            break;
        case WM_CLOSE: app->request_close(); return 0;
        case WM_ENDSESSION: app->end_windows_session(wparam != 0, static_cast<std::uint32_t>(lparam)); return 0;
        case session_update_message:
            // Worker completion only wakes the host. Ordinary telemetry must
            // not renew the interaction grace and force permanent 60 FPS.
            return 0;
        case WM_SYSCOMMAND:
            if ((wparam & 0xfff0) == SC_KEYMENU) return 0;
            break;
        case WM_DESTROY: app->quit = true; PostQuitMessage(0); return 0;
        }
    }
    if (app && app->initialized && ImGui_ImplWin32_WndProcHandler(window, message, wparam, lparam)) return 1;
    return DefWindowProcW(window, message, wparam, lparam);
}
bool load_font(std::vector<unsigned char>& chinese) {
    // Classic text goes through FreeType, as in released 1.9.1 (Dear PyGui):
    // its hinting gives the whole-pixel glyph advances and stem shapes seen
    // there. Focused keeps stb_truetype, set per font so its text is unchanged.
    ImGui::GetIO().Fonts->SetFontLoader(ImGuiFreeType::GetFontLoader());
    const ImFontLoader* stb = ImFontAtlasGetFontLoaderForStbTruetype();
    wchar_t directory[MAX_PATH]{};
    const bool have_directory = GetWindowsDirectoryW(directory, MAX_PATH) != 0;
    const auto load = [&](const wchar_t* filename, float size, const ImFontLoader* loader) -> ImFont* {
        if (!have_directory) return nullptr;
        const std::wstring path = std::wstring(directory) + L"\\Fonts\\" + filename;
        HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            const DWORD length = GetFileSize(f, nullptr);
            if (length > 0 && length < 32*1024*1024) {
                void* bytes = IM_ALLOC(length); DWORD read = 0;
                if (bytes && ReadFile(f, bytes, length, &read, nullptr) && read == length) {
                    ImFontConfig config; config.FontLoader = loader;
                    auto* font = ImGui::GetIO().Fonts->AddFontFromMemoryTTF(bytes, int(length), size, &config);
                    CloseHandle(f); return font;
                }
                if (bytes) IM_FREE(bytes);
            }
            CloseHandle(f);
        }
        return nullptr;
    };
    // Keep Focused's default face/size unchanged. Classic follows released
    // 1.9.1's separate body, semibold heading and monospaced reading faces.
    if (!load(L"segoeui.ttf", 18, stb)) {
        ImFontConfig config; config.SizePixels = 18; config.FontLoader = stb;
        ImGui::GetIO().Fonts->AddFontDefault(&config);
    }
    druta::ui::classic_fonts.body = load(L"segoeui.ttf", 16, nullptr);
    druta::ui::classic_fonts.heading = load(L"seguisb.ttf", 26, nullptr);
    druta::ui::classic_fonts.mono = load(L"consola.ttf", 14, nullptr);
    druta::ui::classic_fonts.mono_plain = load(L"consola.ttf", 14, stb);

    // ImGui 1.92 rasterizes on demand. Share a single Windows Chinese font
    // file across the UI, heading and data faces until the atlas is destroyed.
    if (!have_directory) return false;
    auto* atlas = ImGui::GetIO().Fonts;
    for (auto name : {L"msyh.ttc", L"msjh.ttc", L"simsun.ttc", L"mingliu.ttc", L"simhei.ttf"}) {
        const auto path = std::filesystem::path(directory) / L"Fonts" / name;
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        if (!file) continue;
        const auto size = static_cast<std::streamoff>(file.tellg());
        if (size <= 0 || size > 64 * 1024 * 1024) continue;
        chinese.resize(static_cast<size_t>(size));
        if (!file.seekg(0).read(reinterpret_cast<char*>(chinese.data()), size)) continue;
        for (auto* face : atlas->Fonts) {
            ImFontConfig config;
            config.MergeMode = true;
            config.DstFont = face;
            config.FontDataOwnedByAtlas = false;
            if (!atlas->AddFontFromMemoryTTF(chinese.data(), static_cast<int>(size), 0, &config))
                return false;
        }
        return true;
    }
    return false;
}

// An opt-in bounded renderer harness. Live mode only reads; fixture mode opens
// no GPU handle. The report keeps real completed reads and fixture ticks separate.
struct Smoke {
    static constexpr int phase_count=24;
    const wchar_t* captures[phase_count] = {L"01-focused.bmp", L"02-always.bmp", L"03-minimized.bmp", nullptr,
        L"05-restored.bmp", nullptr, L"07-default.bmp", L"08-classic.bmp", L"09-advanced.bmp",
        L"10-monitor.bmp", L"11-small.bmp", L"12-shunt.bmp", L"13-catalog-focused.bmp", L"14-catalog-classic.bmp", L"15-policy-workspace.bmp", L"16-timing-capture.bmp", L"17-power-saving.bmp", L"18-clock-gating.bmp", L"19-policy-profiles.bmp", L"20-integral-profiles.bmp", L"21-voltage-requests.bmp", L"22-device-delays.bmp", L"23-power-weights.bmp", L"24-device-replaced.bmp"};
    const char* names[phase_count] = {"visible_default", "always_visible", "always_minimized", "explicit_pause",
        "hotkey_restore", "default_minimized", "default_restored", "classic", "advanced", "monitor", "resize_1024x768", "shunt_editor", "catalog_focused", "catalog_classic", "policy_workspace", "timing_capture_controls", "power_saving_controls", "clock_gating_controls", "policy_profile_controls", "integral_profile_controls", "voltage_request_controls", "voltage_delay_controls", "power_weight_controls", "device_replaced"};
    int phase = 0; bool captured = false, passed = true, finished = false, live = false;
    double start = 0, cpu = 0;
    unsigned long long frames = 0, presents = 0, samples = 0;
    std::string report;
    explicit Smoke(App& app) : live(!!app.session) {
        report = std::string("{\n  \"live_mode\": ") + (live ? "true" : "false") + ",\n  \"phases\": [\n";
        begin(app);
    }
    unsigned long long sample_count(App& app) const {
        return live ? app.session->snapshot()->completed_reads : app.fixture_sample_ticks;
    }
    void begin(App& app) {
        start = now_seconds(); cpu = process_seconds(); frames = app.frames;
        presents = app.presents; samples = sample_count(app); captured = false;
    }
    void advance(App& app, const std::wstring& directory) {
        if (finished || now_seconds()-start < 2.0) return;
        // Slow VM rendering can need more than the two-second observation
        // interval to settle and save a frame. The loop watchdog bounds this
        // wait if a capture never becomes possible.
        if (captures[phase] && !captured) return;
        const auto f = app.frames-frames, p = app.presents-presents, t = sample_count(app)-samples;
        // Pause may finish one read which was already in flight.
        bool ok = (phase == 3 || phase == 5) ? (f == 0 && t <= (live ? 1u : 0u)) : (f > 0 && p > 0 && captured);
        if (live) {
            const auto snapshot = app.session->snapshot();
            // Allow only the bounded clock reads plus the Timings helper selection.
            const auto clock_reads = static_cast<uint64_t>(std::count_if(snapshot->log.begin(), snapshot->log.end(), [](const auto& log) {
                return log.automatic && log.operation == druta::ui::Command::Operation::pascal_clock_read;
            }));
            // Classic discovers its helper on entry, even on the Control page.
            const auto helper_selections = static_cast<uint64_t>(std::count_if(snapshot->log.begin(), snapshot->log.end(), [](const auto& log) {
                return log.automatic && log.ok && log.operation == druta::ui::Command::Operation::timings_select_helper;
            }));
            ok = ok && snapshot->data.connected && clock_reads <= 2 && helper_selections <= 1 &&
                snapshot->completed_actions == clock_reads + helper_selections;
        }
        if (live && phase == 2) ok = ok && t > 0;
        if (phase >= 7) {
            const auto& draft = app.view.drafts[static_cast<size_t>(druta::ui::ControlId::memory)];
            ok = ok && (live ? (draft.dirty && draft.value == 26.875) : app.view.memory_offset_mhz == 26.875f);
        }
        if (phase == 10) ok = ok && app.width == 1024 && app.height == 768 && app.resets > 0;
        if (phase == 11) ok = ok && app.view.shunt.open && !app.view.shunt.dirty && !app.view.shunt.save_requested;
        if (phase == 12 || phase == 13) {
            const auto& intents = app.view.profile_catalog_intents;
            // Opening the fixture catalog queues a read; only a live session consumes it.
            const bool pending_read = !live && intents.size() == 1 &&
                intents.front().operation == druta::ui::ProfileCatalogIntent::Operation::refresh_library;
            ok = ok && app.view.profile_catalog_view.open && !app.view.profile_catalog_view.preflight_ok &&
                (intents.empty() || pending_read);
        }
        if (phase == 14) ok = ok && app.view.policy_workspace.open && !app.view.save_policy_annotations && !app.view.policy_workspace.preview;
        if (phase == 15) ok = ok && !app.view.timings_view.auto_capture &&
            !app.view.timings_view.classic_auto_capture && app.view.commands.empty();
        if(phase==16)ok=ok&&app.view.power_saving_intents.empty()&&!app.view.open_power_saving_requested;
        if(phase==17)ok=ok&&app.view.clock_gating_intents.empty()&&!app.view.open_clock_gating_requested;
        if(phase==18)ok=ok&&app.view.voltage_policy_profile_intents.empty()&&!app.view.open_voltage_policy_requested;
        if(phase==19)ok=ok&&app.view.power_integral_profile_intents.empty()&&!app.view.open_power_integral_requested;
        if(phase==20)ok=ok&&app.view.voltage_tables_intents.empty()&&!app.view.open_voltage_tables_requested;
        if(phase==21)ok=ok&&app.view.voltage_limits_intents.empty()&&!app.view.open_voltage_limits_requested;
        if(phase==22)ok=ok&&app.view.commands.empty()&&app.view.power_weights_intents.empty()&&!app.view.open_power_weights_requested;
        // Frames, presents and the capture above come from the replacement device.
        if (phase == 23) ok = ok && app.replacements == 1;
        passed = passed && ok;
        char row[400];
        snprintf(row, sizeof(row), "    {\"phase\": \"%s\", \"frames\": %llu, \"presents\": %llu, \"%s\": %llu, \"cpu_seconds\": %.6f, \"passed\": %s}%s\n",
            names[phase], f, p, live ? "telemetry_reads" : "fixture_ticks", t, process_seconds()-cpu, ok ? "true" : "false", phase == phase_count-1 ? "" : ",");
        report += row;
        if (++phase == phase_count) {
            const auto snapshot = live ? app.session->snapshot() : nullptr;
            auto actions = druta::ui::ProfileJson::array();
            if (snapshot) for (const auto& entry : snapshot->log) {
                if (entry.operation) actions.push_back({{"operation", static_cast<int>(*entry.operation)},
                    {"automatic", entry.automatic}, {"ok", entry.ok}, {"message", entry.message}});
            }
            report += "  ],\n  \"completed_worker_actions\": " + std::to_string(snapshot ? snapshot->completed_actions : 0)
                + ",\n  \"worker_actions\": " + actions.dump(-1, ' ', false, druta::ui::ProfileJson::error_handler_t::replace)
                + ",\n  \"device_resets\": " + std::to_string(app.resets)
                + ",\n  \"device_replacements\": " + std::to_string(app.replacements)
                + ",\n  \"hotkey_registered\": " + (app.view.hotkey_available ? "true" : "false")
                + ",\n  \"passed\": " + (passed ? "true" : "false") + "\n}\n";
            passed = write_bytes(directory + L"\\smoke.json", report.data(), DWORD(report.size())) && passed;
            finished = true; return;
        }
        if (phase == 1) { app.view.always_refresh = true; app.policy.set_always_refresh(true, now_seconds()); }
        if (phase == 2 || phase == 5) ShowWindow(app.window, SW_MINIMIZE);
        if (phase == 3) app.pause();
        if (phase == 4) SendMessageW(app.window, WM_HOTKEY, restore_hotkey, 0); // delivery test, not physical keyboard
        if (phase == 5) { app.view.always_refresh = false; app.policy.set_always_refresh(false, now_seconds()); }
        if (phase == 6) app.restore();
        if (phase == 7) {
            if (live) {
                auto& draft = app.view.drafts[static_cast<size_t>(druta::ui::ControlId::memory)];
                draft.value = 26.875; draft.dirty = true;
            } else app.view.memory_offset_mhz = 26.875f;
            app.view.presentation = druta::ui::Presentation::classic;
        }
        if (phase == 8) app.view.page = druta::ui::Page::advanced;
        if (phase == 9) { app.view.presentation = druta::ui::Presentation::focused; app.view.page = druta::ui::Page::monitor; }
        if (phase == 10) { app.view.page = druta::ui::Page::daily; app.client_size(1024, 768); }
        if (phase == 11) app.view.shunt.open = true;
        if (phase == 12) {
            app.view.shunt.open=false;app.client_size(1800,1200);app.view.profile_catalog_view.open=true;
            const druta::ui::ProfileJson example={{"schema",2},{"saved_at","2026-11-13"},{"saved_ts",1},{"device",{{"name","Read-only import example"},{"uuid","GPU-example"},{"slot","0000:06:00.0"}}},{"incomplete",druta::ui::ProfileJson::array()},{"mem_off_units",160},{"mem_off_true_mhz",10},{"mem_off_scale",16},{"vf_deltas",{{"0",15000},{"2",30000}}}};
            druta::ui::add_profile_catalog_item(app.view.profile_catalog_view,"smoke-only-full-tune","Python full tune (read-only example)",example);
        }
        if (phase == 13) {
            app.view.presentation=druta::ui::Presentation::classic;
            if(live)app.view.profile_catalog_intents.push_back({druta::ui::ProfileCatalogIntent::Operation::stage_newest_history,{},{},{}});
        }
        if (phase == 14) {app.view.profile_catalog_view.open=false;app.view.policy_workspace.open=true;app.view.presentation=druta::ui::Presentation::focused;}
        if (phase == 15) {app.view.policy_workspace.open=false;app.view.page=druta::ui::Page::timings;app.view.presentation=druta::ui::Presentation::classic;}
        // Advanced has a static preview. Its individual hardware panels exist only in live sessions.
        if(phase==16){app.view.page=druta::ui::Page::advanced;app.view.presentation=druta::ui::Presentation::focused;app.view.open_power_saving_requested=live;}
        if(phase==17){app.view.page=druta::ui::Page::advanced;app.view.presentation=druta::ui::Presentation::classic;app.view.open_clock_gating_requested=live;}
        if(phase==18){app.view.presentation=druta::ui::Presentation::focused;app.view.open_voltage_policy_requested=live;}
        if(phase==19){app.view.presentation=druta::ui::Presentation::classic;app.view.open_power_integral_requested=live;}
        if(phase==20){app.view.presentation=druta::ui::Presentation::focused;app.view.open_voltage_tables_requested=live;}
        if(phase==21){app.view.presentation=druta::ui::Presentation::classic;app.view.open_voltage_limits_requested=live;}
        if(phase==22){app.view.presentation=druta::ui::Presentation::focused;app.view.open_power_weights_requested=live;}
        // Replace a working device, as a stranded one is replaced: the new device must draw.
        if (phase == 23) app.replace_device(now_seconds());
        begin(app);
    }
};
// The process modes other instances start: no window, renderer or settings.
// The exit code, or nothing when the arguments name none of them.
std::optional<int> dispatch_helper(std::vector<std::wstring>& arguments) {
    if (arguments.size() < 2) return {};
    std::vector<wchar_t*> argv;
    for (auto& argument : arguments) argv.push_back(argument.data());
    const int count = static_cast<int>(argv.size());
    if (arguments[1] == L"--timing-cuda-worker") return druta::ui::timing_cuda_worker_entry(count, argv.data());
    int exit_code = 2;
    if (druta::ui::dispatch_crash_reporter(count, argv.data(), exit_code) ||
        druta::ui::dispatch_power_weight_host(count, argv.data(), exit_code) ||
        druta::ui::overrides::dispatch(count, argv.data(), exit_code, active_administrator_token())) return exit_code;
    if (arguments[1] != L"--device-restart-child") return {};
    if (count != 4) return 2;
    std::string slot;
    for (wchar_t c : arguments[2]) {
        if (c >= 128) return 2;
        slot.push_back(static_cast<char>(c));
    }
    return druta::ui::device_restart_child(slot, arguments[3]);
}
} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    auto arguments = druta::ui::launch_arguments(GetCommandLineW());
    if (const auto exit_code = dispatch_helper(arguments)) return *exit_code;
    int command_exit = 0;
    if (druta::ui::dispatch_console_command(arguments, active_administrator_token(), command_exit)) return command_exit;

    druta::ui::LaunchOptions options;
    if (!druta::ui::parse_launch_options(arguments, options)) {
        const std::string usage = druta::ui::usage_text();
        MessageBoxW(nullptr, std::wstring(usage.begin(), usage.end()).c_str(), L"Druta", MB_ICONERROR);
        return 2;
    }
    if(options.recovery_helper){
        try{
            std::vector<wchar_t> path(32768);const auto length=GetModuleFileNameW(nullptr,path.data(),static_cast<DWORD>(path.size()));if(!length||length>=path.size())return 2;
            druta::ui::DeviceRecoveryRequest request;request.target={options.slot,options.restart_instance,L"selected GPU"};request.uuid=options.expected_uuid;
            request.parent_pid=options.parent_pid;request.executable=std::wstring(path.data(),length);request.receipt=options.recovery_receipt;
            return druta::ui::device_recovery_helper(request,druta::ui::device_recovery_directory());
        }catch(...){return 2;}
    }
    if(options.restart_child||options.parent_pid||!options.restart_instance.empty())return 2;
    const bool administrator=active_administrator_token();
    if(options.startup_profile&&!administrator){
        OutputDebugStringW(L"Druta sign-in profile refused: the scheduled task has no active administrator token.\n");
        return ERROR_ELEVATION_REQUIRED;
    }
    std::string elevation_status;
    const bool interactive=!options.preview&&!options.startup_profile&&options.smoke_dir.empty()&&options.capture.empty();
    if(druta::ui::interactive_elevation_needed(administrator,options.elevation_attempted,
                                               options.preview,options.startup_profile,!interactive)){
        DWORD error=ERROR_SUCCESS;
        if (!arguments.empty()) arguments.erase(arguments.begin());
        if (relaunch_elevated(current_executable(), arguments, error)) return 0;
        elevation_status=error==ERROR_CANCELLED
            ? "Administrator approval was declined. Druta is running without elevated rights; File > Restart as administrator retries."
            : "Administrator relaunch failed (Windows error "+std::to_string(error)+"). File > Restart as administrator retries.";
    }else if(options.elevation_attempted&&!administrator){
        elevation_status="Windows did not give the relaunched Druta an active administrator token. GPU writes may fail.";
    }
    druta::ui::install_crash_reporter();
    ImGui_ImplWin32_EnableDpiAwareness();
    App app; active = &app;
    app.view.app_actions.administrator=administrator;
    app.view.app_actions.status=elevation_status;
    app.view.controls_unlocked=administrator;
    try { app.view.experts.accepted = druta::ui::expert_terms_accepted(druta::ui::expert_terms_path()); }
    catch (const std::exception&) { app.view.experts.accepted = false; }
    std::optional<druta::ui::StartupProfile> sign_in_binding;
    std::string sign_in_refused;
    if (!options.preview) {
        try {
            auto binding = druta::ui::registered_startup_profile();
            app.show_startup_binding(binding);
            if (binding) try { druta::ui::validate_startup_profile(*binding); }
            catch (const std::exception& e) { sign_in_refused = "startup profile '" + binding->name + "' does not load at sign-in: " + e.what(); }
            app.view.startup_profile_status = sign_in_refused;
            if (options.startup_profile) {
                if (!binding) return 0;
                options.slot = binding->slot;
                options.expected_uuid = binding->uuid;
                sign_in_binding = std::move(binding);
            }
        } catch (const std::exception& e) {
            app.view.startup_profile_status = e.what();
            if (options.startup_profile) return 3;
        }
    }
    if (!options.preview && options.smoke_dir.empty() && options.capture.empty()) app.state_directory = druta::ui::local_state_directory();
    std::string startup_blocked;
    if (!app.state_directory.empty()) {
        app.journal.emplace(app.state_directory / L"native-session.json", druta::ui::windows_processes(), druta::ui::windows_boot_id);
        startup_blocked = app.journal->begin(options.startup_profile);
        // The open window already follows this PC's cards; a second one in the tray would only compete with it.
        if (options.startup_profile && app.journal->other_window()) { app.journal->close(true); return 0; }
        app.saved_headroom = druta::ui::load_headroom_setting(app.state_directory / L"vf-headroom.json");
        app.view.hold_headroom = app.saved_headroom.enabled;
        app.view.headroom_margin_mv = app.saved_headroom.margin_mv;
        druta::ui::set_nct3933_display_file(app.state_directory / L"nct3933-board.json");
    }
    app.scale_override = options.scale;
    // The renderer harness has named captures beginning with its Focused layout.
    auto layout = options.smoke_dir.empty() ? druta::ui::default_presentation : druta::ui::Presentation::focused;
    if (!options.presentation && !options.preview && options.smoke_dir.empty()) try {
        // The size of the window depends on the layout, so it is needed before the rest of the preferences.
        druta::ui::Appearance saved;
        saved.restore(appearance_path());
        if (saved.focused) layout = *saved.focused ? druta::ui::Presentation::focused : druta::ui::Presentation::classic;
    } catch (const std::exception&) {}
    app.view.presentation = options.presentation.value_or(layout);
    const bool classic = app.view.presentation == druta::ui::Presentation::classic;
    WNDCLASSEXW wc{sizeof(wc), CS_CLASSDC, window_proc, 0, 0, instance, nullptr,
        LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, window_class, nullptr};
    if (!RegisterClassExW(&wc)) return 3;
    app.window = CreateWindowExW(0, window_class, options.preview ? L"Druta Native UI - Preview" : L"Druta - Native", WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, nullptr, nullptr, instance, nullptr);
    if (app.window) {
        app.scale = options.scale > 0 ? options.scale : ImGui_ImplWin32_GetDpiScaleForHwnd(app.window);
        if (classic && !options.width && !options.height) {
            const RECT work = app.work_area();
            const auto place = druta::ui::classic_default_window_placement(app.scale,
                work.right - work.left, work.bottom - work.top, app.frame_width());
            SetWindowPos(app.window, nullptr, work.left + place.x, work.top + place.y,
                         place.width, place.height, SWP_NOZORDER | SWP_NOACTIVATE);
        } else {
            const SIZE client = druta::ui::initial_client_pixels({options.width, options.height}, classic ? 1.0f : app.scale);
            const int minimum = classic ? druta::ui::classic_minimum_client_width(app.scale) : 0;
            app.client_size(std::max<int>(client.cx, minimum), client.cy,
                            classic ? client.cx <= minimum : !options.width, !classic && !options.height);
        }
        RECT client{};
        if (GetClientRect(app.window, &client) && client.right > 0 && client.bottom > 0) {
            app.width = UINT(client.right); app.height = UINT(client.bottom);
        }
    }
    if (!app.window || !app.create_device()) {
        MessageBoxW(nullptr, L"The Direct3D 9 preview window could not be created.", L"Druta native preview", MB_ICONERROR);
        if (app.device) app.device->Release(); if (app.d3d) app.d3d->Release();
        if (app.window) DestroyWindow(app.window); UnregisterClassW(window_class, instance); active = nullptr; return 4;
    }
    if (!options.preview && options.smoke_dir.empty())
        druta::ui::start_crash_watchdog(app.window);
    IMGUI_CHECKVERSION(); ImGui::CreateContext(); ImPlot::CreateContext();
    ImGuiIO& io = ImGui::GetIO(); io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr; io.LogFilename = nullptr; // no automatic state/tuning persistence
    std::vector<unsigned char> chinese_font;
    app.view.appearance.chinese_font = load_font(chinese_font);
    if (!options.preview && options.smoke_dir.empty()) {
        try { app.view.appearance.restore(appearance_path()); }
        catch (const std::exception&) { app.view.appearance.error = "Could not read appearance settings."; }
    }
    druta::ui::apply_theme(app.scale); ImGui::GetStyle().FontScaleDpi = app.scale;
    ImGui_ImplWin32_Init(app.window); ImGui_ImplDX9_Init(app.device); app.initialized = true;
    app.view.page = options.page;
    app.view.preview = options.preview;
    app.connect_overrides();
    if(!options.preview){druta::ui::set_shunt_config(app.view.shunt,druta::ui::ShuntConfig::load());app.initialize_policy_notes();}
    if(!options.recovery_receipt.empty()){
        try{const auto receipt=druta::ui::read_device_recovery_receipt(options.recovery_receipt,druta::ui::device_recovery_directory(),options.slot,options.expected_uuid);
            app.override_actions.last_recovery=receipt.message;
            app.view.app_actions.status=receipt.message+(receipt.reboot_required?" Windows reports that a reboot is required.":"")+" A fresh session was opened; no tuning was reapplied.";
        }catch(const std::exception& e){app.view.app_actions.status=std::string("Recovery receipt unavailable: ")+e.what();}
    }
    app.view.hotkey_available = RegisterHotKey(app.window, restore_hotkey, MOD_CONTROL | MOD_SHIFT, VK_F11) != FALSE;
    if (!options.preview) {
        auto backend = druta::ui::create_core_backend(app.state_directory.empty() ? nullptr :
            std::make_shared<druta::ui::HeadroomMarkers>(app.state_directory / L"vf-headroom-active"));
        app.view.planner_api = backend->planner_api(); // pure calls
        app.session = std::make_unique<druta::ui::Session>(std::move(backend),
            [window = app.window] { PostMessageW(window, session_update_message, 0, 0); },
            app.view.shunt.config.path.empty() ? std::wstring{} : app.view.shunt.config.path.substr(0,app.view.shunt.config.path.find_last_of(L"\\/")) + L"\\i2c-routes-native.json");
        if (options.startup_profile) {
            app.startup_hidden = true;
            app.set_tray_icon(true);
            app.policy.set_explicit_pause(app.startup_hidden,now_seconds());
            try {
                if (!sign_in_refused.empty()) throw std::runtime_error(sign_in_refused);
                if (!startup_blocked.empty()) throw std::runtime_error("startup profile skipped: " + startup_blocked);
                druta::ui::claim_profile_startup();
            }
            catch (const std::exception& e) {
                app.view.startup_profile_status = e.what();
                sign_in_binding.reset();
                app.session->note(false,app.view.startup_profile_status);
            }
        }
        app.session->set_live_readouts(!app.startup_hidden && app.view.presentation == druta::ui::Presentation::classic);
        if (!options.slot.empty()) druta::ui::crash_reporter_selection(options.slot);
        app.session->start(options.slot,options.expected_uuid);
        if(!elevation_status.empty())app.session->note(false,elevation_status);
        if(!options.startup_profile&&!startup_blocked.empty()&&!app.view.startup_profile_id.empty())app.session->note(false,"startup profile skipped: "+startup_blocked);
        if(administrator&&!app.state_directory.empty())try{
            if(druta::ui::python_startup_task_exists())app.session->note(false,"The sign-in task of the earlier Druta version ('Druta profile startup' in Windows Task Scheduler) still exists and "
                "may load its own profile at sign-in. Turning 'Apply on startup' on or off here removes it, or delete it in Task Scheduler.");
        }catch(const std::exception&){}
        app.startup_launch.start(*app.session,std::move(sign_in_binding),app.startup_hidden);
        app.view.live = app.session->snapshot();
    }
    if (!app.startup_hidden) { ShowWindow(app.window, SW_SHOW); UpdateWindow(app.window); }
    app.weight_initial_receipt=options.weight_result;app.weight_expected_slot=options.slot;app.weight_expected_uuid=options.expected_uuid;
    app.weight_reopen_page=options.page;
    if(options.restore_modes.any()&&app.session)app.mode_restore.emplace(options.restore_modes,options.slot,options.expected_uuid);
    Smoke smoke(app); MessageWait waiter; const bool testing = !options.smoke_dir.empty();
    if (testing) app.view.timings_view.classic_auto_capture = false;
    bool success = true, captured_output = false; unsigned settled_frames = 0;
    const double started = now_seconds();
    while (!app.quit) {
        MSG message;
        for (unsigned drained = 0; drained < 256 && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE); ++drained) {
            if (message.message == WM_QUIT) app.quit = true;
            TranslateMessage(&message); DispatchMessageW(&message);
        }
        if (app.quit) break;
        if (app.session) {
            app.view.live = app.session->snapshot();
            if (app.view.live) druta::ui::settle_queued_notes(app.queued_notes, *app.view.live);
            if (app.view.live && app.view.live->data.connected &&
                app.view.live->data.identity.slot[0]) {
                const auto& id = app.view.live->data.identity;
                druta::ui::crash_reporter_adapter(id.slot, id.name, id.driver);
            }
            app.consume_annotation_completions();app.save_policy_notes();
            app.tick_startup_profile();
            app.follow_safety();
            app.poll_profile_library();
            if (!app.startup_hidden && !app.startup_launch.pending()) app.timing_setup.consume(*app.session,app.view,app.window);
            if(app.weight_prepare_pending||app.canceled_clock_refresh||!app.weight_initial_receipt.empty())app.consume_power_weights();
            if(app.mode_restore)app.consume_mode_restore();
            if (app.closing && app.session->finished()) break;
            if (app.closing && app.view.live->close_refused) app.close_refused();
        }
        if (testing) {
            smoke.advance(app, options.smoke_dir);
            if (smoke.finished) { success = smoke.passed; break; }
        }
        const double now = now_seconds();
        if (!app.startup_hidden && !app.startup_launch.pending()) {
            app.consume_timing_profile_save();
            if (!testing) app.consume_timing_startup_read();
            app.consume_timing_captures();
            // Smoke renders Timings but does not execute the helper or capture registers.
            if (!testing) app.consume_timing_auto();
        }
        if(app.view.advanced_view.rail_gate_flash_until>ImGui::GetTime() || app.view.advanced_view.xoc_gate_flash_until>ImGui::GetTime() || app.view.i2c_gate_flash_until>ImGui::GetTime())
            app.policy.note_activity(now);
        if (app.policy.telemetry_due(now)) {
            // Only Classic shows the rail live/effective readouts; Focused makes no read for them.
            if (app.session && !app.closing) app.session->set_live_readouts(app.view.presentation == druta::ui::Presentation::classic);
            // Classic's open Power policies section: the backend re-reads the policy
            // table at most once a second (read-only; Focused never sets it).
            if (app.session && !app.closing) app.session->set_policy_readouts(app.view.presentation == druta::ui::Presentation::classic
                && app.view.page == druta::ui::Page::advanced && app.view.power_policies_open);
            if (app.session && !app.closing) app.session->request_poll();
            else if (options.preview) ++app.fixture_sample_ticks;
            app.policy.sampled(now);
        }
        if (app.policy.render_due(now) && now >= app.device_retry_at) {
            std::wstring capture;
            const bool view_ready = options.preview || (app.view.live && !app.view.live->opening &&
                app.view.live->revision > 1 && (options.capture.empty() || druta::ui::front_clock_capture_ready(app.view)));
            if (testing && !smoke.captured && smoke.captures[smoke.phase] && app.frames-smoke.frames >= 2 && settled_frames >= 2)
                capture = options.smoke_dir + L"\\" + smoke.captures[smoke.phase];
            // ImPlot applies auto-fit on the next frame after points arrive.
            if (!options.capture.empty() && view_ready && settled_frames >= 2) capture = options.capture;
            const bool rendered = app.render(capture);
            if (rendered && view_ready) ++settled_frames; else if (!view_ready) settled_frames = 0;
            app.policy.rendered(now_seconds());
            if (!capture.empty() && rendered) {
                if (testing) smoke.captured = true;
                if (!options.capture.empty()) { captured_output = true; break; }
            }
        }
        // Each smoke phase needs two seconds of observation. A single five-second
        // allowance for all 23 transitions is too tight on software-rendered VMs:
        // Vista can write the last capture just as that global deadline expires.
        // Bound both a stalled phase and the whole run, leaving room below the
        // guest-check runner's 120-second child timeout.
        if (testing && (now_seconds()-smoke.start > 12.0 ||
                        now_seconds()-started > 100.0)) {
            char detail[160];
            const int length = snprintf(detail, sizeof(detail),
                "smoke timeout: phase=%s phase_seconds=%.2f total_seconds=%.2f\n",
                smoke.names[smoke.phase], now_seconds()-smoke.start, now_seconds()-started);
            if (length > 0) write_bytes(options.smoke_dir + L"\\smoke-timeout.txt",
                detail, DWORD(std::min<int>(length, sizeof(detail)-1)));
            success = false; break;
        }
        if (!options.capture.empty() && now_seconds()-started > 45.0) { success = false; break; }
        if(app.view.app_actions.recovery_preparing&&!app.closing)app.consume_app_actions();
        double delay = app.policy.wait_seconds(now_seconds(), app.device_retry_at);
        if (testing) delay = std::min(delay, std::max(0.001, smoke.start+2.0-now_seconds()));
        if (!options.capture.empty()) delay = std::min(delay, 0.25);
        if(app.view.app_actions.recovery_preparing||app.library_read.valid()||app.timing_setup.pending())delay=std::min(delay,0.1);
        if (app.session) delay = app.startup_launch.wait_seconds(delay);
        waiter.wait(delay);
    }
    if (testing && !smoke.finished) success = false;
    if (!options.capture.empty() && !captured_output) success = false;
    app.end_journal();
    if (app.session) { app.session->begin_shutdown(); app.session.reset(); }
    app.set_tray_icon(false);
    if (app.view.hotkey_available) UnregisterHotKey(app.window, restore_hotkey);
    ImGui_ImplDX9_Shutdown(); ImGui_ImplWin32_Shutdown(); app.initialized = false;
    ImPlot::DestroyContext(); ImGui::DestroyContext();
    app.device->Release(); app.d3d->Release();
    if (IsWindow(app.window)) DestroyWindow(app.window);
    UnregisterClassW(window_class, instance); active = nullptr;
    return success ? 0 : 5;
}
