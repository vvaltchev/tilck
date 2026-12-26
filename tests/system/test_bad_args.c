/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <limits.h>
#include <unistd.h>
#include <errno.h>
#include <sys/syscall.h>

#include "devshell.h"
#include "test_common.h"

/*
 * System calls with numbers and pointers that no correct program passes. Any
 * program can pass them: the answer is an error, and never a kernel panic.
 */

/* Test sys_tilck_cmd() with commands that do not exist */
int cmd_bad_cmd_num(int argc, char **argv)
{
    static const int cmds[] =
    {
        -1, -2, -1000, -1000000, INT_MIN,
        TILCK_CMD_COUNT, TILCK_CMD_COUNT + 1, 1000000, INT_MAX,
    };

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    for (int i = 0; i < ARRAY_SIZE(cmds); i++) {

        const long rc = syscall(TILCK_CMD_SYSCALL, cmds[i], 0, 0, 0, 0);
        const int err = errno;

        printf("Command %d: rc: %ld, errno: %d\n", cmds[i], rc, err);
        DEVSHELL_CMD_ASSERT(rc == -1 && err == EINVAL);
    }

    return 0;
}

/* Test the numbers that are not of any system call */
int cmd_bad_sys_num(int argc, char **argv)
{
    static const struct {
        int first;
        int last;
        bool only_on_tilck;     /* Linux has some of them, or it can */
    } nums[] = {

#if defined(__i386__)
        { 17, 17 },
        { 31, 32 },
        { 98, 98 },
        { 222, 223 },
        { 387, 392 },
        { 415, 415 },
        { 449, 452, true },

        /* The old interface of the signals, which Tilck does not support */
        { SYS_signal, SYS_signal, true },
        { SYS_sigaction, SYS_sigaction, true },
        { SYS_sigprocmask, SYS_sigprocmask, true },
#elif defined(__riscv)
        { 38, 38, true },
        { 244, 258, true },
        { 295, 423, true },
#endif
        { 453, TILCK_CMD_SYSCALL - 1, true },
        { TILCK_CMD_SYSCALL + 1, 1100, true },
        { INT_MIN, INT_MIN },
        { -1, -1 },
    };

    for (int i = 0; i < ARRAY_SIZE(nums); i++) {

        const int first = nums[i].first;
        const int last = nums[i].last;

        if (nums[i].only_on_tilck && !running_on_tilck())
            continue;

        printf("System calls from %d to %d\n", first, last);

        for (int n = first; n <= last; n++) {

            const long rc = syscall(n, 0, 0, 0, 0, 0, 0);
            const int err = errno;

            if (rc != -1 || err != ENOSYS)
                printf("Number %d: rc: %ld, errno: %d\n", n, rc, err);

            DEVSHELL_CMD_ASSERT(rc == -1 && err == ENOSYS);
        }
    }

    return 0;
}
