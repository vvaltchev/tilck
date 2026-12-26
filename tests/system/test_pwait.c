/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <poll.h>
#include <limits.h>
#include <sys/select.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/syscall.h>

#include "devshell.h"
#include "test_common.h"

/*
 * ppoll() and pselect6(): the time limit, which the kernel replaces with the
 * time left, and the signal mask to use during the wait. On a 32-bit machine,
 * each of them is two system calls, one for each format of the time. All the
 * expected values are the ones of Linux, where these tests pass too.
 */

struct pw_call {

    const char *name;
    int sys_n;
    bool select;
    bool time32;
};

static const struct pw_call pw_calls[] = {

#if defined(__i386__)
    { "ppoll(), 32-bit time",    SYS_ppoll,            false, true  },
    { "ppoll(), 64-bit time",    SYS_ppoll_time64,     false, false },
    { "pselect6(), 32-bit time", SYS_pselect6,         true,  true  },
    { "pselect6(), 64-bit time", SYS_pselect6_time64,  true,  false },
#else
    { "ppoll()",                 SYS_ppoll,            false, false },
    { "pselect6()",              SYS_pselect6,         true,  false },
#endif
};

/* A time as the system call wants it, in one of the two formats */
union pw_time {
    s64 t64[2];
    s32 t32[2];
};

/* The last argument of pselect6(): ppoll() has two arguments for that */
struct pw_mask {
    const void *mask;
    size_t size;
};

static int pw_ready[2];                /* a pipe with something to read */
static int pw_empty[2];                /* a pipe with nothing to read */

