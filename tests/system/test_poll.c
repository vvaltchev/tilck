/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <errno.h>
#include <stdlib.h>
#include <signal.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <poll.h>
#include <time.h>

#include "devshell.h"

void regular_poll_or_select_on_pipe_child(int rfd, int wfd)
{
    const static char msg[] = "hello from poll1!";
    int rc, tot = 0;
    char buf[64];

    printf(STR_CHILD "Hello from child, wait 100ms\n");
    usleep(100 * 1000);

    printf(STR_CHILD "write() on the pipe\n");
    rc = write(wfd, msg, sizeof(msg));

    if (rc <= 0) {
        printf(STR_CHILD "ERR: write() returned %d -> %s\n",
               rc, strerror(errno));
        exit(1);
    }

    printf(STR_CHILD "wait 200ms\n");
    usleep(200 * 1000);

    printf(STR_CHILD "read from rfd\n");

    for (int i = 0; i < 64; i++) {

        rc = read(rfd, buf, sizeof(buf));

        if (rc < 0) {
            printf(
                STR_CHILD "ERR: read() returned %d -> %s\n", rc, strerror(errno)
            );
            exit(1);
        }

        if (rc == 0)
            break;

        tot += rc;
    }

    printf(STR_CHILD "tot read: %d\n", tot);
    printf(STR_CHILD "exit(0)\n");
    exit(0);
}

