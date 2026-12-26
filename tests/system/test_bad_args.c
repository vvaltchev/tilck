/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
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
