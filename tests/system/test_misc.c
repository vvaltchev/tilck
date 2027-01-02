/* SPDX-License-Identifier: BSD-2-Clause */
/* style_check: disable hex_literal_lowercase */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <errno.h>
#include <stdlib.h>
#include <fcntl.h>
#include <time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <sys/times.h>

#include "devshell.h"
#include "sysenter.h"

bool running_on_tilck(void)
{
    return getenv("TILCK") != NULL;
}

void not_on_tilck_message(void)
{
    fprintf(stderr, "[SKIP]: Test designed to run exclusively on Tilck\n");
}


int cmd_loop(int argc, char **argv)
{
    printf(PFX "Do a long NOP loop\n");
    for (int i = 0; i < (2 * 1000 * 1000 * 1000); i++) {
        asmVolatile("nop");
    }

    return 0;
}

int cmd_bad_read(int argc, char **argv)
{
    int ret, err;
    void *addr = (void *) 0xB0000000;

    printf("[cmd] req. kernel to read unaccessibile user addr: %p\n", addr);

    /* write to stdout a buffer unaccessibile for the user */
    errno = 0;
    ret = write(1, addr, 16);
    err = errno;
    printf("ret: %i, errno: %i: %s\n", ret, err, strerror(err));
    DEVSHELL_CMD_ASSERT(err == EFAULT);

    addr = (void *) 0xC0000000;
    printf("[cmd] req. kernel to read unaccessible user addr: %p\n", addr);

    /* write to stdout a buffer unaccessibile for the user */
    errno = 0;
    ret = write(1, addr, 16);
    err = errno;
    printf("ret: %i, errno: %i: %s\n", ret, err, strerror(err));
    DEVSHELL_CMD_ASSERT(err == EFAULT);

    printf("Open with filename invalid ptr\n");

    errno = 0;
    ret = open((char*)0xB0000000, 0);
    err = errno;
    printf("ret: %i, errno: %i: %s\n", ret, errno, strerror(errno));
    DEVSHELL_CMD_ASSERT(err == EFAULT);
    return 0;
}

/*
 * A buffer that begins in the memory of the kernel and it's so long that its
 * end, past the top of the address space, looks like a user address.
 */
int cmd_bad_range(int argc, char **argv)
{
    static const ulong offsets[] = { 1 * MB, 16 * MB, 100 * MB, 127 * MB };
    const int fd = open("/dev/zero", O_RDONLY);
    long rc;

    DEVSHELL_CMD_ASSERT(fd >= 0);

    for (int i = 0; i < ARRAY_SIZE(offsets); i++) {

        const ulong addr = BASE_VA + offsets[i];
        const ulong len = 16 - addr;

        printf("The kernel writes %#lx bytes at %#lx\n", len, addr);

        rc = syscall(SYS_read, fd, addr, len);
        printf("read(): %ld, errno: %d\n", rc, errno);
        DEVSHELL_CMD_ASSERT(rc == -1);
        DEVSHELL_CMD_ASSERT(errno == EFAULT);

        rc = syscall(SYS_rt_sigprocmask, 0, NULL, addr, len);
        printf("rt_sigprocmask(): %ld, errno: %d\n", rc, errno);
        DEVSHELL_CMD_ASSERT(rc == -1);
        DEVSHELL_CMD_ASSERT(errno == EFAULT || errno == EINVAL);

        rc = syscall(SYS_rt_sigpending, addr, len);
        printf("rt_sigpending(): %ld, errno: %d\n", rc, errno);
        DEVSHELL_CMD_ASSERT(rc == -1);
        DEVSHELL_CMD_ASSERT(errno == EFAULT || errno == EINVAL);
    }

    close(fd);
    return 0;
}

int cmd_bad_write(int argc, char **argv)
{
    int ret, err;
    void *addr = (void *) 0xB0000000;

    errno = 0;
    ret = syscall(SYS_gettimeofday, addr, NULL);
    err = errno;
    printf("ret: %i, errno: %i: %s\n", ret, err, strerror(err));
    DEVSHELL_CMD_ASSERT(err == EFAULT);
    return 0;
}

