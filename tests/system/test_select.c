/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <errno.h>
#include <stdlib.h>
#include <signal.h>
#include <fcntl.h>
#include <time.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <sys/select.h>
#include <sys/syscall.h>

#include "devshell.h"
#include "test_common.h"

void regular_poll_or_select_on_pipe_child(int rfd, int wfd);
void rearm_poll_or_select_on_pipe_child(int rfd, int wfd);


/* Regular comunication with child via pipe, before poll timeout */
int cmd_select1(int argc, char **argv)
{
    struct timeval tv;
    fd_set readfds, writefds;
    int nfds, pipefd[2];
    int wstatus;
    int rc, fl, tot;
    char buf[64];
    pid_t childpid;
    int failed = 0;

    signal(SIGPIPE, SIG_IGN); /* ignore SIGPIPE */

    printf(STR_PARENT "Calling pipe()\n");
    rc = pipe(pipefd);

    if (rc < 0) {
        printf(STR_PARENT "pipe() failed. Error: %s\n", strerror(errno));
        exit(1);
    }

    printf(STR_PARENT "fork()..\n");
    childpid = fork();
    DEVSHELL_CMD_ASSERT(childpid >= 0);

    if (!childpid)
        regular_poll_or_select_on_pipe_child(pipefd[0], pipefd[1]);

    /* Wait on the read end of the pipe */
    FD_ZERO(&readfds);
    FD_ZERO(&writefds);
    FD_SET(pipefd[0], &readfds);
    tv.tv_sec = 3;
    tv.tv_usec = 0;
    nfds = pipefd[0] + 1;

    /* Now, wait for the child to start and write something to the pipe */

    do {
        rc = select(nfds, &readfds, &writefds, NULL, &tv);
    } while (rc < 0 && errno == EINTR);

    if (rc < 0) {
        printf(STR_PARENT "ERROR: select() failed with: %s\n", strerror(errno));
        failed = 1;
        goto wait_child_and_return;
    }

    if (rc == 0) {
        printf(STR_PARENT "ERROR: select() timed out (unexpected)\n");
        failed = 1;
        goto wait_child_and_return;
    }

    if (rc != 1) {
        printf(STR_PARENT "ERROR: select() returned %d (expected: 1)\n", rc);
        failed = 1;
        goto wait_child_and_return;
    }

    if (!FD_ISSET(pipefd[0], &readfds)) {
        printf(STR_PARENT "ERROR: pipefd[0] is NOT set in readfds\n");
        failed = 1;
        goto wait_child_and_return;
    }

    rc = read(pipefd[0], buf, sizeof(buf));

    if (rc < 0) {
        printf(STR_PARENT "ERROR: read(rfd]) failed with: %s\n",
               strerror(errno));
        failed = 1;
        goto wait_child_and_return;
    }

    buf[rc] = 0;
    printf(STR_PARENT "Got: '%s' from child\n", buf);
    printf(STR_PARENT "Now make wfd nonblock and fill the buffer\n");

    fl = fcntl(pipefd[1], F_GETFL, 0);

    if (fl < 0) {
        printf(STR_PARENT "fcntl(pipefd[1]) failed with: %s\n",
               strerror(errno));
        goto wait_child_and_return;
    }

    fl |= O_NONBLOCK;
    rc = fcntl(pipefd[1], F_SETFL, fl);
    DEVSHELL_CMD_ASSERT(rc == 0);

    tot = 0;

    do {

        if ((rc = write(pipefd[1], &buf[0], 1)) > 0)
            tot += rc;

    } while (rc > 0);

    printf(STR_PARENT "Restore the blocking mode on wfd\n");
    rc = fcntl(pipefd[1], F_SETFL, fl & ~O_NONBLOCK);
    DEVSHELL_CMD_ASSERT(rc == 0);

    printf(STR_PARENT "The pipe buffer is full after writing %d bytes\n", tot);
    printf(STR_PARENT "Now select() wfd with writefds\n");

    FD_ZERO(&readfds);
    FD_ZERO(&writefds);
    FD_SET(pipefd[1], &writefds);
    tv.tv_sec = 3;
    tv.tv_usec = 0;
    nfds = pipefd[1] + 1;

    do {
        rc = select(nfds, &readfds, &writefds, NULL, &tv);
    } while (rc < 0 && errno == EINTR);

    if (rc < 0) {
        printf(STR_PARENT "ERROR: select() failed with: %s\n", strerror(errno));
        failed = 1;
        goto wait_child_and_return;
    }

    if (rc == 0) {
        printf(STR_PARENT "ERROR: select() timed out (unexpected)\n");
        failed = 1;
        goto wait_child_and_return;
    }

    if (rc != 1) {
        printf(STR_PARENT "ERROR: select() returned %d (expected: 1)\n", rc);
        failed = 1;
        goto wait_child_and_return;
    }

    if (!FD_ISSET(pipefd[1], &writefds)) {
        printf(STR_PARENT "ERROR: pipefd[1] is NOT set in writefds\n");
        failed = 1;
        goto wait_child_and_return;
    }

    printf(STR_PARENT "select() completed as expected\n");

wait_child_and_return:

    printf(STR_PARENT "waitpid()..\n");
    rc = waitpid(childpid, &wstatus, 0);

    if (rc < 0) {
        printf(STR_PARENT "waitpid() failed. Error: %s\n", strerror(errno));
        return 1;
    }

    printf(STR_PARENT "waitpid() done\n");
    close(pipefd[0]);
    close(pipefd[1]);
    return failed;
}

