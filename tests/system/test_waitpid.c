/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <errno.h>
#include <stdlib.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/mman.h>

#include "devshell.h"
#include "sysenter.h"
#include "test_common.h"

/*
 * Call waitpid() after the child exited.
 */
int cmd_wpid1(int argc, char **argv)
{
    int wstatus;
    int exit_code;
    pid_t pid;

    int child_pid = fork();

    if (child_pid < 0) {
        printf("fork() failed\n");
        return 1;
    }

    if (!child_pid) {
        // This is the child, just exit
        printf("child: exit\n");
        exit(23);
    }

    printf("Created child with pid: %d\n", child_pid);

    /* Wait for the child to exit */
    usleep(100*1000);

    /* Now, let's see call waitpid() after the child exited */
    pid = waitpid(child_pid, &wstatus, 0);

    if (!WIFEXITED(wstatus)) {

        printf("[pid: %d] PARENT: the child %d did NOT exited normally\n",
               getpid(), pid);

        return 1;
    }

    exit_code = WEXITSTATUS(wstatus);
    printf("waitpid() returned %d, exit code: %d\n", pid, exit_code);

    if (pid != child_pid) {
        printf("Expected waitpid() to return child's pid (got: %d)\n", pid);
        return 1;
    }

    if (exit_code != 23) {
        printf("Expected the exit code to be 23 (got: %d)\n", exit_code);
        return 1;
    }

    return 0;
}

/* waitpid(-1): wait any child to exit */
int cmd_wpid2(int argc, char **argv)
{
    const int child_count = 3;

    int pids[child_count];
    int wstatus;
    pid_t pid;

    for (int i = 0; i < child_count; i++) {

        int child_pid = fork();

        if (child_pid < 0) {
            printf("fork() failed\n");
            return 1;
        }

        if (!child_pid) {
            printf("[pid: %d] child: exit (%d)\n", getpid(), 10 + i);
            usleep((child_count - i) * 100*1000);
            exit(10 + i); // exit from the child
        }

        pids[i] = child_pid;
    }

    usleep(120 * 1000);

    for (int i = child_count-1; i >= 0; i--) {

        int exit_code;

        printf("[pid: %d] PARENT: waitpid(-1)\n", getpid());
        pid = waitpid(-1, &wstatus, 0);

        if (!WIFEXITED(wstatus)) {

            printf("[pid: %d] PARENT: the child %d did NOT exited normally\n",
                    getpid(), pid);

            return 1;
        }

        exit_code = WEXITSTATUS(wstatus);

        printf("[pid: %d] PARENT: waitpid() returned %d, exit code: %d\n",
               getpid(), pid, exit_code);

        if (pid != pids[i]) {
            printf("Expected waitpid() to return %d (got: %d)\n", pids[i], pid);
            return 1;
        }

        if (exit_code != 10+i) {
            printf("Expected the exit code to be %d (got: %d)\n",
                   10+i, exit_code);
            return 1;
        }
    }

    return 0;
}

/* wait on any child after they exit */
int cmd_wpid3(int argc, char **argv)
{
    int wstatus;
    int exit_code;
    pid_t pid;

    int child_pid = fork();

    if (child_pid < 0) {
        printf("fork() failed\n");
        return 1;
    }

    if (!child_pid) {
        /* This is the child, just exit with a special code */
        printf("child: exit\n");
        exit(23);
    }

    printf("Created child with pid: %d\n", child_pid);

    /* Wait for the child to exit */
    usleep(100*1000);

    /* Now, let's see call waitpid() after the child exited */
    pid = waitpid(-1, &wstatus, 0);

    if (!WIFEXITED(wstatus)) {

        printf("[pid: %d] PARENT: the child %d did NOT exited normally\n",
               getpid(), pid);

        return 1;
    }

    exit_code = WEXITSTATUS(wstatus);
    printf("waitpid() returned %d, exit code: %d\n", pid, exit_code);

    if (pid != child_pid) {
        printf("Expected waitpid() to return child's pid (got: %d)\n", pid);
        return 1;
    }

    if (exit_code != 23) {
        printf("Expected the exit code to be 23 (got: %d)\n", exit_code);
        return 1;
    }

    return 0;
}


/*
 * Test the case of a parent dying before its children.
 */
