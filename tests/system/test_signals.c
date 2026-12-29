/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <errno.h>
#include <stdlib.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sched.h>
#include <time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/mman.h>

#include "devshell.h"

/* cause a general fault protection */
static void child_generate_gpf(void *unused)
{
#if defined(__i386__) || defined(__x86_64__)

    asmVolatile("hlt");

#elif defined(__riscv)
/*
 * The GPF type exception does not exist in riscv, and if executing a
 * privileged instruction in user space then it generates an illegal
 * instruction exception.
 * Here we access the zero address to generate a page exception.
 */
    asmVolatile("lw zero, (zero)" : : : "memory");
#endif
}

/* cause non-CoW page fault */
static void child_generate_non_cow_page_fault(void *unused)
{
    /* A stack variable to read from */
    int val = 25;

    /* A volatile pointer to use as a destination address */
    void *volatile invalid_addr = (void *)0xabc;

    /* A memcpy() call that will trigger a non-CoW page fault */
    memcpy(invalid_addr, &val, sizeof(val));
}

static void child_generate_sigill(void *unused)
{
    execute_illegal_instruction();
}

static void child_generate_sigfpe(void *unused)
{
    volatile int zero_val = 0;
    volatile int val = 35 / zero_val;

    printf("FAIL: expected SIGFPE, got val: %d\n", val);
    exit(1);
}

static void child_generate_sigabrt(void *unused)
{
    abort();
}

static void child_generate_and_ignore_sigint(void *unused)
{
    signal(SIGINT, SIG_IGN); /* ignore SIGINT */
    raise(SIGINT);           /* expect nothing to happen */
    exit(0);
}

struct generic_child_ctx {

    int sig;
    void *handler;
    int masked_sig1;
    int masked_sig2;
    void (*main_action_cb)(struct generic_child_ctx *);
    void (*after_unmask_cb)(void);
};

static void gc_action_pause(struct generic_child_ctx *ctx)
{
    pause();
}

static void gc_action_self_kill(struct generic_child_ctx *ctx)
{
    kill(getpid(), ctx->sig);
}

static void gc_action_gen_gpf(struct generic_child_ctx *ctx)
{
    child_generate_gpf(NULL);
}

static void gc_action_gen_page_fault(struct generic_child_ctx *ctx)
{
    child_generate_non_cow_page_fault(NULL);
}

void mask_signal(int sig)
{
    sigset_t set;
    int rc;

    sigemptyset(&set);
    sigaddset(&set, sig);

    rc = sigprocmask(SIG_BLOCK, &set, NULL);

    if (rc != 0) {
        printf("FAIL: sigprocmask() failed with %s (%d)\n",
               strerror(errno), errno);
        exit(1);
    }
}

void unmask_signal(int sig)
{
    sigset_t set;
    int rc;

    sigemptyset(&set);
    sigaddset(&set, sig);

    rc = sigprocmask(SIG_UNBLOCK, &set, NULL);

    if (rc != 0) {
        printf("FAIL: sigprocmask() failed with %s (%d)\n",
               strerror(errno), errno);
        exit(1);
    }
}

static void
generic_child_do_mask(struct generic_child_ctx *ctx, sigset_t *set)
{
    int rc;

    sigemptyset(set);

    if (ctx->masked_sig1)
        sigaddset(set, ctx->masked_sig1);

    if (ctx->masked_sig2)
        sigaddset(set, ctx->masked_sig2);

    rc = sigprocmask(SIG_BLOCK, set, NULL);

    if (rc != 0) {
        printf("FAIL[1]: sigprocmask() failed with: %s (%d)\n",
                 strerror(errno), errno);
        exit(1);
    }
}

static void
generic_child_check_pending(struct generic_child_ctx *ctx)
{
    sigset_t pending_set;
    int rc = sigpending(&pending_set);

    if (rc != 0) {
        printf("FAIL[2]: sigpending failed with: %s (%d)\n",
                 strerror(errno), errno);
        exit(1);
    }

    if (ctx->masked_sig1) {
        if (!sigismember(&pending_set, ctx->masked_sig1)) {
            printf("FAIL[3]: masked_sig1 is NOT pending\n");
            exit(1);
        }
    }

    if (ctx->masked_sig2) {
        if (!sigismember(&pending_set, ctx->masked_sig2)) {
            printf("FAIL[3]: masked_sig2 is NOT pending\n");
            exit(1);
        }
    }
}

static void
generic_child(void *arg)
{
    struct generic_child_ctx *ctx = arg;
    sigset_t set;
    int rc;

    signal(ctx->sig, ctx->handler);

    if (ctx->masked_sig1 || ctx->masked_sig2)
        generic_child_do_mask(ctx, &set);

    if (ctx->main_action_cb)
        ctx->main_action_cb(ctx);
    else
        pause();

    if (ctx->after_unmask_cb) {

        generic_child_check_pending(ctx);

        /*
         * Run the after_mask_cb callback. The purpose of this callback is to
         * alter the global state used by signal handlers in a way to allow the
         * test to distinguish the case where the signal handler has been run
         * despite being masked (bug) from the one where the signal handler has
         * been run after the signal handler is unblocked here below.
         */
        ctx->after_unmask_cb();

        rc = sigprocmask(SIG_UNBLOCK, &set, NULL);

        if (rc != 0) {
            printf("FAIL[3]: sigprocmask() failed with: %s (%d)\n",
                   strerror(errno), errno);
            exit(1);
        }
    }

    exit(0);
}

int
test_sig(void (*child_func)(void *),
         void *arg,
         int expected_sig,
         int expected_code,
         int signal_to_send)
{
    int code, term_sig;
    int child_pid;
    int wstatus;
    int rc;

    child_pid = fork();

    if (child_pid < 0) {
        printf("fork() failed\n");
        return 1;
    }

    if (!child_pid) {
        child_func(arg);
        exit(0);
    }

    if (signal_to_send) {

        printf("parent: wait 100ms...\n");
        usleep(100 * 1000);

        printf("parent: send signal %d to child\n", signal_to_send);
        kill(child_pid, signal_to_send);
    }

    rc = waitpid(-1, &wstatus, 0);

    if (rc != child_pid) {
        printf("waitpid returned %d instead of child's pid: %d\n",
               rc, child_pid);
        return 1;
    }

    code = WEXITSTATUS(wstatus);
    term_sig = WTERMSIG(wstatus);

    if (expected_sig > 0) {

        if (code != 0) {
            printf("FAIL: expected child to exit with 0, got: %d\n", code);
            return 1;
        }

        if (term_sig != expected_sig) {
            printf("FAIL: expected child exit due to signal "
                   "%d, instead got terminated by: %d\n",
                   expected_sig, term_sig);
            return 1;
        }

        printf("parent: the child exited with signal %d, as expected.\n",
               expected_sig);

    } else {

        if (term_sig != 0) {
            printf("FAIL: expected child to exit with code %d, "
                   "it got terminated with signal: %d\n",
                   expected_code, term_sig);
            return 1;
        }

        if (code != expected_code) {
            printf("FAIL: expected child exit with "
                   "code %d, got: %d\n", expected_code, code);
            return 1;
        }

        printf("parent: the child exited with code %d, as expected.\n",
               expected_code);
    }
    return 0;
}