static void pw_create_pipes(void)
{
    int rc;

    if (pw_ready[1])
        return;

    rc = pipe(pw_ready);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = pipe(pw_empty);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = write(pw_ready[1], "x", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
}

static void
pw_set_time(const struct pw_call *c, union pw_time *t, s64 sec, s64 nsec)
{
    if (c->time32) {
        t->t32[0] = (s32)sec;
        t->t32[1] = (s32)nsec;
    } else {
        t->t64[0] = sec;
        t->t64[1] = nsec;
    }
}

/* In milliseconds, rounded up */
static s64 pw_get_time(const struct pw_call *c, const union pw_time *t)
{
    const s64 sec = c->time32 ? t->t32[0] : t->t64[0];
    const s64 nsec = c->time32 ? t->t32[1] : t->t64[1];

    return sec * 1000 + (nsec + 999999) / 1000000;
}

static s64 pw_now_ms(void)
{
    struct timespec tp;
    int rc;

    rc = clock_gettime(CLOCK_MONOTONIC, &tp);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return (s64)tp.tv_sec * 1000 + tp.tv_nsec / 1000000;
}

/*
 * Waits until there is something to read in `fd`, or for nothing if it's -1.
 * Returns what the system call does, or -errno.
 */
static int
pw_wait(const struct pw_call *c, int fd, void *limit, const struct pw_mask *m)
{
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    const int nfds = fd >= 0;
    fd_set set;
    int rc;

    if (c->select) {

        FD_ZERO(&set);

        if (fd >= 0)
            FD_SET(fd, &set);

        rc = syscall(c->sys_n, fd + 1, nfds ? &set : NULL, NULL, NULL, limit,m);

    } else {

        rc = syscall(c->sys_n,
                     nfds ? &pfd : NULL,
                     nfds,
                     limit,
                     m ? m->mask : NULL,
                     m ? m->size : 0);
    }

    return rc < 0 ? -errno : rc;
}

static void pw_expect(const char *what, int rc, int expected)
{
    printf("    %s: %d, expected: %d\n", what, rc, expected);
    DEVSHELL_CMD_ASSERT(rc == expected);
}

static void pw_expect_ms(const char *what, s64 ms, s64 min, s64 max)
{
    printf("    %s: %lld ms, expected: %lld to %lld\n",
           what, (long long)ms, (long long)min, (long long)max);

    DEVSHELL_CMD_ASSERT(IN_RANGE_INC(ms, min, max));
}

static void pw_test_bad_args(const struct pw_call *c)
{
    static const u64 no_signals;
    static const struct {
        s64 sec;
        s64 nsec;
        int expected;
    } limits[] = {
        {       5,         0,       1 },
        {       0,         0,       1 },
        {       0, 999999999,       1 },
        { INT_MAX, 999999999,       1 },
        {      -1,         0, -EINVAL },
        { INT_MIN,         0, -EINVAL },
        {       0,        -1, -EINVAL },
        {       5,        -1, -EINVAL },
        {       0, 1000000000, -EINVAL },
    };

    const struct {
        const char *what;
        struct pw_mask m;
        int expected;
    } masks[] = {
        { "no mask, size 8",       { NULL, 8 },                       1 },
        { "no mask, size 0",       { NULL, 0 },                       1 },
        { "no mask, size 1234",    { NULL, 1234 },                    1 },
        { "a mask, size 0",        { &no_signals, 0 },          -EINVAL },
        { "a mask, size 4",        { &no_signals, 4 },          -EINVAL },
        { "a mask, size 16",       { &no_signals, 16 },         -EINVAL },
        { "a mask at the addr. 8", { (void *)8, 8 },            -EFAULT },
    };

    const int fd = pw_ready[0];
    union pw_time t;
    int rc;

    pw_expect("no limit, no mask", pw_wait(c, fd, NULL, NULL), 1);
    pw_expect("limit at the address 8",
              pw_wait(c, fd, (void *)8, NULL),
              -EFAULT);

    for (int i = 0; i < ARRAY_SIZE(limits); i++) {

        pw_set_time(c, &t, limits[i].sec, limits[i].nsec);
        rc = pw_wait(c, fd, &t, NULL);
        printf("    limit {%lld, %lld}: %d, expected: %d\n",
               (long long)limits[i].sec, (long long)limits[i].nsec,
               rc, limits[i].expected);

        DEVSHELL_CMD_ASSERT(rc == limits[i].expected);
    }

    if (!c->time32) {
        pw_set_time(c, &t, INT64_MAX, 999999999);
        pw_expect("the longest limit", pw_wait(c, fd, &t, NULL), 1);
    }

    for (int i = 0; i < ARRAY_SIZE(masks); i++) {
        rc = pw_wait(c, fd, NULL, &masks[i].m);
        pw_expect(masks[i].what, rc, masks[i].expected);
    }

    if (c->select) {
        rc = syscall(c->sys_n, fd + 1, NULL, NULL, NULL, NULL, (void *)8);
        pw_expect("last argument at the address 8", rc < 0 ? -errno : rc,
                  -EFAULT);
    }
}

/* Test the arguments of ppoll() and pselect6() */
int cmd_pwait_args(int argc, char **argv)
{
    pw_create_pipes();

    for (int i = 0; i < ARRAY_SIZE(pw_calls); i++) {
        printf("%s\n", pw_calls[i].name);
        pw_test_bad_args(&pw_calls[i]);
    }

    return 0;
}

/* Waits up to `limit` for a file that is not ready, or for no files */
static void
pw_test_whole_time(const struct pw_call *c, const char *what, int fd, void *lim)
{
    const s64 start = pw_now_ms();
    const int rc = pw_wait(c, fd, lim, NULL);

    pw_expect(what, rc, 0);
    pw_expect_ms("time", pw_now_ms() - start, 40, 1000);
}

#define PW_50_MS                     (50 * 1000 * 1000)

/* The kernel cannot write the time left here: they are in read-only memory */
static const union pw_time pw_ro_time32 = { .t32 = { 0, PW_50_MS } };
static const union pw_time pw_ro_time64 = { .t64 = { 0, PW_50_MS } };

static void pw_test_time(const struct pw_call *c)
{
    const union pw_time *ro;
    union pw_time t;
    int pid, rc;

    pw_set_time(c, &t, 5, 0);
    pw_expect("ready file", pw_wait(c, pw_ready[0], &t, NULL), 1);
    pw_expect_ms("time left", pw_get_time(c, &t), 4000, 5000);

    pw_set_time(c, &t, 0, PW_50_MS);
    pw_test_whole_time(c, "a file not ready", pw_empty[0], &t);
    pw_expect_ms("time left", pw_get_time(c, &t), 0, 0);

    pw_set_time(c, &t, 0, PW_50_MS);
    pw_test_whole_time(c, "no files", -1, &t);
    pw_expect_ms("time left", pw_get_time(c, &t), 0, 0);

    /* The time left has nowhere to go, but the call was right */
    ro = c->time32 ? &pw_ro_time32 : &pw_ro_time64;
    pw_test_whole_time(c, "limit in read-only memory", pw_empty[0], (void *)ro);

#if defined(__i386__)
    if (!c->time32) {

        /* The nanoseconds are a long: there, the upper half is not used */
        pw_set_time(c, &t, 0, PW_50_MS | (7ll << 32));
        pw_test_whole_time(c, "upper half of tv_nsec", pw_empty[0], &t);
    }
#endif

    pw_set_time(c, &t, 0, 0);
    pw_expect("no time", pw_wait(c, pw_empty[0], &t, NULL), 0);

    /*
     * A child makes the file ready after 200 ms. The time limit is longer than
     * that, but in milliseconds it does not fit in 32 bits: what is left there
     * is 50 ms.
     */
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        usleep(200 * 1000);
        rc = write(pw_empty[1], "x", 1);
        _exit(rc != 1);
    }

    pw_set_time(c, &t, (1ll << 32) / 1000, ((1ll << 32) % 1000 + 50) * 1000000);
    rc = pw_wait(c, pw_empty[0], &t, NULL);
    pw_expect("a long limit", rc, 1);
    pw_expect_ms("time left", pw_get_time(c, &t), 4294900000ll, 1ll << 32);

    rc = read(pw_empty[0], &t, 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    rc = waitpid(pid, NULL, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
}

/* Test the time limit of ppoll() and pselect6(), and the time that is left */
int cmd_pwait_time(int argc, char **argv)
{
    pw_create_pipes();

    for (int i = 0; i < ARRAY_SIZE(pw_calls); i++) {
        printf("%s\n", pw_calls[i].name);
        pw_test_time(&pw_calls[i]);
    }

    return 0;
}

/* Test ppoll() and pselect(), as a program calls them, with the C library */
int cmd_pwait_libc(int argc, char **argv)
{
    static const time_t secs[] = { 0, 5, INT_MAX, (time_t)INT_MAX * 4 };
    struct timespec ts;
    struct pollfd pfd;
    fd_set set;
    int rc;

    pw_create_pipes();
    pfd = (struct pollfd) { .fd = pw_ready[0], .events = POLLIN };

    for (int i = 0; i <= ARRAY_SIZE(secs); i++) {

        const bool limit = i < ARRAY_SIZE(secs);

        ts = (struct timespec) { .tv_sec = limit ? secs[i] : 0 };
        printf("Limit: %lld seconds%s\n",
               (long long)ts.tv_sec, limit ? "" : ", NULL");

        rc = ppoll(&pfd, 1, limit ? &ts : NULL, NULL);
        pw_expect("ppoll()", rc < 0 ? -errno : rc, 1);

        FD_ZERO(&set);
        FD_SET(pfd.fd, &set);
        rc = pselect(pfd.fd + 1, &set, NULL, NULL, limit ? &ts : NULL, NULL);
        pw_expect("pselect()", rc < 0 ? -errno : rc, 1);
    }

    ts = (struct timespec) { .tv_nsec = 20 * 1000 * 1000 };
    rc = ppoll(NULL, 0, &ts, NULL);
    pw_expect("ppoll(), as a sleep", rc < 0 ? -errno : rc, 0);
    rc = pselect(0, NULL, NULL, NULL, &ts, NULL);
    pw_expect("pselect(), as a sleep", rc < 0 ? -errno : rc, 0);
    return 0;
}

static volatile int pw_handled;

static void pw_handler(int sig)
{
    pw_handled++;
}

enum pw_when {
    PW_BEFORE,                   /* the process sends the signal to itself */
    PW_DURING,                   /* a child does that, during the wait */
};

enum pw_file {
    PW_READY,
    PW_EMPTY,
    PW_NONE,                     /* no files at all */
};

struct pw_sig_case {

    const char *what;
    bool blocked;                /* SIGUSR1 blocked outside of the call */
    bool blocked_by_call;        /* ... and by the mask of the call */
    enum pw_when when;
    int limit_ms;                /* -1: no limit */
    enum pw_file file;

    int rc;
    int handled;                 /* times that the handler runs */
    int min_left;                /* range for the time left, in ms */
    int max_left;
};

static const struct pw_sig_case pw_sig_cases[] = {

    {
        "pending, unblocked by the call",
        true, false, PW_BEFORE, 5000, PW_EMPTY, -EINTR, 1, 4000, 5000
    },
    {
        "pending, unblocked by the call, no limit",
        true, false, PW_BEFORE, -1, PW_EMPTY, -EINTR, 1
    },
    {
        "pending, unblocked by the call, no time",
        true, false, PW_BEFORE, 0, PW_EMPTY, -EINTR, 1
    },
    {
        "pending, unblocked by the call, no files",
        true, false, PW_BEFORE, 5000, PW_NONE, -EINTR, 1, 4000, 5000
    },
    {
        "pending, unblocked by the call, no files, no limit",
        true, false, PW_BEFORE, -1, PW_NONE, -EINTR, 1
    },
    {
        "pending, unblocked by the call, but the file is ready",
        true, false, PW_BEFORE, 5000, PW_READY, 1, 0, 4000, 5000
    },
    {
        "it comes later, unblocked by the call",
        true, false, PW_DURING, 5000, PW_EMPTY, -EINTR, 1, 2000, 4960
    },
    {
        "it comes later, unblocked by the call, no limit",
        true, false, PW_DURING, -1, PW_EMPTY, -EINTR, 1
    },
    {
        "it comes later, unblocked by the call, no files, no limit",
        true, false, PW_DURING, -1, PW_NONE, -EINTR, 1
    },
    {
        "it comes later, blocked just by the call",
        false, true, PW_DURING, 200, PW_EMPTY, 0, 1, 0, 0
    },
    {
        "it comes later, blocked just by the call, no files",
        false, true, PW_DURING, 200, PW_NONE, 0, 1, 0, 0
    },
    {
        "it comes later, always blocked",
        true, true, PW_DURING, 200, PW_EMPTY, 0, 0, 0, 0
    },
    {
        "it comes later, never blocked",
        false, false, PW_DURING, 5000, PW_EMPTY, -EINTR, 1, 2000, 4960
    },
};

static bool pw_is_usr1_pending(void)
{
    sigset_t set;
    int rc;

    rc = sigpending(&set);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return sigismember(&set, SIGUSR1);
}

static void
pw_run_sig_case(const struct pw_call *c, const struct pw_sig_case *sc)
{
    const unsigned mask = SIG_BIT(SIGUSR2) | (sc->blocked * SIG_BIT(SIGUSR1));
    const u64 call_set = (u64)sc->blocked_by_call << (SIGUSR1 - 1);
    const struct pw_mask call_mask = { &call_set, sizeof(call_set) };
    const int fds[] = { pw_ready[0], pw_empty[0], -1 };
    const int self = getpid();
    const bool limit = sc->limit_ms >= 0;
    union pw_time t;
    int pid = -1, rc;

    pw_handled = 0;
    sigh_install(SIGUSR1, &pw_handler);
    sigh_set_mask(mask);

    if (sc->when == PW_BEFORE) {

        kill(self, SIGUSR1);

    } else {

        pid = fork();
        DEVSHELL_CMD_ASSERT(pid >= 0);

        if (!pid) {
            usleep(80 * 1000);
            kill(self, SIGUSR1);
            _exit(0);
        }
    }

    DEVSHELL_CMD_ASSERT(pw_handled == 0);
    pw_set_time(c, &t, sc->limit_ms / 1000, sc->limit_ms % 1000 * 1000000ll);
    rc = pw_wait(c, fds[sc->file], limit ? &t : NULL, &call_mask);

    printf("    %s: %d, expected: %d, handler runs: %d, expected: %d\n",
           sc->what, rc, sc->rc, pw_handled, sc->handled);

    DEVSHELL_CMD_ASSERT(rc == sc->rc);
    DEVSHELL_CMD_ASSERT(pw_handled == sc->handled);
    DEVSHELL_CMD_ASSERT(pw_is_usr1_pending() == !sc->handled);
    sigh_check_mask("After the call", mask);

    if (limit) {
        const s64 left = pw_get_time(c, &t);
        pw_expect_ms("time left", left, sc->min_left, sc->max_left);
    }

    /* This discards the signal, if it's still pending */
    sigh_install(SIGUSR1, SIG_IGN);

    if (pid > 0) {
        rc = waitpid(pid, NULL, 0);
        DEVSHELL_CMD_ASSERT(rc == pid);
    }

    sigh_install(SIGUSR1, SIG_DFL);
    sigh_set_mask(0);
}

/* A wrong array of files: the mask is back, and the signal is still there */
static void pw_test_bad_ptr(const struct pw_call *c)
{
    static const u64 no_signals;
    const struct pw_mask call_mask = { &no_signals, sizeof(no_signals) };
    void *const bad_ptr = (void *)8;
    int rc;

    pw_handled = 0;
    sigh_install(SIGUSR1, &pw_handler);
    sigh_set_mask(SIG_BIT(SIGUSR1));
    kill(getpid(), SIGUSR1);

    if (c->select)
        rc = syscall(c->sys_n, 1, bad_ptr, NULL, NULL, NULL, &call_mask);
    else
        rc = syscall(c->sys_n, bad_ptr, 1, NULL, &no_signals, 8);

    pw_expect("files at the address 8", rc < 0 ? -errno : rc, -EFAULT);
    DEVSHELL_CMD_ASSERT(pw_handled == 0);
    DEVSHELL_CMD_ASSERT(pw_is_usr1_pending());
    sigh_check_mask("After the call", SIG_BIT(SIGUSR1));
    sigh_install(SIGUSR1, SIG_IGN);
    sigh_install(SIGUSR1, SIG_DFL);
    sigh_set_mask(0);
}

/* Test the signal mask of ppoll() and pselect6() */
int cmd_pwait_mask(int argc, char **argv)
{
    pw_create_pipes();

    for (int i = 0; i < ARRAY_SIZE(pw_calls); i++) {

        printf("%s\n", pw_calls[i].name);

        for (int j = 0; j < ARRAY_SIZE(pw_sig_cases); j++)
            pw_run_sig_case(&pw_calls[i], &pw_sig_cases[j]);

        pw_test_bad_ptr(&pw_calls[i]);
    }

    return 0;
}
