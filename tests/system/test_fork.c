/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <errno.h>
#include <stdlib.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/mman.h>

#include "devshell.h"
#include "sysenter.h"
#include "test_common.h"

/*
 * How long each step of fork_test() uses the CPU. It's a time, and not a number
 * of iterations: in an emulator, the same loop can be 10 times slower only
 * because the linker moved it across the boundary of two pages.
 *
 * In each step, the process has to be interrupted and preempted many times. In
 * the default configuration, 400 ms are 100 ticks of the timer and, for a
 * process that has no competitors, 5 time slices: see KRN_TIMER_HZ and
 * KRN_SCHED_LATENCY_TICKS. With KRN_MINIMAL_TIME_SLICE, a time slice ends at
 * each tick. All of this is true also on a slow machine because, in Tilck, it's
 * the interrupt of the timer that moves the clock.
 */
#define FORK_TEST_CPU_MS              400
#define FORK_TEST_EXIT_CODE           123

static const char fork2_file[] = "/tmp/fork2_file";

static int fork_get_ms(void)
{
    struct timespec tp;
    int rc = clock_gettime(CLOCK_MONOTONIC, &tp);

    DEVSHELL_CMD_ASSERT(rc == 0);
    return (int)(tp.tv_sec * 1000 + tp.tv_nsec / 1000000);
}

static int sysenter_fork(void)
{
#if defined(__i386__) || defined(__x86_64__)
    return sysenter_call0(SYS_fork /* fork */);
#elif defined(__riscv)
    return fork();
#endif
}

/* Use the CPU in user mode: reading the clock takes almost none of the time */
static void fork_test_use_cpu(void)
{
    const int start = fork_get_ms();

    do {
        for (volatile int i = 0; i < 100 * 1000; i++) { }
    } while (fork_get_ms() - start < FORK_TEST_CPU_MS);
}

/*
 * A process uses the CPU, calls fork() and waits for its child, that uses the
 * CPU too before it exits. Then it's the turn of the parent again.
 */
static int fork_test(int (*fork_func)(void))
{
    int pid, rc, wstatus;

    printf(STR_PARENT "Use the CPU, and then call fork()\n");
    fork_test_use_cpu();

    pid = fork_func();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        printf(STR_CHILD "Use the CPU, and then exit\n");
        fork_test_use_cpu();
        exit(FORK_TEST_EXIT_CODE);
    }

    printf(STR_PARENT "Wait for the child, with pid %d\n", pid);
    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    print_waitpid_change(pid, wstatus);

    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus));
    DEVSHELL_CMD_ASSERT(WEXITSTATUS(wstatus) == FORK_TEST_EXIT_CODE);

    printf(STR_PARENT "Use the CPU again\n");
    fork_test_use_cpu();
    return 0;
}

int cmd_fork0(int argc, char **argv)
{
    return fork_test(&fork);
}

static int do_fork_perf(int (*fork_func)(void))
{
    int rc, wstatus, child_pid;
    ull_t start, duration;
    const int iters = 150000;

    start = RDTSC();

    for (int i = 0; i < iters; i++) {

        child_pid = fork_func();

        if (child_pid < 0) {
            perror("fork() failed");
            return 1;
        }

        if (!child_pid)
            exit(0); // exit from the child

        rc = waitpid(child_pid, &wstatus, 0);

        if (rc < 0) {
            perror("waitpid() failed");
            return 1;
        }

        if (rc != child_pid) {
            printf("waitpid() returned %d [expected: %d]\n", rc, child_pid);
            return 1;
        }
    }

    duration = RDTSC() - start;
    printf("duration: %llu\n", duration/iters);
    return 0;
}

int cmd_fork_se(int argc, char **argv)
{
    return fork_test(&sysenter_fork);
}

int cmd_fork_perf(int argc, char **argv)
{
    return do_fork_perf(&fork);
}

int cmd_vfork_perf(int argc, char **argv)
{
    return do_fork_perf(&vfork);
}