/* Trigger SIGSEGV it with a real fault */
int cmd_sigsegv0(int argc, char **argv)
{
    return test_sig(child_generate_gpf, NULL, SIGSEGV, 0, 0);
}

/* Mask SIGSEGV and then trigger it with a real GPF */
int cmd_sigsegv1(int argc, char **argv)
{
    mask_signal(SIGSEGV);
    return test_sig(child_generate_gpf, NULL, SIGSEGV, 0, 0);
}

/* Mask SIGSEGV and then trigger it with a real page-fault */
int cmd_sigsegv2(int argc, char **argv)
{
    mask_signal(SIGSEGV);
    return test_sig(child_generate_non_cow_page_fault, NULL, SIGSEGV, 0, 0);
}

/* Mask SIGILL and then trigger it with a real fault */
int cmd_sigill(int argc, char **argv)
{
    mask_signal(SIGILL);
    return test_sig(child_generate_sigill, NULL, SIGILL, 0, 0);
}

/* Mask SIGFPE and then trigger it with a real fault */
int cmd_sigfpe(int argc, char **argv)
{
#if defined(__riscv)
    printf("Note: RISC-V do not have a SIGFPE, just skip!\n");
    return 0;
#endif

    mask_signal(SIGFPE);
    return test_sig(child_generate_sigfpe, NULL, SIGFPE, 0, 0);
}

int cmd_sigabrt(int argc, char **argv)
{
    return test_sig(child_generate_sigabrt, NULL, SIGABRT, 0, 0);
}

int cmd_sig_ignore(int argc, char **argv)
{
    return test_sig(child_generate_and_ignore_sigint, NULL, 0, 0, 0);
}

static int compare_sig_tests(int id, sigset_t *set, sigset_t *oldset)
{
    for (int i = 1; i < 32; i++) {

        if (sigismember(set, i) != sigismember(oldset, i)) {

            printf(
                "[case %d], set[%d]: %d != oldset[%d]: %d\n",
                id, i, sigismember(set, i), i, sigismember(oldset, i)
            );
            return 1;
        }
    }

    return 0;
}

int cmd_sigmask(int argc, char **argv)
{
    int rc;
    sigset_t set, oldset;

    sigemptyset(&set);

    rc = sigprocmask(SIG_SETMASK, &set, NULL);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = sigprocmask(0 /* how ignored */, NULL, &oldset);
    DEVSHELL_CMD_ASSERT(rc == 0);

    if (compare_sig_tests(0, &set, &oldset))
        return 1;

    sigemptyset(&set);
    rc = sigprocmask(SIG_SETMASK, &set, NULL);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = sigprocmask(0 /* how ignored */, NULL, &oldset);
    DEVSHELL_CMD_ASSERT(rc == 0);

    if (compare_sig_tests(1, &set, &oldset))
        return 1;

    sigemptyset(&set);
    sigaddset(&set, 5);
    sigaddset(&set, 10);
    sigaddset(&set, 12);
    sigaddset(&set, 20);

    rc = sigprocmask(SIG_BLOCK, &set, NULL);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = sigprocmask(0 /* how ignored */, NULL, &oldset);
    DEVSHELL_CMD_ASSERT(rc == 0);

    if (compare_sig_tests(2, &set, &oldset))
        return 1;

    sigemptyset(&set);
    sigaddset(&set, 12);

    rc = sigprocmask(SIG_UNBLOCK, &set, NULL);
    DEVSHELL_CMD_ASSERT(rc == 0);

    sigdelset(&oldset, 12);
    memcpy(&set, &oldset, sizeof(sigset_t));

    rc = sigprocmask(0 /* how ignored */, NULL, &oldset);
    DEVSHELL_CMD_ASSERT(rc == 0);

    if (compare_sig_tests(3, &set, &oldset))
        return 1;

    return 0;
}

static volatile bool test_got_sig[_NSIG];

void child_sig_handler(int signum)
{
    printf("child: handle signal: %d\n", signum);

    if (!is_stack_aligned_16()) {
        printf("child: stack is NOT aligned at 16-bytes boundary\n");
        exit(1);
    }

    test_got_sig[signum] = true;
    fflush(stdout);
}

static bool got_all_signals(int n)
{
    switch (n) {

        case 1:
            return test_got_sig[SIGHUP];

        case 2:
            return test_got_sig[SIGHUP] && test_got_sig[SIGINT];

        default:
            abort();
    }
}

static void test_sig_child_body(int n, bool busy_loop, int ready_fd)
{
    /*
     * Special variables FORCED to be on the stack by using "volatile" and the
     * magic DO_NOT_OPTIMIZE_AWAY(). We need them to check that the kernel
     * restored correctly the stack pointer after the signal handler run.
     */
    volatile unsigned long magic1 = 0xcafebabe;
    volatile unsigned long magic2 = 0x11223344;
    const char ready_byte = 'r';

    DO_NOT_OPTIMIZE_AWAY(magic1);
    DO_NOT_OPTIMIZE_AWAY(magic2);

    memset((void *)test_got_sig, 0, sizeof(test_got_sig));

    signal(SIGHUP, &child_sig_handler);
    signal(SIGINT, &child_sig_handler);

    write(ready_fd, &ready_byte, 1);
    close(ready_fd);

    /*
     * Wait for all expected signals to arrive. Both variants poll
     * test_got_sig (set by child_sig_handler) and BOUND the wait:
     * if the kernel ever fails to deliver an expected signal, the
     * loop terminates after a finite time and the child exits 1
     * with the "didn't run handlers" message below -- devshell's
     * run_child then reaps a clean exit and moves on. We avoid
     * pause()/sigsuspend() here precisely because they would let
     * a missed signal hang the child forever: devshell's
     * waitpid(child_pid, ..., 0) has no timeout, so any orphan
     * grandchild stuck in an indefinite wait would freeze the
     * whole runall loop until the outer Python test runner timed
     * out the VM, turning a precise "didn't run handlers" failure
     * into a vague "test timed out" one.
     *
     *   busy_loop variant -- tight userspace spin, ~hundreds of ms
     *                        of headroom. Tests signal delivery on
     *                        the IRQ/return-to-usermode path.
     *
     *   sleep variant     -- usleep loop. usleep is a syscall that
     *                        returns -EINTR when a signal handler
     *                        runs, so each delivered signal wakes
     *                        the child immediately and we re-check.
     *                        ~2 s wall-clock budget total. Tests
     *                        signal delivery on the syscall-exit
     *                        path.
     */
    if (busy_loop) {

        for (int i = 0; i < 100*1000*1000; i++) {
            if (got_all_signals(n))
                break;
        }

    } else {

        for (int i = 0; i < 2000; i++) {
            if (got_all_signals(n))
                break;
            usleep(1000);
        }
    }

    if (!got_all_signals(n)) {

        int count = 0;

        if (n >= 1) {
            count += test_got_sig[SIGHUP];

            if (n >= 2)
                count += test_got_sig[SIGINT];
        }

        if (busy_loop)
            printf("child: timeout!\n");

        printf("child: didn't run handlers for all expected signals [%d/%d]\n",
               count, n);

        fflush(stdout);
        exit(1);
    }

    if (magic1 != 0xcafebabe || magic2 != 0x11223344) {
        printf("child: magic variables got corrupted!\n");
        exit(1);
    }

    exit(0);
}

