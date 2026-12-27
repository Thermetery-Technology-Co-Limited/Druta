// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <vector>
namespace druta::ui {
// Once everything that was sent reads back, it is no longer staged. Requests that did not land stay for review.
template<class Request, class Reached, class Same>
void retire_landed(std::vector<Request>& staged, std::vector<Request>& sent, Reached reached, Same same) {
    if (sent.empty() || !std::all_of(sent.begin(),sent.end(),reached)) return;
    staged.erase(std::remove_if(staged.begin(),staged.end(),[&](const Request& r){
        return std::any_of(sent.begin(),sent.end(),[&](const Request& s){ return same(r,s); }); }),staged.end());
    sent.clear();
}
}