int cmd_execve0(int argc, char **argv)
{
    int rc, pid, wstatus;
    char buf[32];
    const char *devshell_path = get_devshell_path();

    if (argc >= 2 && !strcmp(argv[0], "--test1")) {

        printf("[execve child] Trying to access mapped mem before fork\n");
        const ulong val = strtoul(argv[1], NULL, 16);
        void *const ptr = (void *)val;
        strcpy(ptr, "hello world\n");
        printf("[execve child] Something's wrong: I succeeded!\n");
        return 0;
    }

    printf(STR_PARENT "Calling fork()...\n");
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        printf(STR_CHILD "alloc 1 MB with mmap()\n");

        void *const res = mmap(NULL,
                               1 * MB,
                               PROT_READ | PROT_WRITE,
                               MAP_ANONYMOUS | MAP_PRIVATE,
                               -1,
                               0);

        DEVSHELL_CMD_ASSERT(res != (void *)-1);
        strcpy(res, "I can write here, for sure!");

        sprintf(buf, "%p", res);
        printf(STR_CHILD "call execve(devshell)\n");
        execl(devshell_path, "devshell", "-c", "execve0", "--test1", buf, NULL);
        perror("execl");
        exit(123);
    }

    printf(STR_PARENT "Wait for child, expecting it killed by SIGSEGV\n");

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    print_waitpid_change(pid, wstatus);

    DEVSHELL_CMD_ASSERT(WIFSIGNALED(wstatus));
    DEVSHELL_CMD_ASSERT(WTERMSIG(wstatus) == SIGSEGV);
    return 0;
}

int cmd_fork1(int argc, char **argv)
{
    int rc, pid, wstatus;
    void *mmap_addr;

    printf(STR_CHILD "alloc 1 MB with mmap()\n");

    mmap_addr = mmap(NULL,
                     1 * MB,
                     PROT_READ | PROT_WRITE,
                     MAP_ANONYMOUS | MAP_PRIVATE,
                     -1,
                     0);

    DEVSHELL_CMD_ASSERT(mmap_addr != (void *)-1);

    strcpy(mmap_addr, "hello from parent");
    printf(STR_PARENT "Calling fork()...\n");

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        printf(STR_CHILD "hello from the child\n");
        printf(STR_CHILD "mmap_addr: '%s'\n", (char *)mmap_addr);
        printf(STR_CHILD "Calling munmap()..\n");

        if ((rc = munmap(mmap_addr, 1 * MB))) {
            perror("munmap failed in the child");
            exit(1);
        }

        printf(STR_CHILD "clean exit\n");
        exit(0);
    }

    printf(STR_PARENT "Wait for the child\n");
    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    print_waitpid_change(pid, wstatus);

    DEVSHELL_CMD_ASSERT(!WIFSIGNALED(wstatus));
    DEVSHELL_CMD_ASSERT(WEXITSTATUS(wstatus) == 0);

    if ((rc = munmap(mmap_addr, 1 * MB)))
        perror("munmap failed in the parent");

    printf(STR_PARENT "clean exit\n");
    return 0;
}

/*
 * A fork() or a vfork() with no memory for the kernel stack of the child: its
 * page directory is there already. Returns false if there's no way to make the
 * allocations of the kernel fail, as in a release build.
 */
static bool fork2_fail(bool use_vfork)
{
    int pid, rc;

    if (!DEBUG_CHECKS)
        return false;

    rc = sysenter_call2(TILCK_CMD_SYSCALL,
                        TILCK_CMD_CALL_FUNC_0,
                        "test_fail_next_kernel_stack");
    if (rc)
        return false;

    if (!(pid = use_vfork ? vfork() : fork()))
        _exit(0);

    DEVSHELL_CMD_ASSERT(pid < 0 && errno == ENOMEM);
    return true;
}

static int fork2_open(const char *path)
{
    const int fd = open(path, O_RDWR);
    DEVSHELL_CMD_ASSERT(fd > 0);
    return fd;
}

static void fork2_write_byte(char *map, int fd, off_t off, char c)
{
    char got;
    int rc;

    *(volatile char *)(map + off) = c;
    rc = pread(fd, &got, 1, off);
    DEVSHELL_CMD_ASSERT(rc == 1 && got == c);
}

/*
 * The parent of a process that failed to be created still has its mapping of
 * a file of two holes, and it can close a file and do a fork().
 */
