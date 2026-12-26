/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <limits.h>
#include <poll.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>

#include <tilck/common/dp_abi.h>

#include "devshell.h"
#include "test_common.h"

/*
 * System calls with numbers and pointers that no correct program passes. Any
 * program can pass them: the answer is an error, and never a kernel panic.
 */

/* Test sys_tilck_cmd() with commands that do not exist */
int cmd_bad_cmd_num(int argc, char **argv)
{
    static const int cmds[] =
    {
        -1, -2, -1000, -1000000, INT_MIN,
        TILCK_CMD_COUNT, TILCK_CMD_COUNT + 1, 1000000, INT_MAX,
    };

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    for (int i = 0; i < ARRAY_SIZE(cmds); i++) {

        const long rc = syscall(TILCK_CMD_SYSCALL, cmds[i], 0, 0, 0, 0);
        const int err = errno;

        printf("Command %d: rc: %ld, errno: %d\n", cmds[i], rc, err);
        DEVSHELL_CMD_ASSERT(rc == -1 && err == EINVAL);
    }

    return 0;
}

/* Test the numbers that are not of any system call */
int cmd_bad_sys_num(int argc, char **argv)
{
    static const struct {
        int first;
        int last;
        bool only_on_tilck;     /* Linux has some of them, or it can */
    } nums[] = {

#if defined(__i386__)
        { 17, 17 },
        { 31, 32 },
        { 98, 98 },
        { 222, 223 },
        { 387, 392 },
        { 415, 415 },
        { 449, 452, true },

        /* The old interface of the signals, which Tilck does not support */
        { SYS_signal, SYS_signal, true },
        { SYS_sigaction, SYS_sigaction, true },
        { SYS_sigprocmask, SYS_sigprocmask, true },
#elif defined(__riscv)
        { 38, 38, true },
        { 244, 258, true },
        { 295, 423, true },
#endif
        { 453, TILCK_CMD_SYSCALL - 1, true },
        { TILCK_CMD_SYSCALL + 1, 1100, true },
        { INT_MIN, INT_MIN },
        { -1, -1 },
    };

    for (int i = 0; i < ARRAY_SIZE(nums); i++) {

        const int first = nums[i].first;
        const int last = nums[i].last;

        if (nums[i].only_on_tilck && !running_on_tilck())
            continue;

        printf("System calls from %d to %d\n", first, last);

        for (int n = first; n <= last; n++) {

            const long rc = syscall(n, 0, 0, 0, 0, 0, 0);
            const int err = errno;

            if (rc != -1 || err != ENOSYS)
                printf("Number %d: rc: %ld, errno: %d\n", n, rc, err);

            DEVSHELL_CMD_ASSERT(rc == -1 && err == ENOSYS);
        }
    }

    return 0;
}

/* Test the MTRRs command with counts whose size in bytes wraps around */
int cmd_bad_mtrr_num(int argc, char **argv)
{
    static struct dp_mtrr_entry buf[256];
    static const ulong counts[] =
    {
        1000 * 1000,                                 /* 24 MB */
        ULONG_MAX / sizeof(buf[0]) + 1,              /* a few bytes */
        ULONG_MAX / 8 + 1,                           /* zero bytes */
        ULONG_MAX,
    };

    const int cmd = TILCK_CMD_DP_GET_MTRRS;
    long rc, expected;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    expected = syscall(TILCK_CMD_SYSCALL, cmd, buf, ARRAY_SIZE(buf), NULL);
    printf("MTRRs: %ld, errno: %d\n", expected, errno);
    DEVSHELL_CMD_ASSERT(expected >= 0 || errno == EOPNOTSUPP);

    for (int i = 0; i < ARRAY_SIZE(counts); i++) {

        rc = syscall(TILCK_CMD_SYSCALL, cmd, buf, counts[i], NULL);
        printf("With a count of %#lx: %ld, errno: %d\n", counts[i], rc, errno);
        DEVSHELL_CMD_ASSERT(rc == expected);
    }

    return 0;
}

