/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <errno.h>
#include <stdlib.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#include <sched.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/select.h>
#include <sys/time.h>

#include "devshell.h"
#include "test_common.h"

static void pipe_cmd1_child(int rfd, int wfd)
{
    char buf[64];
    int rc;

    printf(STR_CHILD "read from pipe...\n");

    rc = read(rfd, buf, sizeof(buf));

    if (rc < 0) {
        printf(STR_CHILD "read returned %d, error: %s\n", rc, strerror(errno));
        exit(1);
    }

    buf[rc] = 0;

    printf(STR_CHILD "got: '%s'\n", buf);
    printf(STR_CHILD "Done.\n");
    exit(0);
}

/* Basic pipe read/write test between parent and child process */
int cmd_pipe1(int argc, char **argv)
{
    char buf[64];
    int rfd, wfd;
    int wstatus;
    int rc;
    pid_t childpid;

    printf(STR_PARENT "Creating the pipe..\n");

    {
        int pipefd[2];
        rc = pipe(pipefd);

        if (rc < 0) {
            printf(STR_PARENT "pipe() failed. Error: %s\n", strerror(errno));
            return 1;
        }

        rfd = pipefd[0];
        wfd = pipefd[1];
    }

    printf(STR_PARENT "Doing fork()..\n");
    childpid = fork();
    DEVSHELL_CMD_ASSERT(childpid >= 0);

    if (!childpid)
        pipe_cmd1_child(rfd, wfd);

    printf(STR_PARENT "Wait 100 ms\n");
    usleep(100 * 1000);

    printf(STR_PARENT "Writing 'hello' to the pipe..\n");

    strcpy(buf, "hello");
    rc = write(wfd, buf, strlen(buf));

    if (rc < 0) {
        printf(STR_PARENT "write() failed. Error: %s\n", strerror(errno));
        return 1;
    }

    printf(STR_PARENT "Done.\n");
    rc = waitpid(childpid, &wstatus, 0);

    if (rc < 0) {
        printf(STR_PARENT "waitpid() failed. Error: %s\n", strerror(errno));
        return 1;
    }

    printf(STR_PARENT "Child done.\n");
    return 0;
}

static void pipe_cmd2_child(int rfd, int wfd)
{
    char buf[64] = "whatever";
    int rc;

    printf(STR_CHILD "close the read side of the pipe\n");
    close(rfd);

    printf(STR_CHILD "write to pipe, expecting SIGPIPE\n");
    errno = 0;
    rc = write(wfd, buf, sizeof(buf));

    printf(STR_CHILD "write returned %d (%s)\n", rc, strerror(errno));
    printf(STR_CHILD "while we expected to die\n");
    exit(1);
}

/* Test the broken pipe case */
int cmd_pipe2(int argc, char **argv)
{
    int code, term_sig;
    int rfd, wfd;
    int wstatus;
    int rc;
    pid_t childpid;

    printf(STR_PARENT "Creating the pipe..\n");

    {
        int pipefd[2];
        rc = pipe(pipefd);

        if (rc < 0) {
            printf(STR_PARENT "pipe() failed. Error: %s\n", strerror(errno));
            return 1;
        }

        rfd = pipefd[0];
        wfd = pipefd[1];
    }

    printf(STR_PARENT "Close the read side of the pipe\n");
    close(rfd);

    printf(STR_PARENT "Doing fork()..\n");
    childpid = fork();
    DEVSHELL_CMD_ASSERT(childpid >= 0);

    if (!childpid)
        pipe_cmd2_child(rfd, wfd);

    printf(STR_PARENT "Done.\n");
    rc = waitpid(childpid, &wstatus, 0);

    if (rc < 0) {
        printf(STR_PARENT "waitpid() failed. Error: %s\n", strerror(errno));
        return 1;
    }

    printf(STR_PARENT "Child done.\n");

    code = WEXITSTATUS(wstatus);
    term_sig = WTERMSIG(wstatus);

    if (term_sig != SIGPIPE) {
        printf(STR_PARENT "The child didn't die with SIGPIPE as expected\n");
        printf(STR_PARENT "exit code: %d, term_sig: %d\n", code, term_sig);
        return 1;
    }

    printf(STR_PARENT "The child died with SIGPIPE, as expected\n");
    return 0;
}

static void pipe_cmd3_child(void *unused_arg)
{
    int pipefd[2];
    int rc;

    printf("Ignore SIGPIPE..\n");
    signal(SIGPIPE, SIG_IGN); /* ignore SIGPIPE */

    printf("Calling pipe()\n");
    rc = pipe(pipefd);

    if (rc < 0) {
        printf("pipe() failed. Error: %s\n", strerror(errno));
        exit(1);
    }

    printf("Close the read side of the pipe...\n");
    close(pipefd[0]);

    printf("Trying to write something..\n");
    rc = write(pipefd[1], &rc, sizeof(rc));

    if (rc >= 0) {
        printf("write() succeeded returning %d instead of failing\n", rc);
        exit(1);
    }

    if (errno != EPIPE) {
        printf("write() failed with %s instead of with EPIPE\n",
               strerror(errno));
        exit(1);
    }

    printf("write() failed with EPIPE, as expected\n");
    exit(0);
}

