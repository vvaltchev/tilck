/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/syscall.h>

#include "devshell.h"
#include "test_common.h"

/*
 * What a process can do with its signal handlers. All of these tests pass on
 * Linux too. On Tilck, all the signals are blocked while a handler runs: where
 * that makes a difference, the handler is installed with a full sa_mask.
 */

/*
 * The registers that a signal handler has interrupted are on the user stack,
 * above the handler's own frame, and rt_sigreturn() puts them back: here, the
 * handler changes them.
 */

enum forge_op {
    forge_set,             /* a word of the frame gets the value */
    forge_or,
    forge_and,
    forge_fill,            /* all the words get the value */
    forge_random,          /* the same, but the value is just the seed */
};

static struct {

    enum forge_op op;
    ulong val;
    int word;

} forge;

static volatile ulong *forge_stack_end;
static volatile ulong forge_sp;            /* the stack pointer of the child */

/* True if the value looks like an address of our code */
static bool forge_is_text_addr(ulong val)
{
    extern char __executable_start[];
    extern char etext[];

    return IN_RANGE(val, (ulong)__executable_start, (ulong)etext);
}

static void forge_handler(int sig)
{
    volatile ulong *const frame = __builtin_frame_address(0);

    /*
     * On Tilck, the frame ends at the aligned stack pointer, and its last word
     * is the size of the FPU registers. With a bad value there, Tilck does not
     * look at the rest. So, don't change it together with the other words.
     */
    volatile ulong *const fpu_size =
        (volatile ulong *)(forge_sp & ~15ul) - 1;

    /* From here, there is the frame, after some padding */
#if defined(__i386__)
    volatile ulong *const begin = frame + 3;  /* ebp, return address, sig */
#elif defined(__x86_64__)
    volatile ulong *const begin = frame + 2;  /* rbp, return address */
#else
    volatile ulong *const begin = frame;
#endif

    volatile ulong *const w = begin + forge.word;
    ulong val = forge.val;

    if (forge.op >= forge_fill) {

        for (volatile ulong *p = begin; p < forge_stack_end; p++) {

            if (forge.op == forge_random)
                val = val * 1103515245 + 12345;

            if (p != fpu_size)
                *p = val;
        }

        return;
    }

    if (w >= forge_stack_end)
        return;

    if (forge.op == forge_set)
        *w = val;
    else if (!forge_is_text_addr(*w)) /* don't jump to some code of ours */
        *w = forge.op == forge_or ? *w | val : *w & val;
}

/*
 * Get a signal and, right after its handler, run a privileged instruction. No
 * matter what the handler has done to the registers, it must not succeed.
 */
static void forge_child(void)
{
    const int pid = getpid();
    ulong stack_var;

    forge_stack_end = &stack_var;
    signal(SIGUSR1, &forge_handler);

#if defined(__i386__)
    asmVolatile("mov %%esp, %0\n\t"
                "int $0x80\n\t"
                "cli\n\t"
                : "=m" (forge_sp)
                : "a" (SYS_kill), "b" (pid), "c" (SIGUSR1)
                : "memory");
#elif defined(__x86_64__)
    asmVolatile("mov %%rsp, %0\n\t"
                "syscall\n\t"
                "cli\n\t"
                : "=m" (forge_sp)
                : "a" (SYS_kill), "D" (pid), "S" (SIGUSR1)
                : "rcx", "r11", "memory");
#elif defined(__riscv)
    {
        register ulong a0 asm("a0") = pid;
        register ulong a1 asm("a1") = SIGUSR1;
        register ulong a7 asm("a7") = SYS_kill;

        asmVolatile("sd sp, %1\n\t"
                    "ecall\n\t"
                    "csrr a0, sstatus\n\t"
                    : "+r" (a0), "=m" (forge_sp)
                    : "r" (a1), "r" (a7)
                    : "memory");
    }
#endif

    _exit(1);
}

static bool forge_run(enum forge_op op, int word, ulong val)
{
    int pid, rc, wstatus;

    forge.op = op;
    forge.word = word;
    forge.val = val;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid)
        forge_child();

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);

    if (WIFSIGNALED(wstatus))
        return true;

    printf("FAIL: op: %d, word: %d, value: %p: the child was not killed\n",
           op, word, (void *)val);
    return false;
}

/* Test that a signal handler cannot use rt_sigreturn() to get any privilege */
int cmd_sigframe1(int argc, char **argv)
{
    static const ulong bad_values[] = {
        0,
        (ulong)-1,
        0xffff,
        0x8,               /* i386: the selector of the kernel's code */
        0x10,              /* i386: the selector of the kernel's data */
        (ulong)-1 << (NBITS - 2), /* i386: an address of the kernel */
    };

    static const ulong bits[] = {
        0x100,             /* riscv: SPP */
        0x3000,            /* i386: IOPL */
        0x20000,           /* i386: VM */
        0x40000,           /* riscv: SUM */
    };

    int failures = 0;

    for (int word = 0; word < 48; word++) {

        for (int i = 0; i < ARRAY_SIZE(bad_values); i++)
            failures += !forge_run(forge_set, word, bad_values[i]);

        for (int i = 0; i < ARRAY_SIZE(bits); i++) {
            failures += !forge_run(forge_or, word, bits[i]);
            failures += !forge_run(forge_and, word, ~bits[i]);
        }
    }

    for (int i = 0; i < ARRAY_SIZE(bad_values); i++)
        failures += !forge_run(forge_fill, 0, bad_values[i]);

    for (int i = 0; i < 50; i++)
        failures += !forge_run(forge_random, 0, i);

    printf("Failures: %d\n", failures);
    return failures > 0;
}

static volatile double sigframe2_num = 1.5;

static void sigframe2_handler(int sig)
{
    sigframe2_num *= 2;
}

/*
 * Test that a process can use the FPU for the first time in a signal handler
 * and go on using it after that.
 */