static int test_sig_n(int n, bool busy_loop, int exp_term_sig)
{
    int code, term_sig;
    int child_pid;
    int wstatus;
    int rc;
    int ready_pipe[2];
    char ready_byte;

    DEVSHELL_CMD_ASSERT(n == 1 || n == 2);

    if (pipe(ready_pipe) < 0) {
        printf("FAIL: pipe() failed: %s\n", strerror(errno));
        return 1;
    }

    child_pid = fork();

    if (!child_pid) {
        close(ready_pipe[0]);
        test_sig_child_body(n, busy_loop, ready_pipe[1]);
    }

    /* --- parent --- */

    close(ready_pipe[1]);

    /*
     * Block on the ready byte from the child. By the time read()
     * returns, the child has installed its signal handlers (and, for
     * the pause variant, blocked SIGHUP/SIGINT in preparation for
     * sigsuspend). Signals fired now can't be lost or mis-routed.
     */
    if (read(ready_pipe[0], &ready_byte, 1) != 1) {
        printf("FAIL: parent: child sync read failed\n");
        close(ready_pipe[0]);
        return 1;
    }

    close(ready_pipe[0]);

    if (exp_term_sig) {

        kill(child_pid, exp_term_sig);

    } else {

        kill(child_pid, SIGHUP);

        if (n >= 2)
            kill(child_pid, SIGINT);
    }

    rc = waitpid(child_pid, &wstatus, 0);

    if (rc != child_pid) {
        printf("waitpid returned %d instead of child's pid: %d\n",
               rc, child_pid);
        return 1;
    }

    code = WEXITSTATUS(wstatus);
    term_sig = WTERMSIG(wstatus);

    printf("parent: child exit code: %d, term_sig: %d\n", code, term_sig);

    if (exp_term_sig) {

        if (term_sig != exp_term_sig) {
            printf("FAIL: expected child to be killed by sig %d. It did not.\n",
                   exp_term_sig);
            return 1;
        }

    } else {

        if (term_sig || code != 0) {
            printf("FAIL: expected child to exit gracefully. It did not.\n");
            return 1;
        }
    }

    return 0;
}

/* Test delivery of single signal durning syscall */
int cmd_sig1(int argc, char **argv)
{
    return test_sig_n(1, false, 0);
}

/* Test delivery of two signals durning syscall */
int cmd_sig2(int argc, char **argv)
{
    return test_sig_n(2, false, 0);
}

/* Test signal delivery while user space is running */
int cmd_sig3(int argc, char **argv)
{
    return test_sig_n(1, true, 0);
}

/* Test killing signal delivery while user space is running */
int cmd_sig4(int argc, char **argv)
{
    return test_sig_n(1, true, SIGKILL);
}

static int sig_handler_call_exit_code = 42;

static void sig_handler_call_exit(int sig)
{
    exit(sig_handler_call_exit_code);
}

static void increase_call_exit_code(void)
{
    sig_handler_call_exit_code++;
}

/* Test that exit() works in signal handlers */
int cmd_sig5(int argc, char **argv)
{
    struct generic_child_ctx ctx = {
        .sig = SIGTERM,
        .handler = &sig_handler_call_exit,
        .masked_sig1 = 0,
        .masked_sig2 = 0,
        .main_action_cb = &gc_action_pause,
    };

    return test_sig(
        &generic_child,
        &ctx,
        0,
        42,
        SIGTERM
    );
}

static void sig_handler_self_kill(int sig)
{
    kill(getpid(), SIGQUIT);
}

/* Test that kill() works in signal handlers */
int cmd_sig6(int argc, char **argv)
{
    struct generic_child_ctx ctx = {
        .sig = SIGTERM,
        .handler = &sig_handler_self_kill,
        .masked_sig1 = 0,
        .masked_sig2 = 0,
        .main_action_cb = &gc_action_pause,
    };

    return test_sig(
        &generic_child,
        &ctx,
        SIGQUIT,
        0,
        SIGTERM
    );
}

/*
 * Test that with sigprocmask() a signal handler won't be executed until
 * the signal in unmasked.
 */
int cmd_sig7(int argc, char **argv)
{
    struct generic_child_ctx ctx = {
        .sig = SIGTERM,
        .handler = &sig_handler_call_exit,
        .masked_sig1 = SIGTERM,
        .masked_sig2 = 0,
        .after_unmask_cb = &increase_call_exit_code,
        .main_action_cb = &gc_action_self_kill,
    };

    return test_sig(
        &generic_child,
        &ctx,
        0,
        43,
        0
    );
}

/* Test that with sigprocmask() a terminating signal still be masked */
int cmd_sig8(int argc, char **argv)
{
    struct generic_child_ctx ctx = {
        .sig = SIGTERM,
        .handler = SIG_DFL, /* default action: terminate for SIGTERM */
        .masked_sig1 = SIGTERM,
        .masked_sig2 = 0,
        .main_action_cb = &gc_action_self_kill,
    };

    return test_sig(
        &generic_child,
        &ctx,
        0,
        0,
        0
    );
}

/* Test that with sigprocmask() a SIGSEGV signal will still be masked */
int cmd_sigsegv3(int argc, char **argv)
{
    struct generic_child_ctx ctx = {
        .sig = SIGSEGV,
        .handler = SIG_DFL, /* default action: terminate for SIGSEGV */
        .masked_sig1 = SIGSEGV,
        .masked_sig2 = 0,
        .main_action_cb = &gc_action_self_kill,
    };

    return test_sig(
        &generic_child,
        &ctx,
        0,
        0,
        0
    );
}

/* Test that with sigprocmask() we cannot mask SIGKILL */
int cmd_sig9(int argc, char **argv)
{
    struct generic_child_ctx ctx = {
        .sig = SIGKILL,
        .handler = SIG_DFL,
        .masked_sig1 = SIGKILL,
        .masked_sig2 = 0,
        .main_action_cb = &gc_action_pause,
    };

    return test_sig(
        &generic_child,
        &ctx,
        SIGKILL,
        0,
        SIGKILL
    );
}

static bool is_single_signal_pending(int sig)
{
    sigset_t set;
    int rc;

    sigemptyset(&set);
    sigaddset(&set, sig);

    rc = sigpending(&set);

    if (rc != 0) {
        printf("FAIL: sigpending() failed with %s (%d)\n",
               strerror(errno), errno);
        exit(1);
    }

    return sigismember(&set, sig);
}