int cmd_wpid4(int argc, char **argv)
{
    pid_t pid;
    int wstatus;
    int child_pid;
    bool failed = false;

    printf("[grandparent] my pid: %d\n", getpid());

    child_pid = fork();

    if (child_pid < 0) {
        printf("fork() failed\n");
        return 1;
    }

    if (!child_pid) {

        /* in the child: now create other children and die before them */

        int grand_child1, grand_child2;

        grand_child1 = fork();

        if (grand_child1 < 0) {
            printf("fork() failed\n");
            exit(1);
        }

        if (!grand_child1) {
            usleep(50*1000);
            exit(10);
        }

        printf(STR_PARENT "child 1: %d\n", grand_child1);

        grand_child2 = fork();

        if (grand_child2 < 0) {
            printf("fork() failed\n");
            exit(1);
        }

        if (!grand_child2) {
            usleep(100*1000);
            exit(11);
        }

        printf(STR_PARENT "child 2: %d\n", grand_child2);
        printf(STR_PARENT "exit\n");
        exit(0);
    }

    /* in the grandparent: wait for any child */
    printf("[grandparent] child pid: %d\n", child_pid);

    while ((pid = waitpid(-1, &wstatus, 0)) > 0) {

        int code = WEXITSTATUS(wstatus);
        printf("[grandparent] waitpid(): child %d exited with %d\n", pid, code);

        if (code != 0)
            failed = true;
    }

    printf("[grandparent] exit (failed: %d)\n", failed);
    return failed ? 1 : 0;
}

void
print_waitpid_change(int child, int wstatus)
{
    int code = WEXITSTATUS(wstatus);
    int sig = WTERMSIG(wstatus);

    if (WIFSTOPPED(wstatus))
        printf(STR_PARENT "child %d: STOPPED\n", child);
    else if (WIFCONTINUED(wstatus))
        printf(STR_PARENT "child %d: CONTINUED\n", child);
    else if (WIFEXITED(wstatus))
        printf(STR_PARENT "child %d: EXITED with %d\n", child, code);
    else if (WIFSIGNALED(wstatus))
        printf(STR_PARENT "child %d: KILLED by sig: %d\n", child, sig);
    else
        printf(STR_PARENT "child %d: UNKNOWN status change!\n", child);

    fflush(stdout);
}

static int
call_waitpid(int wait_pid, int *wstatus, int *children, int n)
{
    int pid = waitpid(wait_pid, wstatus, WUNTRACED | WCONTINUED);

    if (pid > 0) {

        int child_index = -1;

        for (int i = 0; i < n && child_index < 0; i++)
            if (children[i] == pid)
                child_index = i;

        print_waitpid_change(child_index, *wstatus);
    }

    return pid;
}

/*
 * Wait on children getting SIGSTOP and SIGCONT
 */
int cmd_wpid5(int argc, char **argv)
{
    pid_t children[2];
    int pid, wstatus;

    children[0] = fork();

    if (children[0] < 0) {
        printf(STR_PARENT "fork() failed\n");
        return 1;
    }

    if (!children[0]) {

        /* child 0's body */
        printf("[child 0] Hello from pid %d\n", getpid());

        for (int i = 0; i < 10; i++) {
            printf("[child 0] i = %d\n", i);
            usleep(100 * 1000);
        }

        printf("[child 0] exit\n");
        exit(0);
    }

    printf(STR_PARENT "children[0] pid: %d\n", children[0]);

    children[1] = fork();

    if (children[1] < 0) {
        printf(STR_PARENT "fork() failed\n");
        kill(children[0], SIGKILL);
        return 1;
    }

    if (!children[1]) {

        /* child 1's body */
        printf("[child 1] Hello from pid %d\n", getpid());

        printf("[child 1] Wait some time...\n");
        usleep(250 * 1000);

        printf("[child 1] Send SIGSTOP to child 0\n");
        kill(children[0], SIGSTOP);

        printf("[child 1] Wait some time...\n");
        usleep(250 * 1000);

        printf("[child 1] Send SIGCONT to child 0\n");
        kill(children[0], SIGCONT);

        printf("[child 1] Wait some time...\n");
        usleep(50 * 1000);

        printf("[child 1] exit\n");
        exit(0);
    }

    /* Expect child 0 stopped */
    pid = call_waitpid(-1, &wstatus, children, 2);
    DEVSHELL_CMD_ASSERT(pid == children[0]);
    DEVSHELL_CMD_ASSERT(WIFSTOPPED(wstatus));

    /* Expect child 0 continued */
    pid = call_waitpid(-1, &wstatus, children, 2);
    DEVSHELL_CMD_ASSERT(pid == children[0]);
    DEVSHELL_CMD_ASSERT(WIFCONTINUED(wstatus));

    /* Expect that child 1 exited */
    pid = call_waitpid(-1, &wstatus, children, 2);
    DEVSHELL_CMD_ASSERT(pid == children[1]);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus));

    /* Expect that child 0 exited */
    pid = call_waitpid(-1, &wstatus, children, 2);
    DEVSHELL_CMD_ASSERT(pid == children[0]);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus));

    return 0;
}