int cmd_sigframe2(int argc, char **argv)
{
    int pid, rc, wstatus;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        signal(SIGUSR1, &sigframe2_handler);
        kill(getpid(), SIGUSR1);
        sigframe2_num += 1;
        usleep(1000); /* let the kernel save the FPU registers */
        sigframe2_num *= 4;
        _exit(sigframe2_num != 16.0);
    }

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);

    if (WIFSIGNALED(wstatus))
        printf("FAIL: child killed by signal %d\n", WTERMSIG(wstatus));

    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
    return 0;
}

/* Installs a handler with all the signals in its sa_mask */
void sigh_install(int sig, void (*handler)(int))
{
    struct sigaction act = { .sa_handler = handler };
    int rc;

    sigfillset(&act.sa_mask);
    rc = sigaction(sig, &act, NULL);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

/* The current mask: a bit for each of the signals from 1 to 31 */
unsigned sigh_get_mask(void)
{
    unsigned mask = 0;
    sigset_t set;
    int rc;

    rc = sigprocmask(0, NULL, &set);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 1; i < 32; i++)
        mask |= (unsigned)sigismember(&set, i) << i;

    return mask;
}

void sigh_set_mask(unsigned mask)
{
    sigset_t set;
    int rc;

    sigemptyset(&set);

    for (int i = 1; i < 32; i++) {
        if (mask & (1u << i))
            sigaddset(&set, i);
    }

    rc = sigprocmask(SIG_SETMASK, &set, NULL);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

void sigh_check_mask(const char *when, unsigned expected)
{
    const unsigned mask = sigh_get_mask();

    if (mask != expected)
        printf("%s: mask: %#x, expected: %#x\n", when, mask, expected);

    DEVSHELL_CMD_ASSERT(mask == expected);
}

/*
 * Waits for the end of a child, for two seconds at most. Returns its exit code,
 * minus the signal that has killed it, or 1000 if it is still there.
 */
static int sigh_wait_end(int pid)
{
    int rc, wstatus;

    for (int i = 0; i < 2000; i++) {

        rc = waitpid(pid, &wstatus, WNOHANG);
        DEVSHELL_CMD_ASSERT(rc == 0 || rc == pid);

        if (rc == pid) {
            return WIFSIGNALED(wstatus)
                    ? -WTERMSIG(wstatus)
                    : WEXITSTATUS(wstatus);
        }

        usleep(1000);
    }

    kill(pid, SIGKILL);
    return 1000;
}

/* Runs `func` in a child and checks how it ends: see sigh_wait_end() */
void sigh_run(const char *what, void (*func)(void), int expected)
{
    int pid, res;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        func();
        exit(0);
    }

    res = sigh_wait_end(pid);
    printf("%s: %d, expected: %d\n", what, res, expected);
    DEVSHELL_CMD_ASSERT(res == expected);
}

static void sigh_sender_handler(int sig)
{
    /* do nothing: the signal is there just to end a wait */
}

/*
 * Creates a child that sends SIGUSR1 to this process every 20 ms, for a few
 * seconds at most: a wait that would last longer ends with EINTR.
 */
int sigh_start_sender(void)
{
    const int parent_pid = getpid();
    int pid;

    sigh_install(SIGUSR1, &sigh_sender_handler);
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        for (int i = 0; i < 200; i++) {
            usleep(20 * 1000);
            kill(parent_pid, SIGUSR1);
        }

        _exit(0);
    }

    return pid;
}

void sigh_stop_sender(int pid)
{
    int rc;

    /* From now on, a signal does not end the waitpid() below */
    sigh_install(SIGUSR1, SIG_IGN);

    rc = kill(pid, SIGKILL);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = waitpid(pid, NULL, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    sigh_install(SIGUSR1, SIG_DFL);
}

static volatile int sigh_count;

static void sigh_count_handler(int sig)
{
    sigh_count++;
}

/*
 * Test that the system calls that set the mask, or the action of a signal, can
 * take the new value and return the old one in the same buffer.
 */
int cmd_sig_same_buf(int argc, char **argv)
{
    /* The set that is passed has SIGHUP and SIGTERM */
    static const struct {

        int how;
        unsigned before;
        unsigned after;

    } cases[] = {

        {
            SIG_SETMASK,
            SIG_BIT(SIGINT),
            SIG_BIT(SIGHUP) | SIG_BIT(SIGTERM),
        },

        {
            SIG_BLOCK,
            SIG_BIT(SIGINT),
            SIG_BIT(SIGINT) | SIG_BIT(SIGHUP) | SIG_BIT(SIGTERM),
        },

        {
            SIG_UNBLOCK,
            SIG_BIT(SIGINT) | SIG_BIT(SIGTERM),
            SIG_BIT(SIGINT),
        },
    };

    const ulong handler = (ulong)&sigh_count_handler;
    ulong act[16] = { handler }; /* as the kernel has it: the rest is 0 */
    sigset_t set;
    int rc;

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {

        sigh_set_mask(cases[i].before);
        sigemptyset(&set);
        sigaddset(&set, SIGHUP);
        sigaddset(&set, SIGTERM);

        rc = syscall(SYS_rt_sigprocmask, cases[i].how, &set, &set, _NSIG / 8);
        DEVSHELL_CMD_ASSERT(rc == 0);
        sigh_check_mask("The same buffer", cases[i].after);

        for (int sig = 1; sig < 32; sig++) {
            const bool was_blocked = !!(cases[i].before & SIG_BIT(sig));
            DEVSHELL_CMD_ASSERT(sigismember(&set, sig) == was_blocked);
        }
    }

    signal(SIGUSR1, SIG_IGN);
    rc = syscall(SYS_rt_sigaction, SIGUSR1, act, act, _NSIG / 8);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(act[0] == (ulong)SIG_IGN);

    rc = syscall(SYS_rt_sigaction, SIGUSR1, NULL, act, _NSIG / 8);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(act[0] == handler);
    return 0;
}

/*
 * What the four system calls that take a set of signals do with its size, for a
 * good pointer: 0 or the errno. The set of the kernel has 8 bytes.
 */
static const struct {

    long size;
    int other_calls;          /* sigprocmask, sigaction, sigsuspend */
    int sigpending;

} sig_set_sizes[] = {

    { 0,          EINVAL, 0      },
    { 1,          EINVAL, 0      },
    { 4,          EINVAL, 0      },
    { 7,          EINVAL, 0      },
    { 8,          0,      0      },
    { 9,          EINVAL, EINVAL },
    { 16,         EINVAL, EINVAL },
    { 4096,       EINVAL, EINVAL },
    { 128 * 1024, EINVAL, EINVAL },
    { -1,         EINVAL, EINVAL },
};

/* Checks the result, and that the kernel has written `n` bytes at most */
static void
sig_set_size_check(const char *name, long size, int rc, int err, u8 *buf, int n)
{
    const int res = rc ? errno : 0;

    if (res != err)
        printf("%s, size %ld: %d, expected: %d\n", name, size, res, err);

    DEVSHELL_CMD_ASSERT(res == err);

    for (int i = err ? 0 : n; i < 256 * 1024; i++) {

        if (buf[i] != 0xaa)
            printf("%s, size %ld: byte %d changed\n", name, size, i);

        DEVSHELL_CMD_ASSERT(buf[i] == 0xaa);
    }

    memset(buf, 0xaa, 256);
}

/* Test that the kernel does not write more than a set of signals */
int cmd_sig_set_size(int argc, char **argv)
{
    static ulong set[64];     /* no signals */
    static ulong act[64];     /* SIG_DFL */
    static u8 buf[256 * 1024];
    long size;
    int rc, err;

    memset(buf, 0xaa, sizeof(buf));

    for (int i = 0; i < ARRAY_SIZE(sig_set_sizes); i++) {

        size = sig_set_sizes[i].size;
        err = sig_set_sizes[i].other_calls;

        rc = syscall(SYS_rt_sigprocmask, SIG_SETMASK, set, NULL, size);
        sig_set_size_check("sigprocmask, set", size, rc, err, buf, 0);
        rc = syscall(SYS_rt_sigprocmask, 0, NULL, buf, size);
        sig_set_size_check("sigprocmask, old set", size, rc, err, buf, 8);

        rc = syscall(SYS_rt_sigaction, SIGUSR1, act, NULL, size);
        sig_set_size_check("sigaction", size, rc, err, buf, 0);
        rc = syscall(SYS_rt_sigaction, SIGUSR1, NULL, buf, size);
        sig_set_size_check("sigaction, old action", size, rc, err, buf, 64);

        /* The size comes first */
        rc = syscall(SYS_rt_sigsuspend, (void *)8, size);
        err = err ? err : EFAULT;
        sig_set_size_check("sigsuspend, bad set", size, rc, err, buf, 0);

        rc = syscall(SYS_rt_sigpending, buf, size);
        err = sig_set_sizes[i].sigpending;
        sig_set_size_check("sigpending", size, rc, err, buf, (int)size);
    }

    rc = syscall(SYS_rt_sigpending, NULL, 8);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EFAULT);
    return 0;
}