/* Test the broken pipe case with SIGPIPE ignored */
int cmd_pipe3(int argc, char **argv)
{
    int rc;

    printf("Try the broken pipe case with SIGPIPE ignored...\n");
    rc = test_sig(&pipe_cmd3_child, NULL, 0, 0, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/* Test pipes with O_NONBLOCK */
int cmd_pipe4(int argc, char **argv)
{
    char buf[64];
    int pipefd[2];
    int rc;
    int tot;

    printf("Calling pipe()\n");
    rc = pipe(pipefd);

    if (rc < 0) {
        printf("pipe() failed. Error: %s\n", strerror(errno));
        return 1;
    }

    printf("Set the read fd in NONBLOCK mode\n");
    rc = fcntl(pipefd[0], F_GETFL);

    if (rc < 0) {
        printf("fcntl(pipefd[0], F_GETFL) failed: %s\n", strerror(errno));
        return 1;
    }

    rc = fcntl(pipefd[0], F_SETFL, rc | O_NONBLOCK);

    if (rc < 0) {
        printf("fcntl(pipefd[0], F_SETFL) failed: %s\n", strerror(errno));
        return 1;
    }

    printf("read() expecting to get EAGAIN\n");

    rc = read(pipefd[0], buf, sizeof(buf));
    DEVSHELL_CMD_ASSERT(rc == -1);
    DEVSHELL_CMD_ASSERT(errno == EAGAIN);

    printf("write() hello\n");
    rc = write(pipefd[1], "hello", 5);
    DEVSHELL_CMD_ASSERT(rc == 5);

    printf("read() expecting to get 'hello'\n");
    rc = read(pipefd[0], buf, sizeof(buf));
    DEVSHELL_CMD_ASSERT(rc == 5);
    buf[rc] = 0;

    DEVSHELL_CMD_ASSERT(!strcmp(buf, "hello"));

    printf("Set the write fd in NONBLOCK mode\n");

    rc = fcntl(pipefd[1], F_GETFL);

    if (rc < 0) {
        printf("fcntl(pipefd[0], F_GETFL) failed: %s\n", strerror(errno));
        return 1;
    }

    rc = fcntl(pipefd[1], F_SETFL, rc | O_NONBLOCK);

    if (rc < 0) {
        printf("fcntl(pipefd[0], F_SETFL) failed: %s\n", strerror(errno));
        return 1;
    }

    printf("write until EAGAIN is hit\n");

    for (tot = 0; ; tot++) {

        rc = write(pipefd[1], buf, 1);

        if (rc < 0)
            break;
    }

    rc = errno;

    printf("write() failed [expected] with: %s\n", strerror(rc));
    printf("bytes written: %d\n", tot);

    DEVSHELL_CMD_ASSERT(rc == EAGAIN);

    printf("Done.\n");
    close(pipefd[0]);
    close(pipefd[1]);
    return 0;
}

static void
pipe_reader_child(int id, int fd)
{
    char buf[4096];
    int rc;
    int to_read;
    int tot_read = 0;
    int fail = 0;

    while (true) {

        to_read = rand() % sizeof(buf) + 1;
        rc = read(fd, buf, to_read);

        if (rc < 0) {

            printf("[reader %d]: read(%d) failed with %s\n",
                   id, to_read, strerror(errno));

            fail = 1;
            break;
        }

        if (rc == 0)
            break;

        tot_read += rc;
    }

    printf("[reader %d]: tot_read: %d (%d KB)\n", id, tot_read, tot_read / KB);
    exit(fail);
}

static void
pipe_writer_child(int id, int fd, int write_lim)
{
    char buf[4096];
    int rc;
    int tot_written = 0;
    int fail = 0;
    int to_write = 0;

    while (tot_written < write_lim) {

        to_write = rand() % sizeof(buf) + 1;

        if (tot_written + to_write > write_lim) {
            /* Make sure to write no more than `write_lim` */
            to_write = write_lim - tot_written;
        }

        rc = write(fd, buf, to_write);

        if (rc < 0) {

            printf("[writer %d]: write(%d) failed with %s\n",
                   id, to_write, strerror(errno));

            fail = 1;
            break;
        }

        tot_written += rc;
    }

    printf("[writer %d]: tot_written: %d (%d KB)\n",
           id, tot_written, tot_written / KB);

    close(fd);
    exit(fail);
}

static int
pipe_random_test(int readers, int writers)
{
    int pipefd[2];
    int wstatus;
    int rc;
    int fail = 0;

    printf("[Pipe random test] readers: %d, writers: %d\n", readers, writers);

    rc = pipe(pipefd);

    if (rc < 0) {
        printf("pipe() failed. Error: %s\n", strerror(errno));
        return 1;
    }

    if (!getenv("TILCK")) {
        fcntl(pipefd[0], F_SETPIPE_SZ, 4096);
        fcntl(pipefd[1], F_SETPIPE_SZ, 4096);
    }

    for (int i = 0; i < writers; i++) {

        rc = fork();

        if (rc < 0) {
            printf("[Pipe random test] fork failed with %s\n", strerror(errno));
            fail = 1;
            break;
        }

        if (!rc) {
            close(pipefd[0]);
            pipe_writer_child(i, pipefd[1], readers * 32 * KB);
        }
    }

    for (int i = 0; i < readers; i++) {

        rc = fork();

        if (rc < 0) {
            printf("[Pipe random test] fork failed with %s\n", strerror(errno));
            fail = 1;
            break;
        }

        if (!rc) {
            close(pipefd[1]);
            pipe_reader_child(i, pipefd[0]);
        }
    }

    close(pipefd[0]);
    close(pipefd[1]);
    printf("[Pipe random test] wait for children\n");

    do {

        rc = waitpid(-1, &wstatus, 0);

        if (rc > 0) {


            int code = WEXITSTATUS(wstatus);
            int term_sig = WTERMSIG(wstatus);

            if (code || term_sig) {

                printf("[Pipe random test] child %d failed, "
                       "code: %d, sig: %d\n", rc, code, term_sig);

                fail = 1;
            }
        }

    } while (rc > 0);

    printf("[Pipe random test] done\n");
    return fail;
}

int cmd_pipe5(int argc, char **argv)
{
    int rc;

    if ((rc = pipe_random_test(10, 1)))
        return rc;

    if ((rc = pipe_random_test(1, 10)))
        return rc;

    if ((rc = pipe_random_test(5, 5)))
        return rc;

    return 0;
}

/* Operations that a pipe does not support must fail, not crash */
int cmd_pipe6(int argc, char **argv)
{
    char buf[256];
    int rc, pipefd[2];

    rc = pipe(pipefd);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = getdents64(pipefd[0], (void *)buf, sizeof(buf));
    DEVSHELL_CMD_ASSERT(rc == -ENOTDIR);

    if (running_on_tilck()) {

        /*
         * Pipes live in Tilck's kernelfs, which has no chmod operation:
         * fchmod() fails like chmod() on a path of such a file system. On
         * Linux, it succeeds.
         */
        rc = fchmod(pipefd[0], 0600);
        DEVSHELL_CMD_ASSERT(rc < 0);
        DEVSHELL_CMD_ASSERT(errno == EPERM);
    }

    close(pipefd[0]);
    close(pipefd[1]);
    return 0;
}

#define PIPE7_WRITERS    4
#define PIPE7_RECORDS   30
#define PIPE7_REC_LEN   32

static void pipe7_writer(int wfd, char letter)
{
    char hdr[2] = { letter, '#' };
    char body[PIPE7_REC_LEN - 2];
    struct iovec iov[4];
    int rc;

    memset(body, letter, sizeof(body));
    iov[0] = (struct iovec) { .iov_base = hdr, .iov_len = 2 };
    iov[1] = (struct iovec) { .iov_base = body, .iov_len = 10 };
    iov[2] = (struct iovec) { .iov_base = body + 10, .iov_len = 10 };
    iov[3] = (struct iovec) { .iov_base = body + 20, .iov_len = 10 };

    for (int i = 0; i < PIPE7_RECORDS; i++) {

        rc = writev(wfd, iov, 4);

        if (rc != PIPE7_REC_LEN)
            exit(1);

        sched_yield();
    }

    exit(0);
}

/*
 * writev() on a pipe, from several writers at once: the segments of each call
 * arrive together, never with another writer's bytes between them. All the
 * records fit in the pipe, so no call is ever cut short by a full pipe.
 */
int cmd_pipe7(int argc, char **argv)
{
    const int tot = PIPE7_WRITERS * PIPE7_RECORDS * PIPE7_REC_LEN;
    int counts[PIPE7_WRITERS] = {0};
    int rc, pipefd[2], wstatus;
    char *buf;
    int n = 0;

    DEVSHELL_CMD_ASSERT(tot < 4096);
    buf = malloc(tot + 1);
    DEVSHELL_CMD_ASSERT(buf != NULL);

    rc = pipe(pipefd);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int w = 0; w < PIPE7_WRITERS; w++) {

        int pid = fork();
        DEVSHELL_CMD_ASSERT(pid >= 0);

        if (!pid) {
            close(pipefd[0]);
            pipe7_writer(pipefd[1], (char)('A' + w));
        }
    }

    close(pipefd[1]);

    for (int w = 0; w < PIPE7_WRITERS; w++) {
        rc = wait(&wstatus);
        DEVSHELL_CMD_ASSERT(rc > 0);
        DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && !WEXITSTATUS(wstatus));
    }

    while ((rc = read(pipefd[0], buf + n, tot + 1 - n)) > 0)
        n += rc;

    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(n == tot);

    for (int r = 0; r < tot; r += PIPE7_REC_LEN) {

        const char letter = buf[r];

        DEVSHELL_CMD_ASSERT(letter >= 'A');
        DEVSHELL_CMD_ASSERT(letter < 'A' + PIPE7_WRITERS);
        DEVSHELL_CMD_ASSERT(buf[r + 1] == '#');

        for (int i = 2; i < PIPE7_REC_LEN; i++)
            DEVSHELL_CMD_ASSERT(buf[r + i] == letter);

        counts[letter - 'A']++;
    }

    for (int w = 0; w < PIPE7_WRITERS; w++)
        DEVSHELL_CMD_ASSERT(counts[w] == PIPE7_RECORDS);

    close(pipefd[0]);
    free(buf);
    return 0;
}

