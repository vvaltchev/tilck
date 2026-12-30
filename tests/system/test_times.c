/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include "devshell.h"
#include "test_common.h"

/*
 * Test that nanosleep() reads only the timespec that it is given, which is of
 * two longs on every architecture: here, there's no memory after it.
 */
int cmd_nanosleep1(int argc, char **argv)
{
    char *const pages = mmap(NULL,
                             2 * PAGE_SIZE,
                             PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS,
                             -1, 0);

    long *const ts = (void *)(pages + PAGE_SIZE - 2 * sizeof(long));
    int rc;

    DEVSHELL_CMD_ASSERT(pages != MAP_FAILED);
    rc = munmap(pages + PAGE_SIZE, PAGE_SIZE);
    DEVSHELL_CMD_ASSERT(rc == 0);

    ts[0] = 0;                      /* seconds */
    ts[1] = 10 * 1000 * 1000;       /* nanoseconds */

    rc = syscall(SYS_nanosleep, ts, NULL);
    printf("nanosleep(): %d, errno: %d\n", rc, errno);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = syscall(SYS_nanosleep, ts, ts);
    printf("nanosleep(), with the remaining time: %d, errno: %d\n", rc, errno);
    DEVSHELL_CMD_ASSERT(rc == 0);

    munmap(pages, PAGE_SIZE);
    return 0;
}

#define UT_FILE     "/tmp/utimens1"
#define UT_SEC      1200000000
#define UT_SEC2     1300000000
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

/*
 * utimensat() of UT_FILE when its mode is `mode`. With no `times`, both are the
 * current time. Returns 1 if the call fails, or if it sets another time.
 */
static int
utimens2_check(mode_t mode, const struct utimens1_times *times)
{
    const s64 nsec = times ? times->mtime_nsec : UTIME_NOW;
    struct stat st;
    int rc, res;
    bool ok;

    /* First, the time to change: the file might be read-only from before */
    rc = chmod(UT_FILE, 0644);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = utimens1_call(UT_SEC, UT_NSEC);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = chmod(UT_FILE, mode);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = syscall(UT_SYSCALL, AT_FDCWD, UT_FILE, times, 0);
    res = rc < 0 ? errno : 0;
    rc = stat(UT_FILE, &st);
    DEVSHELL_CMD_ASSERT(rc == 0);

    if (nsec == UTIME_NOW)
        ok = st.st_mtime > UT_SEC2;
    else
        ok = st.st_mtime == (nsec == UTIME_OMIT ? UT_SEC : UT_SEC2);

    if (!res && ok)
        return 0;

    printf("mode: %04o, nsecs: %#lx, %#lx: %d (%s), mtime after: %lld\n",
           (unsigned)mode,
           times ? (long)times->atime_nsec : 0,
           times ? (long)times->mtime_nsec : 0,
           res, strerror(res), (long long)st.st_mtime);
    return 1;
}

/*
 * The owner of a file sets its times whatever the mode of the file is: to the
 * ones that it gives, to the current one, or just one of the two.
 */
