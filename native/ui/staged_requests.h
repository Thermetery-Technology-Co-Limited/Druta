// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <vector>
namespace druta::ui {
// A sent request that reads back is no longer staged. Requests that did not land stay for review and can be sent again.
template<class Request, class Reached, class Same>
void retire_landed(std::vector<Request>& staged, std::vector<Request>& sent, Reached reached, Same same) {
    const auto landed = std::stable_partition(sent.begin(),sent.end(),[&](const Request& s){ return !reached(s); });
    staged.erase(std::remove_if(staged.begin(),staged.end(),[&](const Request& r){
        return std::any_of(landed,sent.end(),[&](const Request& s){ return same(r,s); }); }),staged.end());
    sent.erase(landed,sent.end());
}
}
