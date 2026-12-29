/* SPDX-License-Identifier: BSD-2-Clause */

#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>

#include "devshell.h"
#include "test_common.h"

#define VFORK_FLAGS          (CLONE_VM | CLONE_VFORK | SIGCHLD)

static char clone2_stack[16 * KB] ALIGNED_AT(16);

static void check_exit_code(int pid, int expected)
{
    int rc, wstatus;

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    print_waitpid_change(pid, wstatus);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus));
    DEVSHELL_CMD_ASSERT(WEXITSTATUS(wstatus) == expected);
}

/*
 * The system call itself, without the C library: with just SIGCHLD, it is a
 * fork(). The other call has arguments that no C library passes: it has to
 * fail, and nothing else.
 */
int cmd_clone1(int argc, char **argv)
{
    long pid;

    pid = syscall(SYS_clone, 0x1000L, (long)SIGCHLD, 0L, 0L, 0L);
    DEVSHELL_CMD_ASSERT(pid == -1);

    pid = syscall(SYS_clone, (long)SIGCHLD, 0L, 0L, 0L, 0L);
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid)
        _exit(5);

    check_exit_code(pid, 5);
    return 0;
}

static int clone2_child(void *arg)
{
    char *const here = __builtin_frame_address(0);
    char *const end = clone2_stack + sizeof(clone2_stack);

    if (!IN_RANGE(here, clone2_stack, end))
        return 1;

    return *(int *)arg;
}

/*
 * The child of clone() runs on the stack that the caller gives, which is how
 * the C library passes it what to do. posix_spawn() relies on that.
 */
int cmd_clone2(int argc, char **argv)
{
    const char *const path = get_devshell_path();
    char *const args[] = { "devshell", "-c", "clone2", "--spawned", NULL };
    char *const env[] = { NULL };
    char *const stack_top = clone2_stack + sizeof(clone2_stack);
    int pid, rc, code;

    if (argc > 0 && !strcmp(argv[0], "--spawned"))
        return 9;

    printf("clone() with a stack, as fork()\n");
    code = 6;
    pid = clone(clone2_child, stack_top, SIGCHLD, &code);
    DEVSHELL_CMD_ASSERT(pid > 0);
    check_exit_code(pid, 6);

    printf("clone() with a stack, as vfork()\n");
    code = 7;
    pid = clone(clone2_child, stack_top, VFORK_FLAGS, &code);
    DEVSHELL_CMD_ASSERT(pid > 0);
    check_exit_code(pid, 7);

    printf("posix_spawn()\n");
    rc = posix_spawn(&pid, path, NULL, NULL, args, env);
    DEVSHELL_CMD_ASSERT(rc == 0);
    check_exit_code(pid, 9);

    printf("posix_spawn() of a file that doesn't exist\n");
    rc = posix_spawn(&pid, "/does/not/exist", NULL, NULL, args, env);
    DEVSHELL_CMD_ASSERT(rc == ENOENT);
    return 0;
}
