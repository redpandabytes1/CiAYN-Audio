// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Minimal shared test helpers for CiAYN unit tests (no framework).

#include <iostream>

namespace ciayn::test {

inline int& failure_count() noexcept
{
    static int failures = 0;
    return failures;
}

inline void check(bool condition, const char* name)
{
    if (condition) {
        std::cout << "[PASS] " << name << '\n';
    } else {
        std::cerr << "[FAIL] " << name << '\n';
        ++failure_count();
    }
}

// Returns the process exit status for main().
inline int finish(const char* suite)
{
    if (failure_count() != 0) {
        std::cerr << '\n' << failure_count() << ' ' << suite
                  << " test(s) failed.\n";
        return 1;
    }

    std::cout << "\nAll " << suite << " tests passed.\n";
    return 0;
}

} // namespace ciayn::test
