/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <signal.h>
#include <unistd.h>
#include <functional>

#include <gtest/gtest.h>

/*
 * Expect `func` to panic with a message that contains `msg`. The fake panic()
 * writes on the stdout, while gtest looks at the stderr of the process that
 * dies, and it calls abort(): exit instead, as a core dump is of no use here.
 */
static inline void
expect_panic(const char *msg, const std::function<void()> &func)
{
    const auto func_in_child = [&]() {
        dup2(STDERR_FILENO, STDOUT_FILENO);
        signal(SIGABRT, [](int) { _exit(1); });
        func();
    };

    EXPECT_DEATH(func_in_child(), msg);
}
