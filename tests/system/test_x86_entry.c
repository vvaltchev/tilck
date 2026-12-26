/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/syscall.h>

#include "devshell.h"
#include "sysenter.h"
#include "test_common.h"

/*
 * The two ways to make a system call on i386, `int $0x80` and `sysenter`, with
 * signals and with the flags that any program can set by itself. With `int`,
 * the CPU saves the registers of the program, and clears the flags TF and NT.
 * With `sysenter`, it does neither. All of these tests pass on Linux too.
 */

#if defined(__i386__)

/* What the kernel expects on the user stack, with the return address first */
#define X86_BEFORE_SYSENTER     "pushl $1f\n\t"                       \
                                "pushl %%ecx\n\t"                     \
                                "pushl %%edx\n\t"                     \
                                "pushl %%ebp\n\t"                     \
                                "movl %%esp, %%ebp\n\t"

#define X86_SYSENTER            "sysenter\n\t"                        \
                                "1:\n\t"

static volatile int x86_sig_count;

static void x86_sig_handler(int sig)
{
    x86_sig_count++;
}

/* A handler runs on the way out, and the program finds all its registers */
static void sysenter_sig_regs(void)
{
    const int pid = getpid();
    long a = SYS_kill, b = pid, c = SIGUSR1;
    long d = 0x0d0d0d0d, si = 0x51515151, di = 0x71717171;

    sigh_install(SIGUSR1, &x86_sig_handler);

    asmVolatile(X86_BEFORE_SYSENTER
                X86_SYSENTER
                : "+a" (a), "+b" (b), "+c" (c), "+d" (d), "+S" (si), "+D" (di)
                : /* no other input */
                : "memory", "cc");

    printf("ret: %ld, handlers: %d, ebx: %#lx, ecx: %#lx, edx: %#lx, "
           "esi: %#lx, edi: %#lx\n", a, x86_sig_count, b, c, d, si, di);

    DEVSHELL_CMD_ASSERT(a == 0);
    DEVSHELL_CMD_ASSERT(x86_sig_count == 1);
    DEVSHELL_CMD_ASSERT(b == pid && c == SIGUSR1 && d == 0x0d0d0d0d);
    DEVSHELL_CMD_ASSERT(si == 0x51515151 && di == 0x71717171);
}

/* The handler does not change what the interrupted system call returns */
static void sysenter_sig_suspend(void)
{
    ulong empty_set[2] = {0};
    int rc;

    sigh_install(SIGUSR1, &x86_sig_handler);
    sigh_set_mask(SIG_BIT(SIGUSR1));
    kill(getpid(), SIGUSR1);
    DEVSHELL_CMD_ASSERT(x86_sig_count == 0);

    rc = sysenter_call2(SYS_rt_sigsuspend, empty_set, 8);
    DEVSHELL_CMD_ASSERT(rc == -EINTR);
    DEVSHELL_CMD_ASSERT(x86_sig_count == 1);
    sigh_check_mask("After sigsuspend()", SIG_BIT(SIGUSR1));
}

/*
 * The child of a fork() made with sysenter starts from there. On Tilck, the
 * signal is usually there before the child runs for the first time.
 */
static void sysenter_sig_fork(void)
{
    int pid, rc, wstatus;

    sigh_install(SIGUSR1, &x86_sig_handler);
    pid = sysenter_call0(SYS_fork);
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        for (int i = 0; i < 1000 && !x86_sig_count; i++)
            usleep(1000);

        _exit(x86_sig_count != 1);
    }

    kill(pid, SIGUSR1);
    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
    DEVSHELL_CMD_ASSERT(x86_sig_count == 0);
}

/* Test the signals that come on the way out of a system call with sysenter */
int cmd_sysenter_sig(int argc, char **argv)
{
    sigh_run("Registers", &sysenter_sig_regs, 0);
    sigh_run("Interrupted call", &sysenter_sig_suspend, 0);
    sigh_run("Child of fork()", &sysenter_sig_fork, 0);
    return 0;
}