/*
 * The rules of a write to a pipe, as Linux and POSIX give them. A write of at
 * most PIPE_BUF bytes is atomic: blocking, it waits until all of it fits;
 * non-blocking, it writes all of it or fails with EAGAIN. A larger blocking
 * write is complete, in pieces; a larger non-blocking one writes what fits.
 *
 * The tests use a pipe that holds 4096 bytes, as Tilck's pipes do; on Linux,
 * whose pipes hold 64 KB, F_SETPIPE_SZ makes it so.
 */

#define SMALL_PIPE_SIZE        4096

static void small_pipe(int pipefd[2])
{
    int rc = pipe(pipefd);
    DEVSHELL_CMD_ASSERT(rc == 0);

    if (!running_on_tilck()) {
        rc = fcntl(pipefd[1], F_SETPIPE_SZ, SMALL_PIPE_SIZE);
        DEVSHELL_CMD_ASSERT(rc == SMALL_PIPE_SIZE);
    }
}

static void set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL);
    DEVSHELL_CMD_ASSERT(fl >= 0);
    DEVSHELL_CMD_ASSERT(fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0);
}

/* Writes `n` bytes of `c`, at most a pipe's worth, in one call */
static void put_bytes(int fd, char c, int n)
{
    char buf[SMALL_PIPE_SIZE];
    int rc;

    DEVSHELL_CMD_ASSERT(n <= SMALL_PIPE_SIZE);
    memset(buf, c, n);

    rc = write(fd, buf, n);
    DEVSHELL_CMD_ASSERT(rc == n);
}