static void fork2_child(void *use_vfork)
{
    const size_t pg = getpagesize();
    int fd, other_fd, rc, pid, wstatus;
    char *map;

    fd = fork2_open(fork2_file);
    map = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);
    other_fd = fork2_open("/dev/null");

    fork2_fail(use_vfork != NULL);
    fork2_write_byte(map, fd, 0, 'p');

    rc = close(other_fd);
    DEVSHELL_CMD_ASSERT(rc == 0);
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        fork2_write_byte(map, fd, pg, 'q');
        exit(0);
    }

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);

    /* Exit with the mapping in place: that must find its handle too */
}

/*
 * How much memory the allocator of the kernel has given. Returns false if there
 * is no way to know that: on Linux, for example.
 */
bool get_kernel_used_mem(long *val)
{
    if (!running_on_tilck())
        return false;

    sysenter_call2(TILCK_CMD_SYSCALL,
                   TILCK_CMD_CALL_FUNC_0,
                   "update_test_kmalloc_used_mem");

    return !sysenter_call3(TILCK_CMD_SYSCALL,
                           TILCK_CMD_GET_VAR_LONG,
                           "test_kmalloc_used_mem",
                           val);
}

/*
 * Runs `func` in a child, which has to end with status 0, and checks that then
 * the kernel has no more memory in use than before, to the exact byte.
 *
 * All of that twice, as the first time doesn't count: this process writes to
 * some pages that it shares with its parent, and it gets a copy of them.
 */
void check_mem_given_back(void (*func)(void *))
{
    long before = 0, after = 0;
    int rc;

    for (int i = 0; i < 2; i++) {

        get_kernel_used_mem(&before);
        rc = test_sig(func, NULL, 0, 0, 0);
        DEVSHELL_CMD_ASSERT(rc == 0);

        if (get_kernel_used_mem(&after))
            printf("Memory still in use: %ld bytes\n", after - before);
    }

    DEVSHELL_CMD_ASSERT(after <= before);
}

/*
 * What a failed fork() allocated is freed. The kernel can allocate something
 * else meanwhile: less than a page for each failure is not the page directory
 * of a process, nor its kernel stack.
 */
static void fork2_check_mem(bool use_vfork)
{
    const int iters = 20;
    long before, after;

    fork2_fail(use_vfork);

    if (get_kernel_used_mem(&before)) {

        for (int i = 0; i < iters; i++)
            fork2_fail(use_vfork);

        get_kernel_used_mem(&after);
        printf("Memory used by %d failures: %ld\n", iters, after - before);
        DEVSHELL_CMD_ASSERT(after - before < iters * getpagesize());

    } else {

        printf("No kernel symbols: the memory in use is not checked\n");
    }
}

/*
 * A fork() or a vfork() that fails for lack of memory leaves the parent as it
 * was, and no memory in use. With the argument "fail", just does it (see
 * execve1).
 */
int cmd_fork2(int argc, char **argv)
{
    int fd, rc;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    if (!fork2_fail(false)) {
        printf("The kernel's allocations cannot fail here: test skipped\n");
        return 0;
    }

    if (argc > 0 && !strcmp(argv[0], "fail")) {
        fork2_fail(true);
        return 0;
    }

    for (int use_vfork = 0; use_vfork < 2; use_vfork++) {

        printf("%s\n", use_vfork ? "vfork()" : "fork()");
        fd = open(fork2_file, O_CREAT | O_EXCL | O_RDWR, 0644);
        DEVSHELL_CMD_ASSERT(fd > 0);
        rc = ftruncate(fd, 2 * getpagesize());
        DEVSHELL_CMD_ASSERT(rc == 0);

        rc = test_sig(fork2_child, use_vfork ? &fd : NULL, 0, 0, 0);
        DEVSHELL_CMD_ASSERT(rc == 0);
        fork2_check_mem(use_vfork);

        close(fd);
        rc = unlink(fork2_file);
        DEVSHELL_CMD_ASSERT(rc == 0);
    }

    return 0;
}