/* args: the number of the system call and its six arguments */
static long x86_sysenter_call6(const long args[7])
{
    long rc;

    asmVolatile("pushl %%ebp\n\t"
                "movl 24(%%eax), %%ebp\n\t"
                "movl (%%eax), %%eax\n\t"
                X86_BEFORE_SYSENTER
                X86_SYSENTER
                "popl %%ebp\n\t"
                : "=a" (rc)
                : "a" (args), "b" (args[1]), "c" (args[2]), "d" (args[3]),
                  "S" (args[4]), "D" (args[5])
                : "memory", "cc");

    return rc;
}

/* The program has nothing at the address where its stack should be */
static void x86_sysenter_bad_stack(void)
{
    asmVolatile("movl $16, %%ebp\n\t"
                "sysenter\n\t"
                : /* no output */
                : "a" (SYS_mmap2), "b" (0), "c" (PAGE_SIZE), "d" (PROT_READ),
                  "S" (MAP_PRIVATE | MAP_ANONYMOUS), "D" (-1)
                : "memory", "cc");
}

/*
 * Test the sixth argument of a system call made with sysenter: it's in ebp, but
 * that register is also the only way to tell where the stack is. So, it goes on
 * the stack.
 */
int cmd_sysenter_6th(int argc, char **argv)
{
    static const char path[] = "/tmp/sysenter_6th";
    static char page[PAGE_SIZE];
    int fd, rc;

    fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(fd >= 0);

    for (int i = 0; i < 4; i++) {
        memset(page, 'a' + i, sizeof(page));
        rc = write(fd, page, sizeof(page));
        DEVSHELL_CMD_ASSERT(rc == sizeof(page));
    }

    for (int i = 0; i < 4; i++) {

        const long args[7] = {
            SYS_mmap2, 0, PAGE_SIZE, PROT_READ, MAP_SHARED, fd, i,
        };

        const long res = x86_sysenter_call6(args);
        const bool failed = (ulong)res >= -4095ul;
        const char *const ptr = failed ? "?" : (const char *)res;

        printf("mmap2() at the page %d: %#lx, '%c'\n", i, res, *ptr);
        DEVSHELL_CMD_ASSERT(!failed);
        DEVSHELL_CMD_ASSERT(ptr[0] == 'a' + i);
        DEVSHELL_CMD_ASSERT(ptr[PAGE_SIZE - 1] == 'a' + i);
        rc = munmap((void *)res, PAGE_SIZE);
        DEVSHELL_CMD_ASSERT(rc == 0);
    }

    close(fd);
    unlink(path);
    sigh_run("Bad stack", &x86_sysenter_bad_stack, -SIGSEGV);
    return 0;
}

#define X86_FLAG_TF             0x100
#define X86_FLAG_DF             0x400
#define X86_FLAG_NT            0x4000
#define X86_FLAG_AC           0x40000
#define X86_FLAG_ID          0x200000

/*
 * Sleep for a while, so that other tasks run, in a system call made with the
 * flags `fl` set. Returns the flags that the program has after it.
 */
static ulong x86_sleep_with_flags(ulong fl, bool use_sysenter)
{
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 20 * 1000 * 1000 };
    long rc = SYS_nanosleep;

    if (use_sysenter) {

        asmVolatile("pushf\n\t"
                    X86_BEFORE_SYSENTER
                    "pushf\n\t"
                    "orl %[fl], (%%esp)\n\t"
                    "popf\n\t"
                    X86_SYSENTER
                    "pushf\n\t"
                    "popl %[fl]\n\t"
                    "popf\n\t"
                    : "+a" (rc), [fl] "+S" (fl)
                    : "b" (&ts), "c" (0)
                    : "memory", "cc");

    } else {

        asmVolatile("pushf\n\t"
                    "pushf\n\t"
                    "orl %[fl], (%%esp)\n\t"
                    "popf\n\t"
                    "int $0x80\n\t"
                    "pushf\n\t"
                    "popl %[fl]\n\t"
                    "popf\n\t"
                    : "+a" (rc), [fl] "+S" (fl)
                    : "b" (&ts), "c" (0)
                    : "memory", "cc");
    }

    DEVSHELL_CMD_ASSERT(rc == 0);
    return fl;
}