int cmd_utimens2(int argc, char **argv)
{
    static const mode_t modes[] = { 0644, 0444, 0200, 0000 };
    static const s64 nsecs[] = { UT_NSEC, UTIME_NOW, UTIME_OMIT };
    int fd, rc, wrong = 0;

    fd = open(UT_FILE, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    close(fd);

    for (int i = 0; i < ARRAY_SIZE(modes); i++) {

        wrong += utimens2_check(modes[i], NULL);

        for (int j = 0; j < ARRAY_SIZE(nsecs) * ARRAY_SIZE(nsecs); j++) {

            const struct utimens1_times times = {
                .atime_sec = UT_SEC2,
                .atime_nsec = nsecs[j / ARRAY_SIZE(nsecs)],
                .mtime_sec = UT_SEC2,
                .mtime_nsec = nsecs[j % ARRAY_SIZE(nsecs)],
            };

            wrong += utimens2_check(modes[i], &times);
        }
    }

    rc = unlink(UT_FILE);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return wrong != 0;
}

struct utime1_call {
    const char *name;
    int sys_n;
    bool has_dirfd;
};

/* The first two are the old ones: riscv64 does not have them */
static const struct utime1_call utime1_calls[] = {

#ifdef SYS_utime
    { "utime",     SYS_utime,  false },
#endif

#ifdef SYS_utimes
    { "utimes",    SYS_utimes, false },
#endif

    { "utimensat", UT_SYSCALL, true  },
};

/*
 * The system call `c` with `path` and `times`. Returns 1 if the error is not
 * the expected one, or if the time of UT_FILE is wrong after it: with no error,
 * it is the current one or, with some `times`, UT_SEC2. With an error, it does
 * not change.
 */
static int
utime1_check(const struct utime1_call *c,
             const char *what,
             const char *path,
             const void *times,
             int exp_err)
{
    struct stat st;
    int rc, err;
    bool ok;

    rc = utimens1_call(UT_SEC, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);

    if (c->has_dirfd)
        rc = syscall(c->sys_n, AT_FDCWD, path, times, 0);
    else
        rc = syscall(c->sys_n, path, times);

    err = rc < 0 ? errno : 0;
    rc = stat(UT_FILE, &st);
    DEVSHELL_CMD_ASSERT(rc == 0);

    if (err)
        ok = st.st_mtime == UT_SEC;
    else
        ok = times ? st.st_mtime == UT_SEC2 : st.st_mtime > UT_SEC2;

    if (ok && err == exp_err)
        return 0;

    printf("%s(), %s: %d (%s), expected: %d (%s), mtime after: %lld\n",
           c->name, what, err, strerror(err), exp_err, strerror(exp_err),
           (long long)st.st_mtime);
    return 1;
}

static void
utime1_create_file(void)
{
    const int fd = open(UT_FILE, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    close(fd);
}

/*
 * What all the calls that set the times of a file do: with no times, both are
 * the current one. The errors of the times come before the ones of the path.
 */
int cmd_utime1(int argc, char **argv)
{
    static const char no_file[] = "/tmp/utime1_nothing";
    static char long_path[8192];
    const void *const bad = (void *)sizeof(long);
    int rc, wrong = 0;

    memset(long_path, '/', sizeof(long_path) - 1);
    utime1_create_file();

    for (int i = 0; i < ARRAY_SIZE(utime1_calls); i++) {

        const struct utime1_call *const c = &utime1_calls[i];

        printf("%s()\n", c->name);
        wrong += utime1_check(c, "no times", UT_FILE, NULL, 0);
        wrong += utime1_check(c, "bad times", UT_FILE, bad, EFAULT);
        wrong += utime1_check(c, "no file", no_file, NULL, ENOENT);
        wrong += utime1_check(c, "bad path", bad, NULL, EFAULT);
        wrong += utime1_check(c, "long path", long_path, NULL, ENAMETOOLONG);
        wrong += utime1_check(c, "both", long_path, bad, EFAULT);
    }

    rc = unlink(UT_FILE);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return wrong != 0;
}

/* The microseconds of utimes() go from 0 to 999999, in both the times */
int cmd_utime2(int argc, char **argv)
{
#ifdef SYS_utimes

    static const struct utime1_call c = { "utimes", SYS_utimes, false };
    static const long good[] = { 0, 1, 999999 };
    static const long bad[] = { 1000000, 1500000, -1, -1000000 };
    long tv[4] = { UT_SEC2, 0, UT_SEC2, 0 };
    char what[32];
    int rc, wrong = 0;

    utime1_create_file();

    /* The microseconds of the access time, and then of the other one */
    for (int i = 1; i < 4; i += 2) {

        for (int j = 0; j < ARRAY_SIZE(good); j++) {
            tv[i] = good[j];
            sprintf(what, "tv[%d]: %ld", i, tv[i]);
            wrong += utime1_check(&c, what, UT_FILE, tv, 0);
        }

        for (int j = 0; j < ARRAY_SIZE(bad); j++) {
            tv[i] = bad[j];
            sprintf(what, "tv[%d]: %ld", i, tv[i]);
            wrong += utime1_check(&c, what, UT_FILE, tv, EINVAL);
            wrong += utime1_check(&c, what, "/tmp/utime2/no", tv, EINVAL);
        }

        tv[i] = 0;
    }

    rc = unlink(UT_FILE);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return wrong != 0;

#else
    printf("[SKIP]: there is only utimensat() on this architecture\n");
    return 0;
#endif
}