/* Regular comunication with child via pipe, before poll timeout */
int cmd_poll1(int argc, char **argv)
{
    struct pollfd fds[1];
    int pipefd[2];
    int wstatus;
    int rc, fl, tot;
    int failed = 0;
    char buf[64];
    pid_t childpid;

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

    fds[0] = (struct pollfd) {
        .fd = pipefd[0],        /* read end of the pipe */
        .events = POLLIN
    };

    /* Now, wait for the child to start and write something to the pipe */

    do {
        rc = poll(fds, 1, 3000 /* ms */);
    } while (rc < 0 && errno == EINTR);

    if (rc < 0) {
        printf(STR_PARENT "ERROR: poll() failed with: %s\n", strerror(errno));
        failed = 1;
        goto wait_child_and_return;
    }

    if (rc == 0) {
        printf(STR_PARENT "ERROR: poll() timed out (unexpected)\n");
        failed = 1;
        goto wait_child_and_return;
    }

    if (rc != 1) {
        printf(STR_PARENT "ERROR: poll() returned %d (expected: 1)\n", rc);
        failed = 1;
        goto wait_child_and_return;
    }

    if (!(fds[0].revents & POLLIN)) {
        printf(STR_PARENT "ERROR: no POLLIN in fds[0].revents\n");
        failed = 1;
        goto wait_child_and_return;
    }

    rc = read(fds[0].fd, buf, sizeof(buf));

    if (rc < 0) {
        printf(
            STR_PARENT "ERROR: read(fds[0]) failed with: %s\n", strerror(errno)
        );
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
    printf(STR_PARENT "Now poll() wfd with POLLOUT\n");

    fds[0] = (struct pollfd) {
        .fd = pipefd[1],        /* write end of the pipe */
        .events = POLLOUT
    };

    do {
        rc = poll(fds, 1, 3000 /* ms */);
    } while (rc < 0 && errno == EINTR);

    if (rc < 0) {
        printf(STR_PARENT "ERROR: poll() failed with: %s\n", strerror(errno));
        failed = 1;
        goto wait_child_and_return;
    }

    if (rc == 0) {
        printf(STR_PARENT "ERROR: poll() timed out (unexpected)\n");
        failed = 1;
        goto wait_child_and_return;
    }

    if (rc != 1) {
        printf(STR_PARENT "ERROR: poll() returned %d (expected: 1)\n", rc);
        failed = 1;
        goto wait_child_and_return;
    }

    if (!(fds[0].revents & POLLOUT)) {
        printf(STR_PARENT "ERROR: no POLLOUT in fds[0].revents\n");
        failed = 1;
        goto wait_child_and_return;
    }

    printf(STR_PARENT "poll() completed with POLLOUT as expected\n");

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

int cmd_poll2(int argc, char **argv)
{
    struct pollfd fds[1];
    int pipefd[2];
    int rc;

    printf("Creating a pipe...\n");
    rc = pipe(pipefd);

    if (rc < 0) {
        printf("pipe() failed. Error: %s\n", strerror(errno));
        return 1;
    }

    fds[0] = (struct pollfd) {
        .fd = pipefd[0],
        .events = POLLIN
    };

    /* NOTE: using timeout of 1 ms which is < 1 tick */
    printf("Running poll(fd, ..., 1 ms)\n");
    rc = poll(fds, ARRAY_SIZE(fds), 1);

    if (rc < 0) {
        perror("poll");
        goto err_end;
    }

    printf("poll() returned: %d\n", rc);

    if (rc != 0) {
        printf("poll() did *not* timeout as expected\n");
        goto err_end;
    }

    printf("poll() timed out, as expected\n");
    close(pipefd[0]);
    close(pipefd[1]);
    return 0;

err_end:
    close(pipefd[0]);
    close(pipefd[1]);
    return 1;
}

int cmd_poll3(int argc, char **argv)
{
    struct pollfd fds[1];
    int pipefd[2];
    char buf[64];
    int rc;

    printf("Creating a pipe...\n");
    rc = pipe(pipefd);

    if (rc < 0) {
        printf("pipe() failed. Error: %s\n", strerror(errno));
        return 1;
    }

    fds[0] = (struct pollfd) {
        .fd = pipefd[0],
        .events = POLLIN
    };

    printf("Running poll(rfd, ..., 0 ms)\n");
    rc = poll(fds, ARRAY_SIZE(fds), 0);

    if (rc < 0) {
        perror("poll");
        goto err_end;
    }

    printf("poll() returned (immediately): %d\n", rc);

    if (rc != 0) {
        printf("poll() did *not* return 0 as expected\n");
        goto err_end;
    }

    printf("Write something on the pipe\n");

    rc = write(pipefd[1], "hello", 5);
    DEVSHELL_CMD_ASSERT(rc == 5);

    printf("Running poll(rfd, ..., 0 ms)\n");
    rc = poll(fds, ARRAY_SIZE(fds), 0);

    if (rc < 0) {
        perror("poll");
        goto err_end;
    }

    printf("poll() returned (immediately): %d\n", rc);

    if (rc != 1) {
        printf("poll() did return 1 as expected\n");
        goto err_end;
    }

    printf("fds[0].revents = %p\n", (void*)(long)fds[0].revents);

    if (!(fds[0].revents & POLLIN)) {
        printf("ERROR: fds[0].revents did *not* contain POLLIN, as expected\n");
        goto err_end;
    }

    printf("Everything is alright, got POLLIN\n");

    rc = read(fds[0].fd, buf, sizeof(buf));
    DEVSHELL_CMD_ASSERT(rc > 0);

    buf[rc] = 0;
    printf("Got from the pipe: '%s'\n", buf);

    close(pipefd[0]);
    close(pipefd[1]);
    return 0;

err_end:
    close(pipefd[0]);
    close(pipefd[1]);
    return 1;
}

static void wait_and_close_child(int fd)
{
    printf(STR_CHILD "Sleep 100 ms\n");
    usleep(100 * 1000);

    printf(STR_CHILD "Close the other side of the pipe [fd: %d]\n", fd);
    close(fd);

    printf(STR_CHILD "exit(0)\n");
    exit(0);
}

static int common_pollerr_pollhup_test(const bool close_read)
{
    struct pollfd fds[1];
    int pipefd[2];
    int wstatus;
    int rc;
    int saved_errno;
    pid_t childpid;
    int fail = 0;
    int fdn = close_read ? 0 : 1;
    const char *name = close_read ? "read" : "write";

    signal(SIGPIPE, SIG_IGN); /* ignore SIGPIPE */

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
        wait_and_close_child(pipefd[fdn]);

    printf(STR_PARENT "Close the %s side of the pipe [fd: %d]\n",
           name, pipefd[fdn]);

    close(pipefd[fdn]);

    fds[0] = (struct pollfd) {
        .fd = pipefd[1 - fdn],   /* read or write side of the pipe */
        .events = 0              /* wait for errors */
    };

    printf(STR_PARENT "poll({pipefd[%d]: %d, 0}, ...)\n", 1-fdn, pipefd[1-fdn]);
    rc = poll(fds, 1, -1);

    if (rc < 0) {
        printf(STR_PARENT "poll() failed with: %s\n", strerror(errno));
        return 1;
    }

    printf(STR_PARENT "poll() returned: %d [expected: 0]\n", rc);

    if (fds[0].revents & POLLIN)
        printf(STR_PARENT "POLLIN in revents\n");

    if (fds[0].revents & POLLOUT)
        printf(STR_PARENT "POLLOUT in revents\n");

    if (fds[0].revents & POLLERR)
        printf(STR_PARENT "POLLERR in revents\n");

    if (fds[0].revents & POLLHUP)
        printf(STR_PARENT "POLLHUP in revents\n");

    if (close_read && !(fds[0].revents & POLLERR)) {
        printf(STR_PARENT "FAIL: No POLLERR in revents\n");
        fail = 1;
    }

    if (!close_read && !(fds[0].revents & POLLHUP)) {
        printf(STR_PARENT "FAIL: No POLLHUP in revents\n");
        fail = 1;
    }

    printf(STR_PARENT "waitpid()..\n");
    rc = waitpid(childpid, &wstatus, 0);

    if (rc < 0) {
        printf(STR_PARENT "waitpid() failed. Error: %s\n", strerror(errno));
        return 1;
    }

    printf(STR_PARENT "waitpid() done\n");
    printf(STR_PARENT "%s()...\n", name);
    errno = 0;

    if (close_read) {
        rc = write(pipefd[1], &wstatus, sizeof(wstatus));
    } else {
        rc = read(pipefd[0], &wstatus, sizeof(wstatus));
    }

    saved_errno = errno;

    if (rc > 0) {

        /* if rc > 0, fail in both cases */
        printf(STR_PARENT "FAIL: %s() unexpectedly returned %d!\n", name, rc);
        return 1;
    }

    printf(STR_PARENT "%s() returned %d; errno: %s\n",
           name, rc, saved_errno ? strerror(saved_errno) : "<no error>");

    if (close_read) {

        /*
         * When we close the read side of the pipe, we expect the write() to
         * fail with -1 and errno to be EPIPE.
         */

        if (!rc || saved_errno != EPIPE)
            fail = 1;

    } else {

        /*
         * When we close the write side of the pipe, we expect the read() to
         * just return 0.
         */

        if (rc < 0)
            fail = 1;
    }

    if (fail)
        printf(STR_PARENT "TEST *FAILED*\n");

    return fail;
}

/*
 * Use a pipe to communicate with child, expect POLLERR in parent after closing
 * the read side of the pipe.
 */

int cmd_pollerr(int argc, char **argv)
{
    return common_pollerr_pollhup_test(true);
}


/*
 * Use a pipe to communicate with child, expect POLLHUP in parent after closing
 * the write side of the pipe.
 */

int cmd_pollhup(int argc, char **argv)
{
    return common_pollerr_pollhup_test(false);
}

/*
 * Regression test for the multi-obj waiter "deafness on re-sleep" bug
 * that poll() and select() shared. The child writes one byte, drains
 * it itself, yields long enough to let the parent re-check the pipe
 * (finding it empty) and re-sleep, then writes again. Before the
 * signaled_list / rearm fix in wobj.c, the parent's mwobj_elem stayed
 * deregistered after the first signal — so the 2nd write fell on an
 * empty kcond wait_list and the parent slept until the poll/select
 * timeout fired. After the fix, the rearm helper puts the elem back
 * before the parent re-sleeps; the 2nd write reaches it.
 *
 * The single-CPU ordering is what makes this deterministic: on Tilck,
 * after the kernel's write() path signals the kcond and flips the
 * parent to RUNNABLE, the child keeps running until it itself yields.
 * So the read() that drains the byte happens before the parent's
 * re-check, and the parent's re-check happens before the child's 2nd
 * write (because the child is asleep in usleep at that point).
 */
void rearm_poll_or_select_on_pipe_child(int rfd, int wfd)
{
    char buf;
    int rc;

    printf(STR_CHILD "1st write\n");
    rc = write(wfd, "a", 1);

    if (rc != 1) {
        printf(STR_CHILD "ERR: 1st write returned %d -> %s\n",
               rc, strerror(errno));
        exit(1);
    }

    /*
     * Drain the byte ourselves. On single-CPU Tilck, the parent is now
     * RUNNABLE but won't get the CPU until we yield — so by the time
     * the parent's poll loop re-checks the pipe, it'll be empty.
     */

    printf(STR_CHILD "drain the byte we just wrote\n");
    rc = read(rfd, &buf, 1);

    if (rc != 1) {
        printf(STR_CHILD "ERR: read returned %d -> %s\n",
               rc, strerror(errno));
        exit(1);
    }

    /*
     * Yield: lets the parent run its re-check (finds nothing) and
     * re-sleep. The bug, if any, manifests on this very re-sleep.
     */

    printf(STR_CHILD "usleep 100ms\n");
    usleep(100 * 1000);

    printf(STR_CHILD "2nd write\n");
    rc = write(wfd, "b", 1);

    if (rc != 1) {
        printf(STR_CHILD "ERR: 2nd write returned %d -> %s\n",
               rc, strerror(errno));
        exit(1);
    }

    printf(STR_CHILD "exit(0)\n");
    exit(0);
}

int cmd_poll4(int argc, char **argv)
{
    struct pollfd fds[1];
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

    fds[0] = (struct pollfd) {
        .fd = pipefd[0],
        .events = POLLIN
    };

    /*
     * The child's yield is 100ms. A 2s timeout makes the failure mode
     * unambiguous: if poll returns 0, the bug ate our 2nd write — not
     * "the test didn't wait long enough".
     */

    printf(STR_PARENT "poll([rfd], 2000ms)..\n");

    do {
        rc = poll(fds, 1, 2000);
    } while (rc < 0 && errno == EINTR);

    waitpid(childpid, &wstatus, 0);
    close(pipefd[0]);
    close(pipefd[1]);

    if (rc < 0) {
        printf(STR_PARENT "ERROR: poll() failed with: %s\n", strerror(errno));
        return 1;
    }

    if (rc == 0) {
        printf(STR_PARENT "FAIL: poll() timed out — 2nd write was lost\n");
        return 1;
    }

    if (!(fds[0].revents & POLLIN)) {
        printf(STR_PARENT "FAIL: poll() returned %d but no POLLIN\n", rc);
        return 1;
    }

    printf(STR_PARENT "poll() correctly woke on the 2nd write\n");
    return 0;
}

/* Returns the number of the wrong results */
static int poll5_check(const char *path, int flags)
{
    struct pollfd fds[1];
    struct timeval tv = {0};
    fd_set readfds;
    int fd, poll_rc, select_rc;

    fd = open(path, flags);
    DEVSHELL_CMD_ASSERT(fd >= 0);

    fds[0] = (struct pollfd) {
        .fd = fd,
        .events = POLLIN,
    };

    FD_ZERO(&readfds);
    FD_SET(fd, &readfds);

    poll_rc = poll(fds, 1, 0);
    select_rc = select(fd + 1, &readfds, NULL, NULL, &tv);
    close(fd);

    printf("%s, flags %d: poll(): %d, revents: %#x; select(): %d\n",
           path, flags, poll_rc, fds[0].revents, select_rc);

    return poll_rc != 1 || fds[0].revents != POLLIN || select_rc != 1;
}

/*
 * A file on which read() never waits is always readable, for poll() and for
 * select(): also when it is opened read-only.
 */
int cmd_poll5(int argc, char **argv)
{
    const char *const path = "/tmp/poll5";
    int fd, rc, failures = 0;

    fd = open(path, O_CREAT | O_WRONLY, 0644);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    close(fd);

    failures += poll5_check(path, O_RDONLY);
    failures += poll5_check(path, O_RDWR);
    failures += poll5_check("/dev/null", O_RDONLY);
    failures += poll5_check("/tmp", O_RDONLY);

    rc = unlink(path);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return failures != 0;
}

/*
 * What poll() and select() say of a handle, asked if it is ready for both a
 * read and a write: as events of poll(), they must be `exp`. Returns the
 * number of the wrong results.
 */
static int poll6_check(const char *what, int fd, int exp)
{
    struct pollfd fds[1];
    struct timeval tv = {0};
    fd_set readfds, writefds;
    int rc, selected = 0;

    fds[0] = (struct pollfd) {
        .fd = fd,
        .events = POLLIN | POLLOUT,
    };

    rc = poll(fds, 1, 0);
    DEVSHELL_CMD_ASSERT(rc == !!fds[0].revents);

    FD_ZERO(&readfds);
    FD_ZERO(&writefds);
    FD_SET(fd, &readfds);
    FD_SET(fd, &writefds);
    rc = select(fd + 1, &readfds, &writefds, NULL, &tv);
    DEVSHELL_CMD_ASSERT(rc >= 0);

    if (FD_ISSET(fd, &readfds))
        selected |= POLLIN;

    if (FD_ISSET(fd, &writefds))
        selected |= POLLOUT;

    printf("%-22s poll(): %#x, select(): %#x, expected: %#x\n",
           what, fds[0].revents, selected, exp);

    return fds[0].revents != exp || selected != exp;
}

static int poll6_check_path(const char *path, int flags, const char *what)
{
    int fd, wrong;

    fd = open(path, flags);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    wrong = poll6_check(what, fd, POLLIN | POLLOUT);
    close(fd);
    return wrong;
}

/*
 * A file on which no read() and no write() ever waits is ready for both, for
 * poll() and for select(), whatever the mode it was opened with: the call that
 * the mode does not allow fails at once. An end of a pipe, instead, is never
 * ready for what only the other end does. All as on Linux.
 */
int cmd_poll6(int argc, char **argv)
{
    const char *const path = "/tmp/poll6";
    int fd, rc, pipefd[2], wrong = 0;

    fd = open(path, O_CREAT | O_WRONLY, 0644);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    close(fd);

    wrong += poll6_check_path(path, O_RDONLY, "file, O_RDONLY");
    wrong += poll6_check_path(path, O_WRONLY, "file, O_WRONLY");
    wrong += poll6_check_path(path, O_RDWR, "file, O_RDWR");
    wrong += poll6_check_path("/tmp", O_RDONLY, "directory, O_RDONLY");
    wrong += poll6_check_path("/dev/null", O_RDONLY, "/dev/null, O_RDONLY");
    wrong += poll6_check_path("/dev/null", O_WRONLY, "/dev/null, O_WRONLY");

    rc = pipe(pipefd);
    DEVSHELL_CMD_ASSERT(rc == 0);
    wrong += poll6_check("empty pipe, read end", pipefd[0], 0);
    wrong += poll6_check("empty pipe, write end", pipefd[1], POLLOUT);

    rc = write(pipefd[1], "x", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    wrong += poll6_check("1 byte, read end", pipefd[0], POLLIN);

    close(pipefd[0]);
    close(pipefd[1]);
    rc = unlink(path);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return wrong != 0;
}

static volatile int poll7_signals;

static void poll7_handler(int sig)
{
    poll7_signals++;
}

/* Waits for nothing: a child sends a signal after 100 ms */
static void poll7_wait(bool use_select)
{
    const int parent = getpid();
    struct timespec before, after;
    int pid, rc, saved_errno, elapsed;

    poll7_signals = 0;
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        usleep(100 * 1000);
        kill(parent, SIGUSR1);
        _exit(0);
    }

    clock_gettime(CLOCK_MONOTONIC, &before);
    rc = use_select ? select(0, NULL, NULL, NULL, NULL) : poll(NULL, 0, -1);
    saved_errno = errno;
    clock_gettime(CLOCK_MONOTONIC, &after);

    elapsed = (int)(after.tv_sec - before.tv_sec) * 1000;
    elapsed += (int)(after.tv_nsec - before.tv_nsec) / 1000000;

    printf("%s: %d, errno: %d, after %d ms, signals: %d\n",
           use_select ? "select()" : "poll()",
           rc, saved_errno, elapsed, poll7_signals);

    DEVSHELL_CMD_ASSERT(rc == -1 && saved_errno == EINTR);
    DEVSHELL_CMD_ASSERT(poll7_signals == 1);
    DEVSHELL_CMD_ASSERT(elapsed >= 50);
    rc = waitpid(pid, NULL, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
}

/* Test poll() and select() without files nor timeout: a signal ends them */
int cmd_poll7(int argc, char **argv)
{
    signal(SIGUSR1, &poll7_handler);
    poll7_wait(false);
    poll7_wait(true);
    signal(SIGUSR1, SIG_DFL);
    return 0;
}

/*
 * Test poll() and select() with files that are not open. For poll(), a negative
 * number is not a file: it's just ignored. Any other one is an event, with no
 * need to wait. The expected values are the ones of Linux.
 */
int cmd_poll8(int argc, char **argv)
{
    static const int timeouts[] = { -1, 0, 20 };
    struct pollfd fds[2];
    struct timeval tv = {0};
    int rc, pipefd[2];
    fd_set set;

    rc = pipe(pipefd);
    DEVSHELL_CMD_ASSERT(rc == 0);
    close(pipefd[0]);

    for (int i = 0; i < ARRAY_SIZE(timeouts); i++) {

        fds[0] = (struct pollfd) { .fd = pipefd[0], .events = POLLIN };
        rc = poll(fds, 1, timeouts[i]);
        printf("A closed file, timeout: %d: %d, revents: %#x\n",
               timeouts[i], rc, fds[0].revents);

        DEVSHELL_CMD_ASSERT(rc == 1 && fds[0].revents == POLLNVAL);

        fds[0] = (struct pollfd) { .fd = -1, .events = POLLIN };
        fds[1] = (struct pollfd) { .fd = pipefd[0], .events = POLLIN };
        rc = poll(fds, 2, timeouts[i]);
        printf("The file -1 and a closed one: %d, revents: %#x, %#x\n",
               rc, fds[0].revents, fds[1].revents);

        DEVSHELL_CMD_ASSERT(rc == 1 && !fds[0].revents);
        DEVSHELL_CMD_ASSERT(fds[1].revents == POLLNVAL);

        if (timeouts[i] < 0)
            continue;

        fds[0] = (struct pollfd) { .fd = -1, .events = POLLIN };
        rc = poll(fds, 1, timeouts[i]);
        printf("The file -1: %d, revents: %#x\n", rc, fds[0].revents);
        DEVSHELL_CMD_ASSERT(rc == 0 && !fds[0].revents);
    }

    FD_ZERO(&set);
    FD_SET(pipefd[0], &set);
    rc = select(pipefd[0] + 1, &set, NULL, NULL, NULL);
    printf("select() of a closed file: %d, errno: %d\n", rc, errno);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EBADF);

    rc = select(pipefd[0] + 1, &set, NULL, NULL, &tv);
    printf("select(), with a timeout of 0: %d, errno: %d\n", rc, errno);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EBADF);

    close(pipefd[1]);
    return 0;
}

/* The system call as it is, with a timeout in 64 bits on every machine */
static int
raw_ppoll(struct pollfd *fds, unsigned nfds, const void *timeout)
{
#ifdef SYS_ppoll_time64
    return syscall(SYS_ppoll_time64, fds, nfds, timeout, NULL, 8);
#else
    return syscall(SYS_ppoll, fds, nfds, timeout, NULL, 8);
#endif
}

/*
 * ppoll() with a timeout at an address that is not of the user: EFAULT, also if
 * there is no need to wait.
 */
int cmd_ppoll1(int argc, char **argv)
{
    static const s64 no_wait[2] = { 0, 0 };
    const ulong bad_ptrs[] = {
        BASE_VA + 16 * MB, BASE_VA, BASE_VA - 8, 8, -16ul, -8ul,
    };

    struct pollfd fds[1];
    int rc, pipefd[2], failures = 0;

    rc = pipe(pipefd);
    DEVSHELL_CMD_ASSERT(rc == 0);

    fds[0] = (struct pollfd) {
        .fd = pipefd[1],
        .events = POLLOUT,
    };

    for (int i = 0; i < ARRAY_SIZE(bad_ptrs); i++) {

        errno = 0;
        rc = raw_ppoll(fds, 1, (void *)bad_ptrs[i]);
        printf("timeout at %#lx: %d, errno: %d, expected: %d\n",
               bad_ptrs[i], rc, errno, EFAULT);

        failures += rc != -1 || errno != EFAULT;
    }

    rc = raw_ppoll(fds, 1, no_wait);
    printf("a good timeout: %d, expected: 1\n", rc);
    failures += rc != 1 || fds[0].revents != POLLOUT;

    rc = raw_ppoll(fds, 1, NULL);
    printf("no timeout: %d, expected: 1\n", rc);
    failures += rc != 1 || fds[0].revents != POLLOUT;

    close(pipefd[0]);
    close(pipefd[1]);
    DEVSHELL_CMD_ASSERT(failures == 0);
    return 0;
}

/*
 * poll() of so many files that the size of their array wraps, on a 32-bit
 * machine, to the size of one or of none: they are too many. The arguments are
 * the ones of ppoll(), that every machine has.
 */
int cmd_ppoll2(int argc, char **argv)
{
    static const unsigned counts[] = { 1u << 29, (1u << 29) + 1, -1u };
    static const s64 no_wait[2] = { 0, 0 };
    struct pollfd fds[1] = {{ .fd = -1 }};
    int rc, failures = 0;

    for (int i = 0; i < ARRAY_SIZE(counts); i++) {

        errno = 0;
        rc = raw_ppoll(fds, counts[i], no_wait);
        printf("%#x files: %d, errno: %d, expected: %d\n",
               counts[i], rc, errno, EINVAL);

        failures += rc != -1 || errno != EINVAL;
    }

    DEVSHELL_CMD_ASSERT(failures == 0);
    return 0;
}

/*
 * poll() does not wait for less than its timeout, also if that's not a whole
 * number of timer ticks.
 */
int cmd_poll9(int argc, char **argv)
{
    const int n = 4, ms = 7;
    struct timespec t0, t1;
    long us;
    int rc;

    clock_gettime(CLOCK_MONOTONIC, &t0);

    for (int i = 0; i < n; i++) {
        rc = poll(NULL, 0, ms);
        DEVSHELL_CMD_ASSERT(rc == 0);
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    us = (long)(t1.tv_sec - t0.tv_sec) * 1000000 +
         (t1.tv_nsec - t0.tv_nsec) / 1000;

    printf("%d calls with %d ms to wait: %ld us\n", n, ms, us);

    /* The first call can begin in the middle of a tick */
    return us < (n - 1) * ms * 1000;
}