/* With NT set, `iret` is the return from a nested task: there is none */
static void x86_iret_with_nt(void)
{
    asmVolatile("pushf\n\t"
                "pushl %%cs\n\t"
                "pushl $1f\n\t"
                "pushf\n\t"
                "orl %[nt], (%%esp)\n\t"
                "popf\n\t"
                "iret\n\t"
                "1:\n\t"
                : /* no output */
                : [nt] "r" (X86_FLAG_NT)
                : "memory", "cc");
}

/* Uses the CPU in user mode, for two seconds at most, until it's killed */
static void x86_spin(void)
{
    const time_t end = time(NULL) + 2;

    while (time(NULL) < end) {
        for (volatile int i = 0; i < 1000 * 1000; i++) { }
    }
}

/*
 * Test that the kernel is not disturbed by the flags of a program, NT first,
 * and that the program finds them as they were. While it sleeps, the kernel has
 * to go back to another process, that was interrupted in user mode.
 */
int cmd_x86_flags(int argc, char **argv)
{
    static const struct {
        const char *name;
        ulong val;
    } flags[] = {
        { "NT", X86_FLAG_NT },
        { "DF", X86_FLAG_DF },
        { "AC", X86_FLAG_AC },
        { "ID", X86_FLAG_ID },
    };

    int pid, rc, wstatus;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        x86_spin();
        _exit(0);
    }

    usleep(20 * 1000); /* let it start */

    for (int i = 0; i < ARRAY_SIZE(flags); i++) {

        const ulong val = flags[i].val;
        const ulong fl1 = x86_sleep_with_flags(val, false);
        const ulong fl2 = x86_sleep_with_flags(val, true);

        printf("%s: after int 0x80: %#lx, after sysenter: %#lx\n",
               flags[i].name, fl1, fl2);

        DEVSHELL_CMD_ASSERT((fl1 & val) && (fl2 & val));
    }

    kill(pid, SIGKILL);
    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);

    sigh_run("iret with NT set", &x86_iret_with_nt, -SIGSEGV);
    return 0;
}

#define X86_TRAPS_MAX           16

#define X86_SET_TF              "pushf\n\t"                           \
                                "orl $0x100, (%%esp)\n\t"             \
                                "popf\n\t"

#define X86_CLEAR_TF            "pushf\n\t"                           \
                                "andl $~0x100, (%%esp)\n\t"           \
                                "popf\n\t"

/* How far the traced code was, at each trap */
static volatile int x86_step;
static volatile int x86_traps[X86_TRAPS_MAX];
static volatile int x86_traps_count;
static volatile ulong x86_flags_in_trap;

static void x86_trap_handler(int sig)
{
    ulong flags;

    asmVolatile("pushf\n\t"
                "pop %0\n\t"
                : "=r" (flags));

    if (x86_traps_count == X86_TRAPS_MAX)
        _exit(1);

    x86_flags_in_trap |= flags;
    x86_traps[x86_traps_count++] = x86_step;
}

static void x86_check_traps(const int *expected, int count)
{
    printf("Traps: %d, expected: %d. Steps:", x86_traps_count, count);

    for (int i = 0; i < x86_traps_count; i++)
        printf(" %d", x86_traps[i]);

    printf("\n");
    DEVSHELL_CMD_ASSERT(!(x86_flags_in_trap & X86_FLAG_TF));
    DEVSHELL_CMD_ASSERT(x86_traps_count == count);

    for (int i = 0; i < count; i++)
        DEVSHELL_CMD_ASSERT(x86_traps[i] == expected[i]);
}

static void x86_trace_code(void)
{
    asmVolatile(X86_SET_TF
                "incl %0\n\t"
                "incl %0\n\t"
                X86_CLEAR_TF
                "incl %0\n\t"
                : "+m" (x86_step)
                : /* no other input */
                : "memory", "cc");
}

static void x86_trap_ignored(void)
{
    signal(SIGTRAP, SIG_IGN);
    x86_trace_code();
}

static void x86_trap_blocked(void)
{
    sigh_install(SIGTRAP, &x86_trap_handler);
    sigh_set_mask(SIG_BIT(SIGTRAP));
    x86_trace_code();
}