static void
wpid6_test_child(int n, int pgid)
{
    printf("[child %d] Hello from pid %d\n", n, getpid());

    printf("[child %d] curr pgid: %d\n", n, getpgid(0));
    setpgid(0, pgid);
    printf("[child %d] new pgid: %d\n", n, getpgid(0));


    for (int i = 0; i < 10; i++) {
        printf("[child %d] i = %d\n", n, i);
        usleep(100 * 1000);
    }

    printf("[child %d] exit\n", n);
    exit(0);
}

static void
wpid6_test_active_child(int n, int pgid1, int pgid2)
{
    printf("[active child %d] Hello from pid %d\n", n, getpid());
    usleep(500 * 1000);

    printf("[active child %d] Send SIGKILL to the pgid %d\n", n, pgid1);
    kill(-pgid1, SIGKILL);

    usleep(100 * 1000);
    printf("[active child %d] Send SIGKILL to the pgid %d\n", n, pgid2);
    kill(-pgid2, SIGKILL);

    printf("[active child %d] exit\n", n);
    exit(0);
}

/*
 * Wait on a process group + send a signal to a process group
 */
int cmd_wpid6(int argc, char **argv)
{
    int pid, rc, wstatus;
    int cld[7] = {0};
    int g1_killed = 0;
    int g2_killed = 0;

    printf(STR_PARENT "Hello, pid: %d, pgid: %d\n", getpid(), getpgid(0));
    printf(STR_PARENT "Start children..\n");

    for (int i = 0; i < ARRAY_SIZE(cld) - 1; i++) {

        const int first = i < 3 ? 0 : 3;

        cld[i] = fork();
        DEVSHELL_CMD_ASSERT(cld[i] >= 0);

        if (!cld[i])
            wpid6_test_child(i, cld[first]);

        /*
         * As the child does: the next one can join only a group that exists.
         * Whichever of us comes first, the other one changes nothing.
         */
        rc = setpgid(cld[i], cld[first]);
        DEVSHELL_CMD_ASSERT(rc == 0);
    }

    cld[6] = fork();
    DEVSHELL_CMD_ASSERT(cld[6] >= 0);

    if (!cld[6])
        wpid6_test_active_child(6, cld[0], cld[3]);

    printf(STR_PARENT "Wait for children to change their pgid\n");
    usleep(100 * 1000);

    printf(STR_PARENT "Wait on the 1st process group\n");
    while ((pid = call_waitpid(-cld[0], &wstatus, cld, ARRAY_SIZE(cld))) > 0) {
        if (pid == cld[0] || pid == cld[1] || pid == cld[2])
            g1_killed++;
    }

    DEVSHELL_CMD_ASSERT(g1_killed == 3);

    printf(STR_PARENT "Wait on the 2st process group\n");
    while ((pid = call_waitpid(-cld[3], &wstatus, cld, ARRAY_SIZE(cld))) > 0) {
        if (pid == cld[3] || pid == cld[4] || pid == cld[5])
            g2_killed++;
    }

    DEVSHELL_CMD_ASSERT(g2_killed == 3);

    printf(STR_PARENT "Wait on any other child\n");
    pid = call_waitpid(-1, &wstatus, cld, ARRAY_SIZE(cld));
    DEVSHELL_CMD_ASSERT(pid == cld[6]);
    return 0;
}

/*
 * Signals sent to a child and calls to waitpid(), one character per step:
 *
 *    s, t, c     send SIGSTOP, SIGTSTP, SIGCONT
 *    S, C, B     waitpid() with WUNTRACED, WCONTINUED, both of them
 *
 * What each call to waitpid() has to report:
 *
 *    s, t, c     child stopped by SIGSTOP, by SIGTSTP, child continued
 *    -           nothing
 */