int cmd_sysenter(int argc, char **argv)
{
    const char *str = "hello from a sysenter call!\n";
    size_t len = strlen(str);
    struct timespec req = { .tv_sec = 0, .tv_nsec = 100*1000*1000 };

    int ret = sysenter_call3(SYS_write  /* write */,
                             1  /* stdout */,
                             str,
                             len);

    printf("The syscall returned: %i\n", ret);
    printf("sleep (int 0x80)..\n");
    usleep(100*1000);
    printf("after sleep, everything is fine.\n");
    printf("same sleep, but with sysenter:\n");

#ifdef __i386__
    ASSERT(SYS_nanosleep == 162);
#endif

    sysenter_call3(SYS_nanosleep /* nanosleep_time32 */, &req, NULL, NULL);
    printf("after sleep, everything is fine. Prev ret: %i\n", ret);
    return 0;
}

int cmd_syscall_perf(int argc, char **argv)
{
    ull_t start, duration;
    const int major_iters = 100;
    const int iters = 1000;
    ull_t best = (ull_t) -1;

    for (int j = 0; j < major_iters; j++) {

        start = RDTSC();

        for (int i = 0; i < iters; i++)
            syscall(SYS_getuid);

        duration = RDTSC() - start;

        if (duration < best)
            best = duration;
    }

    printf("int 0x80 getuid(): %llu cycles\n", best/iters);
    best = (ull_t) -1;

    for (int j = 0; j < major_iters; j++) {

        start = RDTSC();

        for (int i = 0; i < iters; i++)
            sysenter_call0(SYS_getuid);

        duration = RDTSC() - start;

        if (duration < best)
            best = duration;
    }

    printf("sysenter getuid(): %llu cycles\n", best/iters);
    return 0;
}

int cmd_fpu(int argc, char **argv)
{
    long double e = 1.0;
    long double f = 1.0;

    for (unsigned i = 1; i < 40; i++) {
        f *= i;
        e += (1.0 / f);
    }

    printf("e(1): %.10Lf\n", e);
    return 0;
}

int cmd_fpu_loop(int argc, char **argv)
{
    register double num = 0;

    for (unsigned i = 0; i < 1000*1000*1000; i++) {

        if (!(i % 1000000))
            printf("%f\n", num);

        num += 1e-6;
    }

    return 0;
}

/*
 * Test the scenario where a user copy-on-write happens in the kernel because
 * of a syscall.
 */
int cmd_kcow(int argc, char **argv)
{
    static char cow_buf[4096];

    int wstatus;
    int child_pid = fork();

    if (child_pid < 0) {
        printf("fork() failed\n");
        return 1;
    }

    if (!child_pid) {

        int rc = stat("/", (void *)cow_buf);

        if (rc != 0) {
            printf("stat() failed with %d: %s [%d]\n",
                   rc, strerror(errno), errno);
            exit(1);
        }

        exit(0); // exit from the child
    }

    waitpid(child_pid, &wstatus, 0);
    return 0;
}


static int cloexec_do_exec(int argc, char **argv)
{
    int rc =
        fprintf(stderr,
                COLOR_RED "[execve-proc] stderr works [it should NOT!]"
                RESET_ATTRS "\n");

    if (rc < 0) {
        printf("[execve-proc] write to stderr failed, AS EXPECTED\n");
        return 0;
    }

    return 1;
}

int cmd_cloexec(int argc, char **argv)
{
    int pid;
    int wstatus;
    const char *devshell_path = get_devshell_path();

    if (argc > 0) {

        if (!strcmp(argv[0], "do_exec"))
            return cloexec_do_exec(argc, argv);

        printf(PFX "[cloexec] Invalid sub-command '%s'\n", argv[0]);
        return 1;
    }

    pid = fork();

    if (pid < 0) {
        perror("fork() failed");
        exit(1);
    }

    if (!pid) {
        char *argv[] = { "devshell", "-c", "cloexec", "do_exec", NULL };

        int flags = fcntl(2 /* stderr */, F_GETFD);
        int rc = fcntl(2 /* stderr */, F_SETFD, flags | FD_CLOEXEC);

        if (rc < 0) {
            perror("fcntl() failed");
            exit(1);
        }

        fprintf(stderr, "[forked-child] Stderr works [expected to work]\n");
        execvpe(devshell_path, argv, shell_env);
        fprintf(stderr, "execvpe('%s') failed\n", devshell_path);
        exit(1);
    }

    waitpid(pid, &wstatus, 0);

    if (!WIFEXITED(wstatus)) {
        printf("Test child killed by signal: %s\n",
               strsignal(WTERMSIG(wstatus)));
        exit(1);
    }

    return WEXITSTATUS(wstatus);
}

/*
 * The flags of two handles that the parent opened, the second one with
 * O_CLOEXEC: they must be 0 and `exp`, or -1 for a handle that is not open.
 */