int cmd_vfork0(int argc, char **argv)
{
    static const char child_hello[] = "Hello from the child!!";
    static const char parent_hello[] = "Hello from the parent!!";

    int rc, pid, wstatus;
    int failed = 0;
    volatile int stack_var = 0;       /* changed by child: must be volatile */
    void *volatile mmap_addr = NULL;  /* changed by child: must be volatile */

    printf(STR_PARENT "Call vfork()..\n");
    pid = vfork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        printf(STR_CHILD "In vfork-ed child..\n");
        printf(STR_CHILD "mmap(1 MB)...\n");

        mmap_addr = mmap(NULL,
                         1 * MB,
                         PROT_READ | PROT_WRITE,
                         MAP_ANONYMOUS | MAP_PRIVATE,
                         -1,
                         0);

        printf(STR_CHILD "mmap_addr: %p\n", mmap_addr);
        DEVSHELL_CMD_ASSERT(mmap_addr != (void *)-1);
        forced_memcpy(mmap_addr, child_hello, sizeof(child_hello));

        printf(STR_CHILD "Sleep a little\n");
        usleep(70 * 1000);

        printf(STR_CHILD "Setting stack_var\n");
        stack_var = 12345;

        printf(STR_CHILD "Call _exit(0)\n");
        _exit(0);
    }

    if (stack_var != 12345) {
        printf(STR_PARENT "ERROR: stack_var not set by vforked-child!\n");
        failed = 1;
    }

    printf(STR_PARENT "Read from mmap_addr:\n");
    printf(STR_PARENT "'%s'\n", (char *)mmap_addr);

    printf(STR_PARENT "Write to mmap_addr...\n");
    forced_memcpy(mmap_addr, parent_hello, sizeof(parent_hello));

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    print_waitpid_change(pid, wstatus);
    return failed;
}

/* The pipes used by the processes of vfork1, one byte per event */
static struct {
    int blocked[2];      /* child -> test: the parent is blocked in vfork() */
    int exit_now[2];     /* test -> child */
    int unblocked[2];    /* parent -> test: vfork() returned */
} v1;

/*
 * Create a process blocked in vfork(). It goes on, and exits with 7, when its
 * child gets a byte from the `exit_now` pipe.
 */
static int vfork1_create_blocked_parent(void)
{
    char c = 0;
    int pid, child;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        child = vfork();

        if (!child) {
            write(v1.blocked[1], &c, 1);
            read(v1.exit_now[0], &c, 1);
            _exit(0);
        }

        write(v1.unblocked[1], &c, 1);
        waitpid(child, NULL, 0);
        _exit(7);
    }

    DEVSHELL_CMD_ASSERT(read(v1.blocked[0], &c, 1) == 1);
    return pid;
}

static void vfork1_unblock_parent(void)
{
    char c = 0;
    DEVSHELL_CMD_ASSERT(write(v1.exit_now[1], &c, 1) == 1);
}

static bool vfork1_did_parent_go_on(void)
{
    char c;
    return read(v1.unblocked[0], &c, 1) == 1; /* non-blocking */
}

static void vfork1_wait_exit(int pid)
{
    int rc, wstatus;

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 7);
    DEVSHELL_CMD_ASSERT(vfork1_did_parent_go_on());
}

/*
 * A process blocked in vfork() is not a stopped one, for waitpid(). A stop
 * signal sent to it stops it: it does not go on after its child exits.
 */
int cmd_vfork1(int argc, char **argv)
{
    int rc, pid, wstatus;

    DEVSHELL_CMD_ASSERT(pipe(v1.blocked) == 0);
    DEVSHELL_CMD_ASSERT(pipe(v1.exit_now) == 0);
    DEVSHELL_CMD_ASSERT(pipe(v1.unblocked) == 0);
    DEVSHELL_CMD_ASSERT(fcntl(v1.unblocked[0], F_SETFL, O_NONBLOCK) == 0);

    printf(STR_PARENT "waitpid() on a process blocked in vfork()\n");
    pid = vfork1_create_blocked_parent();
    rc = waitpid(pid, &wstatus, WUNTRACED | WCONTINUED | WNOHANG);
    DEVSHELL_CMD_ASSERT(rc == 0);
    vfork1_unblock_parent();
    vfork1_wait_exit(pid);

    printf(STR_PARENT "Stop it, and then continue it\n");
    pid = vfork1_create_blocked_parent();
    DEVSHELL_CMD_ASSERT(kill(pid, SIGSTOP) == 0);
    vfork1_unblock_parent();
    rc = waitpid(pid, &wstatus, WUNTRACED);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFSTOPPED(wstatus) && WSTOPSIG(wstatus) == SIGSTOP);
    usleep(50 * 1000);
    DEVSHELL_CMD_ASSERT(!vfork1_did_parent_go_on());
    DEVSHELL_CMD_ASSERT(kill(pid, SIGCONT) == 0);
    vfork1_wait_exit(pid);

    printf(STR_PARENT "Stop it and continue it while it's blocked\n");
    pid = vfork1_create_blocked_parent();
    DEVSHELL_CMD_ASSERT(kill(pid, SIGSTOP) == 0);
    DEVSHELL_CMD_ASSERT(kill(pid, SIGCONT) == 0);
    vfork1_unblock_parent();
    vfork1_wait_exit(pid);

    printf(STR_PARENT "Stop it, and then kill it\n");
    pid = vfork1_create_blocked_parent();
    DEVSHELL_CMD_ASSERT(kill(pid, SIGSTOP) == 0);
    DEVSHELL_CMD_ASSERT(kill(pid, SIGKILL) == 0);
    vfork1_unblock_parent();
    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFSIGNALED(wstatus) && WTERMSIG(wstatus) == SIGKILL);

    for (int i = 0; i < 2; i++) {
        close(v1.blocked[i]);
        close(v1.exit_now[i]);
        close(v1.unblocked[i]);
    }

    return 0;
}