/* Test select() with tv != NULL, but tv_sec = tv_usec = 0 */
int cmd_select2(int argc, char **argv)
{
    struct timeval tv;
    fd_set readfds;
    int nfds, pipefd[2];
    char buf[64];
    int rc;

    printf("Creating a pipe...\n");
    rc = pipe(pipefd);

    if (rc < 0) {
        printf("pipe() failed. Error: %s\n", strerror(errno));
        return 1;
    }

    FD_ZERO(&readfds);
    FD_SET(pipefd[0], &readfds);
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    nfds = pipefd[0] + 1;

    printf("Running select()...\n");
    rc = select(nfds, &readfds, NULL, NULL, &tv);

    if (rc < 0) {
        perror("select");
        return 1;
    }

    printf("select() returned (immediately): %d\n", rc);

    if (rc != 0) {
        printf("select() did *not* return 0 as expected\n");
        return 1;
    }

    printf("Write something on the pipe\n");

    rc = write(pipefd[1], "hello", 5);
    DEVSHELL_CMD_ASSERT(rc == 5);

    FD_ZERO(&readfds);
    FD_SET(pipefd[0], &readfds);
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    nfds = pipefd[0] + 1;

    printf("Running select()\n");
    rc = select(nfds, &readfds, NULL, NULL, &tv);

    if (rc < 0) {
        perror("select");
        return 1;
    }

    printf("select() returned (immediately): %d\n", rc);

    if (rc != 1) {
        printf("select() did return 1 as expected\n");
        return 1;
    }

    if (!FD_ISSET(pipefd[0], &readfds)) {
        printf(STR_PARENT "ERROR: pipefd[0] is NOT set in readfds\n");
        return 1;
    }

    printf("Everything is alright, pipefd[0] is set in readfds\n");

    rc = read(pipefd[0], buf, sizeof(buf));
    DEVSHELL_CMD_ASSERT(rc > 0);

    buf[rc] = 0;
    printf("Got from the pipe: '%s'\n", buf);

    close(pipefd[0]);
    close(pipefd[1]);
    return 0;
}

/* Trigger the timeout case */
int cmd_select3(int argc, char **argv)
{
    struct timeval tv;
    fd_set readfds;
    int pipefd[2];
    int rc;

    printf("Creating a pipe...\n");
    rc = pipe(pipefd);

    if (rc < 0) {
        printf("pipe() failed. Error: %s\n", strerror(errno));
        return 1;
    }

    FD_ZERO(&readfds);
    FD_SET(pipefd[0], &readfds);
    tv.tv_sec = 0;
    tv.tv_usec = 100 * 1000;

    printf("Running select()\n");
    rc = select(1, &readfds, NULL, NULL, &tv);

    if (rc < 0) {
        perror("select");
        goto err_end;
    }

    if (rc > 0) {
        printf("ERROR: unexpected return value %d > 0\n", rc);
        goto err_end;
    }

    printf("select() returned 0 (timeout), as expected\n");
    close(pipefd[0]);
    close(pipefd[1]);
    return 0;

err_end:
    close(pipefd[0]);
    close(pipefd[1]);
    return 1;
}