static int cloexec2_check(const char *who, int kept, int marked, int exp)
{
    const int kept_flags = fcntl(kept, F_GETFD);
    const int marked_flags = fcntl(marked, F_GETFD);

    printf("  %s: %d and %d, expected: 0 and %d\n",
           who, kept_flags, marked_flags, exp);

    return kept_flags != 0 || marked_flags != exp;
}

static int cloexec2_run_child(bool use_vfork)
{
    char kept_str[16], marked_str[16];
    char *argv[] = {
        "devshell", "-c", "cloexec2", kept_str, marked_str, "0", NULL
    };

    int kept, marked, pid, rc, wstatus;
    int failures = 0;

    kept = open("/dev/null", O_RDONLY);
    marked = open("/dev/null", O_RDONLY | O_CLOEXEC);
    DEVSHELL_CMD_ASSERT(kept > 0 && marked > 0);
    sprintf(kept_str, "%d", kept);
    sprintf(marked_str, "%d", marked);

    printf("%s\n", use_vfork ? "vfork()" : "fork()");
    pid = use_vfork ? vfork() : fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        if (cloexec2_check("child", kept, marked, FD_CLOEXEC))
            argv[5] = "1";

        execve(get_devshell_path(), argv, shell_env);
        _exit(100);
    }

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    failures += !WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0;
    failures += cloexec2_check("parent", kept, marked, FD_CLOEXEC);

    close(kept);
    close(marked);
    return failures;
}

/*
 * The child of a fork() or of a vfork() has the handles of its parent with
 * their FD_CLOEXEC flag: an execve() in the child closes the ones that have it.
 */
int cmd_cloexec2(int argc, char **argv)
{
    int failures = 0;

    if (argc == 3) {

        /* After the execve(): argv[2] says if the child's check failed */
        failures += cloexec2_check("execve", atoi(argv[0]), atoi(argv[1]), -1);
        return failures || atoi(argv[2]);
    }

    failures += cloexec2_run_child(false);
    failures += cloexec2_run_child(true);
    return failures != 0;
}

/* Two free handles, the lowest ones: when they were in use, they had `flags` */
static void cloexec3_free_two(int fds[2], int flags)
{
    int rc;

    for (int i = 0; i < 2; i++) {
        fds[i] = dup(0);
        DEVSHELL_CMD_ASSERT(fds[i] > 0);
        rc = fcntl(fds[i], F_SETFD, flags);
        DEVSHELL_CMD_ASSERT(rc == 0);
    }

    close(fds[0]);
    close(fds[1]);
}

/* `fd` must be the handle `exp_fd` and have the flags `exp`: then, close it */
static int cloexec3_check(const char *what, int fd, int exp_fd, int exp)
{
    const int flags = fcntl(fd, F_GETFD);

    printf("  %s: %d with %d, expected: %d with %d\n",
           what, fd, flags, exp_fd, exp);

    close(fd);
    return fd != exp_fd || flags != exp;
}

static int cloexec3_new_handles(int src, int old_flags)
{
    int fds[2], pipefd[2];
    int failures = 0;
    int rc;

    /* With the raw system call: open() of libc sets FD_CLOEXEC itself, too */
    cloexec3_free_two(fds, old_flags);
    rc = syscall(SYS_openat, AT_FDCWD, "/dev/null", O_RDONLY, 0);
    failures += cloexec3_check("open()", rc, fds[0], 0);

    cloexec3_free_two(fds, old_flags);
    rc = syscall(SYS_openat, AT_FDCWD, "/dev/null", O_RDONLY | O_CLOEXEC, 0);
    failures += cloexec3_check("open(O_CLOEXEC)", rc, fds[0], FD_CLOEXEC);

    cloexec3_free_two(fds, old_flags);
    failures += cloexec3_check("dup()", dup(src), fds[0], 0);

    cloexec3_free_two(fds, old_flags);
    failures += cloexec3_check("dup2()", dup2(src, fds[1]), fds[1], 0);

    /* The same, on a handle in use */
    rc = dup2(0, fds[1]);
    DEVSHELL_CMD_ASSERT(rc == fds[1]);
    rc = fcntl(fds[1], F_SETFD, old_flags);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = dup2(src, fds[1]);
    failures += cloexec3_check("dup2() on an open one", rc, fds[1], 0);

    cloexec3_free_two(fds, old_flags);
    rc = pipe(pipefd);
    DEVSHELL_CMD_ASSERT(rc == 0);
    failures += cloexec3_check("pipe(), read", pipefd[0], fds[0], 0);
    failures += cloexec3_check("pipe(), write", pipefd[1], fds[1], 0);

    cloexec3_free_two(fds, old_flags);
    rc = syscall(SYS_pipe2, pipefd, O_CLOEXEC);
    DEVSHELL_CMD_ASSERT(rc == 0);
    failures += cloexec3_check("pipe2(), read", pipefd[0], fds[0], FD_CLOEXEC);
    failures += cloexec3_check("pipe2(), write", pipefd[1], fds[1], FD_CLOEXEC);
    return failures;
}