/* Reads `n` bytes, which must all be `c`, in as many calls as it takes */
static void expect_bytes(int fd, char c, int n)
{
    char buf[1024];
    int rc;

    while (n > 0) {

        rc = read(fd, buf, MIN(n, (int)sizeof(buf)));
        DEVSHELL_CMD_ASSERT(rc > 0);

        for (int i = 0; i < rc; i++)
            DEVSHELL_CMD_ASSERT(buf[i] == c);

        n -= rc;
    }
}

/* The pipe has nothing more to read now */
static void expect_empty(int fd)
{
    char c;
    int rc;

    set_nonblock(fd);
    rc = read(fd, &c, 1);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EAGAIN);
}

static bool still_running(int pid)
{
    int wstatus;
    return waitpid(pid, &wstatus, WNOHANG) == 0;
}

static void expect_child_ok(int pid)
{
    int wstatus;
    int rc = waitpid(pid, &wstatus, 0);

    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus));
    DEVSHELL_CMD_ASSERT(WEXITSTATUS(wstatus) == 0);
}

/*
 * A blocking write of 200 bytes, into a pipe with 4000 bytes in it: there is
 * room for 96. The write waits until a reader makes room for all of it, and
 * the 200 bytes arrive as one piece.
 */
int cmd_pipe8(int argc, char **argv)
{
    char buf[256];
    int pipefd[2];
    int rc, pid;

    small_pipe(pipefd);
    put_bytes(pipefd[1], 'a', 4000);

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        close(pipefd[0]);
        memset(buf, 'b', 200);
        rc = write(pipefd[1], buf, 200);
        printf(STR_CHILD "write(200) returned %d\n", rc);
        exit(rc == 200 ? 0 : 1);
    }

    close(pipefd[1]);

    usleep(100 * 1000);
    DEVSHELL_CMD_ASSERT(still_running(pid));

    /* 100 bytes read, the room is 196: still not enough */
    expect_bytes(pipefd[0], 'a', 100);
    usleep(100 * 1000);
    DEVSHELL_CMD_ASSERT(still_running(pid));

    /* All read: the write goes on */
    expect_bytes(pipefd[0], 'a', 3900);
    expect_child_ok(pid);

    rc = read(pipefd[0], buf, sizeof(buf));
    DEVSHELL_CMD_ASSERT(rc == 200);

    for (int i = 0; i < 200; i++)
        DEVSHELL_CMD_ASSERT(buf[i] == 'b');

    rc = read(pipefd[0], buf, sizeof(buf));
    DEVSHELL_CMD_ASSERT(rc == 0);

    close(pipefd[0]);
    return 0;
}

/*
 * A non-blocking write of 200 bytes, into a pipe with room for 96: it fails
 * with EAGAIN and writes nothing. A write of 96 bytes fits, and is written.
 */
int cmd_pipe9(int argc, char **argv)
{
    char buf[256];
    int pipefd[2];
    int rc;

    small_pipe(pipefd);
    put_bytes(pipefd[1], 'a', 4000);
    set_nonblock(pipefd[1]);

    memset(buf, 'b', 200);
    rc = write(pipefd[1], buf, 200);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EAGAIN);

    memset(buf, 'c', 96);
    rc = write(pipefd[1], buf, 96);
    DEVSHELL_CMD_ASSERT(rc == 96);

    /* Now the pipe is full: even one byte does not fit */
    rc = write(pipefd[1], buf, 1);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EAGAIN);

    /* The 4000 bytes and the 96, and nothing of the 200 */
    expect_bytes(pipefd[0], 'a', 4000);
    expect_bytes(pipefd[0], 'c', 96);
    expect_empty(pipefd[0]);

    close(pipefd[0]);
    close(pipefd[1]);
    return 0;
}

/* The byte at position `i` of the stream that pipe10 writes */
static char pipe10_byte(int i)
{
    return (char)('a' + i % 23);
}

/*
 * Blocking writes larger than the pipe, of 20000 bytes and of 64 KB, with a
 * reader that drains the pipe slowly: each one returns its whole count, and
 * the reader gets every byte, in order.
 */
int cmd_pipe10(int argc, char **argv)
{
    static const int sizes[] = { 20000, 64 * KB };
    const int tot = sizes[0] + sizes[1];
    char buf[1500];
    int pipefd[2];
    int rc, pid;
    int n = 0;

    small_pipe(pipefd);

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        char *data = malloc(64 * KB);
        int off = 0;

        if (!data)
            exit(1);

        close(pipefd[0]);

        for (int k = 0; k < 2; k++) {

            for (int i = 0; i < sizes[k]; i++)
                data[i] = pipe10_byte(off + i);

            rc = write(pipefd[1], data, sizes[k]);
            printf(STR_CHILD "write(%d) returned %d\n", sizes[k], rc);

            if (rc != sizes[k])
                exit(1);

            off += sizes[k];
        }

        exit(0);
    }

    close(pipefd[1]);

    for (int r = 0; n < tot; r++) {

        rc = read(pipefd[0], buf, 1 + rand() % sizeof(buf));
        DEVSHELL_CMD_ASSERT(rc > 0);

        for (int i = 0; i < rc; i++)
            DEVSHELL_CMD_ASSERT(buf[i] == pipe10_byte(n + i));

        n += rc;

        /* A slow reader: the writer finds the pipe full, again and again */
        if (r % 4 == 0)
            usleep(1000);
    }

    expect_child_ok(pid);

    rc = read(pipefd[0], buf, sizeof(buf));
    DEVSHELL_CMD_ASSERT(rc == 0);

    close(pipefd[0]);
    return 0;
}

/*
 * A non-blocking write larger than the pipe writes what fits and returns that
 * count; on a full pipe, it fails with EAGAIN.
 */