/* The signals that nobody can handle, and one that is there to compare */
static const int sigact_kill_sigs[] = { SIGKILL, SIGSTOP, SIGUSR1 };

/* Calls rt_sigaction() and checks its result: 0 or an errno */
static void
sigact_kill_call(const char *what, int sig, void *act, void *old, int expected)
{
    const int rc = syscall(SYS_rt_sigaction, sig, act, old, _NSIG / 8);
    const int res = rc ? errno : 0;

    printf("Signal %d, %s: %d, expected: %d\n", sig, what, res, expected);
    DEVSHELL_CMD_ASSERT(res == expected);
}

/*
 * Test that the action of SIGKILL and SIGSTOP can be read, and that it's the
 * default one: only an attempt to set it is an error.
 */
int cmd_sigact_kill(int argc, char **argv)
{
    /* As the kernel has them, with no flags and an empty mask */
    static ulong actions[3][16] =
    {
        { (ulong)SIG_DFL            },
        { (ulong)SIG_IGN            },
        { (ulong)&sigh_count_handler },
    };
    void *const bad_ptr = (void *)8;
    struct sigaction sa;
    ulong old[16];
    int rc;

    for (int i = 0; i < ARRAY_SIZE(sigact_kill_sigs); i++) {

        const int sig = sigact_kill_sigs[i];
        const int set_err = sig == SIGUSR1 ? 0 : EINVAL;

        memset(old, 0xaa, sizeof(old));
        sigact_kill_call("read", sig, NULL, old, 0);
        DEVSHELL_CMD_ASSERT(old[0] == (ulong)SIG_DFL);

        if (set_err)
            DEVSHELL_CMD_ASSERT(old[1] == 0); /* sa_flags */

        sigact_kill_call("no pointers", sig, NULL, NULL, 0);
        sigact_kill_call("read, bad pointer", sig, NULL, bad_ptr, EFAULT);
        sigact_kill_call("set, bad pointer", sig, bad_ptr, NULL, EFAULT);

        for (int j = 0; j < ARRAY_SIZE(actions); j++) {

            sigact_kill_call("set", sig, actions[j], NULL, set_err);
            memset(old, 0xaa, sizeof(old));
            sigact_kill_call("set and read", sig, actions[j], old, set_err);

            if (set_err)
                DEVSHELL_CMD_ASSERT(old[0] == (ulong)0xaaaaaaaaaaaaaaaaull);
            else
                DEVSHELL_CMD_ASSERT(old[0] == actions[j][0]);
        }

        /* The same with the function of the libc */
        memset(&sa, 0xaa, sizeof(sa));
        rc = sigaction(sig, NULL, &sa);
        DEVSHELL_CMD_ASSERT(rc == 0);

        if (set_err)
            DEVSHELL_CMD_ASSERT(sa.sa_handler == SIG_DFL);
    }

    return 0;
}

static volatile int sig_set_all_last;

static void sig_set_all_handler(int sig)
{
    sig_set_all_last = sig;
}

/* The mask of the process, or its pending signals, as the kernel has them */
static unsigned long long sig_set_all_get(bool pending)
{
    unsigned long long set = 0;
    int rc;

    if (pending)
        rc = syscall(SYS_rt_sigpending, &set, sizeof(set));
    else
        rc = syscall(SYS_rt_sigprocmask, 0, NULL, &set, sizeof(set));

    DEVSHELL_CMD_ASSERT(rc == 0);
    return set;
}

