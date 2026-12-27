// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "console_commands.h"
#include "launch_options.h"
#include <cstdio>
#include <cstdlib>
using namespace druta::ui;
#define CHECK(x) do{if(!(x)){std::fprintf(stderr,"%d: %s\n",__LINE__,#x);std::abort();}}while(false)
namespace {
const std::wstring exe = L"\"C:\\Program Files\\Druta\\druta-ui.exe\"";
const std::wstring old_core = L" --core \"C:\\Program Files\\Druta\\drutacore.dll\"";
bool parse(const std::wstring& arguments, LaunchOptions& options) {
    options = {};
    return parse_launch_options(launch_arguments((exe + arguments).c_str()), options);
}
void core_path_from_older_versions_is_ignored() {
    LaunchOptions o;
    CHECK(parse(L" --startup-profile" + old_core, o) && o.startup_profile);
    CHECK(parse(old_core + L" --startup-profile", o) && o.startup_profile);
    // A second window or a relaunch after a firmware override.
    CHECK(parse(L" --gpu 0000:03:00.0 --expect-uuid GPU-1" + old_core + L" --weight-result abc-1 --page advanced --classic", o));
    CHECK(o.slot == "0000:03:00.0" && o.expected_uuid == "GPU-1" && o.weight_result == "abc-1");
    CHECK(o.page == Page::advanced && o.presentation == Presentation::classic);
    // Helper modes read the same list, so their argument positions hold.
    const auto helper = launch_arguments((exe + L" --weight-verify-child id" + old_core + L" expected path").c_str());
    CHECK(helper.size() == 5 && helper[1] == L"--weight-verify-child" && helper[3] == L"expected" && helper[4] == L"path");
    CHECK(!parse(L" --core", o)); // no value
}
void sign_in_task_takes_nothing_else() {
    LaunchOptions o;
    CHECK(parse(L" --startup-profile", o) && o.startup_profile);
    CHECK(!parse(L" --startup-profile --gpu 0000:03:00.0", o));
    CHECK(!parse(L" --startup-profile --page curve" + old_core, o));
}
void refuses_what_it_does_not_understand() {
    LaunchOptions o;
    CHECK(parse(L"", o) && !o.presentation && o.slot.empty());
    CHECK(!parse(L" --unknown", o) && !parse(L" --unknown value", o) && !parse(L" --page", o) && !parse(L" --page fans", o));
    CHECK(!parse(L" --expect-uuid GPU-1", o));                               // no slot
    CHECK(!parse(L" --preview --gpu 0000:03:00.0 --expect-uuid GPU-1", o));  // a preview has no adapter
    CHECK(!parse(L" --gpu 0000:03:00.0 --weight-result abc", o));            // unidentified adapter
    CHECK(!parse(L" --restore-xoc", o));                                     // nothing to restore after
    // A restart helper that knows no UUID reopens Druta without the modes.
    const std::wstring result = L" --gpu 0000:03:00.0 --recovery-result C:\\result.json";
    CHECK(parse(result, o) && o.expected_uuid.empty() && !parse(result + L" --restore-xoc", o));
    CHECK(parse(result + L" --restore-xoc --expect-uuid GPU-1", o) && o.restore_modes.xoc);
    CHECK(!parse(L" --width 100", o) && !parse(L" --scale 9", o) && !parse(L" --scale nan", o));
    CHECK(parse(L" --width 1280 --height 800 --scale 1.5", o) && o.width == 1280 && o.height == 800 && o.scale == 1.5f);
    CHECK(!parse_launch_options({}, o));
}
void console_commands_run_without_a_window() {
    const auto run = [](const std::wstring& arguments, int& code) {
        code = -1;
        return dispatch_console_command(launch_arguments((exe + arguments).c_str()), false, code);
    };
    int code = 0;
    CHECK(!run(L"", code) && !run(L" --classic", code) && !run(L" --gpu 0000:03:00.0", code) && code == -1);
    for (const auto* name : {L" --help", L" -h", L" /?", L" --version"}) CHECK(run(name, code) && code == 0);
    CHECK(run(L" --version extra", code) && code == 2);
    // Refused before any device is looked up: no slot, and no administrator rights.
    CHECK(run(L" --restart-gpu", code) && code == 2);
    CHECK(run(L" --restart-gpu 0000:03:00.0", code) && code == 2);
}
}
int main() {
    console_commands_run_without_a_window();
    core_path_from_older_versions_is_ignored();
    sign_in_task_takes_nothing_else();
    refuses_what_it_does_not_understand();
    std::puts("launch options passed");
}