int cmd_pipe11(int argc, char **argv)
{
    const int len = 20000;
    int pipefd[2];
    char *buf;
    int rc;

    buf = malloc(len);
    DEVSHELL_CMD_ASSERT(buf != NULL);
    memset(buf, 'x', len);

    small_pipe(pipefd);
    set_nonblock(pipefd[1]);

    rc = write(pipefd[1], buf, len);
    DEVSHELL_CMD_ASSERT(rc == SMALL_PIPE_SIZE);

    rc = write(pipefd[1], buf, len);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EAGAIN);

    if (running_on_tilck()) {

        /*
         * The room that a read makes is there to write at once. On Linux, a
         * pipe is not full only when a whole page of it is free.
         */
        expect_bytes(pipefd[0], 'x', 1000);
        rc = write(pipefd[1], buf, len);
        DEVSHELL_CMD_ASSERT(rc == 1000);
    }

    expect_bytes(pipefd[0], 'x', SMALL_PIPE_SIZE);
    expect_empty(pipefd[0]);

    close(pipefd[0]);
    close(pipefd[1]);
    free(buf);
    return 0;
}

#define PIPE12_WRITERS     4
#define PIPE12_RECORDS    24

/* The record sizes, all of them at most PIPE_BUF */
static const int pipe12_sizes[] =
{
    4096, 100, 2500, 7, 4000, 1000, 3333, 4095,
};

/*
 * A writer of pipe12: records of the sizes above, each a header (its letter,
 * then its length in two bytes) and a body of its letter. A program that
 * writes the rest of a record after a short count is how a record gets split:
 * the writer does so, and also fails if any write was short.
 */
static void pipe12_writer(int wfd, char letter, int first)
{
    char rec[4096];
    int shorts = 0;
    int rc, len;

    for (int r = 0; r < PIPE12_RECORDS; r++) {

        len = pipe12_sizes[(first + r) % ARRAY_SIZE(pipe12_sizes)];

        memset(rec, letter, len);
        rec[1] = (char)(len & 0xff);
        rec[2] = (char)(len >> 8);

        for (int done = 0; done < len; done += rc) {

            rc = write(wfd, rec + done, len - done);

            if (rc <= 0)
                exit(1);

            if (rc < len - done)
                shorts++;
        }
    }

    if (shorts)
        printf(STR_CHILD "%c: %d short writes\n", letter, shorts);

    exit(shorts ? 2 : 0);
}

/* The reader's view of the stream of records */
struct pipe12_parser {
    int pos;                       /* bytes of the stream so far */
    int hdr;                       /* bytes of the current header seen */
    char letter;                   /* the current record's letter */
    int len;                       /* the current record's length */
    int left;                      /* bytes of its body still to come */
    int counts[PIPE12_WRITERS];    /* records seen, per writer */
    int bad_pos;                   /* where the stream went wrong, or -1 */
};

static bool pipe12_is_size(int len)
{
    for (int i = 0; i < ARRAY_SIZE(pipe12_sizes); i++) {
        if (pipe12_sizes[i] == len)
            return true;
    }

    return false;
}

/* Takes one byte of the stream: returns false when it breaks a record */
static bool pipe12_take(struct pipe12_parser *ps, char b)
{
    switch (ps->hdr) {

        case 0:
            ps->letter = b;
            ps->hdr++;
            return b >= 'A' && b < 'A' + PIPE12_WRITERS;

        case 1:
            ps->len = (u8)b;
            ps->hdr++;
            return true;

        case 2:
            ps->len |= (u8)b << 8;
            ps->left = ps->len - 3;
            ps->hdr++;
            return pipe12_is_size(ps->len);

        default:
            if (b != ps->letter)
                return false;

            if (--ps->left == 0) {
                ps->counts[ps->letter - 'A']++;
                ps->hdr = 0;
            }

            return true;
    }
}

/*
 * Several writers of records of at most PIPE_BUF bytes, from 7 to 4096, into
 * one pipe, and a reader that drains it slowly, in reads of random sizes: no
 * record is ever split, nor mixed with another writer's bytes. With a slow
 * reader, the pipe is often nearly full, and a record that did not fit would
 * be split if it were written in part.
 */
int cmd_pipe12(int argc, char **argv)
{
    struct pipe12_parser ps = { .bad_pos = -1 };
    char buf[4096];
    int pipefd[2];
    int wstatus;
    int rc;

    small_pipe(pipefd);

    for (int w = 0; w < PIPE12_WRITERS; w++) {

        int pid = fork();
        DEVSHELL_CMD_ASSERT(pid >= 0);

        if (!pid) {
            close(pipefd[0]);
            pipe12_writer(pipefd[1], (char)('A' + w), 2 * w);
        }
    }

    close(pipefd[1]);

    for (int r = 0; (rc = read(pipefd[0], buf, 1 + rand() % 3000)) > 0; r++) {

        for (int i = 0; i < rc && ps.bad_pos < 0; i++) {
            if (!pipe12_take(&ps, buf[i]))
                ps.bad_pos = ps.pos + i;
        }

        ps.pos += rc;

        if (r % 2 == 0)
            usleep(1000);
    }

    DEVSHELL_CMD_ASSERT(rc == 0);

    if (ps.bad_pos >= 0)
        printf("The stream breaks a record at byte %d\n", ps.bad_pos);

    for (int w = 0; w < PIPE12_WRITERS; w++) {
        rc = wait(&wstatus);
        DEVSHELL_CMD_ASSERT(rc > 0);
        DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && !WEXITSTATUS(wstatus));
    }

    DEVSHELL_CMD_ASSERT(ps.bad_pos < 0);
    DEVSHELL_CMD_ASSERT(ps.hdr == 0);

    for (int w = 0; w < PIPE12_WRITERS; w++)
        DEVSHELL_CMD_ASSERT(ps.counts[w] == PIPE12_RECORDS);

    close(pipefd[0]);
    return 0;
}