static void
sig_set_all_check(const char *name,
                  int sig,
                  unsigned long long set,
                  unsigned long long expected)
{
    if (set != expected)
        printf("%d, %s: %#llx, expected: %#llx\n", sig, name, set, expected);

    DEVSHELL_CMD_ASSERT(set == expected);
}

static void sig_set_all_block(unsigned long long set)
{
    int rc;

    rc = syscall(SYS_rt_sigprocmask, SIG_SETMASK, &set, NULL, sizeof(set));
    DEVSHELL_CMD_ASSERT(rc == 0);
}

/* Test that each of the 64 signals has a place of its own in the sets */
int cmd_sig_set_all(int argc, char **argv)
{
    const unsigned long long never_blocked =
        (1ull << (SIGKILL - 1)) | (1ull << (SIGSTOP - 1));

    for (int sig = 1; sig <= 64; sig++) {

        const unsigned long long set = 1ull << (sig - 1);

        if (sig == SIGKILL || sig == SIGSTOP)
            continue;

        /* The libc keeps the first three real-time signals for itself */
        if (sig < 32 || sig > 34)
            sigh_install(sig, &sig_set_all_handler);

        sig_set_all_block(set);
        sig_set_all_check("blocked", sig, sig_set_all_get(false), set);

        if (sig >= 32 && sig <= 34)
            continue;

        sig_set_all_last = 0;
        kill(getpid(), sig);
        sig_set_all_check("pending", sig, sig_set_all_get(true), set);
        DEVSHELL_CMD_ASSERT(sig_set_all_last == 0);

        sig_set_all_block(0);
        sig_set_all_check("handled", sig, sig_set_all_get(true), 0);
        DEVSHELL_CMD_ASSERT(sig_set_all_last == sig);
    }

    sig_set_all_block(~0ull);
    sig_set_all_check("all", 0, sig_set_all_get(false), ~never_blocked);
    return 0;
}

#if defined(__i386__) || defined(__x86_64__)

#define X86_FLAG_DF     0x400

static volatile ulong sigh_flags_in_handler;

static void sigh_flags_handler(int sig)
{
    ulong flags;

    asmVolatile("pushf\n\t"
                "pop %0\n\t"
                : "=r" (flags));

    sigh_flags_in_handler = flags;
}

/*
 * Test that a handler starts with the direction flag clear, as any C function
 * expects, and that the interrupted code gets its own back.
 */
int cmd_sigh_flags(int argc, char **argv)
{
    const int pid = getpid();
    ulong flags;

    sigh_install(SIGUSR1, &sigh_flags_handler);

#if defined(__i386__)
    asmVolatile("std\n\t"
                "int $0x80\n\t"
                "pushf\n\t"
                "pop %0\n\t"
                "cld\n\t"
                : "=a" (flags)
                : "a" (SYS_kill), "b" (pid), "c" (SIGUSR1)
                : "memory", "cc");
#else
    asmVolatile("std\n\t"
                "syscall\n\t"
                "pushf\n\t"
                "pop %0\n\t"
                "cld\n\t"
                : "=a" (flags)
                : "a" (SYS_kill), "D" (pid), "S" (SIGUSR1)
                : "rcx", "r11", "memory", "cc");
#endif

    printf("In the handler: %#lx, after it: %#lx\n",
           sigh_flags_in_handler, flags);

    DEVSHELL_CMD_ASSERT(sigh_flags_in_handler != 0);
    DEVSHELL_CMD_ASSERT(!(sigh_flags_in_handler & X86_FLAG_DF));
    DEVSHELL_CMD_ASSERT(flags & X86_FLAG_DF);
    return 0;
}

#else

int cmd_sigh_flags(int argc, char **argv)
{
    printf("No direction flag on this architecture: skip\n");
    return 0;
}

#endif

static jmp_buf sigh_jump_buf1;
static sigjmp_buf sigh_jump_buf2;
static void *volatile sigh_jump_frame;

/* What a shell does for Ctrl+C */
static void sigh_jump_handler1(int sig)
{
    sigset_t set;

    sigh_jump_frame = __builtin_frame_address(0);
    sigfillset(&set);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    longjmp(sigh_jump_buf1, 1);
}

static void sigh_jump_handler2(int sig)
{
    sigh_jump_frame = __builtin_frame_address(0);
    siglongjmp(sigh_jump_buf2, 1);
}

static void sigh_jump_child(void)
{
    void *volatile first_frame;
    sigset_t set;
    int rc;

    sigh_install(SIGUSR1, &sigh_jump_handler1);
    sigh_install(SIGUSR2, &sigh_count_handler);

    for (volatile int i = 0; i < 5000; i++) {

        if (i == 2500)
            sigh_install(SIGUSR1, &sigh_jump_handler2);

        if (!setjmp(sigh_jump_buf1) && !sigsetjmp(sigh_jump_buf2, 1)) {
            kill(getpid(), SIGUSR1);
            DEVSHELL_CMD_ASSERT(false);
        }

        /* Nothing is left on the stack */
        if (i % 2500 == 0)
            first_frame = sigh_jump_frame;

        DEVSHELL_CMD_ASSERT(sigh_jump_frame == first_frame);
    }

    sigh_check_mask("After the handlers", 0);

    /* The other signals are handled, and sigsuspend() works */
    kill(getpid(), SIGUSR2);
    DEVSHELL_CMD_ASSERT(sigh_count == 1);

    sigh_set_mask(SIG_BIT(SIGUSR2));
    kill(getpid(), SIGUSR2);
    DEVSHELL_CMD_ASSERT(sigh_count == 1);

    sigemptyset(&set);
    rc = sigsuspend(&set);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EINTR);
    DEVSHELL_CMD_ASSERT(sigh_count == 2);
}

/* Test that a process can leave its signal handlers with longjmp() */
int cmd_sigh_jump(int argc, char **argv)
{
    sigh_run("longjmp() and siglongjmp()", &sigh_jump_child, 0);
    return 0;
}

static int sigh_kill_mode;
static int sigh_kill_pipe[2];