/* Test fstatat() with AT_EMPTY_PATH, where the path can be any pointer */
int cmd_bad_fstatat(int argc, char **argv)
{
#if defined(__i386__)
    const int sys_n = SYS_fstatat64;
#else
    const int sys_n = SYS_newfstatat;
#endif

    char *const pages = mmap(NULL,
                             2 * PAGE_SIZE,
                             PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS,
                             -1, 0);

    const int fd = open(get_devshell_path(), O_RDONLY);
    const int bad_fd = 77;
    struct stat st;

    const struct {
        const char *what;
        int fd;
        const char *path;
        int expected;           /* as measured on Linux */
    } cases[] = {
        { "empty path",            fd,     "",                    0 },
        { "empty path, page end",  fd,     pages + PAGE_SIZE - 1, 0 },
        { "no path",               fd,     NULL,                  0 },
        { "unmapped address",      fd,     pages + PAGE_SIZE,     EFAULT },
        { "address 16",            fd,     (void *)16,            EFAULT },
        { "address of the kernel", fd,     (void *)BASE_VA,       EFAULT },
        { "bad fd, empty path",    bad_fd, "",                    EBADF },
        { "bad fd, bad address",   bad_fd, pages + PAGE_SIZE,     EFAULT },
    };

    DEVSHELL_CMD_ASSERT(pages != MAP_FAILED);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    DEVSHELL_CMD_ASSERT(munmap(pages + PAGE_SIZE, PAGE_SIZE) == 0);
    pages[PAGE_SIZE - 1] = 0;

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {

        const int cfd = cases[i].fd;
        const char *const path = cases[i].path;
        long rc;

        bzero(&st, sizeof(st));
        errno = 0;
        rc = syscall(sys_n, cfd, path, &st, AT_EMPTY_PATH);

        printf("%s: rc: %ld, errno: %d, expected: %d, mode: %o\n",
               cases[i].what, rc, errno, cases[i].expected, st.st_mode);

        DEVSHELL_CMD_ASSERT(errno == cases[i].expected);
        DEVSHELL_CMD_ASSERT(rc == (cases[i].expected ? -1 : 0));
        DEVSHELL_CMD_ASSERT(rc || S_ISREG(st.st_mode));
    }

    close(fd);
    munmap(pages, PAGE_SIZE);
    return 0;
}

/* Test that the kernel does not write its coverage data in its own memory */
int cmd_bad_gcov_buf(int argc, char **argv)
{
    char *const bufs[] =
    {
        NULL,
        (void *)16,
        (void *)BASE_VA,
        (void *)(BASE_VA + 16 * MB),
        (void *)(BASE_VA + 100 * MB),
    };

    int rc;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    if (tilck_get_num_gcov_files() <= 0) {
        printf("[SKIP]: the kernel has no coverage data\n");
        return 0;
    }

    for (int i = 0; i < ARRAY_SIZE(bufs); i++) {
        rc = tilck_get_gcov_file(0, bufs[i]);
        printf("File 0 in a buffer at %p: %d\n", bufs[i], rc);
        DEVSHELL_CMD_ASSERT(rc == -EFAULT);
    }

    return 0;
}

/*
 * Test readv() and writev() with so many segments that the size of their array
 * wraps, on a 32-bit machine, to the size of a few of them or of none. There
 * are too many of them, wherever they are.
 */
int cmd_bad_iov_num(int argc, char **argv)
{
    static const int counts[] = { 1 << 29, (1 << 29) + 1, 1 << 30, INT_MAX };
    static struct iovec segs[1];
    const struct iovec *const ptrs[] = { segs, (void *)16, (void *)BASE_VA };
    int fd, rc, failures = 0;

    fd = open("/dev/null", O_RDWR);
    DEVSHELL_CMD_ASSERT(fd >= 0);

    for (int i = 0; i < ARRAY_SIZE(counts); i++) {

        for (int j = 0; j < ARRAY_SIZE(ptrs); j++) {

            errno = 0;
            rc = syscall(SYS_readv, fd, ptrs[j], counts[i]);
            printf("readv(), %#x segments at %p: %d, errno: %d\n",
                   counts[i], ptrs[j], rc, errno);

            failures += rc != -1 || errno != EINVAL;

            errno = 0;
            rc = syscall(SYS_writev, fd, ptrs[j], counts[i]);
            printf("writev(), %#x segments at %p: %d, errno: %d\n",
                   counts[i], ptrs[j], rc, errno);

            failures += rc != -1 || errno != EINVAL;
        }
    }

    close(fd);
    DEVSHELL_CMD_ASSERT(failures == 0);
    return 0;
}