static const struct {

    const char *steps;
    const char *reports;

} wpid7_cases[] = {

    /* Every stop is reported, and once */
    { "sSS",       "s-"  },
    { "sScsSS",    "ss-" },
    { "sScsCB",    "s-s" },
    { "sSccsScsS", "sss" },

    /* Every continue is reported, and once, even if the stop was not */
    { "sScCC",     "sc-" },
    { "scCC",      "c-"  },
    { "scSBB",     "-c-" },
    { "sccCC",     "c-"  },

    /* Only the last change counts, if it was not reported in time */
    { "scsB",      "s"   },
    { "sScscB",    "sc"  },

    /* Signals that don't change anything */
    { "cB",        "-"   },
    { "sSsS",      "s-"  },
    { "tsBcB",     "tc"  },
};

static char wpid7_get_report(int pid, char step)
{
    int rc, wstatus;
    int opts = WNOHANG;

    if (step == 'S' || step == 'B')
        opts |= WUNTRACED;

    if (step == 'C' || step == 'B')
        opts |= WCONTINUED;

    rc = waitpid(pid, &wstatus, opts);

    if (!rc)
        return '-';

    if (rc == pid && WIFCONTINUED(wstatus))
        return 'c';

    if (rc == pid && WIFSTOPPED(wstatus))
        return WSTOPSIG(wstatus) == SIGSTOP ? 's' : 't';

    return '?';
}

static bool wpid7_run_case(const char *steps, const char *reports, bool busy)
{
    char res[16] = {0};
    int n = 0;
    int rc, pid;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    while (!pid) {
        if (!busy)
            pause();
    }

    /* Our group can be orphaned: SIGTSTP would not stop the child there */
    rc = setpgid(pid, pid);
    DEVSHELL_CMD_ASSERT(rc == 0);
    usleep(10 * 1000); /* let the child start */

    for (const char *s = steps; *s; s++) {

        if (*s == 'S' || *s == 'C' || *s == 'B') {
            res[n++] = wpid7_get_report(pid, *s);
            continue;
        }

        kill(pid, *s == 's' ? SIGSTOP : (*s == 't' ? SIGTSTP : SIGCONT));

        if (!running_on_tilck())
            usleep(10 * 1000); /* there, a signal has no immediate effect */
    }

    kill(pid, SIGKILL);
    rc = waitpid(pid, NULL, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);

    const bool success = !strcmp(res, reports);

    printf("%s: %-10s expected: %-4s got: %-4s %s\n",
           busy ? "running " : "sleeping", steps, reports, res,
           success ? "" : "FAIL");

    return success;
}

/* A new process has nothing to report, no matter what happened to its parent */
static void wpid7_child_that_forks(void)
{
    int pid, rc;

    kill(getpid(), SIGSTOP); /* our parent makes us continue */
    pid = fork();

    while (!pid)
        pause();

    rc = waitpid(pid, NULL, WUNTRACED | WCONTINUED | WNOHANG);
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    _exit(rc == 0 ? 0 : 1);
}

/*
 * Test which stops and continues waitpid() reports, and that each of them is
 * reported once.
 */
int cmd_wpid7(int argc, char **argv)
{
    int pid, rc, wstatus;
    int failed = 0;

    for (int i = 0; i < ARRAY_SIZE(wpid7_cases); i++) {

        const char *const steps = wpid7_cases[i].steps;
        const char *const reports = wpid7_cases[i].reports;

        failed += !wpid7_run_case(steps, reports, false);
        failed += !wpid7_run_case(steps, reports, true);
    }

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid)
        wpid7_child_that_forks();

    rc = waitpid(pid, &wstatus, WUNTRACED);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFSTOPPED(wstatus));
    kill(pid, SIGCONT);

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);

    if (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0) {
        printf("FAIL: waitpid() reports a change of a new process\n");
        failed++;
    }

    return failed > 0;
}

/*
 * What waitpid() returns when a child changes state and a signal with a handler
 * is there too, SIGCHLD for a start. The child comes first: EINTR is only for
 * when there is nothing to report. The expected values are the ones of Linux.
 *
 * The test tells what to do to the children of another process, the waiter,
 * while that one is in waitpid(). It has two children, `x` and `y`.
 */
enum wpid8_event {
    wpid8_x_dies,
    wpid8_x_stops,
    wpid8_x_continues,
    wpid8_y_dies,
    wpid8_just_sigusr1,
    wpid8_x_dead_already,          /* and SIGCHLD is blocked, and pending */
};