static void sigh_kill_handler(int sig)
{
    int pipefd[2];
    char c = 0;
    int rc;

    rc = pipe(pipefd);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = write(sigh_kill_pipe[1], &c, 1);
    DEVSHELL_CMD_ASSERT(rc == 1);

    while (true) {

        if (sigh_kill_mode == 1)
            pause();
        else if (sigh_kill_mode == 2)
            read(pipefd[0], &c, 1);
    }
}

/* Test that SIGKILL ends a process that is running a signal handler */
int cmd_sigh_kill(int argc, char **argv)
{
    static const char *const modes[] = { "user mode", "pause()", "read()" };
    int pid, rc, res;
    char c;

    rc = pipe(sigh_kill_pipe);
    DEVSHELL_CMD_ASSERT(rc == 0);
    sigh_install(SIGUSR1, &sigh_kill_handler);

    for (int i = 0; i < ARRAY_SIZE(modes); i++) {

        sigh_kill_mode = i;
        pid = fork();
        DEVSHELL_CMD_ASSERT(pid >= 0);

        if (!pid) {
            kill(getpid(), SIGUSR1);
            exit(1);
        }

        rc = read(sigh_kill_pipe[0], &c, 1);
        DEVSHELL_CMD_ASSERT(rc == 1);
        usleep(10 * 1000); /* let it go to sleep */

        kill(pid, SIGKILL);
        res = sigh_wait_end(pid);
        printf("%s: %d, expected: %d\n", modes[i], res, -SIGKILL);
        DEVSHELL_CMD_ASSERT(res == -SIGKILL);
    }

    return 0;
}

/*
 * Sends a signal to the current process, with known values in the registers
 * that the system call does not use. Returns true if they are still there: a
 * handler has run in the middle.
 */
static bool sigh_kill_self_check_regs(int sig, ulong val)
{
    const int pid = getpid();

#if defined(__i386__)

    ulong r1 = val, r2 = ~val, r3 = val + 1;
    long rc = SYS_kill;

    asmVolatile("int $0x80"
                : "+a" (rc), "+d" (r1), "+S" (r2), "+D" (r3)
                : "b" (pid), "c" (sig)
                : "memory");

#elif defined(__x86_64__)

    register ulong r1 asm("r12") = val;
    register ulong r2 asm("r13") = ~val;
    register ulong r3 asm("r8") = val + 1;
    long rc = SYS_kill;

    asmVolatile("syscall"
                : "+a" (rc), "+r" (r1), "+r" (r2), "+r" (r3)
                : "D" (pid), "S" (sig)
                : "rcx", "r11", "memory");

#elif defined(__riscv)

    register ulong r1 asm("s2") = val;
    register ulong r2 asm("s11") = ~val;
    register ulong r3 asm("t6") = val + 1;
    register long rc asm("a0") = pid;
    register ulong a1 asm("a1") = sig;
    register ulong a7 asm("a7") = SYS_kill;

    asmVolatile("ecall"
                : "+r" (rc), "+r" (r1), "+r" (r2), "+r" (r3)
                : "r" (a1), "r" (a7)
                : "memory");
#endif

    return rc == 0 && r1 == val && r2 == ~val && r3 == val + 1;
}

static void sigh_mask_handler(int sig)
{
    sigh_count++;
    sigh_check_mask("In the handler", ALL_BLOCKED);
    sigh_set_mask(SIG_BIT(SIGHUP));
    sigh_check_mask("Changed by the handler", SIG_BIT(SIGHUP));
}

/* A set with all the signals, but only its first half can be read */
static sigset_t *sigh_get_truncated_set(void)
{
    const size_t page_size = getpagesize();
    int rc;
    char *p;

    p = mmap(NULL,
             2 * page_size,
             PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS,
             -1,
             0);
    DEVSHELL_CMD_ASSERT(p != (void *)-1);
    rc = munmap(p + page_size, page_size);
    DEVSHELL_CMD_ASSERT(rc == 0);

    memset(p, 0xff, page_size);
    return (void *)(p + page_size - _NSIG / 8 / 2);
}

static void sigh_mask_child(void)
{
    const unsigned mask1 = SIG_BIT(SIGINT) | SIG_BIT(SIGQUIT);
    const unsigned mask2 = mask1 | SIG_BIT(SIGUSR1);
    const unsigned mask3 = mask2 | SIG_BIT(SIGUSR2);
    sigset_t set;
    int rc;

    sigh_install(SIGUSR1, &sigh_mask_handler);

    sigh_set_mask(mask1);
    kill(getpid(), SIGUSR1);
    DEVSHELL_CMD_ASSERT(sigh_count == 1);
    sigh_check_mask("After the handler", mask1);

    sigh_set_mask(mask2);
    kill(getpid(), SIGUSR1);
    sigemptyset(&set);
    rc = sigsuspend(&set);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EINTR);
    DEVSHELL_CMD_ASSERT(sigh_count == 2);
    sigh_check_mask("After sigsuspend()", mask2);

    /* The first handler ends sigsuspend(): the other signal is blocked again */
    sigh_install(SIGUSR1, &sigh_count_handler);
    sigh_install(SIGUSR2, &sigh_count_handler);
    sigh_set_mask(mask3);
    kill(getpid(), SIGUSR1);
    kill(getpid(), SIGUSR2);
    rc = sigsuspend(&set);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EINTR);
    DEVSHELL_CMD_ASSERT(sigh_count == 3);
    sigh_check_mask("After sigsuspend(), with two signals", mask3);

    sigh_set_mask(0);
    DEVSHELL_CMD_ASSERT(sigh_count == 4);

    /* A failure does not change the mask */
    sigh_set_mask(mask2);
    rc = sigsuspend((void *)8);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EFAULT);
    sigh_check_mask("After sigsuspend(), with a bad pointer", mask2);

    rc = sigprocmask(SIG_SETMASK, sigh_get_truncated_set(), NULL);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EFAULT);
    sigh_check_mask("After sigprocmask(), with half a set", mask2);
}

/*
 * Test that a process gets back the mask that it had before a signal handler,
 * even if the handler changes it, and before sigsuspend().
 */
int cmd_sigh_mask(int argc, char **argv)
{
    sigh_run("The mask of the signals", &sigh_mask_child, 0);
    return 0;
}

