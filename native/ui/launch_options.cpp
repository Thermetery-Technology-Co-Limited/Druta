// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "launch_options.h"
#include <windows.h>
#include <shellapi.h>
#include <algorithm>
#include <cmath>
#include <cwchar>
namespace druta::ui {
std::vector<std::wstring> launch_arguments(const wchar_t* command_line) {
    int count = 0;
    auto** values = CommandLineToArgvW(command_line, &count);
    if (!values) return {};
    std::vector<std::wstring> out;
    for (int i = 0; i < count; ++i) {
        if (i > 0 && i + 1 < count && !wcscmp(values[i], L"--core")) ++i;
        else out.emplace_back(values[i]);
    }
    LocalFree(values);
    return out;
}
bool parse_launch_options(const std::vector<std::wstring>& args, LaunchOptions& o) {
    if (args.empty()) return false;
    bool valid = true;
    for (size_t i = 1; i < args.size() && valid; ++i) {
        const auto& key = args[i];
        if(key==L"--device-recovery-helper")o.recovery_helper=true;
        else if(key==L"--device-restart-child")o.restart_child=true;
        else if (key == L"--classic" || key == L"--verbose") o.presentation = Presentation::classic;
        else if (key == L"--focused") o.presentation = Presentation::focused;
        else if (key == L"--preview") o.preview = true;
        else if (key == L"--startup-profile") o.startup_profile = true;
        else if (key == L"--elevation-attempted") o.elevation_attempted = true;
        else if (key.rfind(L"--restore-", 0) == 0) valid = parse_session_mode_argument(key.c_str(), o.restore_modes);
        else if (i + 1 >= args.size()) valid = false;
        else {
            const wchar_t* value = args[++i].c_str();
            if (key == L"--smoke-test") { o.smoke_dir = value; o.preview = true; }
            else if (key == L"--live-smoke-test") { o.smoke_dir = value; o.preview = false; }
            else if (key == L"--capture") o.capture = value;
            else if(key==L"--weight-result"){
                const std::wstring id(value);valid=!id.empty()&&id.size()<=128&&std::all_of(id.begin(),id.end(),[](wchar_t c){return (c>=L'0'&&c<=L'9')||(c>=L'a'&&c<=L'z')||(c>=L'A'&&c<=L'Z')||c==L'-';});
                if(valid)for(wchar_t c:id)o.weight_result.push_back(static_cast<char>(c));
            }
            else if(key==L"--recovery-result")o.recovery_receipt=value;
            else if(key==L"--expected-instance")o.restart_instance=value;
            else if(key==L"--parent-pid"){wchar_t* end=nullptr;const auto pid=wcstoul(value,&end,10);valid=*value&&end&&!*end&&pid>0;o.parent_pid=pid;}
            else if (key == L"--gpu") {
                const std::wstring slot(value);
                valid = slot.size() < 24 && std::all_of(slot.begin(), slot.end(), [](wchar_t c) { return c > 0 && c < 128; });
                if (valid) for (wchar_t c : slot) o.slot.push_back(static_cast<char>(c));
            }
            else if (key == L"--expect-uuid") {
                const std::wstring uuid(value);
                valid = !uuid.empty() && uuid.size() < 96 && std::all_of(uuid.begin(),uuid.end(),[](wchar_t c){return c>=0x20 && c<0x7f;});
                if(valid)for(wchar_t c:uuid)o.expected_uuid.push_back(static_cast<char>(c));
            }
            else if (key == L"--width" || key == L"--height") {
                wchar_t* end = nullptr; const long n = wcstol(value, &end, 10);
                valid = *value && end && !*end && n >= 640 && n <= 7680;
                if (key == L"--width") o.width = int(n); else o.height = int(n);
            } else if (key == L"--scale") {
                wchar_t* end = nullptr; const double n = wcstod(value, &end);
                valid = *value && end && !*end && std::isfinite(n) && n >= 1 && n <= 3;
                o.scale = float(n);
            } else if (key == L"--page") {
                if (wcscmp(value, L"advanced") == 0) o.page = Page::advanced;
                else if (wcscmp(value, L"monitor") == 0) o.page = Page::monitor;
                else if (wcscmp(value, L"curve") == 0) o.page = Page::curve;
                else if (wcscmp(value, L"timings") == 0) o.page = Page::timings;
                else if (wcscmp(value, L"rails") == 0) o.page = Page::rails;
                else if (wcscmp(value, L"i2c") == 0) o.page = Page::i2c;
                else if (wcscmp(value, L"daily") != 0) valid = false;
            } else valid = false;
        }
    }
    // The scheduled task decides everything else from its registered profile.
    if (o.startup_profile)
        valid = valid && std::all_of(args.begin() + 1, args.end(), [](const auto& arg) { return arg == L"--startup-profile"; });
    return valid && (o.expected_uuid.empty() || (!o.slot.empty() && !o.preview)) &&
        (o.weight_result.empty() || (!o.slot.empty() && !o.expected_uuid.empty() && !o.preview)) &&
        (!o.restore_modes.any() || !o.weight_result.empty() ||
            (!o.recovery_receipt.empty() && !o.slot.empty() && !o.expected_uuid.empty() && !o.preview));
}
}
