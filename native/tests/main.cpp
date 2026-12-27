// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "test.h"

#include <cstring>

int main(int argc, char** argv) {
    const char* prefix = argc > 1 ? argv[1] : "";
    int ran = 0;
    for (const test::Case& one : test::cases()) {
        if (std::strncmp(one.name, prefix, std::strlen(prefix)) != 0) continue;
        ++ran;
        const int before = test::failures();
        one.run();
        if (test::failures() != before) std::printf("FAILED %s\n", one.name);
    }
    std::printf("%d case(s), %d failed check(s)\n", ran, test::failures());
    // A prefix that selects nothing is a broken registration, not a pass.
    return ran == 0 || test::failures() != 0 ? 1 : 0;
}