static volatile int sigh_nest_level;

/* Handles SIGUSR2, inside the other handler */
static void sigh_nest_inner(int sig)
{
    DEVSHELL_CMD_ASSERT(sigh_nest_level == 1);
    sigh_check_mask("In the inner handler", ALL_BLOCKED);
    sigh_count++;
}

static void sigh_nest_outer(int sig)
{
    const unsigned mask = ALL_BLOCKED & ~SIG_BIT(SIGUSR2);
    sigset_t set;
    int rc;

    sigh_nest_level++;

    /* Blocked: it waits until sigprocmask() */
    kill(getpid(), SIGUSR2);
    DEVSHELL_CMD_ASSERT(sigh_count == 0);
    sigh_set_mask(mask);
    DEVSHELL_CMD_ASSERT(sigh_count == 1);
    sigh_check_mask("After the inner handler", mask);

    /* Not blocked: it's handled now */
    DEVSHELL_CMD_ASSERT(sigh_kill_self_check_regs(SIGUSR2, 0x12345678));
    DEVSHELL_CMD_ASSERT(sigh_count == 2);
    sigh_check_mask("After the inner handler", mask);

    /* sigsuspend() */
    sigh_set_mask(ALL_BLOCKED);
    kill(getpid(), SIGUSR2);
    DEVSHELL_CMD_ASSERT(sigh_count == 2);
    sigfillset(&set);
    sigdelset(&set, SIGUSR2);
    rc = sigsuspend(&set);
    DEVSHELL_CMD_ASSERT(rc == -1 && errno == EINTR);
    DEVSHELL_CMD_ASSERT(sigh_count == 3);
    sigh_check_mask("In a handler, after sigsuspend()", ALL_BLOCKED);

    sigh_nest_level--;
}

static void sigh_nest_child(void)
{
    sigh_install(SIGUSR1, &sigh_nest_outer);
    sigh_install(SIGUSR2, &sigh_nest_inner);

    sigh_set_mask(SIG_BIT(SIGTERM));
    DEVSHELL_CMD_ASSERT(sigh_kill_self_check_regs(SIGUSR1, 0xabcd1234));
    DEVSHELL_CMD_ASSERT(sigh_count == 3 && sigh_nest_level == 0);
    sigh_check_mask("After the outer handler", SIG_BIT(SIGTERM));
}

/* Test sigprocmask(), sigsuspend() and another handler inside a handler */
int cmd_sigh_nest(int argc, char **argv)
{
    sigh_run("A handler inside another one", &sigh_nest_child, 0);
    return 0;
}

static void sigh_fork_handler(int sig)
{
    sigh_count = fork();
}

static void sigh_fork_child(void)
{
    int res;

    sigh_install(SIGUSR1, &sigh_fork_handler);
    sigh_install(SIGUSR2, &sigh_count_handler);
    sigh_set_mask(SIG_BIT(SIGTERM));

    kill(getpid(), SIGUSR1);
    DEVSHELL_CMD_ASSERT(sigh_count >= 0);
    sigh_check_mask("After the handler", SIG_BIT(SIGTERM));

    if (!sigh_count) {
        kill(getpid(), SIGUSR2);
        exit(sigh_count); /* 1 */
    }

    res = sigh_wait_end(sigh_count);
    DEVSHELL_CMD_ASSERT(res == 1);
}

/*
 * As fork(), but with no signal blocked in the child: the one of the libc makes
 * the system call with all of them blocked.
 */
static int sigh_raw_fork(void)
{
#if defined(SYS_fork)
    return syscall(SYS_fork);
#else
    return syscall(SYS_clone, (long)SIGCHLD, 0L, 0L, 0L, 0L);
#endif
}

/*
 * A new process gets two signals, each with a handler. On Tilck, it usually has
 * both before it runs for the first time: so, the kernel writes the frame of
 * the first one on a stack that is still to copy on write. That's a fault of
 * the kernel, and the second signal has to wait: it's not the moment for it.
 */
static void sigh_fork_signals(void)
{
    int pid, rc, res;

    sigh_install(SIGUSR1, &sigh_count_handler);
    sigh_install(SIGUSR2, &sigh_count_handler);

    pid = sigh_raw_fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        /* Just if it has run before the signals */
        for (int i = 0; i < 1000 && sigh_count < 2; i++)
            usleep(1000);

        _exit(sigh_count);
    }

    rc = kill(pid, SIGUSR1);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = kill(pid, SIGUSR2);
    DEVSHELL_CMD_ASSERT(rc == 0);

    res = sigh_wait_end(pid);
    printf("Handlers in the new process: %d, expected: 2\n", res);
    DEVSHELL_CMD_ASSERT(res == 2);
}

/*
 * Test that both processes come back from a handler that calls fork(), and that
 * a new process can have signals to take before it does anything.
 */
int cmd_sigh_fork(int argc, char **argv)
{
    sigh_run("fork() in a handler", &sigh_fork_child, 0);
    sigh_run("Signals for a new process", &sigh_fork_signals, 0);
    return 0;
}

static void sigh_hold_child(void)
{
    sigh_install(SIGUSR2, &sigh_count_handler);
    sigh_set_mask(SIG_BIT(SIGUSR1));

    kill(getpid(), SIGUSR1); /* blocked: it stays pending */
    kill(getpid(), SIGUSR2);
    DEVSHELL_CMD_ASSERT(sigh_count == 1);
}

/* Test that a blocked signal does not hold the ones with a higher number */
int cmd_sigh_hold(int argc, char **argv)
{
    sigh_run("A signal after a blocked one", &sigh_hold_child, 0);
    return 0;
}

