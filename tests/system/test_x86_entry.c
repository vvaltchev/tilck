/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/syscall.h>

#include "devshell.h"
#include "sysenter.h"
#include "test_common.h"

/*
 * The two ways to make a system call on i386, `int $0x80` and `sysenter`, with
 * signals. With `int`, the CPU saves the registers of the program. With
 * `sysenter`, it does not. All of these tests pass on Linux too.
 */

#if defined(__i386__)

/* What the kernel expects on the user stack, with the return address first */
#define X86_BEFORE_SYSENTER     "pushl $1f\n\t"                       \
                                "pushl %%ecx\n\t"                     \
                                "pushl %%edx\n\t"                     \
                                "pushl %%ebp\n\t"                     \
                                "movl %%esp, %%ebp\n\t"

#define X86_SYSENTER            "sysenter\n\t"                        \
                                "1:\n\t"

static volatile int x86_sig_count;

static void x86_sig_handler(int sig)
{
    x86_sig_count++;
}

/* A handler runs on the way out, and the program finds all its registers */
static void sysenter_sig_regs(void)
{
    const int pid = getpid();
    long a = SYS_kill, b = pid, c = SIGUSR1;
    long d = 0x0d0d0d0d, si = 0x51515151, di = 0x71717171;

    sigh_install(SIGUSR1, &x86_sig_handler);

    asmVolatile(X86_BEFORE_SYSENTER
                X86_SYSENTER
                : "+a" (a), "+b" (b), "+c" (c), "+d" (d), "+S" (si), "+D" (di)
                : /* no other input */
                : "memory", "cc");

    printf("ret: %ld, handlers: %d, ebx: %#lx, ecx: %#lx, edx: %#lx, "
           "esi: %#lx, edi: %#lx\n", a, x86_sig_count, b, c, d, si, di);

    DEVSHELL_CMD_ASSERT(a == 0);
    DEVSHELL_CMD_ASSERT(x86_sig_count == 1);
    DEVSHELL_CMD_ASSERT(b == pid && c == SIGUSR1 && d == 0x0d0d0d0d);
    DEVSHELL_CMD_ASSERT(si == 0x51515151 && di == 0x71717171);
}

/* The handler does not change what the interrupted system call returns */
static void sysenter_sig_suspend(void)
{
    ulong empty_set[2] = {0};
    int rc;

    sigh_install(SIGUSR1, &x86_sig_handler);
    sigh_set_mask(SIG_BIT(SIGUSR1));
    kill(getpid(), SIGUSR1);
    DEVSHELL_CMD_ASSERT(x86_sig_count == 0);

    rc = sysenter_call2(SYS_rt_sigsuspend, empty_set, 8);
    DEVSHELL_CMD_ASSERT(rc == -EINTR);
    DEVSHELL_CMD_ASSERT(x86_sig_count == 1);
    sigh_check_mask("After sigsuspend()", SIG_BIT(SIGUSR1));
}

/*
 * The child of a fork() made with sysenter starts from there. On Tilck, the
 * signal is usually there before the child runs for the first time.
 */
static void sysenter_sig_fork(void)
{
    int pid, rc, wstatus;

    sigh_install(SIGUSR1, &x86_sig_handler);
    pid = sysenter_call0(SYS_fork);
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        for (int i = 0; i < 1000 && !x86_sig_count; i++)
            usleep(1000);

        _exit(x86_sig_count != 1);
    }

    kill(pid, SIGUSR1);
    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
    DEVSHELL_CMD_ASSERT(x86_sig_count == 0);
}

/* Test the signals that come on the way out of a system call with sysenter */
int cmd_sysenter_sig(int argc, char **argv)
{
    sigh_run("Registers", &sysenter_sig_regs, 0);
    sigh_run("Interrupted call", &sysenter_sig_suspend, 0);
    sigh_run("Child of fork()", &sysenter_sig_fork, 0);
    return 0;
}

#else

int cmd_sysenter_sig(int argc, char **argv)
{
    printf("No sysenter on this architecture: skip\n");
    return 0;
}

#endif /* defined(__i386__) */
