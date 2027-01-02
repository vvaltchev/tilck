/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * Starts the debugger of the kernel, on the terminal of this program. The
 * prompt and all the commands are in the kernel: see kernel/debugger.c. This
 * program just waits, in its system call, until the debugger ends.
 */

#include <stdio.h>
#include <errno.h>
#include <unistd.h>

#include <tilck/common/syscalls.h>

int main(int argc, char **argv)
{
    if (argc > 1) {
        fprintf(stderr, "Usage: %s\n", argv[0]);
        fprintf(stderr, "Starts the debugger of the kernel on this terminal\n");
        return 1;
    }

    if (!syscall(TILCK_CMD_SYSCALL, TILCK_CMD_DEBUGGER_TOOL, 0, 0, 0, 0))
        return 0;

    switch (errno) {

        case EINVAL:            /* Tilck, built without the debugger */
        case ENOSYS:            /* another system */
            fprintf(stderr, "This kernel has no runtime debugger\n");
            break;

        case ENXIO:
            fprintf(stderr, "The debugger needs a controlling terminal\n");
            break;

        default:
            perror("The debugger failed");
            break;
    }

    return 1;
}