static void forking_sig_handler(int sig)
{
    int code, term_sig;
    int child_pid;
    int wstatus;
    int rc;

    DEVSHELL_CMD_ASSERT(sig == SIGUSR1);
    printf("child: send SIGUSR2 to myself, knowing that it is masked\n");

    rc = kill(getpid(), SIGUSR2);
    DEVSHELL_CMD_ASSERT(rc == 0);

    if (!is_single_signal_pending(SIGUSR2)) {
        printf("FAIL: SIGUSR2 is not pending in child\n");
        exit(1);
    }

    child_pid = fork();

    if (child_pid < 0) {
        printf("FAIL: fork() in sig handler failed with %s (%d)\n",
               strerror(errno), errno);
        exit(1);
    }

    if (!child_pid) {

        /* Mask SIGUSR1 because we know that our parent will send that */
        mask_signal(SIGUSR1);
        printf("** grandchild forked from signal handler, runs **\n");

        if (is_single_signal_pending(SIGUSR2)) {
            printf("FAIL: SIGUSR2 is pending in grandchild\n");
            exit(1);
        }

        /* Make sure to wait FOR THAN ENOUGH for SIGUSR1 to come */
        usleep(100 * 1000);

        /* Check that it is pending */
        if (!is_single_signal_pending(SIGUSR1)) {
            printf("FAIL: grandchild: SIGUSR1 is not pending\n");
            exit(1);
        }

        exit(42);
    }

    printf("child inside signal handler: sleep 10ms\n");
    usleep(50 * 1000);

    printf("child inside signal handler: send SIGUSR1 to grandchild\n");
    kill(child_pid, SIGUSR1);

    rc = waitpid(child_pid, &wstatus, 0);

    if (rc != child_pid) {
        printf("child inside signal handler: waitpid() returned %d instead of "
               "child's pid: %d\n", rc, child_pid);
        exit(1);
    }

    code = WEXITSTATUS(wstatus);
    term_sig = WTERMSIG(wstatus);

    printf("child inside signal handler: gradchild exit code: %d, sig: %d\n",
           code, term_sig);

    if (code != 42) {
        printf("FAIL: expected exit code == 42, got: %d\n", code);
        exit(1);
    }
}

/* Test that we can call fork() in a signal handler */
int cmd_sig10(int argc, char **argv)
{
    struct generic_child_ctx ctx = {
        .sig = SIGUSR1,
        .handler = &forking_sig_handler,
        .masked_sig1 = SIGUSR2,
        .masked_sig2 = 0,
        .main_action_cb = &gc_action_pause,
    };

    return test_sig(
        &generic_child,
        &ctx,
        0,
        0,
        SIGUSR1
    );
}


static void execve_sig_handler(int sig)
{
    int code, term_sig;
    int child_pid;
    int wstatus;
    int rc;

    DEVSHELL_CMD_ASSERT(sig == SIGUSR1);

    child_pid = fork();

    if (child_pid < 0) {
        printf("FAIL: fork() in sig handler failed with %s (%d)\n",
               strerror(errno), errno);
        exit(1);
    }

    if (!child_pid) {

        printf("grandchild: send SIGUSR2 to myself, "
               "knowing that it is masked\n");

        rc = kill(getpid(), SIGUSR2);
        DEVSHELL_CMD_ASSERT(rc == 0);

        if (!is_single_signal_pending(SIGUSR2)) {
            printf("FAIL: SIGUSR2 is not pending in grandchild\n");
            exit(1);
        }

        printf("grandchild: execute devshell, with SIGUSR2 pending\n");

        execle(get_devshell_path(), "devshell", "--blah", NULL, shell_env);

        /* We should never get here */
        printf("grandchild: execl failed with: %s (%d)\n",
               strerror(errno), errno);
        exit(1);
    }

    rc = waitpid(child_pid, &wstatus, 0);

    if (rc != child_pid) {
        printf("child inside signal handler: waitpid() returned %d instead of "
               "child's pid: %d\n", rc, child_pid);
        exit(1);
    }

    code = WEXITSTATUS(wstatus);
    term_sig = WTERMSIG(wstatus);

    printf("child inside signal handler: gradchild exit code: %d, sig: %d\n",
           code, term_sig);

    if (term_sig != SIGUSR2) {

        printf("FAIL: expected granchild to die with SIGUSR2, "
               "got instead: %d\n", term_sig);

        exit(1);
    }

    printf("child inside signal handler: "
           "the gradchild was killed by SIGUSR2, as expected\n");
}

/* Test that we can call fork() in a signal handler */
int cmd_sig11(int argc, char **argv)
{
    struct generic_child_ctx ctx = {
        .sig = SIGUSR1,
        .handler = &execve_sig_handler,
        .masked_sig1 = SIGUSR2,
        .masked_sig2 = 0,
        .main_action_cb = &gc_action_pause,
    };

    return test_sig(
        &generic_child,
        &ctx,
        0,
        0,
        SIGUSR1
    );
}

/* Test sigsuspend() */
int cmd_sig12(int argc, char **argv)
{
    sigset_t set, saved_mask;
    int rc;

    printf("sigsuspend() test: setup the initial mask\n");
    sigemptyset(&saved_mask);
    sigaddset(&saved_mask, SIGINT);
    sigaddset(&saved_mask, SIGQUIT);
    sigaddset(&saved_mask, SIGPWR);

    rc = sigprocmask(SIG_SETMASK, &saved_mask, NULL);

    if (rc) {
        printf("sigprocmask() failed with %s (%d)\n", strerror(errno), errno);
        exit(1);
    }

    printf("mask SIGUSR1 and SIGUSR2\n");
    mask_signal(SIGUSR1);
    mask_signal(SIGUSR2);
    memset((void *)test_got_sig, 0, sizeof(test_got_sig));

    signal(SIGUSR1, &child_sig_handler);
    signal(SIGUSR2, &child_sig_handler);

    printf("send both SIGUSR1 and SIGUSR2 to myself\n");
    kill(getpid(), SIGUSR1);
    kill(getpid(), SIGUSR2);

    printf("prepare the new mask which blocks everything but SIGUSR1\n");
    sigfillset(&set);
    sigdelset(&set, SIGUSR1);

    DEVSHELL_CMD_ASSERT(test_got_sig[SIGUSR1] == false);

    /* Call sigsupend and expect SIGUSR1 to be delievered */
    printf("call sigsuspend()\n");
    sigsuspend(&set);

    DEVSHELL_CMD_ASSERT(test_got_sig[SIGUSR1] == true);
    DEVSHELL_CMD_ASSERT(test_got_sig[SIGUSR2] == false);

    printf("unmask SIGUSR2\n");
    unmask_signal(SIGUSR2);
    DEVSHELL_CMD_ASSERT(test_got_sig[SIGUSR2] == true);

    unmask_signal(SIGUSR1);
    printf("retrive the original mask, expecting no change.\n");
    rc = sigprocmask(0, NULL, &set);

    if (rc) {
        printf("sigprocmask() failed with %s (%d)\n", strerror(errno), errno);
        exit(1);
    }

    for (int i = 1; i < _NSIG; i++) {

        if (sigismember(&set, i) != sigismember(&saved_mask, i)) {

            printf("FAIL: the current and saved mask differ\n");
            printf("current mask[%d]: %d\n", i, sigismember(&set, i));
            printf("saved mask[%d]:   %d\n", i, sigismember(&saved_mask, i));
        }
    }

    return 0;
}

static volatile int sig_chld_count;

static void
handle_sigchld(int sig)
{
    printf("parent: got SIGCHLD, count: %d\n", ++sig_chld_count);
}