/* Select as nanosleep() */
int cmd_select4(int argc, char **argv)
{
    struct timeval tv, rtv1, rtv2;
    u64 ts1, ts2, elapsed;
    int rc;
    int attempts_cnt = 1;
    int sleep_ms = 100;
    const int max_attempts = 5;

again:

    printf("Running select(0, NULL, NULL, NULL, &tv /* %d ms */)\n", sleep_ms);

    gettimeofday(&rtv1, NULL);
    {
        tv.tv_sec = 0;
        tv.tv_usec = sleep_ms * 1000;
        rc = select(0, NULL, NULL, NULL, &tv);

        if (rc != 0) {
            printf("ERROR: selected returned %d instead of 0 [err: %s]\n",
                   rc, strerror(errno));
            return 1;
        }
    }
    gettimeofday(&rtv2, NULL);

    ts1 = (u64)rtv1.tv_sec * 1000 + rtv1.tv_usec / 1000;
    ts2 = (u64)rtv2.tv_sec * 1000 + rtv2.tv_usec / 1000;
    elapsed = ts2 - ts1;
    printf("Elapsed: %" PRIu64 " ms\n", elapsed);

    if ((elapsed < 90 * sleep_ms / 100) || (elapsed > 110 * sleep_ms / 100)) {
        printf("Elapsed was more than expected (%d <= t <= %d ms)\n",
               90 * sleep_ms / 100, 110 * sleep_ms / 100);

        if (attempts_cnt >= max_attempts) {
            printf("We failed already %d times. STOP\n", max_attempts);
            return 1;
        }

        printf("Probably that was caused by the load of the host machine\n");
        printf("Re-running the test again...\n");

        attempts_cnt++;
        sleep_ms *= 2;
        printf("\n\n[attempt %d of %d] ...\n", attempts_cnt, max_attempts);
        goto again;
    }

    return 0;
}

/*
 * Sibling of cmd_poll4: same child dance (write, drain, yield, write),
 * but the parent waits via select() instead of poll(). The underlying
 * multi-obj waiter / signaled_list machinery is shared between the two
 * syscalls, so we want both exercised. See cmd_poll4 in test_poll.c for
 * the full scenario description.
 */
int cmd_select5(int argc, char **argv)
{
    struct timeval tv;
    fd_set readfds;
    int pipefd[2];
    int wstatus;
    int rc;
    pid_t childpid;

    printf(STR_PARENT "Calling pipe()\n");
    rc = pipe(pipefd);

    if (rc < 0) {
        printf(STR_PARENT "pipe() failed. Error: %s\n", strerror(errno));
        return 1;
    }

    printf(STR_PARENT "fork()..\n");
    childpid = fork();
    DEVSHELL_CMD_ASSERT(childpid >= 0);

    if (!childpid)
        rearm_poll_or_select_on_pipe_child(pipefd[0], pipefd[1]);

    FD_ZERO(&readfds);
    FD_SET(pipefd[0], &readfds);
    tv.tv_sec = 2;
    tv.tv_usec = 0;

    printf(STR_PARENT "select(rfd, 2s)..\n");

    do {
        rc = select(pipefd[0] + 1, &readfds, NULL, NULL, &tv);
    } while (rc < 0 && errno == EINTR);

    waitpid(childpid, &wstatus, 0);
    close(pipefd[0]);
    close(pipefd[1]);

    if (rc < 0) {
        printf(STR_PARENT "ERROR: select() failed with: %s\n", strerror(errno));
        return 1;
    }

    if (rc == 0) {
        printf(STR_PARENT "FAIL: select() timed out — 2nd write was lost\n");
        return 1;
    }

    if (!FD_ISSET(pipefd[0], &readfds)) {
        printf(STR_PARENT "FAIL: select() returned %d but rfd not set\n", rc);
        return 1;
    }

    printf(STR_PARENT "select() correctly woke on the 2nd write\n");
    return 0;
}

/*
 * select() of `ready`, which has something to read, and of `closed`, which is
 * not open and is in the set number `set`. Returns 1 if it's not an EBADF, or
 * if the sets are not as they were.
 */
