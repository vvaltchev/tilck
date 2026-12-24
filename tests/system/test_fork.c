/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <errno.h>
#include <stdlib.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/mman.h>

#include "devshell.h"
#include "sysenter.h"

static int sysenter_fork(void)
{
#if defined(__i386__) || defined(__x86_64__)
    return sysenter_call0(SYS_fork /* fork */);
#elif defined(__riscv)
    return fork();
#endif
}

static int fork_test(int (*fork_func)(void))
{
    unsigned n = 1;
    int FORK_TEST_ITERS_hits_count = 0;
    bool inchild = false;
    bool exit_on_next_FORK_TEST_ITERS_hit = false;

    printf("Running infinite loop..\n");

    while (true) {

        if (!(n % FORK_TEST_ITERS)) {

            printf("[PID: %i] FORK_TEST_ITERS hit!\n", getpid());

            if (exit_on_next_FORK_TEST_ITERS_hit) {
                break;
            }

            FORK_TEST_ITERS_hits_count++;

            if (FORK_TEST_ITERS_hits_count == 1) {

                int pid;

                printf("forking..\n");

                pid = fork_func();

                printf("Fork returned %i\n", pid);

                if (pid == 0) {
                    printf("############## I'm the child!\n");
                    inchild = true;
                } else {
                    int wstatus = 0;
                    int p;

                    printf("############## I'm the parent, child's pid = %i\n",
                           pid);
                    printf(STR_PARENT "waiting the child to exit...\n");
                    p = waitpid(pid, &wstatus, 0);
                    printf(STR_PARENT "child (pid: %i) exited with "
                           "status: %i!\n", p, WEXITSTATUS(wstatus));
                    exit_on_next_FORK_TEST_ITERS_hit = true;
                }

            }

            if (FORK_TEST_ITERS_hits_count == 2 && inchild) {
                printf("child: 2 iter hits, exit!\n");
                exit(123); // exit from the child
            }
        }

        n++;
    }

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
