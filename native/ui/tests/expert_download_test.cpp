// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "expert_download.h"
#include "profile_io.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

using namespace druta::ui;
using Clock = std::chrono::steady_clock;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "Line %d: %s\n", __LINE__, #x); std::abort(); } } while (false)

int main() {
    const auto deadline = Clock::now() + std::chrono::seconds(10);
    std::string source = "catalog";
    std::size_t offset = 0, calls = 0;
    const auto read = [&](char* buffer, std::size_t capacity) {
        ++calls;
        const auto count = std::min({capacity, source.size() - offset, std::size_t{5001}});
        std::memcpy(buffer, source.data() + offset, count);
        offset += count;
        return count;
    };
    const auto refused = [&](unsigned status, std::optional<std::size_t> length, Clock::time_point until) {
        offset = calls = 0;
        try { detail::read_expert_response(status, length, until, read); }
        catch (const std::runtime_error&) { return true; }
        return false;
    };
    CHECK(detail::read_expert_response(200, source.size(), deadline, read) == source);
    CHECK(refused(302, {}, deadline) && !calls);
    CHECK(refused(404, {}, deadline) && !calls);
    CHECK(refused(200, profile_max_bytes + 1, deadline) && !calls);
    CHECK(refused(200, {}, Clock::time_point{}) && !calls);
    CHECK(refused(200, source.size() + 1, deadline));
    CHECK(refused(200, source.size() - 1, deadline));
    source.clear();
    CHECK(refused(200, {}, deadline));

    source.assign(profile_max_bytes, 'a');
    CHECK(detail::read_expert_response(200, {}, deadline, read) == source);
    source.append(4096, 'x');
    CHECK(refused(200, {}, deadline) && offset == profile_max_bytes + 1);
    return 0;
}