/* A trap after each instruction, from the second one after `popf` */
static void x86_trap_handled(void)
{
    static const int expected[] = { 1, 2, 2, 2, 2 };

    sigh_install(SIGTRAP, &x86_trap_handler);
    x86_trace_code();
    x86_check_traps(expected, ARRAY_SIZE(expected));
}

/* No trap in the system call, nor right after it */
static void x86_trap_int80(void)
{
    static const int expected[] = { 1, 2, 2, 2, 2 };
    long rc = SYS_getpid;

    sigh_install(SIGTRAP, &x86_trap_handler);

    asmVolatile(X86_SET_TF
                "int $0x80\n\t"
                "incl %1\n\t"
                "incl %1\n\t"
                X86_CLEAR_TF
                : "+a" (rc), "+m" (x86_step)
                : /* no other input */
                : "memory", "cc");

    DEVSHELL_CMD_ASSERT(rc == getpid());
    x86_check_traps(expected, ARRAY_SIZE(expected));
}

/* The four traps at the step 0 are in the vdso, that sysexit returns to */
static void x86_trap_sysenter(void)
{
    static const int expected[] = { 0, 0, 0, 0, 1, 2, 2, 2, 2 };
    long rc = SYS_getpid;

    sigh_install(SIGTRAP, &x86_trap_handler);

    asmVolatile(X86_BEFORE_SYSENTER
                X86_SET_TF
                X86_SYSENTER
                "incl %1\n\t"
                "incl %1\n\t"
                X86_CLEAR_TF
                : "+a" (rc), "+m" (x86_step)
                : /* no other input */
                : "memory", "cc");

    DEVSHELL_CMD_ASSERT(rc == getpid());
    x86_check_traps(expected, ARRAY_SIZE(expected));
}

/*
 * The instruction that raises the debug exception by itself: `int1`. A real
 * CPU does that, and so does QEMU with KVM: the process gets SIGTRAP. The CPU
 * that QEMU emulates when there is no KVM, as in CI, takes it for an invalid
 * instruction: there, the same program gets SIGILL. What the kernel has to do
 * is the same in both cases: end the process, and go on.
 */
static void x86_trap_int1(void)
{
    int pid, wstatus, rc;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        asmVolatile(".byte 0xf1\n\t");
        exit(0);
    }

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFSIGNALED(wstatus));

    printf("The instruction int1: killed by signal %d\n", WTERMSIG(wstatus));
    rc = WTERMSIG(wstatus);
    DEVSHELL_CMD_ASSERT(rc == SIGTRAP || rc == SIGILL);
}

/* Test the trap flag: the CPU raises an exception after each instruction */
int cmd_x86_trap(int argc, char **argv)
{
    sigh_run("Trap flag, no handler", &x86_trace_code, -SIGTRAP);
    sigh_run("Trap flag, SIGTRAP ignored", &x86_trap_ignored, -SIGTRAP);
    sigh_run("Trap flag, SIGTRAP blocked", &x86_trap_blocked, -SIGTRAP);
    sigh_run("Trap flag, with a handler", &x86_trap_handled, 0);
    sigh_run("Trap flag and int 0x80", &x86_trap_int80, 0);
    sigh_run("Trap flag and sysenter", &x86_trap_sysenter, 0);
    x86_trap_int1();
    return 0;
}

/*
 * Exceptions that a program raises and that no fault handler of the kernel
 * claims. Each of them used to stop the kernel; now the process gets a signal,
 * the one that Linux sends (measured). The ones the kernel already handled
 * (division by zero, invalid opcode, general protection) have their own tests:
 * sigfpe, sigill, sigsegv*.
 */

/* Out of bounds (#BR, 5): the index is below the lower bound */
static void x86_fault_bound(void)
{
    volatile int bounds[2] = { 10, 20 };
    int idx = 0;

    asmVolatile("bound %1, %0" : : "m" (bounds), "r" (idx) : "cc");
}

/* Overflow (#OF, 4): `into` after an add that sets the overflow flag */
static void x86_fault_into(void)
{
    asmVolatile("movl $0x7fffffff, %%eax\n\t"
                "addl $1, %%eax\n\t"
                "into\n\t"
                : /* no output */
                : /* no input */
                : "eax", "cc");
}