enum wpid8_target {
    wpid8_x,
    wpid8_any,                     /* waitpid(-1) */
    wpid8_my_group,                /* waitpid(0) */
    wpid8_group,                   /* waitpid(-pgid) */
    wpid8_targets_count,
};

static const struct wpid8_case {

    const char *name;
    enum wpid8_event event;
    int opts;
    char for_x;                    /* what waitpid(x) returns: see below */
    char for_others;               /* the same, for the other ways to wait */

} wpid8_cases[] = {

    /* 'x', 'y': that child, 'i': EINTR */
    { "x dies",                    wpid8_x_dies,         0,          'x', 'x' },
    { "x stops",                   wpid8_x_stops,        0,          'i', 'i' },
    { "x stops, WUNTRACED",        wpid8_x_stops,        WUNTRACED,  'x', 'x' },
    { "x continues",               wpid8_x_continues,    0,          'i', 'i' },
    { "x continues, WCONTINUED",   wpid8_x_continues,    WCONTINUED, 'x', 'x' },
    { "y dies",                    wpid8_y_dies,         0,          'i', 'y' },
    { "SIGUSR1",                   wpid8_just_sigusr1,   0,          'i', 'i' },
    { "x is dead already",         wpid8_x_dead_already, 0,          'x', 'x' },
};

struct wpid8_report {
    char result;                   /* as in wpid8_cases, or '?' */
    int wstatus;
};

static bool wpid8_no_handler;          /* SIGCHLD has the default action */
static const struct wpid8_case *wpid8_curr;
static enum wpid8_target wpid8_curr_target;

/* The only way to send a signal here: never to a pid that is not a process */
static void wpid8_kill(int pid, int sig)
{
    DEVSHELL_CMD_ASSERT(pid > 0);
    kill(pid, sig);
}

static void wpid8_handler(int sig)
{
    /* do nothing */
}

static int wpid8_create_child(void)
{
    const int pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    while (!pid)
        pause();

    return pid;
}

