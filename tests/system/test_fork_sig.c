/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * The signals that come in the middle of a fork(), when the parent is there and
 * the child is not yet. The expected results are the ones of Linux. But there,
 * nothing can stop a fork() at that point, so these tests run on Tilck only.
 */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <errno.h>
#include <stdlib.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/wait.h>

#include "devshell.h"
#include "test_common.h"

enum forksig_target {
    TO_GROUP,                  /* the one of the parent */
    TO_PARENT,
    TO_EVERYBODY,
};

/* What a process of the two knows after the fork() */
struct forksig_report {
    bool child;
    int handled;               /* how many times the handler has run */
    int child_stop;            /* the signal that has stopped the child */
};

struct forksig_case {

    const char *what;
    enum forksig_target target;
    int signals[2];            /* in this order */

    /* What has to happen, to both of them */
    int kill;                  /* the signal that kills them */
    int stop;                  /* the signal that stops them */
    int handled[2];            /* by the parent and by the child */
};

static volatile int forksig_handled;

static void forksig_handler(int sig)
{
    forksig_handled++;
}

static void forksig_send_report(int fd, bool child, int child_stop)
{
    struct forksig_report r = {
        .child = child,
        .handled = forksig_handled,
        .child_stop = child_stop,
    };

    const int rc = write(fd, &r, sizeof(r));
    DEVSHELL_CMD_ASSERT(rc == sizeof(r));
}

/* The parent, in a group of its own, and then its child */
static void forksig_parent(int fd)
{
    int rc, pid, wstatus, child_stop = 0;
    int dev;
    void *map;

    sigh_install(SIGUSR1, &forksig_handler);
    sigh_install(SIGWINCH, &forksig_handler);

    dev = open("/dev/slowfork", O_RDONLY);
    DEVSHELL_CMD_ASSERT(dev > 0);
    map = mmap(NULL, getpagesize(), PROT_READ, MAP_SHARED, dev, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);

    /* The signals come here */
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        forksig_send_report(fd, true, 0);
        _exit(0);
    }

    rc = waitpid(pid, &wstatus, WUNTRACED);

    if (rc == pid && WIFSTOPPED(wstatus)) {
        child_stop = WSTOPSIG(wstatus);
        kill(pid, SIGCONT);
        rc = waitpid(pid, &wstatus, 0);
    }

    forksig_send_report(fd, false, child_stop);
    _exit(rc != pid || wstatus != 0);
}

static void forksig_send_signals(const struct forksig_case *c, int pid)
{
    int rc = -1;

    for (int i = 0; i < ARRAY_SIZE(c->signals) && c->signals[i]; i++) {

        switch (c->target) {

            case TO_GROUP:
                rc = kill(-pid, c->signals[i]);
                break;

            case TO_PARENT:
                rc = kill(pid, c->signals[i]);
                break;

            case TO_EVERYBODY:
                /* This is safe just for a signal that is ignored by default */
                DEVSHELL_CMD_ASSERT(c->signals[i] == SIGWINCH);
                rc = kill(-1, SIGWINCH);
                break;
        }

        DEVSHELL_CMD_ASSERT(rc == 0);
    }
}

/* Runs the case and returns true if everything is as expected */
static bool forksig_run(const struct forksig_case *c)
{
    struct forksig_report r, reports[2] = {0};
    int rc, pid, wstatus, fds[2], stop = 0, count = 0;
    bool ok;

    printf("%s\n", c->what);
    fflush(stdout);
    rc = pipe(fds);
    DEVSHELL_CMD_ASSERT(rc == 0);
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        rc = setpgid(0, 0);
        DEVSHELL_CMD_ASSERT(rc == 0);
        close(fds[0]);
        forksig_parent(fds[1]);
    }

    close(fds[1]);
    slowmap_wait();
    forksig_send_signals(c, pid);
    slowmap_go();

    rc = waitpid(pid, &wstatus, WUNTRACED);
    DEVSHELL_CMD_ASSERT(rc == pid);

    if (WIFSTOPPED(wstatus)) {
        stop = WSTOPSIG(wstatus);
        kill(pid, SIGCONT);
        rc = waitpid(pid, &wstatus, 0);
        DEVSHELL_CMD_ASSERT(rc == pid);
    }

    ok = c->kill ? wstatus == c->kill : wstatus == 0;
    ok = ok && stop == c->stop;

    /* After a SIGKILL there is no child at all. Otherwise, wait for its end */
    if (c->kill == SIGKILL)
        ok = ok && kill(-pid, 0) < 0 && errno == ESRCH;

    while ((rc = read(fds[0], &r, sizeof(r))) > 0) {
        DEVSHELL_CMD_ASSERT(rc == sizeof(r));
        reports[r.child] = r;
        count++;
    }

    close(fds[0]);
    ok = ok && count == (c->kill ? 0 : 2);
    ok = ok && reports[0].child_stop == c->stop;
    ok = ok && reports[0].handled == c->handled[0];
    ok = ok && reports[1].handled == c->handled[1];

    if (!ok) {
        printf("    parent: status 0x%x, stopped by %d, handled %d\n",
               wstatus, stop, reports[0].handled);
        printf("    child: %s, stopped by %d, handled %d\n",
               count ? "it has run" : "it has not run",
               reports[0].child_stop, reports[1].handled);
    }

    return ok;
}

/*
 * A signal that is sent to the group of a process, or to everybody, while it
 * calls fork() is for its child too: no child is left alone after a Ctrl+C.
 * One that is sent just to the parent is not.
 */
int cmd_fork_sig(int argc, char **argv)
{
    static const struct forksig_case cases[] = {
        {
            .what = "SIGINT to the group",
            .signals = { SIGINT },
            .kill = SIGINT,
        },
        {
            .what = "SIGKILL to the group",
            .signals = { SIGKILL },
            .kill = SIGKILL,
        },
        {
            .what = "SIGUSR1, with a handler, to the group",
            .signals = { SIGUSR1 },
            .handled = { 1, 1 },
        },
        {
            .what = "SIGUSR1 to the parent alone",
            .target = TO_PARENT,
            .signals = { SIGUSR1 },
            .handled = { 1, 0 },
        },
        {
            .what = "SIGWINCH, with a handler, to everybody",
            .target = TO_EVERYBODY,
            .signals = { SIGWINCH },
            .handled = { 1, 1 },
        },
        {
            .what = "SIGTSTP to the group",
            .signals = { SIGTSTP },
            .stop = SIGTSTP,
        },
        {
            .what = "SIGSTOP to the group",
            .signals = { SIGSTOP },
            .stop = SIGSTOP,
        },
        {
            .what = "SIGSTOP to the group, and then SIGCONT",
            .signals = { SIGSTOP, SIGCONT },
        },
    };

    int failures = 0;

    if (slowmap_skip())
        return 0;

    slowmap_open(PROT_READ);

    for (int i = 0; i < ARRAY_SIZE(cases); i++)
        failures += !forksig_run(&cases[i]);

    DEVSHELL_CMD_ASSERT(failures == 0);
    return 0;
}