/* Does a system call with the stack pointer set to `sp` */
long sigh_syscall_on_stack(long n, long arg1, long arg2, void *sp)
{
#if defined(__i386__)

    long rc = n;

    asmVolatile("mov %%esp, %%esi\n\t"
                "mov %[sp], %%esp\n\t"
                "int $0x80\n\t"
                "mov %%esi, %%esp\n\t"
                : "+a" (rc)
                : "b" (arg1), "c" (arg2), [sp] "d" (sp)
                : "esi", "memory");

#elif defined(__x86_64__)

    long rc = n;

    asmVolatile("mov %%rsp, %%r12\n\t"
                "mov %[sp], %%rsp\n\t"
                "syscall\n\t"
                "mov %%r12, %%rsp\n\t"
                : "+a" (rc)
                : "D" (arg1), "S" (arg2), [sp] "d" (sp)
                : "rcx", "r11", "r12", "memory");

#elif defined(__riscv)

    register long rc asm("a0") = arg1;
    register long a1 asm("a1") = arg2;
    register long a7 asm("a7") = n;

    asmVolatile("mv s2, sp\n\t"
                "mv sp, %[sp]\n\t"
                "ecall\n\t"
                "mv sp, s2\n\t"
                : "+r" (rc)
                : "r" (a1), "r" (a7), [sp] "r" (sp)
                : "s2", "memory");
#endif

    return rc;
}

static void sigreturn_child_bad_stack(void)
{
    static ulong stack[1024];

    signal(SIGSEGV, &sigh_count_handler);
    memset(stack, 0xff, sizeof(stack));
    sigh_syscall_on_stack(SYS_rt_sigreturn, 0, 0, stack + 512);
}

static void sigreturn_child_no_stack(void)
{
    sigh_syscall_on_stack(SYS_rt_sigreturn, 0, 0, (void *)8);
}

/* Test rt_sigreturn() when no handler is running: anything is on the stack */
int cmd_sigreturn(int argc, char **argv)
{
    sigh_run("No stack", &sigreturn_child_no_stack, -SIGSEGV);

    /* All the signals are blocked then, so the handler does not run */
    sigh_run("A stack of 0xff", &sigreturn_child_bad_stack, -SIGSEGV);
    return 0;
}

static void sigh_make_fault(void)
{
    int *volatile invalid_addr = (int *)0xabc;
    *invalid_addr = 1;
}

static void sigh_exit_handler(int sig)
{
    _exit(42);
}

static void sigh_fault_handler(int sig)
{
    sigh_make_fault();
    _exit(1);
}

static void sigh_fault_handled(void)
{
    sigh_install(SIGSEGV, &sigh_exit_handler);
    sigh_make_fault();
}

static void sigh_fault_blocked(void)
{
    sigh_set_mask(SIG_BIT(SIGSEGV));
    sigh_make_fault();
}

static void sigh_fault_blocked_handled(void)
{
    sigh_install(SIGSEGV, &sigh_exit_handler);
    sigh_fault_blocked();
}

static void sigh_fault_ignored(void)
{
    signal(SIGSEGV, SIG_IGN);
    sigh_make_fault();
}

static void sigh_fault_same_handler(void)
{
    sigh_install(SIGSEGV, &sigh_fault_handler);
    sigh_make_fault();
}

static void sigh_fault_other_handler(void)
{
    sigh_install(SIGSEGV, &sigh_exit_handler);
    sigh_install(SIGUSR1, &sigh_fault_handler);
    kill(getpid(), SIGUSR1);
}

/*
 * Test that a process with a hardware fault does not go on with it forever: if
 * the signal is blocked or ignored, the process is killed.
 */
int cmd_sigh_fault(int argc, char **argv)
{
    sigh_run("Handled", &sigh_fault_handled, 42);
    sigh_run("Blocked", &sigh_fault_blocked, -SIGSEGV);
    sigh_run("Blocked, handled", &sigh_fault_blocked_handled, -SIGSEGV);
    sigh_run("Ignored", &sigh_fault_ignored, -SIGSEGV);
    sigh_run("In its own handler", &sigh_fault_same_handler, -SIGSEGV);
    sigh_run("In another handler", &sigh_fault_other_handler, -SIGSEGV);
    return 0;
}

static volatile int sigh_break_count;

static void sigh_break_handler(int sig)
{
    if (++sigh_break_count == 3)
        _exit(3);
}

static void sigh_breakpoint(void)
{
#if defined(__i386__) || defined(__x86_64__)
    asmVolatile("int3");
#elif defined(__riscv)
    asmVolatile("ebreak");
#endif
}

static void sigh_break_handled(void)
{
    sigh_install(SIGTRAP, &sigh_break_handler);
    sigh_breakpoint();
    _exit(sigh_break_count);
}

/*
 * Test the instruction for the breakpoints: the process gets SIGTRAP. After a
 * handler, on x86 it goes on with the next instruction. On riscv, it goes back
 * to the same one, if the handler doesn't change that, and gets another signal.
 */
int cmd_sigh_break(int argc, char **argv)
{
#if defined(__riscv)
    const int count = 3;
#else
    const int count = 1;
#endif

    sigh_run("Breakpoint, no handler", &sigh_breakpoint, -SIGTRAP);
    sigh_run("Breakpoint, with a handler", &sigh_break_handled, count);
    return 0;
}

/* Stays in user mode forever, with a stack pointer that cannot be used */
static void sigh_stack_loop(void)
{
#if defined(__i386__)
    asmVolatile("mov $64, %esp\n\t"
                "1: jmp 1b\n\t");
#elif defined(__x86_64__)
    asmVolatile("mov $64, %rsp\n\t"
                "1: jmp 1b\n\t");
#elif defined(__riscv)
    asmVolatile("li sp, 64\n\t"
                "1: j 1b\n\t");
#endif
}

/* What the process does with SIGSEGV, when it gets another signal */
static void sigh_stack_segv_handled(void)
{
    sigh_install(SIGSEGV, &sigh_exit_handler);
}

static void sigh_stack_segv_ignored(void)
{
    signal(SIGSEGV, SIG_IGN);
}

static void sigh_stack_segv_blocked(void)
{
    sigh_set_mask(SIG_BIT(SIGSEGV));
}

static void sigh_stack_segv_blocked_handled(void)
{
    sigh_install(SIGSEGV, &sigh_exit_handler);
    sigh_set_mask(SIG_BIT(SIGSEGV));
}