static volatile sig_atomic_t got_signal;

static void count_signal(int sig)
{
    got_signal++;
}

/*
 * Handles `sig` without SA_RESTART, so that a system call it interrupts
 * returns, as Tilck's always do.
 */
static void handle_signal(int sig)
{
    struct sigaction sa = { .sa_handler = &count_signal };
    sigemptyset(&sa.sa_mask);

    if (sigaction(sig, &sa, NULL))
        exit(1);
}

/*
 * A signal while a blocking write waits. A write of 200 bytes, waiting for
 * room in a pipe with 4000 bytes in it, fails with EINTR and writes nothing.
 * A write of 20000 bytes, waiting after it wrote the 4096 that fit, returns
 * 4096.
 */
int cmd_pipe13(int argc, char **argv)
{
    char *buf = malloc(20000);
    int pipefd[2];
    int rc, pid;

    DEVSHELL_CMD_ASSERT(buf != NULL);

    /* A write that wrote nothing: EINTR */
    small_pipe(pipefd);
    put_bytes(pipefd[1], 'a', 4000);

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        handle_signal(SIGUSR1);
        memset(buf, 'b', 200);
        rc = write(pipefd[1], buf, 200);
        printf(STR_CHILD "write(200) returned %d\n", rc);
        exit(rc == -1 && errno == EINTR && got_signal ? 0 : 1);
    }

    close(pipefd[1]);
    usleep(100 * 1000);
    DEVSHELL_CMD_ASSERT(still_running(pid));
    kill(pid, SIGUSR1);
    expect_child_ok(pid);

    expect_bytes(pipefd[0], 'a', 4000);
    rc = read(pipefd[0], buf, 1);
    DEVSHELL_CMD_ASSERT(rc == 0);
    close(pipefd[0]);

    /* A write that wrote part of its bytes: their count */
    small_pipe(pipefd);

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        handle_signal(SIGUSR1);
        memset(buf, 'c', 20000);
        rc = write(pipefd[1], buf, 20000);
        printf(STR_CHILD "write(20000) returned %d\n", rc);
        exit(rc == SMALL_PIPE_SIZE && got_signal ? 0 : 1);
    }

    close(pipefd[1]);
    usleep(100 * 1000);
    DEVSHELL_CMD_ASSERT(still_running(pid));
    kill(pid, SIGUSR1);
    expect_child_ok(pid);

    expect_bytes(pipefd[0], 'c', SMALL_PIPE_SIZE);
    rc = read(pipefd[0], buf, 1);
    DEVSHELL_CMD_ASSERT(rc == 0);
    close(pipefd[0]);

    free(buf);
    return 0;
}

/*
 * The readers going away while a blocking write waits: SIGPIPE, and EPIPE if
 * the write wrote nothing (200 bytes, waiting for room in a pipe with 4000
 * bytes in it), otherwise the count written (20000 bytes, after the 4096 that
 * fit and 1000 more, written when the reader took 1000).
 */
int cmd_pipe14(int argc, char **argv)
{
    char *buf = malloc(20000);
    int pipefd[2];
    int rc, pid;

    DEVSHELL_CMD_ASSERT(buf != NULL);

    /* A write that wrote nothing: EPIPE */
    small_pipe(pipefd);
    put_bytes(pipefd[1], 'a', 4000);

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        handle_signal(SIGPIPE);
        close(pipefd[0]);
        memset(buf, 'b', 200);
        rc = write(pipefd[1], buf, 200);
        printf(STR_CHILD "write(200) returned %d\n", rc);
        exit(rc == -1 && errno == EPIPE && got_signal == 1 ? 0 : 1);
    }

    close(pipefd[1]);
    usleep(100 * 1000);
    DEVSHELL_CMD_ASSERT(still_running(pid));
    close(pipefd[0]);
    expect_child_ok(pid);

    /* A write that wrote part of its bytes: their count */
    small_pipe(pipefd);

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        const int exp = running_on_tilck() ? 5096 : SMALL_PIPE_SIZE;

        handle_signal(SIGPIPE);
        close(pipefd[0]);
        memset(buf, 'c', 20000);
        rc = write(pipefd[1], buf, 20000);
        printf(STR_CHILD "write(20000) returned %d\n", rc);
        exit(rc == exp && got_signal == 1 ? 0 : 1);
    }

    close(pipefd[1]);
    usleep(100 * 1000);
    DEVSHELL_CMD_ASSERT(still_running(pid));

    /* On Tilck, the writer puts 1000 more bytes in the room made */
    expect_bytes(pipefd[0], 'c', 1000);
    usleep(100 * 1000);
    DEVSHELL_CMD_ASSERT(still_running(pid));

    close(pipefd[0]);
    expect_child_ok(pid);

    free(buf);
    return 0;
}

/*
 * When a pipe is writable, for poll() and select(): as on Linux, when a write
 * of PIPE_BUF bytes would not block, so, in a pipe of 4096 bytes, only when it
 * is empty; or when no reader is left, as a write then fails at once.
 */

/* poll() and select() for writing on `wfd`, without waiting: they agree */
static bool writable_now(int wfd)
{
    struct pollfd pfd = { .fd = wfd, .events = POLLOUT };
    struct timeval tv = { 0 };
    bool by_poll, by_select;
    fd_set set;

    DEVSHELL_CMD_ASSERT(poll(&pfd, 1, 0) >= 0);
    by_poll = !!(pfd.revents & POLLOUT);

    FD_ZERO(&set);
    FD_SET(wfd, &set);
    DEVSHELL_CMD_ASSERT(select(wfd + 1, NULL, &set, NULL, &tv) >= 0);
    by_select = !!FD_ISSET(wfd, &set);

    DEVSHELL_CMD_ASSERT(by_poll == by_select);
    return by_poll;
}