static int
select6_check(int ready, int closed, int set, struct timeval *tv)
{
    struct timeval t = {0};
    fd_set sets[3], old_sets[3];
    int rc, err;

    for (int i = 0; i < 3; i++)
        FD_ZERO(&sets[i]);

    FD_SET(ready, &sets[0]);
    FD_SET(closed, &sets[set]);
    memcpy(old_sets, sets, sizeof(sets));

    if (tv)
        t = *tv; /* select() can change it */

    rc = select(MAX(ready, closed) + 1,
                &sets[0], &sets[1], &sets[2], tv ? &t : NULL);

    err = rc < 0 ? errno : 0;

    if (err == EBADF && !memcmp(old_sets, sets, sizeof(sets)))
        return 0;

    printf("ready: %d, closed: %d, in the set %d: rc: %d, errno: %d\n",
           ready, closed, set, rc, err);
    return 1;
}

/*
 * A descriptor that is not open is an EBADF also when another one is ready, in
 * any of the sets, and before or after that one. One that is not less than the
 * first argument is not looked at.
 */
int cmd_select6(int argc, char **argv)
{
    struct timeval zero = {0};
    struct timeval some = { .tv_usec = 20 * 1000 };
    int rc, before, after, pipefd[2], wrong = 0;
    fd_set set;

    before = dup(0);
    DEVSHELL_CMD_ASSERT(before > 0);
    rc = pipe(pipefd);
    DEVSHELL_CMD_ASSERT(rc == 0);
    after = dup(0);
    DEVSHELL_CMD_ASSERT(after > pipefd[0] && before < pipefd[0]);
    close(before);
    close(after);

    rc = write(pipefd[1], "a", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);

    for (int i = 0; i < 3; i++) {
        wrong += select6_check(pipefd[0], before, i, NULL);
        wrong += select6_check(pipefd[0], before, i, &zero);
        wrong += select6_check(pipefd[0], after, i, NULL);
        wrong += select6_check(pipefd[0], after, i, &zero);
        wrong += select6_check(pipefd[0], after, i, &some);
    }

    FD_ZERO(&set);
    FD_SET(pipefd[0], &set);
    FD_SET(after, &set);
    rc = select(after, &set, NULL, NULL, NULL);
    DEVSHELL_CMD_ASSERT(rc == 1 && FD_ISSET(pipefd[0], &set));

    close(pipefd[0]);
    close(pipefd[1]);
    return wrong != 0;
}

/*
 * How long `n` calls of select() take, one after the other, each with a timeout
 * of `usec` and with nothing ready: `fd` is an empty pipe. In microseconds.
 */