/* Test that SIGCHLD is sent when a child changes its state */
int cmd_sig13(int argc, char **argv)
{
    int child_pid;
    int wstatus;
    int rc;

    sig_chld_count = 0;
    child_pid = fork();

    if (child_pid < 0) {
        printf("parent: fork() failed with %s (%d)\n", strerror(errno), errno);
        exit(1);
    }

    if (!child_pid) {

        printf("child: hello!\n");
        printf("child: waiting a little...\n");
        usleep(300 * 1000);
        printf("child: done\n");
        usleep(50 * 1000);
        printf("child: exit(42)\n");
        exit(42);
    }

    signal(SIGCHLD, &handle_sigchld);

    printf("parent: wait...\n");
    usleep(50 * 1000);
    printf("parent: send SIGSTOP..\n");
    kill(child_pid, SIGSTOP);
    printf("parent: wait...\n");
    usleep(50 * 1000);
    printf("parent: send SIGCONT..\n");
    kill(child_pid, SIGCONT);
    printf("parent: wait...\n");
    usleep(200 * 1000);
    printf("parent: waitpid()\n");

    do {
        rc = waitpid(child_pid, &wstatus, 0);
    } while (rc < 0 && errno == EINTR);

    DEVSHELL_CMD_ASSERT(rc == child_pid);
    DEVSHELL_CMD_ASSERT(WEXITSTATUS(wstatus) == 42);
    DEVSHELL_CMD_ASSERT(WTERMSIG(wstatus) == 0);
    DEVSHELL_CMD_ASSERT(sig_chld_count == 3);
    return 0;
}

/*
 * A child that takes short naps, one after the other, and counts them in a
 * page that it shares with the parent: the mapping of a file.
 */
struct napper {
    int pid;
    int fd;
    volatile unsigned *naps;
};

static const char napper_file[] = "/tmp/sig_napper";

static void napper_start(struct napper *n)
{
    int rc;

    n->fd = open(napper_file, O_CREAT | O_TRUNC | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(n->fd >= 0);

    rc = ftruncate(n->fd, getpagesize());
    DEVSHELL_CMD_ASSERT(rc == 0);

    n->naps = mmap(NULL,
                   getpagesize(),
                   PROT_READ | PROT_WRITE,
                   MAP_SHARED,
                   n->fd,
                   0);

    DEVSHELL_CMD_ASSERT(n->naps != MAP_FAILED);

    n->pid = fork();
    DEVSHELL_CMD_ASSERT(n->pid >= 0);

    if (!n->pid) {
        while (true) {
            usleep(1);
            (*n->naps)++;
        }
    }
}

static void napper_kill(struct napper *n)
{
    int rc;

    kill(n->pid, SIGKILL);
    rc = waitpid(n->pid, NULL, 0);
    DEVSHELL_CMD_ASSERT(rc == n->pid);

    close(n->fd);
    unlink(napper_file);
}

static u64 monotonic_time_ns(void)
{
    struct timespec tp;
    int rc = clock_gettime(CLOCK_MONOTONIC, &tp);

    DEVSHELL_CMD_ASSERT(rc == 0);
    return (u64)tp.tv_sec * 1000000000 + (u64)tp.tv_nsec;
}

/*
 * Wait for the child to take two more naps, for one second at most, and tell
 * if it did. Don't sleep: this way we go on right after the child fell asleep.
 */
static bool napper_goes_on(struct napper *n)
{
    const unsigned start = *n->naps;
    const u64 deadline = monotonic_time_ns() + 1000000000;

    while (*n->naps - start < 2) {

        if (monotonic_time_ns() > deadline)
            return false;

        sched_yield();
    }

    return true;
}

/*
 * Test that a stop signal sent while the task's sleep is ending stops it once:
 * the task must not stop again, on its own, after SIGCONT.
 *
 * The timer interrupt that wakes the child up has to land in the middle of the
 * kernel's work for SIGSTOP. Therefore, keep sending SIGSTOP until the child's
 * nap is over: that is when the clock, moved by the same interrupt, changes.
 */
int cmd_sig14(int argc, char **argv)
{
    const int rounds = 300;
    struct napper n;
    int i;

    napper_start(&n);

    for (i = 0; i < rounds && napper_goes_on(&n); i++) {

        const u64 now = monotonic_time_ns();

        do {

            for (int j = 0; j < 8; j++)
                kill(n.pid, SIGSTOP);

        } while (monotonic_time_ns() == now);

        kill(n.pid, SIGCONT);
    }

    const bool success = i == rounds && napper_goes_on(&n);

    if (!success)
        printf("FAIL: child stopped after SIGCONT, at round %d\n", i);

    napper_kill(&n);
    return !success;
}

/*
 * Test that SIGCONT, sent while the task's sleep is ending, always cancels the
 * stop signal that came during the sleep: the task must not be stopped after.
 *
 * As above, the timer interrupt has to land in the middle of the kernel's work
 * for the signal. Therefore, send the two signals all the time.
 */
int cmd_sig15(int argc, char **argv)
{
    const unsigned naps = 500;
    struct napper n;
    int wstatus, rc = 0;

    napper_start(&n);

    while (!rc && *n.naps < naps) {

        for (int i = 0; i < 16 && !rc; i++) {
            kill(n.pid, SIGSTOP);
            kill(n.pid, SIGCONT);
            rc = waitpid(n.pid, &wstatus, WUNTRACED | WNOHANG);
        }

        sched_yield(); /* let the child run, if its nap is over */
    }

    const bool success = !rc && napper_goes_on(&n);

    if (!success)
        printf("FAIL: child stopped after SIGCONT, at nap %u\n", *n.naps);

    napper_kill(&n);
    return !success;
}

static int self_stop_kill(void)
{
    return kill(getpid(), SIGSTOP);
}

static int self_stop_tkill(void)
{
    return syscall(SYS_tkill, getpid(), SIGSTOP);
}

static int self_stop_tgkill(void)
{
    return syscall(SYS_tgkill, getpid(), getpid(), SIGSTOP);
}

static int self_stop_raise(void)
{
    return raise(SIGSTOP);
}

static int self_stop_own_group(void)
{
    return kill(0, SIGSTOP);
}

static int self_stop_group(void)
{
    return kill(-getpid(), SIGSTOP);
}

static const struct {

    const char *name;
    int (*func)(void);

} self_stop_ways[] = {

    { "kill(getpid())",  &self_stop_kill      },
    { "tkill()",         &self_stop_tkill     },
    { "tgkill()",        &self_stop_tgkill    },
    { "raise()",         &self_stop_raise     },
    { "kill(0)",         &self_stop_own_group },
    { "kill(-getpid())", &self_stop_group     },
};

/* A child stops itself, the parent continues it, and the child exits */
static void test_self_stop(int (*stop_func)(void))
{
    int pid, rc, wstatus;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        setpgid(0, 0); /* a group of its own, for the signals to the group */
        _exit(stop_func() == 0 ? 42 : 1);
    }

    rc = waitpid(pid, &wstatus, WUNTRACED);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFSTOPPED(wstatus));
    DEVSHELL_CMD_ASSERT(WSTOPSIG(wstatus) == SIGSTOP);

    rc = kill(pid, SIGCONT);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus));
    DEVSHELL_CMD_ASSERT(WEXITSTATUS(wstatus) == 42);
}