#define X86_MXCSR_DEFAULT           0x1f80
#define X86_MXCSR_ZE                (1u << 2)      /* it has happened */
#define X86_MXCSR_ZM                (1u << 9)      /* it's masked */

/*
 * Let the others use the FPU: the kernel, that draws the text with it when the
 * console is on the framebuffer, and another process, that masks everything.
 */
static void x86_let_others_use_fpu(void)
{
    static const u32 mxcsr = X86_MXCSR_DEFAULT;
    static const char lines[100] = { [0 ... 99] = '\n' };
    int fd, pid, rc;

    fd = open("/dev/tty1", O_WRONLY | O_NOCTTY);

    if (fd >= 0) {
        rc = write(fd, lines, sizeof(lines));
        DEVSHELL_CMD_ASSERT(rc == sizeof(lines));
        close(fd);
    }

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        asmVolatile("fninit\n\t"
                    "ldmxcsr %0\n\t"
                    : /* no output */
                    : "m" (mxcsr));
        _exit(0);
    }

    rc = waitpid(pid, NULL, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
}

/*
 * A division by zero with SSE (#XM, 19), after that exception is unmasked.
 *
 * The CPU that QEMU emulates when there is no KVM, as in CI, never raises this
 * exception: it just sets the bit that says that it has happened. In that case,
 * check that it was still unmasked: that's what the kernel has to take care of.
 */
static void x86_fault_sse(void)
{
    u32 mxcsr = X86_MXCSR_DEFAULT & ~X86_MXCSR_ZM;
    int pid, wstatus, rc;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        asmVolatile("ldmxcsr %0" : : "m" (mxcsr));
        x86_let_others_use_fpu();

        asmVolatile("movl $0x3f800000, %%eax\n\t"
                    "movd %%eax, %%xmm0\n\t"
                    "xorps %%xmm1, %%xmm1\n\t"
                    "divss %%xmm1, %%xmm0\n\t"
                    "stmxcsr %0\n\t"
                    : "=m" (mxcsr)
                    : /* no input */
                    : "eax");

        printf("No signal, mxcsr: %#x\n", mxcsr);
        exit(!(mxcsr & X86_MXCSR_ZE) || (mxcsr & X86_MXCSR_ZM));
    }

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);

    rc = WIFSIGNALED(wstatus) ? -WTERMSIG(wstatus) : WEXITSTATUS(wstatus);
    printf("Division by zero (SSE): %d, expected: %d\n", rc, -SIGFPE);
    DEVSHELL_CMD_ASSERT(rc == -SIGFPE || rc == 0);
}

/* The same with the x87 FPU (#MF, 16) */
static void x86_fault_x87(void)
{
    static const u16 fcw = 0x37f & ~(1u << 2);

    asmVolatile("fldcw %0" : : "m" (fcw));
    x86_let_others_use_fpu();

    asmVolatile("fld1\n\t"
                "fldz\n\t"
                "fdivrp\n\t"
                "fwait\n\t");
}

int cmd_x86_faults(int argc, char **argv)
{
    sigh_run("Out of bounds (bound)", &x86_fault_bound, -SIGSEGV);
    sigh_run("Overflow (into)", &x86_fault_into, -SIGSEGV);
    x86_fault_sse();
    sigh_run("Division by zero (x87)", &x86_fault_x87, -SIGFPE);
    return 0;
}

#else

int cmd_sysenter_sig(int argc, char **argv)
{
    printf("No sysenter on this architecture: skip\n");
    return 0;
}

int cmd_sysenter_6th(int argc, char **argv)
{
    printf("No sysenter on this architecture: skip\n");
    return 0;
}

int cmd_x86_flags(int argc, char **argv)
{
    printf("Not on x86 (32 bit): skip\n");
    return 0;
}

int cmd_x86_trap(int argc, char **argv)
{
    printf("Not on x86 (32 bit): skip\n");
    return 0;
}

int cmd_x86_faults(int argc, char **argv)
{
    printf("Not on x86 (32 bit): skip\n");
    return 0;
}

#endif /* defined(__i386__) */