/*
 * The FD_CLOEXEC flag of a new handle is what the call that makes it says, and
 * nothing else: neither the flag of the handle that it's a duplicate of, nor
 * the one of the handle that had the same number before.
 */
int cmd_cloexec3(int argc, char **argv)
{
    static const int flags[2] = { 0, FD_CLOEXEC };
    int failures = 0;
    int src;

    for (int i = 0; i < 2; i++) {

        src = open("/dev/null", O_RDONLY | (i ? 0 : O_CLOEXEC));
        DEVSHELL_CMD_ASSERT(src > 0);

        for (int j = 0; j < 2; j++) {
            printf("Source with %d, number used before with %d\n",
                   fcntl(src, F_GETFD), flags[j]);
            failures += cloexec3_new_handles(src, flags[j]);
        }

        close(src);
    }

    return failures != 0;
}

/* Test scripts testing EXTRA components running on Tilck */

static const char *extra_test_scripts[] = {
    "tcc",
    "tar",
    "sysfs",
    "tracer-test",
};

/*
 * A script exits 77 when it decided there was nothing to test: the
 * component it exercises is not in this image. That is NOT a pass,
 * and must not print like one -- every EXTRA_* app defaults to OFF,
 * so a run with none of them built would otherwise report a full row
 * of [PASSED] while testing nothing at all.
 */
#define EXTRA_TEST_SKIPPED 77

static int run_extra_test(const char *name)
{
    int rc, pid, wstatus, code;
    char buf[64];

    printf("%s Extra: %s\n", STR_RUN, name);
    sprintf(buf, "/initrd/usr/local/tests/%s", name);

    pid = vfork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        rc = execl(buf, buf, NULL);
        perror("Execve failed");
        _exit(1);
    }

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);

    if (!WIFEXITED(wstatus)) {
        printf("%s Extra: %s\n", STR_FAIL, name);
        return 1;
    }

    code = WEXITSTATUS(wstatus);

    if (code == EXTRA_TEST_SKIPPED) {
        printf("%s Extra: %s\n", STR_SKIP, name);
        return 0;
    }

    printf("%s Extra: %s\n", !code ? STR_PASS : STR_FAIL, name);
    return code != 0;
}

int cmd_extra(int argc, char **argv)
{
    int rc = 0;
    struct stat statbuf;

    if (!getenv("TILCK")) {
        printf(PFX "[SKIP] because we're not running on Tilck\n");
        return 0;
    }

    if (stat("/bin/ash", &statbuf) < 0) {
        printf(PFX "[SKIP] because busybox is not present\n");
        return 0;
    }

    for (int i = 0; i < ARRAY_SIZE(extra_test_scripts); i++) {
        if ((rc = run_extra_test(extra_test_scripts[i])))
            break;
    }

    return rc;
}

int cmd_getuids(int argc, char **argv)
{
    DEVSHELL_CMD_ASSERT(syscall(SYS_getuid) == 0);
    DEVSHELL_CMD_ASSERT(syscall(SYS_getgid) == 0);
    DEVSHELL_CMD_ASSERT(syscall(SYS_geteuid) == 0);

    #ifdef __i386__
        DEVSHELL_CMD_ASSERT(syscall(SYS_getuid16) == 0);
        DEVSHELL_CMD_ASSERT(syscall(SYS_getgid16) == 0);
        DEVSHELL_CMD_ASSERT(syscall(SYS_geteuid16) == 0);
        DEVSHELL_CMD_ASSERT(syscall(SYS_getegid16) == 0);
    #endif

    return 0;
}