/*
 * An empty pipe is writable; with one byte in it, it is not, as a write of
 * PIPE_BUF bytes would block; once the byte is read, it is again.
 */
int cmd_pipe15(int argc, char **argv)
{
    int pipefd[2];

    small_pipe(pipefd);
    DEVSHELL_CMD_ASSERT(writable_now(pipefd[1]));

    put_bytes(pipefd[1], 'a', 1);
    DEVSHELL_CMD_ASSERT(!writable_now(pipefd[1]));

    expect_bytes(pipefd[0], 'a', 1);
    DEVSHELL_CMD_ASSERT(writable_now(pipefd[1]));

    close(pipefd[0]);
    close(pipefd[1]);
    return 0;
}

/* Waits up to 3 s in poll() or select() for `wfd` to become writable */
static void pipe16_child(int wfd, bool use_select)
{
    struct pollfd pfd = { .fd = wfd, .events = POLLOUT };
    struct timeval tv = { .tv_sec = 3 };
    fd_set set;
    int rc;

    if (use_select) {

        FD_ZERO(&set);
        FD_SET(wfd, &set);
        rc = select(wfd + 1, NULL, &set, NULL, &tv);
        printf(STR_CHILD "select() returned %d\n", rc);
        exit(rc == 1 && FD_ISSET(wfd, &set) ? 0 : 1);
    }

    rc = poll(&pfd, 1, 3000);
    printf(STR_CHILD "poll() returned %d, revents: %#x\n", rc, pfd.revents);
    exit(rc == 1 && pfd.revents == POLLOUT ? 0 : 1);
}

/*
 * A process waiting in poll() for POLLOUT, then one in select() for writing,
 * on a pipe with 4000 bytes in it: they still wait when 1 byte is left, and
 * wake up when the reader takes it.
 */
int cmd_pipe16(int argc, char **argv)
{
    int pipefd[2];
    int pid;

    for (int k = 0; k < 2; k++) {

        small_pipe(pipefd);
        put_bytes(pipefd[1], 'a', 4000);

        pid = fork();
        DEVSHELL_CMD_ASSERT(pid >= 0);

        if (!pid) {
            close(pipefd[0]);
            pipe16_child(pipefd[1], k == 1);
        }

        usleep(100 * 1000);
        DEVSHELL_CMD_ASSERT(still_running(pid));

        expect_bytes(pipefd[0], 'a', 3999);
        usleep(100 * 1000);
        DEVSHELL_CMD_ASSERT(still_running(pid));

        expect_bytes(pipefd[0], 'a', 1);
        expect_child_ok(pid);

        close(pipefd[0]);
        close(pipefd[1]);
    }

    return 0;
}

/*
 * A process waiting in poll() for POLLOUT on a pipe with 1 byte in it, when
 * the reader closes its end: it wakes up with POLLERR. Then, without waiting,
 * poll() reports POLLERR, and select() the end as writable: a write would
 * fail at once.
 */
int cmd_pipe17(int argc, char **argv)
{
    struct pollfd pfd;
    struct timeval tv = { 0 };
    int pipefd[2];
    fd_set set;
    int rc, pid;

    small_pipe(pipefd);
    put_bytes(pipefd[1], 'a', 1);

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        close(pipefd[0]);
        pfd = (struct pollfd) { .fd = pipefd[1], .events = POLLOUT };
        rc = poll(&pfd, 1, 3000);
        printf(STR_CHILD "poll() returned %d, revents: %#x\n", rc, pfd.revents);
        exit(rc == 1 && (pfd.revents & POLLERR) ? 0 : 1);
    }

    usleep(100 * 1000);
    DEVSHELL_CMD_ASSERT(still_running(pid));

    close(pipefd[0]);
    expect_child_ok(pid);

    pfd = (struct pollfd) { .fd = pipefd[1], .events = POLLOUT };
    rc = poll(&pfd, 1, 0);
    DEVSHELL_CMD_ASSERT(rc == 1 && (pfd.revents & POLLERR));

    FD_ZERO(&set);
    FD_SET(pipefd[1], &set);
    rc = select(pipefd[1] + 1, NULL, &set, NULL, &tv);
    DEVSHELL_CMD_ASSERT(rc == 1 && FD_ISSET(pipefd[1], &set));

    close(pipefd[1]);
    return 0;
}

#define PIPE18_RECORDS      400
#define PIPE18_REC_LEN      100
#define PIPE18_MAX_EAGAIN  1000

/* A slow reader, in reads of 30 bytes: the room is often less than a record */
static void pipe18_reader(int rfd)
{
    const int tot = PIPE18_RECORDS * PIPE18_REC_LEN;
    char buf[30];
    int n = 0;
    int rc;

    for (int r = 0; (rc = read(rfd, buf, sizeof(buf))) > 0; r++) {

        for (int i = 0; i < rc; i++) {
            if (buf[i] != (char)('a' + (n + i) / PIPE18_REC_LEN % 26))
                exit(1);
        }

        n += rc;

        if (r % 10 == 0)
            usleep(1000);
    }

    printf(STR_CHILD "read %d bytes\n", n);
    exit(rc == 0 && n == tot ? 0 : 1);
}

/*
 * A non-blocking writer driven by poll(), writing records of 100 bytes to a
 * slow reader: told "writable", it never gets EAGAIN. With a pipe writable as
 * soon as it is not full, it got EAGAIN whenever the room was less than a
 * record, and went back to poll(), which returned at once: a busy loop, that
 * this test stops after PIPE18_MAX_EAGAIN rounds.
 */