static long
select7_wait(int fd, int usec, int n)
{
    struct timespec t0, t1;
    struct timeval tv;
    fd_set set;
    int rc;

    clock_gettime(CLOCK_MONOTONIC, &t0);

    for (int i = 0; i < n; i++) {
        tv = (struct timeval) { .tv_usec = usec };
        FD_ZERO(&set);
        FD_SET(fd, &set);
        rc = select(fd + 1, &set, NULL, NULL, &tv);
        DEVSHELL_CMD_ASSERT(rc == 0 && !FD_ISSET(fd, &set));
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    return (long)(t1.tv_sec - t0.tv_sec) * 1000000 +
           (t1.tv_nsec - t0.tv_nsec) / 1000;
}

/*
 * select() does not wait with a timeout of zero. With any other one, it does,
 * and not for less than that: also if it's not a whole number of timer ticks.
 */
int cmd_select7(int argc, char **argv)
{
    static const int usecs[] = { 1000, 6000 };
    const int n = 100;
    int rc, pipefd[2], wrong = 0;
    long us;

    rc = pipe(pipefd);
    DEVSHELL_CMD_ASSERT(rc == 0);

    /* A tick is of 1 ms or more. Not just once: the host can be busy */
    for (int i = 0; i < 5; i++) {

        us = select7_wait(pipefd[0], 0, n);
        printf("%d calls with no time to wait: %ld us\n", n, us);

        if (us < n * 1000 / 2)
            break;
    }

    wrong += us >= n * 1000 / 2;

    for (int i = 0; i < ARRAY_SIZE(usecs); i++) {

        us = select7_wait(pipefd[0], usecs[i], 10);
        printf("10 calls with %d us to wait: %ld us\n", usecs[i], us);

        /* The first call can begin in the middle of a tick */
        wrong += us < 8 * usecs[i];
    }

    close(pipefd[0]);
    close(pipefd[1]);
    return wrong != 0;
}

#if defined(SYS__newselect)
    #define SELECT_SYSCALL       SYS__newselect
#elif defined(SYS_select)
    #define SELECT_SYSCALL       SYS_select
#endif

/*
 * The timeouts that the system call takes, and what it writes back there when
 * nothing is ready in time. The C library is of no use for that: select() has
 * its own checks of the timeout, and calls the kernel with a copy of it.
 */
int cmd_select8(int argc, char **argv)
{
#ifdef SELECT_SYSCALL

    static const struct {

        long tv[2];
        int rc;
        int err;

    } cases[] = {

        { {  0,       0 },  0, 0      },
        { {  0,    1000 },  0, 0      },
        { {  0, 1000000 },  1, 0      },
        { {  0,      -1 }, -1, EINVAL },
        { { -1,       0 }, -1, EINVAL },
        { {  1,   -1000 }, -1, EINVAL },
    };

    int rc, err, empty[2], ready[2], wrong = 0;

    rc = pipe(empty);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = pipe(ready);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = write(ready[1], "a", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {

        const int fd = cases[i].rc ? ready[0] : empty[0];
        const long *const tv = cases[i].tv;
        long t[2] = { tv[0], tv[1] };
        bool ok;
        fd_set set;

        FD_ZERO(&set);
        FD_SET(fd, &set);
        rc = syscall(SELECT_SYSCALL, fd + 1, &set, NULL, NULL, t);
        err = rc < 0 ? errno : 0;
        ok = rc == cases[i].rc && err == cases[i].err;

        if (!rc)
            ok = ok && !t[0] && !t[1];                    /* no time left */
        else if (err)
            ok = ok && t[0] == tv[0] && t[1] == tv[1];    /* as it was */

        printf("[%s] {%ld, %ld}: rc: %d, errno: %d, after: {%ld, %ld}\n",
               ok ? "ok" : "WRONG", tv[0], tv[1], rc, err, t[0], t[1]);

        wrong += !ok;
    }

    close(empty[0]);
    close(empty[1]);
    close(ready[0]);
    close(ready[1]);
    return wrong != 0;

#else
    printf("[SKIP]: there is only pselect6() on this architecture\n");
    return 0;
#endif
}

#ifdef SELECT_SYSCALL

/*
 * select() of `fd`, or of nothing if it's -1, with the timeout `tv`. Returns 1
 * if it does not end with `exp_err`. As in select8, not with the C library.
 */
static int
select9_check(const char *what, int fd, const long *tv, int exp_err)
{
    fd_set set;
    int rc, err;

    FD_ZERO(&set);

    if (fd >= 0)
        FD_SET(fd, &set);

    rc = syscall(SELECT_SYSCALL, fd + 1, &set, NULL, NULL, tv);
    err = rc < 0 ? errno : 0;

    printf("[%s] %s: rc: %d, errno: %d, expected: %d, after: {%ld, %ld}\n",
           err == exp_err ? "ok" : "WRONG",
           what, rc, err, exp_err, tv[0], tv[1]);

    return err != exp_err;
}

#endif

/*
 * The time left is written in the timeout also when a signal ends the wait. If
 * the timeout is in read-only memory, select() returns the same without it.
 */
int cmd_select9(int argc, char **argv)
{
#ifdef SELECT_SYSCALL

    static const long ro_short[2] = { 0, 5000 };
    static const long ro_long[2] = { 1, 0 };
    int rc, pid, pipefd[2], wrong = 0;

    rc = pipe(pipefd);
    DEVSHELL_CMD_ASSERT(rc == 0);
    wrong += select9_check("read-only", -1, ro_short, 0);
    pid = sigh_start_sender();

    for (int i = 0; i < 2; i++) {

        long tv[2] = { 1, 0 };

        if (i == 0)
            wrong += select9_check("no files", -1, tv, EINTR);
        else
            wrong += select9_check("a file", pipefd[0], tv, EINTR);

        if (tv[0] != 0 || !IN_RANGE(tv[1], 1, 1000000)) {
            printf("[WRONG] the time left: it was of 1 second\n");
            wrong++;
        }
    }

    wrong += select9_check("read-only, a signal", -1, ro_long, EINTR);
    sigh_stop_sender(pid);
    close(pipefd[0]);
    close(pipefd[1]);
    return wrong != 0;

#else
    printf("[SKIP]: there is only pselect6() on this architecture\n");
    return 0;
#endif
}
