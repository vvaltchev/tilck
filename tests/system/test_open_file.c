/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * An open file is what open() makes: it has a position, the status flags, and
 * an end. The descriptors that come from it, with dup() and fork(), have all of
 * that in common, in whatever process they are. One that comes from another
 * open() of the same file has nothing in common with them. FD_CLOEXEC is the
 * only thing that each descriptor has for itself.
 */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <errno.h>
#include <stdlib.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <dirent.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include "devshell.h"
#include "test_common.h"

static const char of_path[] = "/tmp/openfile";
static const char of_path2[] = "/tmp/openfile2";
static const char of_dir[] = "/tmp/openfile_dir";

/* Creates the file with this text and returns a descriptor, at its beginning */
static int of_create(const char *text)
{
    const int len = strlen(text);
    int fd, rc;

    fd = open(of_path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(fd > 0);
    rc = write(fd, text, len);
    DEVSHELL_CMD_ASSERT(rc == len);
    rc = lseek(fd, 0, SEEK_SET);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return fd;
}

static void of_remove(int fd)
{
    int rc;

    rc = close(fd);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = unlink(of_path);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

/* All the ways to duplicate a descriptor */
static const char *const of_dup_names[] = {
    "dup()", "dup2()", "F_DUPFD", "F_DUPFD_CLOEXEC",
};

static int of_dup(int fd, int how)
{
    int new_fd;

    switch (how) {

        case 0:
            new_fd = dup(fd);
            break;

        case 1:
            new_fd = dup2(fd, 10);
            break;

        case 2:
            new_fd = fcntl(fd, F_DUPFD, 11);
            break;

        default:
            new_fd = fcntl(fd, F_DUPFD_CLOEXEC, 12);
            break;
    }

    DEVSHELL_CMD_ASSERT(new_fd > 0 && new_fd != fd);
    return new_fd;
}

/* Reads one byte and checks it, and where it leaves the position */
static void of_check_read(int fd, char exp, int exp_pos)
{
    char c = 0;
    int rc;

    rc = read(fd, &c, 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    rc = lseek(fd, 0, SEEK_CUR);
    printf("    read: '%c' and now at %d, expected: '%c', %d\n",
           c, rc, exp, exp_pos);
    DEVSHELL_CMD_ASSERT(c == exp && rc == exp_pos);
}

static void of_check_pos(const char *what, int fd, int exp)
{
    const int pos = lseek(fd, 0, SEEK_CUR);

    printf("    position of %s: %d, expected: %d\n", what, pos, exp);
    DEVSHELL_CMD_ASSERT(pos == exp);
}

static void of_wait(int pid)
{
    int rc, wstatus;

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
}

/* Calls func(fd) in a child, and waits for its end */
static void of_in_child(void (*func)(int), int fd)
{
    int pid;

    fflush(stdout);
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        func(fd);
        exit(0);
    }

    of_wait(pid);
}

static void of1_dup(int how)
{
    int fd, fd2, rc;
    char c;

    printf("%s\n", of_dup_names[how]);
    fd = of_create("abcdefgh");
    fd2 = of_dup(fd, how);

    rc = lseek(fd, 2, SEEK_SET);
    DEVSHELL_CMD_ASSERT(rc == 2);
    of_check_read(fd2, 'c', 3);
    of_check_read(fd, 'd', 4);
    rc = write(fd2, "X", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    of_check_read(fd, 'f', 6);

    /* This one does not use the position */
    rc = pread(fd2, &c, 1, 4);
    DEVSHELL_CMD_ASSERT(rc == 1 && c == 'X');

    /* The open file goes on, with its last descriptor */
    rc = close(fd);
    DEVSHELL_CMD_ASSERT(rc == 0);
    of_check_read(fd2, 'g', 7);
    of_remove(fd2);
}

static void of1_two_opens(void)
{
    int fd, fd2;

    printf("Two open()\n");
    fd = of_create("abcd");
    fd2 = open(of_path, O_RDONLY);
    DEVSHELL_CMD_ASSERT(fd2 > 0);

    of_check_read(fd, 'a', 1);
    of_check_read(fd, 'b', 2);
    of_check_read(fd2, 'a', 1);
    of_check_pos("the first one", fd, 2);
    close(fd2);
    of_remove(fd);
}

static void of1_child_reads(int fd)
{
    of_check_read(fd, 'b', 2);
    of_check_read(fd, 'c', 3);
}

static void of1_child_seeks_and_writes(int fd)
{
    int rc;

    rc = lseek(fd, 5, SEEK_SET);
    DEVSHELL_CMD_ASSERT(rc == 5);
    rc = write(fd, "YZ", 2);
    DEVSHELL_CMD_ASSERT(rc == 2);
}

static void of1_grandchild(int fd)
{
    of_in_child(&of1_child_seeks_and_writes, dup(fd));
}

/* A child that is there already sees what its parent does later */
static void of1_parent_moves(int fd)
{
    int pid, rc, go[2];
    char c;

    rc = pipe(go);
    DEVSHELL_CMD_ASSERT(rc == 0);
    fflush(stdout);
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        rc = read(go[0], &c, 1);
        DEVSHELL_CMD_ASSERT(rc == 1);
        of_check_read(fd, 'd', 4);
        exit(0);
    }

    rc = lseek(fd, 3, SEEK_SET);
    DEVSHELL_CMD_ASSERT(rc == 3);
    rc = write(go[1], "g", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    of_wait(pid);
    of_check_pos("the parent", fd, 4);
    close(go[0]);
    close(go[1]);
}

static void of1_fork(void)
{
    int fd, pid;

    fd = of_create("abcdefgh");
    of_check_read(fd, 'a', 1);

    printf("A child that reads\n");
    of_in_child(&of1_child_reads, fd);
    of_check_read(fd, 'd', 4);

    printf("A child of a child, that writes\n");
    of_in_child(&of1_grandchild, fd);
    of_check_read(fd, 'h', 8);

    printf("A parent that moves the position\n");
    of1_parent_moves(fd);

    printf("A vforked child\n");

    if (!(pid = vfork())) {
        lseek(fd, 6, SEEK_SET);
        _exit(0);
    }

    DEVSHELL_CMD_ASSERT(pid > 0);
    of_wait(pid);
    of_check_read(fd, 'Z', 7);
    of_remove(fd);
}

/* The number of the entries of a directory that a getdents() returns */
static int of1_getdents(int fd, size_t size)
{
    char buf[1024] __attribute__((aligned(8)));
    const struct dirent *de;
    int len, count = 0;

    len = syscall(SYS_getdents64, fd, buf, size);
    DEVSHELL_CMD_ASSERT(len >= 0);

    for (int off = 0; off < len; off += de->d_reclen) {
        de = (const void *)(buf + off);
        count++;
    }

    return count;
}

static void of1_child_getdents(int fd)
{
    const int count = of1_getdents(fd, 100);

    printf("    the child got %d entries\n", count);
    DEVSHELL_CMD_ASSERT(count > 0 && count < 10);
}

/* A directory and a file of another file system, where a child reads a part */
static void of1_other_files(void)
{
    char path[64], a[8], b[8];
    int fd, rc, count, tot = 0;

    printf("A directory\n");
    rc = mkdir(of_dir, 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < 8; i++) {
        sprintf(path, "%s/f%d", of_dir, i);
        rc = close(open(path, O_CREAT | O_EXCL | O_WRONLY, 0644));
        DEVSHELL_CMD_ASSERT(rc == 0);
    }

    fd = open(of_dir, O_RDONLY | O_DIRECTORY);
    DEVSHELL_CMD_ASSERT(fd > 0);
    of_in_child(&of1_child_getdents, fd);

    while ((count = of1_getdents(fd, 1024)) > 0)
        tot += count;

    printf("    the parent got %d entries, of 10\n", tot);
    DEVSHELL_CMD_ASSERT(tot > 0 && tot < 10);
    close(fd);

    for (int i = 0; i < 8; i++) {
        sprintf(path, "%s/f%d", of_dir, i);
        rc = unlink(path);
        DEVSHELL_CMD_ASSERT(rc == 0);
    }

    rc = rmdir(of_dir);
    DEVSHELL_CMD_ASSERT(rc == 0);

    printf("The file of this program\n");
    fd = open(get_devshell_path(), O_RDONLY);
    DEVSHELL_CMD_ASSERT(fd > 0);
    rc = read(dup(fd), a, sizeof(a));
    DEVSHELL_CMD_ASSERT(rc == sizeof(a) && !memcmp(a, "\177ELF", 4));
    rc = read(fd, a, sizeof(a));
    DEVSHELL_CMD_ASSERT(rc == sizeof(a));
    rc = pread(fd, b, sizeof(b), sizeof(a));
    DEVSHELL_CMD_ASSERT(rc == sizeof(b) && !memcmp(a, b, sizeof(b)));
    of_check_pos("the file", fd, 2 * sizeof(a));
    close(fd);
}

/* The position */
int cmd_openfile1(int argc, char **argv)
{
    for (int how = 0; how < ARRAY_SIZE(of_dup_names); how++)
        of1_dup(how);

    of1_two_opens();
    of1_fork();
    of1_other_files();
    return 0;
}

/* Checks one of the status flags of a descriptor */
static void of2_check_flag(const char *what, int fd, int flag, bool exp)
{
    const int flags = fcntl(fd, F_GETFL);
    const bool val = (flags & flag) != 0;

    DEVSHELL_CMD_ASSERT(flags >= 0);
    printf("    %s: %d, expected: %d\n", what, val, exp);
    DEVSHELL_CMD_ASSERT(val == exp);
}

static void of2_change_flag(int fd, int flag, bool on)
{
    const int flags = fcntl(fd, F_GETFL);
    int rc;

    DEVSHELL_CMD_ASSERT(flags >= 0);
    rc = fcntl(fd, F_SETFL, on ? flags | flag : flags & ~flag);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

static void of2_child_sets_append(int fd)
{
    of2_change_flag(fd, O_APPEND, true);
}

static void of2_child_sets_nonblock(int fd)
{
    of2_change_flag(fd, O_NONBLOCK, true);
}

static void of2_child_sets_cloexec(int fd)
{
    const int rc = fcntl(fd, F_SETFD, FD_CLOEXEC);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

static void of2_append(void)
{
    int fd, fd2, other_fd, rc;
    char buf[8] = {0};

    printf("O_APPEND\n");
    fd = of_create("abcd");
    fd2 = dup(fd);
    other_fd = open(of_path, O_RDWR);
    DEVSHELL_CMD_ASSERT(fd2 > 0 && other_fd > 0);

    of2_change_flag(fd2, O_APPEND, true);
    of2_check_flag("the other descriptor", fd, O_APPEND, true);
    of2_check_flag("another open()", other_fd, O_APPEND, false);

    rc = write(fd, "X", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    rc = write(other_fd, "Y", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    rc = pread(fd, buf, sizeof(buf), 0);
    printf("    the file: '%s', expected: 'YbcdX'\n", buf);
    DEVSHELL_CMD_ASSERT(rc == 5 && !memcmp(buf, "YbcdX", 5));

    of2_change_flag(fd, O_APPEND, false);
    of2_check_flag("without it", fd2, O_APPEND, false);
    of_in_child(&of2_child_sets_append, fd);
    of2_check_flag("set by a child", fd, O_APPEND, true);

    close(fd2);
    close(other_fd);
    of_remove(fd);
}

static void of2_nonblock(void)
{
    int rc, fd2, p[2];
    char c;

    printf("O_NONBLOCK\n");
    rc = pipe(p);
    DEVSHELL_CMD_ASSERT(rc == 0);
    fd2 = dup(p[0]);
    DEVSHELL_CMD_ASSERT(fd2 > 0);

    of2_change_flag(fd2, O_NONBLOCK, true);
    of2_check_flag("the other descriptor", p[0], O_NONBLOCK, true);
    of2_check_flag("the other end of the pipe", p[1], O_NONBLOCK, false);
    rc = read(p[0], &c, 1);
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == EAGAIN);

    of2_change_flag(p[0], O_NONBLOCK, false);
    of2_check_flag("without it", fd2, O_NONBLOCK, false);
    of_in_child(&of2_child_sets_nonblock, fd2);
    of2_check_flag("set by a child", p[0], O_NONBLOCK, true);
    rc = read(p[0], &c, 1);
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == EAGAIN);

    close(fd2);
    close(p[0]);
    close(p[1]);
}

static void of2_cloexec(void)
{
    int fd, fd2;

    printf("FD_CLOEXEC\n");
    fd = of_create("abcd");
    fd2 = dup(fd);
    DEVSHELL_CMD_ASSERT(fd2 > 0);

    of2_child_sets_cloexec(fd);
    DEVSHELL_CMD_ASSERT(fcntl(fd, F_GETFD) == FD_CLOEXEC);
    DEVSHELL_CMD_ASSERT(fcntl(fd2, F_GETFD) == 0);
    of_in_child(&of2_child_sets_cloexec, fd2);
    DEVSHELL_CMD_ASSERT(fcntl(fd2, F_GETFD) == 0);

    close(fd2);
    of_remove(fd);
}

/* The flags */
int cmd_openfile2(int argc, char **argv)
{
    of2_append();
    of2_nonblock();
    of2_cloexec();
    return 0;
}

/* What a read() of the pipe says, when it cannot wait and there's no data */
static void of3_check_read(const char *when, int fd, bool exp_eof)
{
    int rc, res;
    char c;

    of2_change_flag(fd, O_NONBLOCK, true);
    rc = read(fd, &c, 1);
    res = rc < 0 ? -errno : rc;
    of2_change_flag(fd, O_NONBLOCK, false);

    printf("    %s: %d, expected: %d\n", when, res, exp_eof ? 0 : -EAGAIN);
    DEVSHELL_CMD_ASSERT(res == (exp_eof ? 0 : -EAGAIN));
}

/* The same for a write() */
static void of3_check_write(const char *when, int fd, bool exp_err)
{
    const int rc = write(fd, "x", 1);
    const int res = rc < 0 ? -errno : rc;

    printf("    %s: %d, expected: %d\n", when, res, exp_err ? -EPIPE : 1);
    DEVSHELL_CMD_ASSERT(res == (exp_err ? -EPIPE : 1));
}

/*
 * A child that has both the ends of the pipe `p`, and closes the end `p[end]`,
 * the last one, when somebody writes to `go`. It has a duplicate of it too.
 */
static int of3_child(int *p, int end, int *go)
{
    int pid, rc, fd;
    char c;

    fflush(stdout);
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        close(p[!end]);
        close(go[1]);
        fd = dup(p[end]);
        DEVSHELL_CMD_ASSERT(fd > 0);
        close(p[end]);

        rc = read(go[0], &c, 1);
        DEVSHELL_CMD_ASSERT(rc == 1);
        exit(0);        /* with `fd` open */
    }

    return pid;
}

/* The descriptors of one end of a pipe: the last one is the end of it */
static void of3_run(int end)
{
    const char *const names[] = { "read", "write" };
    int rc, fd2, pid, p[2], go[2];
    char c;

    printf("The %s end\n", names[end]);
    rc = pipe(p);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = pipe(go);
    DEVSHELL_CMD_ASSERT(rc == 0);

    fd2 = dup(p[end]);
    DEVSHELL_CMD_ASSERT(fd2 > 0);
    pid = of3_child(p, end, go);
    close(p[end]);

    /* The child has a copy of `fd2` too, but it has no use for it */
    if (end)
        of3_check_read("one closed", p[0], false);
    else
        of3_check_write("one closed", p[1], false);

    close(fd2);

    if (end)
        of3_check_read("only a child has it", p[0], false);
    else
        of3_check_write("only a child has it", p[1], false);

    rc = write(go[1], "g", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);

    if (end) {

        /* This one waits for the end of the child */
        rc = read(p[0], &c, 1);
        printf("    a read() that waits: %d, expected: 0\n", rc);
        DEVSHELL_CMD_ASSERT(rc == 0);
        of3_check_read("nobody has it", p[0], true);
    }

    of_wait(pid);

    if (!end)
        of3_check_write("nobody has it", p[1], true);

    close(p[!end]);
    close(go[0]);
    close(go[1]);
}

/* The end of a pipe */
int cmd_openfile3(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    of3_run(1);
    of3_run(0);
    signal(SIGPIPE, SIG_DFL);
    return 0;
}

/* Reads a whole file as a string */
static char *of4_read(const char *path)
{
    const size_t size = 16 * KB;
    char *buf = malloc(size);
    size_t len = 0;
    int fd, rc;

    DEVSHELL_CMD_ASSERT(buf != NULL);
    fd = open(path, O_RDONLY);
    DEVSHELL_CMD_ASSERT(fd > 0);

    while ((rc = read(fd, buf + len, size - 1 - len)) > 0)
        len += rc;

    DEVSHELL_CMD_ASSERT(rc == 0 && len < size - 1);
    close(fd);
    buf[len] = 0;
    return buf;
}

/* Runs a command with the shell, and returns what it left in the file */
static char *of4_run(const char *cmd)
{
    int pid;

    printf("    %s\n", cmd);
    fflush(stdout);
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        execle("/bin/sh", "sh", "-c", cmd, NULL, shell_env);
        _exit(127);
    }

    of_wait(pid);
    return of4_read(of_path);
}

static void of4_check(const char *cmd, const char *exp)
{
    char *const got = of4_run(cmd);

    if (strcmp(got, exp))
        printf("Got:\n%s\nExpected:\n%s\n", got, exp);

    DEVSHELL_CMD_ASSERT(!strcmp(got, exp));
    free(got);
}

/* What the shell does, with the output of more than one process in a file */
int cmd_openfile4(int argc, char **argv)
{
    char *one, *two;
    int rc;

    of4_check("for i in 1 2 3; do (echo line$i); done > /tmp/openfile",
              "line1\nline2\nline3\n");

    of4_check("for i in 1 2 3; do sh -c \"echo l$i\"; done > /tmp/openfile",
              "l1\nl2\nl3\n");

    of4_check("sh -c 'echo out; echo err >&2; echo end' > /tmp/openfile 2>&1",
              "out\nerr\nend\n");

    of4_check("echo first > /tmp/openfile; "
              "(sh -c 'echo a'; echo b; sh -c 'echo c') >> /tmp/openfile",
              "first\na\nb\nc\n");

    of4_check("printf 'x\\ny\\nz\\n' > /tmp/openfile2; "
              "(read a; read b; echo $b$a) < /tmp/openfile2 > /tmp/openfile",
              "yx\n");

    one = of4_run("ls / > /tmp/openfile");
    two = malloc(2 * strlen(one) + 1);
    DEVSHELL_CMD_ASSERT(two != NULL && strlen(one) > 0);
    strcpy(two, one);
    strcat(two, one);
    of4_check("(ls /; ls /) > /tmp/openfile", two);

    free(one);
    free(two);
    rc = unlink(of_path);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = unlink(of_path2);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

#define OF5_RECS                500
#define OF5_REC_LEN              24
#define OF5_CHUNK         (64 * KB)
#define OF5_CHUNKS               16
#define OF5_READ_MS             300

/* Calls func(fd, n) here, with n = 0, and in two children, with 1 and 2 */
static void of5_run(void (*func)(int, int), int fd)
{
    int pids[2];

    fflush(stdout);

    for (int i = 0; i < 2; i++) {

        pids[i] = fork();
        DEVSHELL_CMD_ASSERT(pids[i] >= 0);

        if (!pids[i]) {
            func(fd, i + 1);
            exit(0);
        }
    }

    func(fd, 0);
    of_wait(pids[0]);
    of_wait(pids[1]);
}

/* Writes some records, all of the same letter */
static void of5_write(int fd, int n)
{
    char rec[OF5_REC_LEN];
    int rc;

    memset(rec, 'a' + n, sizeof(rec));

    for (int i = 0; i < OF5_RECS; i++) {
        rc = write(fd, rec, sizeof(rec));
        DEVSHELL_CMD_ASSERT(rc == sizeof(rec));
    }
}

static int of5_get_ms(void)
{
    struct timespec ts;
    const int rc = clock_gettime(CLOCK_MONOTONIC, &ts);

    DEVSHELL_CMD_ASSERT(rc == 0);
    return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/*
 * Reads the file for a while, a chunk at a time, from its beginning again after
 * its end. Each word of the file is its own index there, so a read() that some
 * other process gets in the middle of has two parts that don't follow.
 */
static void of5_read(int fd, int n)
{
    static u32 buf[OF5_CHUNK / sizeof(u32)];
    const int start = of5_get_ms();
    int rc, count = 0;

    do {

        if (!(rc = read(fd, buf, sizeof(buf)))) {
            rc = lseek(fd, 0, SEEK_SET);
            DEVSHELL_CMD_ASSERT(rc == 0);
            continue;
        }

        DEVSHELL_CMD_ASSERT(rc == sizeof(buf));
        DEVSHELL_CMD_ASSERT(buf[0] % ARRAY_SIZE(buf) == 0);

        for (u32 i = 1; i < ARRAY_SIZE(buf); i++)
            DEVSHELL_CMD_ASSERT(buf[i] == buf[0] + i);

        count++;

    } while (of5_get_ms() - start < OF5_READ_MS);

    printf("    process %d: %d chunks\n", n, count);
}

/* Processes that read from one open file: each read() is a single step */
static void of5_readers(void)
{
    u32 buf[256];
    int fd, rc;

    printf("Readers\n");
    fd = of_create("");

    for (u32 i = 0; i < OF5_CHUNKS * OF5_CHUNK / sizeof(u32); i++) {

        buf[i % ARRAY_SIZE(buf)] = i;

        if (i % ARRAY_SIZE(buf) == ARRAY_SIZE(buf) - 1) {
            rc = write(fd, buf, sizeof(buf));
            DEVSHELL_CMD_ASSERT(rc == sizeof(buf));
        }
    }

    of5_run(&of5_read, fd);
    of_remove(fd);
}

/* Processes that write to one open file: no record is lost or broken */
static void of5_writers(void)
{
    int fd, rc, counts[3] = {0};
    char rec[OF5_REC_LEN];

    printf("Writers\n");
    fd = of_create("");
    of5_run(&of5_write, fd);

    of_check_pos("the file", fd, 3 * OF5_RECS * OF5_REC_LEN);
    rc = lseek(fd, 0, SEEK_SET);
    DEVSHELL_CMD_ASSERT(rc == 0);

    while ((rc = read(fd, rec, sizeof(rec))) > 0) {

        DEVSHELL_CMD_ASSERT(rc == sizeof(rec));
        DEVSHELL_CMD_ASSERT(rec[0] >= 'a' && rec[0] <= 'c');

        for (int i = 1; i < OF5_REC_LEN; i++)
            DEVSHELL_CMD_ASSERT(rec[i] == rec[0]);

        counts[rec[0] - 'a']++;
    }

    printf("    records: %d, %d, %d, expected: %d of each\n",
           counts[0], counts[1], counts[2], OF5_RECS);

    for (int i = 0; i < 3; i++)
        DEVSHELL_CMD_ASSERT(counts[i] == OF5_RECS);

    of_remove(fd);
}

/* Processes that use one open file at the same time */
int cmd_openfile5(int argc, char **argv)
{
    of5_writers();
    of5_readers();
    return 0;
}