/* Kills a child of ours, but only if it's there: we could have waited for it */
static void wpid8_end_child(int pid)
{
    int rc;

    if (waitpid(pid, NULL, WNOHANG) != 0)
        return;

    wpid8_kill(pid, SIGKILL);
    rc = waitpid(pid, NULL, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
}

static void wpid8_waiter(int pids_fd, int report_fd)
{
    struct wpid8_report r = { .result = '?' };
    int pids[2], target, rc;

    setpgid(0, 0);

    for (int i = 0; i < 2; i++)
        pids[i] = wpid8_create_child();

    if (wpid8_curr->event == wpid8_x_continues) {
        wpid8_kill(pids[0], SIGSTOP);
        rc = waitpid(pids[0], NULL, WUNTRACED);
        DEVSHELL_CMD_ASSERT(rc == pids[0]);
    }

    if (!wpid8_no_handler)
        sigh_install(SIGCHLD, &wpid8_handler);

    sigh_install(SIGUSR1, &wpid8_handler);

    if (wpid8_curr->event == wpid8_x_dead_already) {
        sigh_set_mask(SIG_BIT(SIGCHLD));
        wpid8_kill(pids[0], SIGKILL);
        usleep(50 * 1000);
    }

    switch (wpid8_curr_target) {

        case wpid8_x:
            target = pids[0];
            break;

        case wpid8_any:
            target = -1;
            break;

        case wpid8_my_group:
            target = 0;
            break;

        default:
            target = -getpid();
            break;
    }

    write(pids_fd, pids, sizeof(pids));
    rc = waitpid(target, &r.wstatus, wpid8_curr->opts);

    if (rc < 0)
        r.result = errno == EINTR ? 'i' : '?';
    else if (rc > 0)
        r.result = rc == pids[0] ? 'x' : rc == pids[1] ? 'y' : '?';

    signal(SIGCHLD, SIG_DFL);
    wpid8_end_child(pids[0]);
    wpid8_end_child(pids[1]);
    write(report_fd, &r, sizeof(r));
    exit(0);
}

static bool wpid8_status_is_right(int wstatus)
{
    if (wpid8_curr->opts & WUNTRACED)
        return WIFSTOPPED(wstatus) && WSTOPSIG(wstatus) == SIGSTOP;

    if (wpid8_curr->opts & WCONTINUED)
        return WIFCONTINUED(wstatus);

    return WIFSIGNALED(wstatus) && WTERMSIG(wstatus) == SIGKILL;
}

static bool wpid8_run_case(void)
{
    static const char *const names[] = { "x", "-1", "0", "-pgid" };

    const enum wpid8_target target = wpid8_curr_target;
    const char expected =
        target == wpid8_x ? wpid8_curr->for_x : wpid8_curr->for_others;

    struct wpid8_report r = { .result = '-' };
    struct pollfd p = { .events = POLLIN };
    int waiter, rc, pids[2], pids_pipe[2], report_pipe[2];

    rc = pipe(pids_pipe);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = pipe(report_pipe);
    DEVSHELL_CMD_ASSERT(rc == 0);

    waiter = fork();
    DEVSHELL_CMD_ASSERT(waiter >= 0);

    if (!waiter)
        wpid8_waiter(pids_pipe[1], report_pipe[1]);

    rc = read(pids_pipe[0], pids, sizeof(pids));
    DEVSHELL_CMD_ASSERT(rc == sizeof(pids));
    usleep(50 * 1000);             /* now it's in waitpid() */

    switch (wpid8_curr->event) {

        case wpid8_x_dies:
            wpid8_kill(pids[0], SIGKILL);
            break;

        case wpid8_x_stops:
            wpid8_kill(pids[0], SIGSTOP);
            break;

        case wpid8_x_continues:
            wpid8_kill(pids[0], SIGCONT);
            break;

        case wpid8_y_dies:
            wpid8_kill(pids[1], SIGKILL);
            break;

        case wpid8_just_sigusr1:
            wpid8_kill(waiter, SIGUSR1);
            break;

        case wpid8_x_dead_already:
            break;
    }

    p.fd = report_pipe[0];

    if (poll(&p, 1, 1000) == 1) {

        read(report_pipe[0], &r, sizeof(r));

    } else {

        /* '-': it's still waiting, so its children are there as well */
        wpid8_kill(waiter, SIGKILL);
        wpid8_kill(pids[0], SIGKILL);
        wpid8_kill(pids[1], SIGKILL);
    }

    rc = waitpid(waiter, NULL, 0);
    DEVSHELL_CMD_ASSERT(rc == waiter);
    close(pids_pipe[0]);
    close(pids_pipe[1]);
    close(report_pipe[0]);
    close(report_pipe[1]);

    printf("    waitpid(%s): '%c', expected: '%c'\n",
           names[target], r.result, expected);

    if (r.result != expected)
        return false;

    return expected == 'i' || wpid8_status_is_right(r.wstatus);
}

int cmd_wpid8(int argc, char **argv)
{
    int failed = 0;

    for (int i = 0; i < ARRAY_SIZE(wpid8_cases); i++) {

        wpid8_curr = &wpid8_cases[i];
        printf("%s\n", wpid8_curr->name);

        for (int j = 0; j < wpid8_targets_count; j++) {
            wpid8_curr_target = j;
            failed += !wpid8_run_case();
        }
    }

    /* Without a handler, nothing but the child itself ends the wait */
    printf("x dies, SIGCHLD has no handler\n");
    wpid8_no_handler = true;
    wpid8_curr = &wpid8_cases[0];

    for (int j = 0; j < wpid8_targets_count; j++) {
        wpid8_curr_target = j;
        failed += !wpid8_run_case();
    }

    printf("failed: %d\n", failed);
    return failed > 0;
}

/* The errno of wait4(), or 0 */
static int wpid9_wait4(int pid, unsigned opts)
{
    return syscall(SYS_wait4, pid, NULL, opts, NULL) < 0 ? errno : 0;
}

static bool wpid9_check(const char *what, unsigned opts, int err, int expected)
{
    printf("%s, options: %#x: errno: %d, expected: %d\n",
           what, opts, err, expected);

    return err == expected;
}

/*
 * Test that wait4() refuses the options that it does not know, before anything
 * else. __WCLONE is not here: on Linux, it's about a kind of children that
 * Tilck does not have. Tilck takes it, but it has no effect.
 */
int cmd_wpid9(int argc, char **argv)
{
    const unsigned known =
        WNOHANG | WUNTRACED | WCONTINUED | __WNOTHREAD | __WALL;

    const int bad_opt = 4;                    /* WEXITED, only for waitid() */
    bool ok = true;
    int pid, rc;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    while (!pid)
        pause();

    for (int i = 0; i < 32; i++) {

        const unsigned opt = 1u << i;
        const int err = wpid9_wait4(pid, WNOHANG | opt);

        if (opt != __WCLONE)
            ok &= wpid9_check("A child", opt, err, known & opt ? 0 : EINVAL);
    }

    wpid8_kill(pid, SIGKILL);
    ok &= wpid9_check("A child", bad_opt, wpid9_wait4(pid, bad_opt), EINVAL);
    rc = waitpid(pid, NULL, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);

    ok &= wpid9_check("No children", 0, wpid9_wait4(-1, 0), ECHILD);
    ok &= wpid9_check("No children", bad_opt, wpid9_wait4(-1, bad_opt), EINVAL);
    ok &= wpid9_check("No such pid", bad_opt, wpid9_wait4(pid, bad_opt),EINVAL);
    return !ok;
}

#define WPID10_CPU_TIME            (20 * 1000)     /* microseconds */

static long wpid10_cpu_time(const struct rusage *ru)
{
    const struct timeval *const ut = &ru->ru_utime;
    const struct timeval *const st = &ru->ru_stime;

    return (long)(ut->tv_sec + st->tv_sec) * 1000 * 1000 +
           (long)(ut->tv_usec + st->tv_usec);
}

/* Use the CPU for a while, to have something in the rusage, and exit */
static void wpid10_child(void)
{
    struct rusage ru;

    for (int i = 0; i < 10000; i++) {

        for (volatile int j = 0; j < 1000 * 1000; j++) { }

        if (getrusage(RUSAGE_SELF, &ru) < 0)
            break;

        if (wpid10_cpu_time(&ru) >= WPID10_CPU_TIME)
            _exit(23);
    }

    _exit(1);
}

/* In every case, after the first wait4() the child is gone */
static bool
wpid10_run_case(const char *what, int *wstatus, struct rusage *ru, int expected)
{
    int pid, rc, err, second_err;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid)
        wpid10_child();

    rc = wait4(pid, wstatus, 0, ru);
    err = rc < 0 ? errno : 0;
    DEVSHELL_CMD_ASSERT(rc < 0 || rc == pid);

    rc = wait4(pid, NULL, 0, NULL);
    second_err = rc < 0 ? errno : 0;

    printf("%s: errno: %d, expected: %d. Again: %d, expected: %d\n",
           what, err, expected, second_err, ECHILD);

    return err == expected && second_err == ECHILD;
}

