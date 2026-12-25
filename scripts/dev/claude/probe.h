/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * probe.h -- what a throw-away test program (a probe) uses to create and to
 * signal processes, in place of fork() and kill(). For the programs that
 * measure how Linux and Tilck behave: see scripts/dev/claude/sandbox and
 * CLAUDE.md, "Test programs never run bare on the host".
 *
 * Why: a probe once passed the -1 of a failed fork() to kill(), on the host.
 * kill(-1, SIGKILL) signals every process of the user: the whole desktop
 * session died. With this header:
 *
 *  - The program runs only on Tilck, or on Linux inside the sandbox. Anywhere
 *    else it exits with 98 before doing anything: the first call of any of
 *    these functions checks that, probe_init() included.
 *
 *  - p_fork() never returns -1: if fork() fails, the process says so and
 *    exits. p_fork_try() is for the probe that wants to see the failure: its
 *    result cannot be ignored.
 *
 *  - p_kill() takes just the pid of one process: a pid <= 0 ends the process
 *    that passed it. p_kill_group() is for a process group, which cannot be 0
 *    or 1. p_kill_raw() takes anything, as kill() does: it's for the probe
 *    whose subject is kill(0) or kill(-1), and its name is there to be seen
 *    in a review.
 *
 * `sandbox probe` and `sandbox lint` refuse a source that calls fork(), kill()
 * or one of their relatives directly.
 */

#pragma once

#ifndef _GNU_SOURCE
    #define _GNU_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/utsname.h>

#define PROBE_EXIT_NOT_SAFE       98     /* not on Tilck, not in the sandbox */
#define PROBE_EXIT_BAD_CALL       99     /* fork() failed, or a bad pid */

/* The first pid namespace of Linux, the one of the host: a kernel constant */
#define PROBE_HOST_PIDNS          "pid:[4026531836]"

static inline void probe_fail(int code, const char *msg)
{
    fprintf(stderr, "probe[%d]: %s\n", (int)getpid(), msg);
    fflush(NULL);
    _exit(code);
}

/* Can this program do no harm here? Checked once per process. */
static inline void probe_init(void)
{
    static int checked;
    struct utsname u;
    char ns[64];
    ssize_t n;

    if (checked)
        return;

    if (uname(&u) == 0 && !strcmp(u.sysname, "Tilck")) {
        checked = 1;
        return;
    }

    n = readlink("/proc/self/ns/pid", ns, sizeof(ns) - 1);

    if (n <= 0)
        probe_fail(PROBE_EXIT_NOT_SAFE, "no pid namespace to check: not run");

    ns[n] = 0;

    if (!strcmp(ns, PROBE_HOST_PIDNS) || !getenv("TILCK_SANDBOX")) {

        probe_fail(
            PROBE_EXIT_NOT_SAFE,
            "this is the host, not the sandbox: not run.\n"
            "Use: scripts/dev/claude/sandbox probe <file.c>"
        );
    }

    checked = 1;
}

/* fork(), for the probe that wants to see it fail: -1 and errno, as fork() */
__attribute__((warn_unused_result))
static inline pid_t p_fork_try(void)
{
    probe_init();
    fflush(NULL);
    return fork();
}

/* fork() that does not fail: 0 in the child, a pid > 0 in the parent */
__attribute__((warn_unused_result))
static inline pid_t p_fork(void)
{
    const pid_t pid = p_fork_try();

    if (pid < 0)
        probe_fail(PROBE_EXIT_BAD_CALL, "fork() failed: giving up");

    return pid;
}

/* Send a signal to one process */
static inline int p_kill(pid_t pid, int sig)
{
    probe_init();

    if (pid <= 0)
        probe_fail(PROBE_EXIT_BAD_CALL, "p_kill() with a pid <= 0: giving up");

    return kill(pid, sig);
}

/* Send a signal to the process group `pgid` */
static inline int p_kill_group(pid_t pgid, int sig)
{
    probe_init();

    if (pgid <= 1)
        probe_fail(PROBE_EXIT_BAD_CALL, "p_kill_group() with a group <= 1");

    return kill(-pgid, sig);
}

/* kill() as it is: only where kill(0, ...) or kill(-1, ...) is the test */
static inline int p_kill_raw(pid_t pid, int sig)
{
    probe_init();
    return kill(pid, sig);
}