/*
 * Test that a process can stop itself and go on after SIGCONT, and that the
 * kernel is still able to preempt a process after that.
 */
int cmd_sig16(int argc, char **argv)
{
    const int rounds = 20;
    struct napper n;
    unsigned start;

    for (int i = 0; i < ARRAY_SIZE(self_stop_ways); i++) {

        printf("Stop with %s\n", self_stop_ways[i].name);

        for (int j = 0; j < rounds; j++)
            test_self_stop(self_stop_ways[i].func);
    }

    napper_start(&n);
    DEVSHELL_CMD_ASSERT(napper_goes_on(&n));
    start = *n.naps;

    /* No system calls here: the child can run only if we get preempted */
    for (int i = 0; i < 100*1000*1000 && *n.naps - start < 2; i++) { }

    const bool success = *n.naps - start >= 2;

    if (!success)
        printf("FAIL: the kernel does not preempt processes any more\n");

    napper_kill(&n);
    return !success;
}

/* Written by the child of sig17: the number of each signal it handles */
static int sig17_pipe[2];

static void sig17_handler(int sig)
{
    const char c = sig;
    write(sig17_pipe[1], &c, 1);
}

/* Return the next signal handled by the child, or 0 if it handles none */
static int sig17_get_handled(int timeout_ms)
{
    struct pollfd p = { .fd = sig17_pipe[0], .events = POLLIN };
    char c = 0;

    if (poll(&p, 1, timeout_ms) == 1)
        read(sig17_pipe[0], &c, 1);

    return c;
}

/* Create a child that has a handler for SIGUSR1, and stop it */
static int
sig17_stopped_child(bool busy, void (*cont_handler)(int), bool mask_cont)
{
    int rc, pid, wstatus;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        signal(SIGUSR1, &sig17_handler);
        signal(SIGCONT, cont_handler);

        if (mask_cont)
            mask_signal(SIGCONT);

        sig17_handler(SIGUSR1); /* tell the parent that we're ready */

        while (true) {
            if (!busy)
                pause();
        }
    }

    DEVSHELL_CMD_ASSERT(sig17_get_handled(1000) == SIGUSR1);
    usleep(10 * 1000); /* let it call pause() */

    kill(pid, SIGSTOP);
    rc = waitpid(pid, &wstatus, WUNTRACED);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFSTOPPED(wstatus));
    return pid;
}

static bool sig17_has_nothing_to_report(int pid)
{
    return !waitpid(pid, NULL, WUNTRACED | WCONTINUED | WNOHANG);
}

static void sig17_continue(int pid)
{
    int rc, wstatus;

    kill(pid, SIGCONT);
    rc = waitpid(pid, &wstatus, WCONTINUED | WNOHANG);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFCONTINUED(wstatus));
}

static void sig17_expect_killed_by(int pid, int sig)
{
    int rc, wstatus;

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFSIGNALED(wstatus));
    DEVSHELL_CMD_ASSERT(WTERMSIG(wstatus) == sig);
}

static void sig17_kill(int pid)
{
    kill(pid, SIGKILL);
    sig17_expect_killed_by(pid, SIGKILL);
}

static void sig17_test_child(bool busy)
{
    int pid;

    printf("Signal with a handler\n");
    pid = sig17_stopped_child(busy, SIG_DFL, false);
    kill(pid, SIGUSR1);
    DEVSHELL_CMD_ASSERT(sig17_get_handled(50) == 0);
    DEVSHELL_CMD_ASSERT(sig17_has_nothing_to_report(pid));
    sig17_continue(pid);
    DEVSHELL_CMD_ASSERT(sig17_get_handled(1000) == SIGUSR1);
    sig17_kill(pid);

    printf("Signal that terminates the process\n");
    pid = sig17_stopped_child(busy, SIG_DFL, false);
    kill(pid, SIGTERM);
    usleep(50 * 1000);
    DEVSHELL_CMD_ASSERT(sig17_has_nothing_to_report(pid));
    kill(pid, SIGCONT);
    sig17_expect_killed_by(pid, SIGTERM);

    printf("SIGKILL\n");
    pid = sig17_stopped_child(busy, SIG_DFL, false);
    sig17_kill(pid);

    printf("SIGCONT with a handler\n");
    pid = sig17_stopped_child(busy, &sig17_handler, false);
    sig17_continue(pid);
    DEVSHELL_CMD_ASSERT(sig17_get_handled(1000) == SIGCONT);
    sig17_kill(pid);

    printf("SIGCONT ignored\n");
    pid = sig17_stopped_child(busy, SIG_IGN, false);
    sig17_continue(pid);
    kill(pid, SIGUSR1);
    DEVSHELL_CMD_ASSERT(sig17_get_handled(1000) == SIGUSR1);
    sig17_kill(pid);

    printf("SIGCONT masked\n");
    pid = sig17_stopped_child(busy, &sig17_handler, true);
    sig17_continue(pid);
    kill(pid, SIGUSR1);
    DEVSHELL_CMD_ASSERT(sig17_get_handled(1000) == SIGUSR1);
    sig17_kill(pid);
}

/*
 * Test that only SIGCONT and SIGKILL make a stopped process run again. The
 * other signals sent to it wait for SIGCONT.
 */
int cmd_sig17(int argc, char **argv)
{
    DEVSHELL_CMD_ASSERT(pipe(sig17_pipe) == 0);

    printf("*** Child stopped while sleeping\n");
    sig17_test_child(false);

    printf("*** Child stopped while running\n");
    sig17_test_child(true);

    close(sig17_pipe[0]);
    close(sig17_pipe[1]);
    return 0;
}

static const char sig18_file[] = "/tmp/sig18_file";
static const char sig18_file2[] = "/tmp/sig18_file2";
static char sig18_buf[8192];

static void sig18_write_file(size_t len)
{
    const int fd = open(sig18_file, O_CREAT | O_RDWR, 0644);

    pwrite(fd, sig18_buf, len, 0);
    close(fd);
}

static void sig18_keep_terminal_lock(void)
{
    write(1, sig18_buf, sizeof(sig18_buf));
}

static void sig18_use_terminal(void)
{
    write(1, "\r", 1);
}

static void sig18_keep_inode_lock(void)
{
    for (int i = 0; i < 100; i++)
        sig18_write_file(sizeof(sig18_buf));
}

static void sig18_use_inode(void)
{
    sig18_write_file(1);
}

static void sig18_keep_fs_lock(void)
{
    close(open(sig18_file2, O_CREAT | O_RDWR, 0644));
    unlink(sig18_file2);
}

static void sig18_use_fs(void)
{
    struct stat st;
    stat(sig18_file, &st);
}

static const struct {

    const char *name;
    void (*keep_lock)(void);
    void (*use_lock)(void);

} sig18_locks[] = {

    { "terminal",    &sig18_keep_terminal_lock, &sig18_use_terminal },
    { "inode",       &sig18_keep_inode_lock,    &sig18_use_inode    },
    { "file system", &sig18_keep_fs_lock,       &sig18_use_fs       },
};