int cmd_exit_cb(int argc, char **argv)
{
    int wstatus;
    int child_pid;
    long before_cb;
    long after_cb;
    int rc;

    rc = sysenter_call3(TILCK_CMD_SYSCALL,
                        TILCK_CMD_GET_VAR_LONG,
                        "test_on_exit_cb_counter",
                        &before_cb);

    if (rc == -ENOENT) {
        printf(PFX "[SKIP] No kernel symbols\n");
        return 0;
    }

    DEVSHELL_CMD_ASSERT(before_cb == 3);
    child_pid = fork();

    if (child_pid < 0) {
        fprintf(stderr, "%s\n", "fork() failed");
        return 1;
    }

    if (!child_pid) {

        int ret = sysenter_call2(TILCK_CMD_SYSCALL,
                                 TILCK_CMD_CALL_FUNC_0,
                                 "register_test_on_exit_callback");

        exit(ret == -ENOENT ? 99 : ret);
    }

    waitpid(child_pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(WEXITSTATUS(wstatus) == 0);

    sysenter_call3(TILCK_CMD_SYSCALL,
                   TILCK_CMD_GET_VAR_LONG,
                   "test_on_exit_cb_counter",
                   &after_cb);

    sysenter_call2(TILCK_CMD_SYSCALL,
                   TILCK_CMD_CALL_FUNC_0,
                   "unregister_test_on_exit_callback");

    DEVSHELL_CMD_ASSERT(after_cb == before_cb + 1);
    return 0;
}

static bool
comes_after(struct timeval t2,
            struct timeval t1)
{
    // t1 must come before t2
    return t2.tv_sec > t1.tv_sec ||
           (t2.tv_sec == t1.tv_sec &&
            t2.tv_usec > t1.tv_usec);
}

static void busy_wait(void)
{
    // Arbitrary amount of work
    for (int i = 0; i < 10000; i++)
        asmVolatile("nop"); // Don't let the compiler optimize this loop
}

static void busy_wait_kernel(void)
{
    int rc = syscall(TILCK_CMD_SYSCALL, TILCK_CMD_BUSY_WAIT, 10000);
    DEVSHELL_CMD_ASSERT(!rc); /* TILCK_CMD_BUSY_WAIT must never fail */
}

int cmd_getrusage(int argc, char **argv)
{
    int rc, n, max;
    int bad_who;
    void *bad_ptr;
    struct rusage buf_0;
    struct rusage buf_1;

    // Try RUSAGE_SELF
    rc = getrusage(RUSAGE_SELF, &buf_0);
    DEVSHELL_CMD_ASSERT(rc == 0);

    // Check that the reported times increase as expected.
    // Do some work in both user and kernel space and then
    // check that the reported time increased relative to
    // the first call to "getrusage". If the busy wait didn't
    // trigger an increment, try again. The test fails on
    // timeout or the number of attempts reaches a given
    // threshold.
    {
        max = 50000;

        busy_wait();
        busy_wait_kernel();

        rc = getrusage(RUSAGE_SELF, &buf_1);
        DEVSHELL_CMD_ASSERT(rc == 0);

        // Note that user and system time are increased
        // indipendantly to do the least amount of busy
        // wait.

        for (n = 0; !comes_after(buf_1.ru_utime, buf_0.ru_utime); n++) {

            busy_wait();

            rc = getrusage(RUSAGE_SELF, &buf_1);
            DEVSHELL_CMD_ASSERT(rc == 0);
            DEVSHELL_CMD_ASSERT(n < max);
        }

        for (n = 0; !comes_after(buf_1.ru_stime, buf_0.ru_stime); n++) {

            busy_wait_kernel();

            rc = getrusage(RUSAGE_SELF, &buf_1);
            DEVSHELL_CMD_ASSERT(rc == 0);
            DEVSHELL_CMD_ASSERT(n < max);
        }
    }

    // Try RUSAGE_THREAD
    rc = getrusage(RUSAGE_THREAD, &buf_1);
    DEVSHELL_CMD_ASSERT(rc == 0);

    // Now check that RUSAGE_CHILDREN doesn't work.
    // At the moment it's not implemented so for it to work
    // there bust be a bug!
    rc = getrusage(RUSAGE_CHILDREN, &buf_0);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EINVAL);

    // Check failure when the "who" argument is invalid.
    bad_who = 1000;
    rc = getrusage(bad_who, &buf_0);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EINVAL);

    // Check failure when the provided buffer pointer
    // doesn't refer to an accessible page
    bad_ptr = NULL;
    rc = getrusage(RUSAGE_SELF, bad_ptr);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EFAULT);

    printf("OK\n");
    return 0;
}