static void vfork2_handler(int sig)
{
    /* do nothing: the signal is here just to end the nanosleep() */
}

/*
 * A signal ends a nanosleep(), and then the process calls vfork(): it waits for
 * the end of its child, also if the time of the nanosleep() passes meanwhile.
 */
int cmd_vfork2(int argc, char **argv)
{
    const struct timespec sleep_time = { .tv_nsec = 300 * 1000 * 1000 };
    const int parent_pid = getpid();
    int rc, pid, start, elapsed, wstatus;

    signal(SIGUSR1, &vfork2_handler);
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        usleep(100 * 1000);
        kill(parent_pid, SIGUSR1);
        _exit(0);
    }

    rc = nanosleep(&sleep_time, NULL);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EINTR);
    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid && wstatus == 0);
    signal(SIGUSR1, SIG_DFL);

    start = fork_get_ms();
    pid = vfork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        usleep(400 * 1000);
        _exit(0);
    }

    elapsed = fork_get_ms() - start;
    printf(STR_PARENT "vfork() returned after %d ms\n", elapsed);
    DEVSHELL_CMD_ASSERT(elapsed >= 380);

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid && wstatus == 0);
    return 0;
}

/*
 * vfork_fork: a vforked process calls fork(). `mem` is private memory, in two
 * page tables: the process shares it with its parent, and its child has a copy.
 */
#define VFORK_FORK_SIZE          (8 * MB)

static bool vfork_fork_check(const volatile char *mem, char first, char last)
{
    return mem[0] == first && mem[VFORK_FORK_SIZE - 1] == last;
}

static void vfork_fork_family(void *unused)
{
    volatile char *mem;
    int rc, pid, wstatus;
    bool ok;

    mem = mmap(NULL,
               VFORK_FORK_SIZE,
               PROT_READ | PROT_WRITE,
               MAP_ANONYMOUS | MAP_PRIVATE,
               -1,
               0);
    DEVSHELL_CMD_ASSERT(mem != MAP_FAILED);
    mem[0] = mem[VFORK_FORK_SIZE - 1] = 'p';
    pid = vfork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        mem[0] = 'v';

        if (!(pid = fork())) {
            ok = vfork_fork_check(mem, 'v', 'p');
            mem[0] = mem[VFORK_FORK_SIZE - 1] = 'f';
            _exit(!ok || !vfork_fork_check(mem, 'f', 'f'));
        }

        ok = pid > 0 && waitpid(pid, &wstatus, 0) == pid && !wstatus;
        ok = ok && vfork_fork_check(mem, 'v', 'p');
        mem[VFORK_FORK_SIZE - 1] = 'w';
        _exit(!ok);
    }

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid && wstatus == 0);
    DEVSHELL_CMD_ASSERT(vfork_fork_check(mem, 'v', 'w'));
}

/*
 * The child of a vforked process is as any other: it has its own memory, and
 * nobody else is in there. So, all of that goes away with it.
 */
int cmd_vfork_fork(int argc, char **argv)
{
    check_mem_given_back(&vfork_fork_family);
    return 0;
}