static int sig18_start(void (*func)(void), bool loop)
{
    const int pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        do {
            func();
        } while (loop);

        _exit(0);
    }

    return pid;
}

/* Wait up to one second for the process to exit */
static bool sig18_exits(int pid)
{
    for (int i = 0; i < 100; i++) {

        if (waitpid(pid, NULL, WNOHANG) == pid)
            return true;

        usleep(10 * 1000);
    }

    return false;
}

/*
 * Test that a process stopped while it was in the kernel does not keep there a
 * lock that the other processes need.
 */
int cmd_sig18(int argc, char **argv)
{
    const int rounds = 12;
    int stopped, other;
    int failed = 0;

    memset(sig18_buf, '\r', sizeof(sig18_buf));

    for (int i = 0; i < ARRAY_SIZE(sig18_locks); i++) {

        int blocked = 0;

        for (int j = 0; j < rounds; j++) {

            stopped = sig18_start(sig18_locks[i].keep_lock, true);
            usleep((10 + j) * 1000);
            kill(stopped, SIGSTOP);

            other = sig18_start(sig18_locks[i].use_lock, false);
            blocked += !sig18_exits(other);

            kill(stopped, SIGKILL);
            kill(other, SIGKILL);
            waitpid(stopped, NULL, 0);
            waitpid(other, NULL, 0);
        }

        printf("Lock of the %s: blocked %d times of %d\n",
               sig18_locks[i].name, blocked, rounds);

        failed += blocked > 0;
    }

    unlink(sig18_file);
    unlink(sig18_file2);
    return failed > 0;
}

/* Test that we can handle SIGSEGV, triggered by GPF */
int cmd_sigsegv4(int argc, char **argv)
{
    struct generic_child_ctx ctx = {
        .sig = SIGSEGV,
        .handler = &sig_handler_call_exit,
        .masked_sig1 = 0,
        .masked_sig2 = 0,
        .main_action_cb = &gc_action_gen_gpf,
    };

    return test_sig(
        &generic_child,
        &ctx,
        0,
        42,
        0
    );
}

/* Test that we can handle SIGSEGV, triggered by page fault */
int cmd_sigsegv5(int argc, char **argv)
{
    struct generic_child_ctx ctx = {
        .sig = SIGSEGV,
        .handler = &sig_handler_call_exit,
        .masked_sig1 = 0,
        .masked_sig2 = 0,
        .main_action_cb = &gc_action_gen_page_fault,
    };

    return test_sig(
        &generic_child,
        &ctx,
        0,
        42,
        0
    );
}

/*
 * Manual test for devshell's per-test timeout + process-group SIGKILL
 * in userapps/devshell/commands.c:run_child. Not auto-enabled
 * (cmds_table.h sets enabled_in_st = false): invoking it via `-c
 * test_hang` bypasses run_child entirely and just hangs the shell,
 * which is the point -- the test verifies that run_child catches
 * the hang when it owns the wrapper fork.
 *
 * To re-verify after touching the watchdog: temporarily flip the
 * enabled_in_st field for test_hang to `true` so it lands in
 * cmd_runall's loop. The expected output sequence is
 *
 *   test_hang: parent pid=N, forking 3 children
 *   test_hang: parent pid=N entering pause()
 *   test_hang: child 0 pid=... entered
 *   test_hang: child 1 pid=... entered
 *   test_hang: child 2 pid=... entered
 *   ... children print "alive tick=K" every 500 ms ...
 *   [devshell] TIMEOUT: 'test_hang' didn't finish in 12000 ms;
 *             killing process group
 *   [devshell] [FAILED] test_hang (12001 ms)
 *
 * with NO "alive tick=" lines from any child past the TIMEOUT
 * marker and NO "SURVIVED kill!" lines at all. If you see ticks
 * after the TIMEOUT, the pgrp kill didn't reach the grandchildren
 * and run_child is broken.
 */
int cmd_test_hang(int argc, char **argv)
{
    const int kids = 3;
    int i, j, cpid;

    printf("test_hang: parent pid=%d, forking %d children\n",
           getpid(), kids);
    fflush(stdout);

    for (i = 0; i < kids; i++) {

        cpid = fork();

        if (cpid < 0) {
            perror("fork");
            exit(1);
        }

        if (!cpid) {

            /*
             * Grandchild: tick every 500 ms for 30 s. Each tick is a
             * usleep + print, so if SIGKILL reaches us mid-usleep we
             * stop printing immediately; if it doesn't, the ticks
             * keep landing in the output past the watchdog deadline.
             * The SURVIVED line at the end only fires if we complete
             * the full 30 s -- a stronger negative signal than just
             * missing ticks.
             */
            printf("test_hang: child %d pid=%d entered\n", i, getpid());
            fflush(stdout);

            for (j = 0; j < 60; j++) {
                usleep(500 * 1000);
                printf("test_hang: child %d pid=%d alive tick=%d\n",
                       i, getpid(), j);
                fflush(stdout);
            }

            printf("test_hang: child %d pid=%d SURVIVED kill!\n",
                   i, getpid());
            fflush(stdout);
            exit(0);
        }
    }

    printf("test_hang: parent pid=%d entering pause()\n", getpid());
    fflush(stdout);
    pause();
    printf("test_hang: parent SURVIVED kill!\n");
    fflush(stdout);
    return 0;
}

static int sig19_pipe[2];

/* A process that reads one byte from the pipe, and exits with its value */
static int sig19_start_reader(void)
{
    const int pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        char c = 0;

        if (read(sig19_pipe[0], &c, 1) != 1)
            _exit(0);

        _exit(c);
    }

    return pid;
}

/* A process that writes `len` bytes of value `c` in the pipe, at once */
static int sig19_start_writer(char c, size_t len)
{
    const int pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        char buf[1024];

        memset(buf, c, sizeof(buf));
        _exit(write(sig19_pipe[1], buf, len) != (ssize_t)len);
    }

    return pid;
}

/* Stops the process and waits until its parent, us, is told so */
static void sig19_stop(int pid)
{
    int wstatus = 0;
    int rc;

    usleep(50 * 1000); /* let it get to its read() or write() */
    kill(pid, SIGSTOP);

    rc = waitpid(pid, &wstatus, WUNTRACED);
    DEVSHELL_CMD_ASSERT(rc == pid && WIFSTOPPED(wstatus));
}

/* Waits up to one second for the process to exit: -1 if it does not */
static int sig19_exit_code(int pid)
{
    int wstatus;

    for (int i = 0; i < 100; i++) {

        if (waitpid(pid, &wstatus, WNOHANG) == pid)
            return WIFEXITED(wstatus) ? WEXITSTATUS(wstatus) : -2;

        usleep(10 * 1000);
    }

    return -1;
}

/* True if the pipe has something to read within `timeout_ms` */
static bool sig19_pipe_has_data(int timeout_ms)
{
    struct pollfd fds = { .fd = sig19_pipe[0], .events = POLLIN };
    return poll(&fds, 1, timeout_ms) == 1 && (fds.revents & POLLIN);
}

static int sig19_check(const char *what, int got, int expected)
{
    if (got == expected)
        return 0;

    printf("%s: %d, expected: %d\n", what, got, expected);
    return 1;
}