/*
 * Test what wait4() writes to the memory of the caller: the status and the
 * resource usage. If it cannot do that, it fails, but the child was reported
 * anyway, as on Linux: nobody can wait for it again.
 */
int cmd_wpid10(int argc, char **argv)
{
    void *const bad_ptr = (void *)8;
    struct rusage ru;
    int wstatus = -1;
    bool ok = true;

    ok &= wpid10_run_case("Bad status pointer", bad_ptr, NULL, EFAULT);
    ok &= wpid10_run_case("Bad rusage pointer", NULL, bad_ptr, EFAULT);

    memset(&ru, 0xff, sizeof(ru));
    ok &= wpid10_run_case("Good pointers", &wstatus, &ru, 0);

    printf("status: %#x, CPU time: %ld us\n", wstatus, wpid10_cpu_time(&ru));
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 23);
    DEVSHELL_CMD_ASSERT(wpid10_cpu_time(&ru) >= WPID10_CPU_TIME);
    return !ok;
}

/*
 * Of the value that a process passes to exit(), its parent gets only the lower
 * 8 bits, and the rest of the status is 0.
 */
int cmd_wpid11(int argc, char **argv)
{
    static const int codes[] = { 0x100, 0x1234, -1 };

    for (int i = 0; i < ARRAY_SIZE(codes); i++) {

        int pid, rc, wstatus;

        pid = fork();
        DEVSHELL_CMD_ASSERT(pid >= 0);

        if (!pid)
            _exit(codes[i]);

        rc = waitpid(pid, &wstatus, 0);
        DEVSHELL_CMD_ASSERT(rc == pid);

        printf("exit(%#x): status: %#x\n", codes[i], wstatus);
        DEVSHELL_CMD_ASSERT(wstatus == (codes[i] & 0xff) << 8);
    }

    return 0;
}