int cmd_pipe18(int argc, char **argv)
{
    char rec[PIPE18_REC_LEN];
    int eagain = 0, polls = 0;
    struct pollfd pfd;
    int pipefd[2];
    int rc, pid;

    small_pipe(pipefd);

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        close(pipefd[1]);
        pipe18_reader(pipefd[0]);
    }

    close(pipefd[0]);
    set_nonblock(pipefd[1]);

    for (int r = 0; r < PIPE18_RECORDS && eagain < PIPE18_MAX_EAGAIN; r++) {

        memset(rec, 'a' + r % 26, sizeof(rec));

        do {

            pfd = (struct pollfd) { .fd = pipefd[1], .events = POLLOUT };
            rc = poll(&pfd, 1, -1);
            DEVSHELL_CMD_ASSERT(rc == 1 && pfd.revents == POLLOUT);
            polls++;

            rc = write(pipefd[1], rec, PIPE18_REC_LEN);
            DEVSHELL_CMD_ASSERT(rc == PIPE18_REC_LEN || errno == EAGAIN);

        } while (rc < 0 && ++eagain < PIPE18_MAX_EAGAIN);
    }

    printf("poll() calls: %d, EAGAIN after POLLOUT: %d\n", polls, eagain);
    close(pipefd[1]);

    DEVSHELL_CMD_ASSERT(eagain == 0);
    expect_child_ok(pid);
    return 0;
}

/* The sets in which select() leaves `fd`, as bits: 1, 2 and 4 */
static int pipe19_select(int fd)
{
    struct timeval tv = { 0 };
    fd_set sets[3];
    int rc, res = 0;

    for (int i = 0; i < 3; i++) {
        FD_ZERO(&sets[i]);
        FD_SET(fd, &sets[i]);
    }

    rc = select(fd + 1, &sets[0], &sets[1], &sets[2], &tv);
    DEVSHELL_CMD_ASSERT(rc >= 0);

    for (int i = 0; i < 3; i++) {
        if (FD_ISSET(fd, &sets[i]))
            res |= 1 << i;
    }

    return res;
}

/*
 * What poll() says of `fd`, asked for nothing, for POLLIN and for POLLOUT: it
 * must be `err`, with POLLIN and with POLLOUT only where `ready` has them.
 * Then, select() must give `exp_sets`. Returns the number of wrong results.
 */
static int
pipe19_check(const char *what, int fd, int err, int ready, int exp_sets)
{
    static const int events[] = { 0, POLLIN, POLLOUT, POLLIN | POLLOUT };
    int exp, rc, sets, wrong = 0;
    struct pollfd pfd;

    for (int i = 0; i < ARRAY_SIZE(events); i++) {

        exp = err | (events[i] & ready);
        pfd = (struct pollfd) { .fd = fd, .events = events[i] };
        rc = poll(&pfd, 1, 0);
        DEVSHELL_CMD_ASSERT(rc == !!pfd.revents);

        printf("%s: poll(%#x): %#x, expected: %#x\n",
               what, events[i], pfd.revents, exp);

        wrong += pfd.revents != exp;
    }

    sets = pipe19_select(fd);
    printf("%s: select(): %d, expected: %d\n", what, sets, exp_sets);
    return wrong + (sets != exp_sets);
}

/* One end of a pipe with `n` bytes in it, after the other end is closed */
static int pipe19_hangup(const char *what, int end, int n, int ready, int sets)
{
    const int err = end == 0 ? POLLHUP : POLLERR;
    int pipefd[2];
    int wrong;

    small_pipe(pipefd);

    if (n > 0)
        put_bytes(pipefd[1], 'a', n);

    close(pipefd[!end]);
    wrong = pipe19_check(what, pipefd[end], err, ready, sets);
    close(pipefd[end]);
    return wrong;
}

/*
 * A process that waits in select() with the write end of a full pipe in one of
 * the three sets, when the last reader closes its end: `exp` is what select()
 * returns, 0 if it does not wake up.
 */
static int pipe19_wait(int set, int exp)
{
    struct timeval tv = { .tv_usec = 500 * 1000 };
    fd_set *sets[3] = { 0 };
    int pid, rc, wstatus, pipefd[2];
    fd_set fds;

    small_pipe(pipefd);
    put_bytes(pipefd[1], 'a', 1);

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        close(pipefd[0]);
        FD_ZERO(&fds);
        FD_SET(pipefd[1], &fds);
        sets[set] = &fds;
        _exit(select(pipefd[1] + 1, sets[0], sets[1], sets[2], &tv));
    }

    usleep(100 * 1000);
    DEVSHELL_CMD_ASSERT(still_running(pid));
    close(pipefd[0]);

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid && WIFEXITED(wstatus));
    close(pipefd[1]);

    printf("wait with the write end in the set %d: %d, expected: %d\n",
           set, WEXITSTATUS(wstatus), exp);

    return WEXITSTATUS(wstatus) != exp;
}

/*
 * What poll() and select() say of one end of a pipe when the other one is
 * closed, all as on Linux. For poll(), an error or a hang-up is only that: it
 * does not make the end readable or writable, which is about the bytes and the
 * room in the pipe. For select(), a hang-up makes it ready for a read, and an
 * error for a read and for a write, also when it is the write end; neither has
 * to do with the third set.
 */
int cmd_pipe19(int argc, char **argv)
{
    int wrong = 0;

    wrong += pipe19_hangup("read end, empty", 0, 0, 0, 1);
    wrong += pipe19_hangup("read end, 1 byte", 0, 1, POLLIN, 1);
    wrong += pipe19_hangup("write end, empty", 1, 0, POLLOUT, 1 | 2);
    wrong += pipe19_hangup("write end, 1 byte", 1, 1, 0, 1 | 2);

    for (int set = 0; set < 3; set++)
        wrong += pipe19_wait(set, set < 2);

    return wrong != 0;
}