/*
 * A process stopped while it waits in read() on a pipe takes nothing from it:
 * what is written then goes to another reader, if there is one, and stays in
 * the pipe otherwise, for when the process is continued.
 */
int cmd_sig19(int argc, char **argv)
{
    int failed = 0;
    int stopped, other;
    int rc;

    rc = pipe(sig19_pipe);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int round = 0; round < 10; round++) {

        /* Two readers, the first one stopped: the byte is for the other */
        stopped = sig19_start_reader();
        sig19_stop(stopped);
        other = sig19_start_reader();
        usleep(50 * 1000);

        write(sig19_pipe[1], "a", 1);
        failed += sig19_check("other reader", sig19_exit_code(other), 'a');
        failed += sig19_check("stopped reader",
                              waitpid(stopped, NULL, WNOHANG), 0);

        /* The stopped one alone: the byte stays in the pipe until SIGCONT */
        write(sig19_pipe[1], "b", 1);
        failed += sig19_check("byte left in the pipe",
                              sig19_pipe_has_data(100), true);
        failed += sig19_check("stopped reader, alone",
                              waitpid(stopped, NULL, WNOHANG), 0);

        kill(stopped, SIGCONT);
        failed += sig19_check("continued reader",
                              sig19_exit_code(stopped), 'b');

        kill(other, SIGKILL);
        kill(stopped, SIGKILL);
        waitpid(other, NULL, 0);
        waitpid(stopped, NULL, 0);

        if (failed)
            break;
    }

    close(sig19_pipe[0]);
    close(sig19_pipe[1]);
    return failed > 0;
}

/* Reads `len` bytes from the pipe: returns how many of them are `c` */
static int sig20_read_count(size_t len, char c)
{
    char buf[1024];
    int count = 0;
    ssize_t rc;

    DEVSHELL_CMD_ASSERT(len <= sizeof(buf));
    rc = read(sig19_pipe[0], buf, len);
    DEVSHELL_CMD_ASSERT(rc == (ssize_t)len);

    for (size_t i = 0; i < len; i++)
        count += buf[i] == c;

    return count;
}

/* Fills the pipe with 'f': returns how many of them */
static size_t sig20_fill_pipe(void)
{
    char fill[256];
    size_t filled = 0;
    ssize_t n;
    int rc;

    memset(fill, 'f', sizeof(fill));
    rc = fcntl(sig19_pipe[1], F_SETFL, O_NONBLOCK);
    DEVSHELL_CMD_ASSERT(rc == 0);

    while ((n = write(sig19_pipe[1], fill, sizeof(fill))) > 0)
        filled += (size_t)n;

    rc = fcntl(sig19_pipe[1], F_SETFL, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return filled;
}

/*
 * A process stopped while it waits in write() on a full pipe writes nothing,
 * and does not keep the writers after it waiting: when there is room, the
 * next one writes.
 */
int cmd_sig20(int argc, char **argv)
{
    const size_t len = 1024;
    int failed = 0;
    int stopped, other;
    size_t filled;
    int rc;

    rc = pipe(sig19_pipe);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int round = 0; round < 5; round++) {

        filled = sig20_fill_pipe();
        DEVSHELL_CMD_ASSERT(filled >= 2 * len);

        /* Two writers wait for room, the first one stopped */
        stopped = sig19_start_writer('s', len);
        sig19_stop(stopped);
        other = sig19_start_writer('o', len);
        usleep(50 * 1000);

        /* Room for one of them: the one that is not stopped writes */
        failed += sig19_check("bytes of the fill, first read",
                              sig20_read_count(len, 'f'), (int)len);
        failed += sig19_check("other writer", sig19_exit_code(other), 0);
        failed += sig19_check("stopped writer",
                              waitpid(stopped, NULL, WNOHANG), 0);

        if (failed) {

            /* The reads below would wait for bytes that nobody writes */
            kill(other, SIGKILL);
            kill(stopped, SIGKILL);
            waitpid(other, NULL, 0);
            waitpid(stopped, NULL, 0);
            break;
        }

        /* Empty the pipe: the bytes of the other writer are there, alone */
        for (size_t left = filled - len; left > 0; left -= len)
            failed += sig19_check("bytes of the fill",
                                  sig20_read_count(len, 'f'), (int)len);

        failed += sig19_check("bytes of the other writer",
                              sig20_read_count(len, 'o'), (int)len);
        failed += sig19_check("pipe empty, with the writer stopped",
                              sig19_pipe_has_data(100), false);

        /* The stopped writer goes on when it is continued */
        kill(stopped, SIGCONT);
        failed += sig19_check("continued writer", sig19_exit_code(stopped), 0);
        failed += sig19_check("bytes of the continued writer",
                              sig20_read_count(len, 's'), (int)len);

        kill(other, SIGKILL);
        kill(stopped, SIGKILL);
        waitpid(other, NULL, 0);
        waitpid(stopped, NULL, 0);

        if (failed)
            break;
    }

    close(sig19_pipe[0]);
    close(sig19_pipe[1]);
    return failed > 0;
}

/* Stops the process and continues it, a few times: is it still there after? */
static int sigcont_pipe_poke(const char *what, int pid)
{
    for (int i = 0; i < 3; i++) {
        sig19_stop(pid);
        kill(pid, SIGCONT);
    }

    usleep(50 * 1000);
    return sig19_check(what, waitpid(pid, NULL, WNOHANG), 0);
}

/*
 * A process that waits on a pipe is woken up by SIGCONT, after a stop, and
 * finds nothing to do: it has to wait again. Then it reads its byte, or it
 * writes when there is room, and a writer has still its place in the line.
 */
int cmd_sigcont_pipe(int argc, char **argv)
{
    const size_t len = 1024;
    int pids[2];
    int failed = 0;
    size_t filled;
    int rc;

    rc = pipe(sig19_pipe);
    DEVSHELL_CMD_ASSERT(rc == 0);

    pids[0] = sig19_start_reader();
    failed += sigcont_pipe_poke("a reader", pids[0]);
    write(sig19_pipe[1], "a", 1);
    failed += sig19_check("its byte", sig19_exit_code(pids[0]), 'a');

    filled = sig20_fill_pipe();
    DEVSHELL_CMD_ASSERT(filled >= 2 * len);

    pids[0] = sig19_start_writer('1', len);
    usleep(50 * 1000);
    pids[1] = sig19_start_writer('2', len);
    failed += sigcont_pipe_poke("the first writer", pids[0]);
    failed += sigcont_pipe_poke("the second writer", pids[1]);

    if (!failed) {

        /* Room for one of them */
        failed += sig19_check("bytes of the fill, first read",
                              sig20_read_count(len, 'f'), (int)len);
        failed += sig19_check("the first writer, with room for it",
                              sig19_exit_code(pids[0]), 0);
        failed += sig19_check("the second writer, with no room",
                              waitpid(pids[1], NULL, WNOHANG), 0);
    }

    kill(pids[0], SIGKILL);
    kill(pids[1], SIGKILL);
    waitpid(pids[0], NULL, 0);
    waitpid(pids[1], NULL, 0);
    close(sig19_pipe[0]);
    close(sig19_pipe[1]);
    return failed > 0;
}