/*
 * Test the calls with a length of zero: nothing is read or written through the
 * pointer, so any pointer is good. poll(NULL, 0, ms) is a way to sleep.
 */
int cmd_zero_len(int argc, char **argv)
{
    static const char link_path[] = "/tmp/zero_len_link";
    void *const ptrs[] = { NULL, (void *)16, (void *)BASE_VA, (void *)-8ul };
    int rc, failures = 0;

    unlink(link_path);
    rc = symlink("target", link_path);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < ARRAY_SIZE(ptrs); i++) {

        errno = 0;
        rc = poll(ptrs[i], 0, 1);
        printf("poll(%p, 0, 1): %d, errno: %d\n", ptrs[i], rc, errno);
        failures += rc != 0;

        errno = 0;
        rc = syscall(SYS_rt_sigpending, ptrs[i], 0);
        printf("rt_sigpending(%p, 0): %d, errno: %d\n", ptrs[i], rc, errno);
        failures += rc != 0;

        /* This one has a rule of its own: there is always something to write */
        errno = 0;
        rc = syscall(SYS_readlinkat, AT_FDCWD, link_path, ptrs[i], 0);
        printf("readlinkat(%p, 0): %d, errno: %d\n", ptrs[i], rc, errno);
        failures += rc != -1 || errno != EINVAL;
    }

    unlink(link_path);
    DEVSHELL_CMD_ASSERT(failures == 0);
    return 0;
}

static void
bad_getdents_check(const char *what, int fd, void *buf, size_t size, int err)
{
    const long rc = syscall(SYS_getdents64, fd, buf, size);
    const int saved_errno = rc < 0 ? errno : 0;

    printf("    %s: rc: %ld, errno: %d, expected: %d\n",
           what, rc, saved_errno, err);

    DEVSHELL_CMD_ASSERT(rc == (err ? -1 : 0));
    DEVSHELL_CMD_ASSERT(saved_errno == err);
}

/*
 * Test getdents64() with a buffer that has no space for one entry, and with one
 * that is not in the memory of the process: they are errors, and not the end of
 * the directory. There, the buffer is not used. The values are the ones of
 * Linux.
 */
int cmd_bad_getdents(int argc, char **argv)
{
    static const char *const dirs[] = { "/", "/dev", "/initrd", "/syst" };
    static char buf[4096];
    int fd;

    for (int i = 0; i < ARRAY_SIZE(dirs); i++) {

        fd = open(dirs[i], O_RDONLY | O_DIRECTORY);

        if (fd < 0) {
            printf("%s: no such directory: skip\n", dirs[i]);
            DEVSHELL_CMD_ASSERT(errno == ENOENT);
            continue;
        }

        printf("%s\n", dirs[i]);
        bad_getdents_check("no space", fd, buf, 0, EINVAL);
        bad_getdents_check("little space", fd, buf, 10, EINVAL);
        bad_getdents_check("address 16", fd, (void *)16, 4096, EFAULT);
        close(fd);

        /* After that error, Linux does not say where the directory is left */
        fd = open(dirs[i], O_RDONLY | O_DIRECTORY);
        DEVSHELL_CMD_ASSERT(fd >= 0);

        while (syscall(SYS_getdents64, fd, buf, sizeof(buf)) > 0) { }

        bad_getdents_check("at the end", fd, buf, sizeof(buf), 0);
        bad_getdents_check("at the end, little space", fd, buf, 10, 0);
        bad_getdents_check("at the end, address 16", fd, (void *)16, 4096, 0);
        close(fd);
    }

    return 0;
}