static const struct {

    const char *name;
    void (*setup)(void);

} sigh_stack_segv[] = {

    { "SIGSEGV: default",          NULL                             },
    { "SIGSEGV: handled",          &sigh_stack_segv_handled         },
    { "SIGSEGV: ignored",          &sigh_stack_segv_ignored         },
    { "SIGSEGV: blocked",          &sigh_stack_segv_blocked         },
    { "SIGSEGV: blocked, handled", &sigh_stack_segv_blocked_handled },
};

/*
 * Runs a handler of `sig` with the stack pointer `sp`: true if it runs, and
 * returns. Otherwise, the process must have been killed by SIGSEGV.
 */
static bool sigh_stack_run(int sig, void *sp, void (*setup)(void))
{
    int pid, res;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        if (setup)
            setup();

        sigh_syscall_on_stack(SYS_kill, getpid(), sig, sp);
        _exit(sigh_count != 1);
    }

    res = sigh_wait_end(pid);

    if (res)
        printf("The child ended with: %d, expected: %d\n", res, -SIGSEGV);

    DEVSHELL_CMD_ASSERT(res == 0 || res == -SIGSEGV);
    return res == 0;
}

/* The same, but the signal comes while the process is in user mode */
static void sigh_stack_run_in_loop(void (*setup)(void))
{
    int pid, res;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        if (setup)
            setup();

        sigh_stack_loop();
    }

    usleep(50 * 1000);
    kill(pid, SIGUSR1);
    res = sigh_wait_end(pid);
    printf("In user mode: %d, expected: %d\n", res, -SIGSEGV);
    DEVSHELL_CMD_ASSERT(res == -SIGSEGV);
}

static void sigh_stack_use_fpu(void)
{
    static volatile double num = 1.5;
    num *= 2;
}

/*
 * Test what happens if there is no room on the stack for a signal handler: the
 * process is killed by SIGSEGV, no matter what it does with that signal.
 */
int cmd_sigh_stack(int argc, char **argv)
{
    const size_t page_size = getpagesize();
    int rc, runs = 0;
    bool res;
    char *p;

    sigh_install(SIGUSR1, &sigh_count_handler);

    /* The stack begins after a page that is not there */
    p = mmap(NULL,
             3 * page_size,
             PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS,
             -1,
             0);
    DEVSHELL_CMD_ASSERT(p != (void *)-1);
    rc = munmap(p, page_size);
    DEVSHELL_CMD_ASSERT(rc == 0);

    p += page_size;
    memset(p, 0, 2 * page_size);

    for (int i = 0; i < ARRAY_SIZE(sigh_stack_segv); i++) {

        printf("%s\n", sigh_stack_segv[i].name);
        res = sigh_stack_run(SIGUSR1, (void *)64, sigh_stack_segv[i].setup);
        DEVSHELL_CMD_ASSERT(!res);
        res = sigh_stack_run(SIGUSR1, p + 32, sigh_stack_segv[i].setup);
        DEVSHELL_CMD_ASSERT(!res);
        sigh_stack_run_in_loop(sigh_stack_segv[i].setup);
    }

    printf("No room for the handler of SIGSEGV\n");
    res = sigh_stack_run(SIGSEGV, (void *)64, &sigh_stack_segv_handled);
    DEVSHELL_CMD_ASSERT(!res);

    /*
     * Nothing can be in the first page. This range includes the size that the
     * frame has on each architecture, without the FPU registers: in that case,
     * the address of the frame is NULL.
     */
    for (ulong sp = 80; sp <= 352; sp += 16) {
        res = sigh_stack_run(SIGUSR1, TO_PTR(sp), NULL);
        DEVSHELL_CMD_ASSERT(!res);
    }

    for (int off = 0; off < 1024; off += 16)
        runs += sigh_stack_run(SIGUSR1, p + off, NULL);

    printf("The handler has run %d times\n", runs);

    /* Now the FPU registers go there too: at times, just they have no room */
    for (int off = 0; off < 1024; off += 64)
        sigh_stack_run(SIGUSR1, p + off, &sigh_stack_use_fpu);

    res = sigh_stack_run(SIGUSR1, p + 2 * page_size - 16, NULL);
    DEVSHELL_CMD_ASSERT(res);
    return 0;
}

/* Stay in user mode until the handler of SIGUSR1 has run */
static void sigh_switch_child(void)
{
    for (u32 i = 0; i < 2000 * 1000 * 1000 && !sigh_count; i++) { }
    _exit(sigh_count);
}

/*
 * Test that a signal handler has nothing to do with the system call of another
 * process, interrupted in the middle of a copy from user memory.
 *
 * Here, execve() reads a long array of pointers, without a NULL at the end: it
 * goes on until a page that is not there, and it fails with EFAULT. That's what
 * this process does all the time, while its child is in user mode and has a
 * signal to take. So, when a tick of the timer gives the CPU to the child, the
 * kernel writes the frame of the signal in the middle of that copy. After that,
 * the copy has to go on, and to end in the same way.
 */
int cmd_sigh_switch(int argc, char **argv)
{
    const size_t page_size = getpagesize();
    const size_t len = 16 * page_size;
    int pid, rc, wstatus;
    char **args;

    args = mmap(NULL,
                len + page_size,
                PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS,
                -1,
                0);
    DEVSHELL_CMD_ASSERT(args != (void *)-1);
    rc = munmap((char *)args + len, page_size);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (size_t i = 0; i < len / sizeof(args[0]); i++)
        args[i] = "arg";

    sigh_install(SIGUSR1, &sigh_count_handler);

    for (int i = 0; i < 3; i++) {

        pid = fork();
        DEVSHELL_CMD_ASSERT(pid >= 0);

        if (!pid)
            sigh_switch_child();

        usleep(1000); /* let it start: when we wake up, it loses the CPU */
        rc = kill(pid, SIGUSR1);
        DEVSHELL_CMD_ASSERT(rc == 0);

        do {
            rc = execve(get_devshell_path(), args, NULL);
            DEVSHELL_CMD_ASSERT(rc == -1 && errno == EFAULT);
            rc = waitpid(pid, &wstatus, WNOHANG);
        } while (!rc);

        DEVSHELL_CMD_ASSERT(rc == pid);
        DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 1);
    }

    sigh_install(SIGUSR1, SIG_DFL);
    return 0;
}