/*
 * The CPU time in user mode and the one in the kernel, as times() gives them,
 * are two parts of the time that has passed: none of it counts twice. To see
 * that, spend some ticks in the kernel.
 */
int cmd_times(int argc, char **argv)
{
    static char buf[64 * 1024];
    const int fd = open("/dev/zero", O_RDONLY);
    struct tms t0, t1;
    long start, elapsed, utime, stime;

    DEVSHELL_CMD_ASSERT(fd >= 0);
    start = times(&t0);

    do {

        DEVSHELL_CMD_ASSERT(read(fd, buf, sizeof(buf)) == sizeof(buf));

        elapsed = times(&t1) - start;
        utime = t1.tms_utime - t0.tms_utime;
        stime = t1.tms_stime - t0.tms_stime;

    } while (stime < 10);

    close(fd);
    printf("elapsed: %ld, user: %ld, system: %ld\n", elapsed, utime, stime);

    /* Each of the three can be wrong by one tick */
    DEVSHELL_CMD_ASSERT(utime + stime <= elapsed + 3);
    return 0;
}

/*
 * clock_getres() with 64-bit times. On a 32-bit system, the C library might
 * use for its own clock_getres() the older system call, with 32-bit ones.
 */
static int clock_getres64(clockid_t clk, struct timespec *res)
{
#ifdef SYS_clock_getres_time64
    return syscall(SYS_clock_getres_time64, clk, res);
#else
    return syscall(SYS_clock_getres, clk, res);
#endif
}

/*
 * clock_getres() with no place for the result, with both the system calls: it
 * just tells if the clock exists. Returns 0 or the error.
 */
static int clock_getres_null(clockid_t clk)
{
    int err = clock_getres64(clk, NULL) ? errno : 0;

#ifdef SYS_clock_getres_time32
    const int err32 = syscall(SYS_clock_getres_time32, clk, NULL) ? errno : 0;

    DEVSHELL_CMD_ASSERT(err32 == err);
#endif

    return err;
}

/*
 * The resolution of a clock: more than zero and less than a second, and the
 * same with the two system calls. On Linux, it's 1 ns, or a tick of the timer
 * for the coarse clocks. A NULL result pointer is fine, if the clock exists.
 */
int cmd_clock_getres(int argc, char **argv)
{
    static const struct {
        const char *name;
        clockid_t clk;
    } clocks[] = {
        { "realtime",         CLOCK_REALTIME           },
        { "realtime_coarse",  CLOCK_REALTIME_COARSE    },
        { "monotonic",        CLOCK_MONOTONIC          },
        { "monotonic_coarse", CLOCK_MONOTONIC_COARSE   },
        { "monotonic_raw",    CLOCK_MONOTONIC_RAW      },
        { "process_cputime",  CLOCK_PROCESS_CPUTIME_ID },
        { "thread_cputime",   CLOCK_THREAD_CPUTIME_ID  },
    };

    struct timespec r1, r2;
    bool failed = false;
    int rc, err;

    for (int i = 0; i < ARRAY_SIZE(clocks); i++) {

        rc = clock_getres(clocks[i].clk, &r1);
        DEVSHELL_CMD_ASSERT(rc == 0);
        rc = clock_getres64(clocks[i].clk, &r2);
        DEVSHELL_CMD_ASSERT(rc == 0);

        err = clock_getres_null(clocks[i].clk);

        printf("    %-16s: %lld.%09ld, %lld.%09ld, NULL: %d\n", clocks[i].name,
               (long long)r1.tv_sec, (long)r1.tv_nsec,
               (long long)r2.tv_sec, (long)r2.tv_nsec, err);

        if (r1.tv_sec || r2.tv_sec || !r1.tv_nsec || r1.tv_nsec != r2.tv_nsec)
            failed = true;

        if (err)
            failed = true;
    }

    err = clock_getres_null(100);
    printf("    %-16s: NULL: %d, expected: %d\n", "no such clock", err, EINVAL);

    return failed || err != EINVAL;
}

/*
 * Not a test: it calls a function of the kernel, with no arguments, in the task
 * of this program. For the serial tests that need a panic of a user program.
 */
int cmd_call_kfunc(int argc, char **argv)
{
    if (argc != 1) {
        fprintf(stderr, "Expected the name of a function\n");
        return 1;
    }

    if (syscall(TILCK_CMD_SYSCALL, TILCK_CMD_CALL_FUNC_0, argv[0])) {
        perror(argv[0]);
        return 1;
    }

    return 0;
}
