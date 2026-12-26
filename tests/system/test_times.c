/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include "devshell.h"
#include "test_common.h"

#define UT_FILE     "/tmp/utimens1"
#define UT_SEC      1200000000
#define UT_NSEC     123456789

/* On a 32-bit machine, the C library uses the system call only after 2038 */
#ifdef SYS_utimensat_time64
    #define UT_SYSCALL       SYS_utimensat_time64
#else
    #define UT_SYSCALL       SYS_utimensat
#endif

/* The access time first, then the modification time */
struct utimens1_times {
    s64 atime_sec;
    s64 atime_nsec;
    s64 mtime_sec;
    s64 mtime_nsec;
};

static int
utimens1_call(s64 mtime_sec, s64 mtime_nsec)
{
    const struct utimens1_times times = {
        .atime_sec = 1100000000,
        .atime_nsec = 1,
        .mtime_sec = mtime_sec,
        .mtime_nsec = mtime_nsec,
    };

    return syscall(UT_SYSCALL, AT_FDCWD, UT_FILE, &times, 0);
}

static void
utimens1_check(const char *what, time_t exp_sec, long exp_nsec)
{
    struct stat st;

    DEVSHELL_CMD_ASSERT(stat(UT_FILE, &st) == 0);

    printf("%s: mtime: %lld.%09ld, expected: %lld.%09ld\n", what,
           (long long)st.st_mtim.tv_sec, st.st_mtim.tv_nsec,
           (long long)exp_sec, exp_nsec);

    DEVSHELL_CMD_ASSERT(st.st_mtim.tv_sec == exp_sec);
    DEVSHELL_CMD_ASSERT(st.st_mtim.tv_nsec == exp_nsec);
}

/* Test utimensat() with the times given by the program */
int cmd_utimens1(int argc, char **argv)
{
    struct stat st;
    time_t before;
    int fd, rc;

    fd = open(UT_FILE, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    close(fd);

    rc = utimens1_call(UT_SEC, UT_NSEC);
    DEVSHELL_CMD_ASSERT(rc == 0);
    utimens1_check("The given time", UT_SEC, UT_NSEC);

    rc = utimens1_call(1, 1000 * 1000 * 1000);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EINVAL);
    utimens1_check("Bad nanoseconds", UT_SEC, UT_NSEC);

    rc = utimens1_call(1, UTIME_OMIT);
    DEVSHELL_CMD_ASSERT(rc == 0);
    utimens1_check("UTIME_OMIT", UT_SEC, UT_NSEC);

    before = time(NULL);
    rc = utimens1_call(1, UTIME_NOW);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(stat(UT_FILE, &st) == 0);

    printf("UTIME_NOW: mtime: %lld.%09ld, now: %lld\n",
           (long long)st.st_mtim.tv_sec, st.st_mtim.tv_nsec,
           (long long)before);

    /* On Linux, the time of a file can be some ms behind the clock */
    DEVSHELL_CMD_ASSERT(st.st_mtim.tv_sec >= before - 1);
    DEVSHELL_CMD_ASSERT(st.st_mtim.tv_sec <= before + 5);
    DEVSHELL_CMD_ASSERT(st.st_mtim.tv_nsec < 1000 * 1000 * 1000);

    rc = unlink(UT_FILE);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}
