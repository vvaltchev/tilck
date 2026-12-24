/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <termios.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/ioctl.h>

#include "devshell.h"

static void tty_pgrp_check(int fd, int expected_pgid)
{
    int rc, pgid = -1;

    rc = ioctl(fd, TIOCGPGRP, &pgid);
    printf("TIOCGPGRP: %d, group: %d, expected: %d\n",
           rc, pgid, expected_pgid);

    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(pgid == expected_pgid);
    DEVSHELL_CMD_ASSERT(tcgetpgrp(fd) == expected_pgid);
}

static void tty_pgrp_check_bad_pointer(int fd, int *ptr)
{
    const int rc = ioctl(fd, TIOCGPGRP, ptr);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EFAULT);
}

/*
 * Test that TIOCGPGRP writes the terminal's foreground process group where the
 * caller wants it, and that tcgetpgrp() returns the one set by tcsetpgrp().
 */
int cmd_tty_pgrp(int argc, char **argv)
{
    /* Not a single int: on riscv64, that would be in a writable section */
    static const int read_only_mem[16] = {1};

    const int my_pgid = getpgid(0);
    int fd, pid, rc;

    fd = open("/dev/tty", O_RDWR);
    DEVSHELL_CMD_ASSERT(fd >= 0);

    /* On Linux, a background process that sets the group gets this signal */
    signal(SIGTTOU, SIG_IGN);

    rc = tcsetpgrp(fd, my_pgid);
    DEVSHELL_CMD_ASSERT(rc == 0);
    tty_pgrp_check(fd, my_pgid);

    /* Make another process group be the foreground one, and then ours again */
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    while (!pid)
        pause();

    rc = setpgid(pid, pid);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = tcsetpgrp(fd, pid);
    DEVSHELL_CMD_ASSERT(rc == 0);
    tty_pgrp_check(fd, pid);

    rc = tcsetpgrp(fd, my_pgid);
    DEVSHELL_CMD_ASSERT(rc == 0);
    tty_pgrp_check(fd, my_pgid);

    kill(pid, SIGKILL);
    rc = waitpid(pid, NULL, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);

    /* Pointers that the kernel cannot write to */
    tty_pgrp_check_bad_pointer(fd, NULL);
    tty_pgrp_check_bad_pointer(fd, (int *)read_only_mem);

    close(fd);
    return 0;
}
