/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_mm.h>

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/syscall.h>

#include "devshell.h"
#include "sysenter.h"
#include "test_common.h"

/*
 * The FPU registers of a process, included the ones that control the rounding
 * and the exceptions: no matter what the other processes and the kernel do with
 * the FPU, a process finds there what it left. The code that the compiler emits
 * uses those registers too. So, each test sets all of them, makes a system call
 * and reads them back, all in a single block of assembly. These tests pass on
 * Linux too.
 */

/*
 * What fpu_run() does in user mode: it sets `in_loop` and waits for `done`, and
 * it doesn't call the kernel in between.
 */
struct fpu_wait {
    volatile int in_loop;
    volatile int done;
};

STATIC_ASSERT(OFFSET_OF(struct fpu_wait, done) == 4);

/* What a signal handler does to the registers saved in its frame */
struct fpu_forge {

    const char *what;
    int off;                 /* from the beginning of the FPU registers */
    int len;
    u32 flip;                /* the bits to flip, in each word of 32 bits */
    int expected;            /* enum fpu_forge_end, or -SIGSEGV: killed */
};

/* How a process goes on, after a handler that has changed its frame */
enum fpu_forge_end {
    fpu_forge_end_same,      /* its FPU registers are the same as before */
    fpu_forge_end_initial,   /* they have their initial values */
    fpu_forge_end_other,
};

#if defined(__i386__)

#include <cpuid.h>

struct fpu_state {

    /* What fxsave writes, in 32-bit mode */
    u16 fcw;                 /* control: rounding, precision and exceptions */
    u16 fsw;
    u16 ftw;                 /* a bit for each register that is not empty */
    u16 unused1[9];
    u32 mxcsr;               /* the same as `fcw`, for the SSE registers */
    u32 mxcsr_mask;
    u8 st[8][16];            /* 10 bytes used of each */
    u8 xmm[8][16];
    u8 unused2[224];

    /* With AVX, each xmm register is the lower half of a ymm one */
    u8 ymm_high[8][16];
    u32 has_avx;

} ALIGNED_AT(16);

STATIC_ASSERT(OFFSET_OF(struct fpu_state, ymm_high) == 512);
STATIC_ASSERT(OFFSET_OF(struct fpu_state, has_avx) == 640);

#define SYS_FPU_FORK                  SYS_fork
#define SYS_FPU_FORK_ARG              0

/* Can a program use the ymm registers, for the CPU and for the kernel? */
static bool fpu_has_avx(void)
{
    const u32 mask = bit_AVX | bit_OSXSAVE;
    u32 a, b, c, d;

    if (!__get_cpuid(1, &a, &b, &c, &d) || (c & mask) != mask)
        return false;

    asmVolatile("xgetbv" : "=a" (a), "=d" (d) : "c" (0));
    return (a & 6) == 6;
}

/* `s` is in esi */
#define FPU_LOAD_YMM(n, off)                                          \
    "vinsertf128 $1, " #off "(%%esi), %%ymm" #n ", %%ymm" #n "\n\t"

/* `s` is in edi */
#define FPU_SAVE_YMM(n, off)                                          \
    "vextractf128 $1, %%ymm" #n ", " #off "(%%edi)\n\t"

#define FPU_ALL_YMM(op)                                               \
    op(0, 512) op(1, 528) op(2, 544) op(3, 560)                       \
    op(4, 576) op(5, 592) op(6, 608) op(7, 624)

/*
 * All the registers have a value that is not the default one. The control ones:
 * round towards zero, and a division by zero is a signal and not infinite.
 */
static void fpu_fill_state(struct fpu_state *s, int seed)
{
    bzero(s, sizeof(*s));
    s->fcw = 0x0f7b;
    s->ftw = 0xff;
    s->mxcsr = 0x7d80;
    memset(s->xmm, seed, sizeof(s->xmm));
    memset(s->ymm_high, seed + 8, sizeof(s->ymm_high));
    s->has_avx = fpu_has_avx();

    for (int i = 0; i < 8; i++) {

        /* A valid number, or the CPU could change it */
        memset(s->st[i], seed + i, 7);
        s->st[i][7] = 0x80;
        s->st[i][8] = 0xff;
        s->st[i][9] = 0x3f;
    }
}

static bool fpu_is_default_control(const struct fpu_state *s)
{
    printf("fcw: %#x, mxcsr: %#x\n", s->fcw, s->mxcsr);
    return s->fcw == 0x37f && s->mxcsr == 0x1f80;
}

static bool fpu_same_state(const struct fpu_state *a, const struct fpu_state *b)
{
    bool same = a->fcw == b->fcw && a->mxcsr == b->mxcsr && a->ftw == b->ftw;

    for (int i = 0; i < 8; i++) {
        same = same && !memcmp(a->st[i], b->st[i], 10);
        same = same && !memcmp(a->xmm[i], b->xmm[i], 16);

        if (a->has_avx)
            same = same && !memcmp(a->ymm_high[i], b->ymm_high[i], 16);
    }

    if (!same) {
        printf("fcw: %#x, %#x; mxcsr: %#x, %#x; ftw: %#x, %#x; "
               "st0: %#x, %#x; xmm0: %#x, %#x; ymm0: %#x, %#x\n",
               a->fcw, b->fcw, a->mxcsr, b->mxcsr, a->ftw, b->ftw,
               a->st[0][0], b->st[0][0], a->xmm[0][0], b->xmm[0][0],
               a->ymm_high[0][0], b->ymm_high[0][0]);
    }

    return same;
}

/* Is there any data register of `b` with the value that it has in `a` ? */
static bool
fpu_any_same_reg(const struct fpu_state *a, const struct fpu_state *b)
{
    for (int i = 0; i < 8; i++) {

        if (!memcmp(a->st[i], b->st[i], 10))
            return true;

        if (!memcmp(a->xmm[i], b->xmm[i], 16))
            return true;

        if (a->has_avx && !memcmp(a->ymm_high[i], b->ymm_high[i], 16))
            return true;
    }

    return false;
}

/* Back to the state that the C code expects */
static void fpu_reset(void)
{
    static const u32 mxcsr = 0x1f80;

    asmVolatile("fninit\n\t"
                "ldmxcsr %0\n\t"
                : /* no output */
                : "m" (mxcsr));
}

/*
 * Set all the registers, make a system call, wait in user mode as `wait` says,
 * and read the registers.
 */
static NO_INLINE long
fpu_run(const struct fpu_state *before,
        struct fpu_state *after,
        long n,
        long a1,
        const void *a2,
        long a3,
        struct fpu_wait *wait)
{
    asmVolatile("fxrstor (%%esi)\n\t"
                "cmpl $0, 640(%%esi)\n\t"
                "je 1f\n\t"
                FPU_ALL_YMM(FPU_LOAD_YMM)
                "1:\n\t"
                "int $0x80\n\t"
                "movl %[wait], %%ecx\n\t"
                "movl $1, (%%ecx)\n\t"
                "2:\n\t"
                "cmpl $0, 4(%%ecx)\n\t"
                "je 2b\n\t"
                "fxsave (%%edi)\n\t"
                "cmpl $0, 640(%%esi)\n\t"
                "je 3f\n\t"
                FPU_ALL_YMM(FPU_SAVE_YMM)
                "3:\n\t"
                : "+a" (n), "+c" (a2)
                : "b" (a1), "d" (a3), "S" (before), "D" (after),
                  [wait] "m" (wait)
                : "memory", "cc");

    fpu_reset();
    return n;
}

/* How many bytes Tilck saves on the stack, for a signal handler */
static int fpu_frame_size(void)
{
    return fpu_has_avx() ? 832 : 512;
}

/* Is that what the kernel has saved of the registers in `s` ? */
static bool fpu_is_saved_state(const void *ptr, const struct fpu_state *s)
{
    return !memcmp(ptr + OFFSET_OF(struct fpu_state, xmm), s->xmm, 128);
}

static const struct fpu_forge fpu_forges[] = {

    /* What can be loaded */
    { "The data registers",        28, 388, 0xffffffff, fpu_forge_end_other },
    { "XSTATE_BV: no AVX state",  512,   4, 0x00000004, fpu_forge_end_other },

    /* What cannot */
    { "MXCSR: reserved bits",      24,   4, 0xffff0000, -SIGSEGV            },
    { "XSTATE_BV: other states",  512,   4, 0xfffffff8, -SIGSEGV            },
    { "XSTATE_BV: second half",   516,   4, 0xffffffff, -SIGSEGV            },
    { "XCOMP_BV: some states",    520,   4, 0x00000007, -SIGSEGV            },
    { "XCOMP_BV: other format",   524,   4, 0x80000000, -SIGSEGV            },
    { "XSAVE: bytes 16 to 23",    528,   8, 0xffffffff, -SIGSEGV            },
    { "XSAVE: bytes 24 to 63",    536,  40, 0xffffffff, -SIGSEGV            },
};

static NO_INLINE void fpu_read_state(struct fpu_state *s)
{
    s->has_avx = fpu_has_avx();

    asmVolatile("fxsave (%%edi)\n\t"
                "cmpl $0, 640(%%edi)\n\t"
                "je 1f\n\t"
                FPU_ALL_YMM(FPU_SAVE_YMM)
                "1:\n\t"
                : /* no output */
                : "D" (s)
                : "memory", "cc");
}

#elif defined(__riscv) && __riscv_xlen == 64

struct fpu_state {
    u64 f[32];
    u64 fcsr;                /* control: rounding and exceptions */
};

#define SYS_FPU_FORK                  SYS_clone
#define SYS_FPU_FORK_ARG              SIGCHLD

/* `ins` is fld or fsd, and t0 points to a struct fpu_state */
#define FPU_ALL_REGS(ins)                                             \
    ins " f0,    0(t0)\n\t" ins " f1,    8(t0)\n\t"                   \
    ins " f2,   16(t0)\n\t" ins " f3,   24(t0)\n\t"                   \
    ins " f4,   32(t0)\n\t" ins " f5,   40(t0)\n\t"                   \
    ins " f6,   48(t0)\n\t" ins " f7,   56(t0)\n\t"                   \
    ins " f8,   64(t0)\n\t" ins " f9,   72(t0)\n\t"                   \
    ins " f10,  80(t0)\n\t" ins " f11,  88(t0)\n\t"                   \
    ins " f12,  96(t0)\n\t" ins " f13, 104(t0)\n\t"                   \
    ins " f14, 112(t0)\n\t" ins " f15, 120(t0)\n\t"                   \
    ins " f16, 128(t0)\n\t" ins " f17, 136(t0)\n\t"                   \
    ins " f18, 144(t0)\n\t" ins " f19, 152(t0)\n\t"                   \
    ins " f20, 160(t0)\n\t" ins " f21, 168(t0)\n\t"                   \
    ins " f22, 176(t0)\n\t" ins " f23, 184(t0)\n\t"                   \
    ins " f24, 192(t0)\n\t" ins " f25, 200(t0)\n\t"                   \
    ins " f26, 208(t0)\n\t" ins " f27, 216(t0)\n\t"                   \
    ins " f28, 224(t0)\n\t" ins " f29, 232(t0)\n\t"                   \
    ins " f30, 240(t0)\n\t" ins " f31, 248(t0)\n\t"

/* Round up, and an exception that has occurred already (inexact result) */
static void fpu_fill_state(struct fpu_state *s, int seed)
{
    for (int i = 0; i < 32; i++)
        s->f[i] = 0x4000000000000000ull + ((u64)seed << 32) + i;

    s->fcsr = (3 << 5) | 1;
}

static bool fpu_is_default_control(const struct fpu_state *s)
{
    printf("fcsr: %#lx\n", (ulong)s->fcsr);
    return s->fcsr == 0;
}

static bool fpu_same_state(const struct fpu_state *a, const struct fpu_state *b)
{
    const bool same = !memcmp(a, b, sizeof(*a));

    if (!same)
        printf("fcsr: %#lx, %#lx; f0: %#lx, %#lx\n",
               (ulong)a->fcsr, (ulong)b->fcsr, (ulong)a->f[0], (ulong)b->f[0]);

    return same;
}

/* Is there any data register of `b` with the value that it has in `a` ? */
static bool
fpu_any_same_reg(const struct fpu_state *a, const struct fpu_state *b)
{
    for (int i = 0; i < 32; i++) {
        if (a->f[i] == b->f[i])
            return true;
    }

    return false;
}

/*
 * Set all the registers, make a system call, wait in user mode as `wait` says,
 * and read the registers.
 */
static NO_INLINE long
fpu_run(const struct fpu_state *before,
        struct fpu_state *after,
        long n,
        long a1,
        const void *a2,
        long a3,
        struct fpu_wait *wait)
{
    register long r_a0 __asm__("a0") = a1;
    register const void *r_a1 __asm__("a1") = a2;
    register long r_a2 __asm__("a2") = a3;
    register long r_a7 __asm__("a7") = n;
    register const struct fpu_state *r_s2 __asm__("s2") = before;
    register struct fpu_state *r_s3 __asm__("s3") = after;
    register struct fpu_wait *r_s4 __asm__("s4") = wait;

    asmVolatile("mv t0, s2\n\t"
                FPU_ALL_REGS("fld")
                "ld t1, 256(t0)\n\t"
                "fscsr t1\n\t"
                "ecall\n\t"
                "li t1, 1\n\t"
                "sw t1, 0(s4)\n\t"
                "1:\n\t"
                "lw t1, 4(s4)\n\t"
                "beqz t1, 1b\n\t"
                "mv t0, s3\n\t"
                FPU_ALL_REGS("fsd")
                "frcsr t1\n\t"
                "sd t1, 256(t0)\n\t"
                "fscsr zero\n\t"
                : "+r" (r_a0), "+r" (r_s4)
                : "r" (r_a1), "r" (r_a2), "r" (r_a7), "r" (r_s2), "r" (r_s3)
                : "memory", "t0", "t1",
                  "f0", "f1", "f2", "f3", "f4", "f5", "f6", "f7",
                  "f8", "f9", "f10", "f11", "f12", "f13", "f14", "f15",
                  "f16", "f17", "f18", "f19", "f20", "f21", "f22", "f23",
                  "f24", "f25", "f26", "f27", "f28", "f29", "f30", "f31");

    return r_a0;
}

/* How many bytes Tilck saves on the stack, for a signal handler */
static int fpu_frame_size(void)
{
    return 264;
}

/* Is that what the kernel has saved of the registers in `s` ? */
static bool fpu_is_saved_state(const void *ptr, const struct fpu_state *s)
{
    return !memcmp(ptr, s->f, sizeof(s->f));
}

/* All the values can be loaded, and the CPU ignores the bits that it lacks */
static const struct fpu_forge fpu_forges[] = {
    { "The data registers",     0, 256, 0xffffffff, fpu_forge_end_other },
    { "fcsr: reserved bits",  256,   4, 0xffffff00, fpu_forge_end_same  },
};

static NO_INLINE void fpu_read_state(struct fpu_state *s)
{
    asmVolatile("mv t0, %0\n\t"
                FPU_ALL_REGS("fsd")
                "frcsr t1\n\t"
                "sd t1, 256(t0)\n\t"
                : /* no output */
                : "r" (s)
                : "memory", "t0", "t1");
}

#endif /* defined(__i386__) */

#if defined(__i386__) || (defined(__riscv) && __riscv_xlen == 64)

/* Nothing to wait for */
static struct fpu_wait fpu_no_wait = { .done = 1 };

/* Set all the registers, make a system call and read them */
static long
fpu_syscall(const struct fpu_state *before,
            struct fpu_state *after,
            long n,
            long a1,
            const void *a2,
            long a3)
{
    return fpu_run(before, after, n, a1, a2, a3, &fpu_no_wait);
}

/* One side of the test: `rfd` and `wfd` are the ends of two different pipes */
static bool fpu_wait_side(int seed, int rfd, int wfd)
{
    struct fpu_state before, after;
    char c = 0;
    long rc;

    fpu_fill_state(&before, seed);

    for (int i = 0; i < 50; i++) {

        rc = write(wfd, &c, 1);
        DEVSHELL_CMD_ASSERT(rc == 1);

        /* The other side is not here yet: this has to wait for it */
        rc = fpu_syscall(&before, &after, SYS_read, rfd, &c, 1);
        DEVSHELL_CMD_ASSERT(rc == 1);

        if (!fpu_same_state(&before, &after)) {
            printf("FAIL: round %d of the process %d\n", i, getpid());
            return false;
        }
    }

    return true;
}

/*
 * Test that a process that waits in a system call finds its FPU registers after
 * that, while another process uses the FPU.
 */
int cmd_fpu_wait(int argc, char **argv)
{
    int pid, rc, wstatus, p1[2], p2[2];
    bool ok;

    rc = pipe(p1);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = pipe(p2);
    DEVSHELL_CMD_ASSERT(rc == 0);

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        close(p1[0]);
        close(p2[1]);
        _exit(!fpu_wait_side(0x51, p2[0], p1[1]));
    }

    /* If a side fails, the other one gets an error, and does not wait */
    signal(SIGPIPE, SIG_IGN);
    close(p1[1]);
    close(p2[0]);
    ok = fpu_wait_side(0xa2, p1[0], p2[1]);

    close(p1[0]);
    close(p2[1]);

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(ok);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
    return 0;
}

/*
 * Test that a process finds its FPU registers after a write() on the console,
 * which makes the kernel use the FPU if the console is on the framebuffer.
 */
int cmd_fpu_console(int argc, char **argv)
{
    static const char lines[100] = { [0 ... 99] = '\n' };
    struct fpu_state before, after;
    long rc;
    int fd;

    fd = open("/dev/tty1", O_WRONLY | O_NOCTTY);

    if (fd < 0) {
        printf("[SKIP]: there is no video console\n");
        return 0;
    }

    fpu_fill_state(&before, 0x77);

    for (int i = 0; i < 10; i++) {
        rc = fpu_syscall(&before, &after, SYS_write, fd, lines, sizeof(lines));
        DEVSHELL_CMD_ASSERT(rc == sizeof(lines));
        DEVSHELL_CMD_ASSERT(fpu_same_state(&before, &after));
    }

    close(fd);
    return 0;
}

/* Test that the child of fork() has the FPU registers of its parent */
int cmd_fpu_fork(int argc, char **argv)
{
    struct fpu_state before, after, child_before;
    int pid, rc, wstatus;

    fpu_fill_state(&before, 0x33);
    pid = fpu_syscall(&before, &after, SYS_FPU_FORK, SYS_FPU_FORK_ARG, NULL, 0);
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        if (!fpu_same_state(&before, &after)) {
            printf("FAIL: in the child\n");
            _exit(1);
        }

        /* From now on, they are its own: wait while the parent uses the FPU */
        fpu_fill_state(&child_before, 0x44);
        fpu_syscall(&child_before, &after, SYS_sched_yield, 0, NULL, 0);
        _exit(!fpu_same_state(&child_before, &after));
    }

    DEVSHELL_CMD_ASSERT(fpu_same_state(&before, &after));
    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
    return 0;
}

/*
 * Runs the same command in a new program, which has not used the FPU yet. The
 * program exits with `expected`, or it's killed by that signal, if negative.
 */
static void fpu_run_new_program(char *cmd, int expected)
{
    char *const argv[] = { "devshell", "-c", cmd, "child", NULL };
    int pid, rc, wstatus;

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        execve(get_devshell_path(), argv, shell_env);
        _exit(1);
    }

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);

    rc = WIFSIGNALED(wstatus) ? -WTERMSIG(wstatus) : WEXITSTATUS(wstatus);
    printf("New program: %d, expected: %d\n", rc, expected);
    DEVSHELL_CMD_ASSERT(rc == expected);
}

static int fpu_exec_child(void)
{
    struct fpu_state old, curr;

    fpu_read_state(&curr);
    fpu_fill_state(&old, 0x66);
    DEVSHELL_CMD_ASSERT(fpu_is_default_control(&curr));
    DEVSHELL_CMD_ASSERT(!fpu_any_same_reg(&old, &curr));
    return 0;
}

/*
 * Test that a new program starts with the default values in the FPU registers,
 * and not with what another program left there.
 */
int cmd_fpu_exec(int argc, char **argv)
{
    static char *const child_argv[] =
    {
        "devshell", "-c", "fpu_exec", "child", NULL,
    };

    struct fpu_state before, after;
    int pid, rc, wstatus;

    if (argc > 0 && !strcmp(argv[0], "child"))
        return fpu_exec_child();

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        fpu_fill_state(&before, 0x66);
        fpu_syscall(&before,
                    &after,
                    SYS_execve,
                    (long)get_devshell_path(),
                    child_argv,
                    (long)shell_env);

        _exit(1);
    }

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
    return 0;
}

static int fpu_oom_child(void)
{
    struct fpu_state curr;
    int rc;

    bzero(&curr, sizeof(curr));        /* the stack is ours, after this */
    rc = sysenter_call2(TILCK_CMD_SYSCALL,
                        TILCK_CMD_CALL_FUNC_0,
                        "test_fail_next_fpu_regs");

    DEVSHELL_CMD_ASSERT(rc == 0);
    fpu_read_state(&curr);
    return 0;
}

/*
 * The first FPU instruction of a program, when there is no memory for its FPU
 * registers. It kills the program, as the write to a page to copy does.
 */
int cmd_fpu_oom(int argc, char **argv)
{
    long used_mem;

    if (argc > 0 && !strcmp(argv[0], "child"))
        return fpu_oom_child();

    /* The second one tells if the functions of the kernel can be called */
    if (!DEBUG_CHECKS || !get_kernel_used_mem(&used_mem)) {
        printf("The kernel's allocations cannot fail here: test skipped\n");
        return 0;
    }

    if (FORK_NO_COW) {
        printf("With FORK_NO_COW, each task has that memory: test skipped\n");
        return 0;
    }

    fpu_run_new_program("fpu_oom", -SIGKILL);
    return 0;
}

/* An address that is not there: see fpu_sigh_handler() */
#define FPU_BAD_ADDR                  ((struct fpu_wait *)0xabc)

static volatile int fpu_sigh_done;             /* the handler has run */
static struct fpu_state fpu_sigh_entry;        /* what it has found */
static ulong *volatile fpu_sigh_stack_end;
static void (*volatile fpu_sigh_extra)(void);  /* something else to do there */
static sigjmp_buf fpu_sigh_jump_buf;
static volatile int fpu_sigh_fork_pid;
static struct fpu_wait *fpu_sigh_wait;         /* shared with a child */

/* Leaves other values in all the registers */
static void fpu_use(int seed)
{
    struct fpu_state s, unused;

    fpu_fill_state(&s, seed);
    fpu_syscall(&s, &unused, SYS_getpid, 0, NULL, 0);
}

static void fpu_sigh_handler(int sig)
{
    void (*const extra)(void) = fpu_sigh_extra;

    fpu_read_state(&fpu_sigh_entry);
    fpu_use(0x5a);

    if (sig == SIGSEGV) {

        /*
         * The bad address is in a register of the interrupted code, so it's in
         * the frame of this handler too: put a good one there.
         */
        for (ulong *p = __builtin_frame_address(0); p < fpu_sigh_stack_end; p++)
            if (*p == (ulong)FPU_BAD_ADDR)
                *p = (ulong)&fpu_no_wait;
    }

    if (extra) {
        fpu_sigh_extra = NULL;
        extra();
    }

    fpu_sigh_done = 1;

    if (fpu_sigh_wait)
        fpu_sigh_wait->done = 1;
}

/*
 * Get a signal during a system call, or after it, and check that its handler
 * has not changed any register.
 */
static void
fpu_sigh_check(const char *what, long n, int sig, struct fpu_wait *wait)
{
    struct fpu_state before, after;

    printf("%s\n", what);
    fpu_sigh_stack_end = __builtin_frame_address(0);
    fpu_fill_state(&before, 0x33);
    fpu_run(&before, &after, n, getpid(), TO_PTR(sig), 0, wait);

    DEVSHELL_CMD_ASSERT(fpu_sigh_done);
    DEVSHELL_CMD_ASSERT(fpu_same_state(&before, &after));
    fpu_sigh_done = 0;

    /* Linux does this on x86. On riscv, nobody has measured what it does */
#if defined(__riscv)
    if (!running_on_tilck())
        return;
#endif

    DEVSHELL_CMD_ASSERT(fpu_is_default_control(&fpu_sigh_entry));
    DEVSHELL_CMD_ASSERT(!fpu_any_same_reg(&before, &fpu_sigh_entry));
}

static void fpu_sigh_check_kill(const char *what)
{
    fpu_sigh_check(what, SYS_kill, SIGUSR1, &fpu_no_wait);
}

/*
 * The signal comes from another process, while this one is in the loop of
 * fpu_run(). To be sure of that, the loop says it in some memory that the two
 * share: with a system call, the signal could come before the end of it.
 */
static void fpu_sigh_check_user_mode(void)
{
    static const char path[] = "/tmp/fpu_sigh";
    const size_t size = sizeof(*fpu_sigh_wait);
    const int prot = PROT_READ | PROT_WRITE;
    const int parent_pid = getpid();
    int pid, fd, rc;

    fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    rc = ftruncate(fd, size);
    DEVSHELL_CMD_ASSERT(rc == 0);
    fpu_sigh_wait = mmap(NULL, size, prot, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(fpu_sigh_wait != (void *)-1);

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {

        fpu_use(0x77);

        while (!fpu_sigh_wait->in_loop) {

            if (getppid() != parent_pid)
                _exit(1); /* it has failed */

            sched_yield();
        }

        kill(parent_pid, SIGUSR1);
        _exit(0);
    }

    fpu_sigh_check("In user mode", SYS_getpid, 0, fpu_sigh_wait);
    rc = waitpid(pid, NULL, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);

    rc = munmap(fpu_sigh_wait, size);
    DEVSHELL_CMD_ASSERT(rc == 0);
    fpu_sigh_wait = NULL;
    close(fd);
    unlink(path);
}

static void fpu_sigh_extra_nested(void)
{
    sigh_set_mask(0);
    fpu_sigh_check_kill("In another handler");
}

static void fpu_sigh_extra_fork(void)
{
    fpu_sigh_fork_pid = fork();
    DEVSHELL_CMD_ASSERT(fpu_sigh_fork_pid >= 0);
}

static void fpu_sigh_extra_jump(void)
{
    siglongjmp(fpu_sigh_jump_buf, 1);
}

/* The handler is the first one to use the FPU, in this program */
static int fpu_sigh_child(void)
{
    struct fpu_state in_handler, curr;

    fpu_fill_state(&in_handler, 0x5a);
    sigh_install(SIGUSR1, &fpu_sigh_handler);
    syscall(SYS_kill, getpid(), SIGUSR1);
    fpu_read_state(&curr);

    DEVSHELL_CMD_ASSERT(fpu_sigh_done);
    DEVSHELL_CMD_ASSERT(fpu_is_default_control(&curr));
    DEVSHELL_CMD_ASSERT(!fpu_any_same_reg(&in_handler, &curr));
    return 0;
}

/*
 * Test that a signal handler can use the FPU, and that the code that it has
 * interrupted finds its own registers after that.
 */
int cmd_fpu_sigh(int argc, char **argv)
{
    int rc, wstatus;

    if (argc > 0 && !strcmp(argv[0], "child"))
        return fpu_sigh_child();

    sigh_install(SIGUSR1, &fpu_sigh_handler);
    sigh_install(SIGSEGV, &fpu_sigh_handler);

    fpu_sigh_check_kill("In a system call");
    fpu_sigh_check("After a fault", SYS_getpid, 0, FPU_BAD_ADDR);
    fpu_sigh_check_user_mode();

    fpu_sigh_extra = &fpu_sigh_extra_nested;
    fpu_sigh_check_kill("With another handler inside");

    fpu_sigh_extra = &fpu_sigh_extra_jump;

    if (!sigsetjmp(fpu_sigh_jump_buf, 1))
        fpu_sigh_check_kill("The handler calls siglongjmp()");

    fpu_sigh_check_kill("After siglongjmp()");

    /* Both of the processes return from the handler */
    fpu_sigh_extra = &fpu_sigh_extra_fork;
    fpu_sigh_check_kill("The handler calls fork()");

    if (!fpu_sigh_fork_pid)
        _exit(0);

    rc = waitpid(fpu_sigh_fork_pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == fpu_sigh_fork_pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);

    printf("The handler is the first one to use the FPU\n");
    fpu_run_new_program("fpu_sigh", 0);
    return 0;
}

static struct fpu_forge fpu_forge;
static struct fpu_state fpu_forge_before;

static void fpu_forge_handler(int sig)
{
    void *p = __builtin_frame_address(0);

    while (!fpu_is_saved_state(p, &fpu_forge_before))
        p += sizeof(ulong);

    for (int i = 0; i < fpu_forge.len; i += 4)
        *(u32 *)(p + fpu_forge.off + i) ^= fpu_forge.flip;
}

static enum fpu_forge_end fpu_forge_child(void)
{
    struct fpu_state after;

    sigh_install(SIGUSR1, &fpu_forge_handler);
    fpu_fill_state(&fpu_forge_before, 0x33);
    fpu_syscall(&fpu_forge_before,
                &after,
                SYS_kill,
                getpid(),
                TO_PTR(SIGUSR1),
                0);

    if (fpu_same_state(&fpu_forge_before, &after))
        return fpu_forge_end_same;

    if (fpu_any_same_reg(&fpu_forge_before, &after))
        return fpu_forge_end_other;

    return fpu_is_default_control(&after)
            ? fpu_forge_end_initial
            : fpu_forge_end_other;
}

static void fpu_forge_run(const struct fpu_forge *f)
{
    int pid, rc, wstatus;

    fpu_forge = *f;
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid)
        _exit(fpu_forge_child());

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);

    rc = WIFSIGNALED(wstatus) ? -WTERMSIG(wstatus) : WEXITSTATUS(wstatus);
    printf("%s: %d, expected: %d\n", f->what, rc, f->expected);
    DEVSHELL_CMD_ASSERT(rc == f->expected);
}

/* The stack of a handler: it begins in the middle of this buffer */
static u8 fpu_frame_stack[4096] ALIGNED_AT(16);

/*
 * The frame of a process that does not use the FPU, at the end of its stack:
 * the last word is the size of the FPU registers, and after them there is what
 * the process wants.
 */
static void fpu_frame_add_regs(int sig)
{
    ((ulong *)(void *)(fpu_frame_stack + 2048))[-1] = (ulong)fpu_frame_size();
}

static int fpu_frame_child(void)
{
    struct fpu_state bad, curr;

    memset(&bad, 0xff, sizeof(bad));
    memset(fpu_frame_stack, 0xff, sizeof(fpu_frame_stack));
    sigh_install(SIGUSR1, &fpu_frame_add_regs);

    sigh_syscall_on_stack(SYS_kill, getpid(), SIGUSR1, fpu_frame_stack + 2048);
    fpu_read_state(&curr);

    DEVSHELL_CMD_ASSERT(fpu_is_default_control(&curr));
    DEVSHELL_CMD_ASSERT(!fpu_any_same_reg(&bad, &curr));
    return 0;
}

static u8 *fpu_frame_sp;     /* the frame ends here: see the function below */
static u8 *fpu_frame_hole;   /* the beginning of the last page of that stack */

/* Of the FPU registers in the frame, leaves the first part, with bad values */
static void fpu_frame_cut_regs(int sig)
{
    u8 *const regs = fpu_frame_sp - (fpu_frame_size() + 15) / 16 * 16;

    memset(regs, 0xff, (size_t)(fpu_frame_hole - regs));
    munmap(fpu_frame_hole, getpagesize());
}

static void fpu_frame_cut_child(void)
{
    const size_t page_size = getpagesize();

    u8 *const p = mmap(NULL,
                       3 * page_size,
                       PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS,
                       -1,
                       0);

    DEVSHELL_CMD_ASSERT(p != (void *)-1);
    sigh_install(SIGUSR1, &fpu_frame_cut_regs);
    fpu_use(0x33);

    fpu_frame_hole = p + 2 * page_size;
    fpu_frame_sp = fpu_frame_hole + 208;
    sigh_syscall_on_stack(SYS_kill, getpid(), SIGUSR1, fpu_frame_sp);
}

/*
 * Test that a signal handler can write anything where the kernel has saved the
 * FPU registers: if the CPU cannot load that, just the process is killed.
 */
int cmd_fpu_frame(int argc, char **argv)
{
    const int size = fpu_frame_size();
    const int size_off = -(int)sizeof(ulong);

    const struct fpu_forge sizes[] = {
        { "Size: 0",    size_off, 4, size,              fpu_forge_end_initial },
        { "Size: less", size_off, 4, size ^ (size - 8), -SIGSEGV              },
        { "Size: more", size_off, 4, size ^ (size + 8), -SIGSEGV              },
        { "Size: huge", size_off, 4, 0x80000000,        -SIGSEGV              },
    };

    if (argc > 0 && !strcmp(argv[0], "child"))
        return fpu_frame_child();

    for (int i = 0; i < ARRAY_SIZE(fpu_forges); i++) {
        if (fpu_forges[i].off < size)
            fpu_forge_run(&fpu_forges[i]);
    }

    sigh_run("Cut in two", &fpu_frame_cut_child, -SIGSEGV);

    if (!running_on_tilck())
        return 0; /* the rest is about the frame of Tilck */

    for (int i = 0; i < ARRAY_SIZE(sizes); i++)
        fpu_forge_run(&sizes[i]);

    printf("FPU registers for a program that does not use them\n");
    fpu_run_new_program("fpu_frame", 0);
    return 0;
}

#else

int cmd_fpu_wait(int argc, char **argv)
{
    printf("Not implemented on this architecture: skip\n");
    return 0;
}

int cmd_fpu_console(int argc, char **argv)
{
    printf("Not implemented on this architecture: skip\n");
    return 0;
}

int cmd_fpu_fork(int argc, char **argv)
{
    printf("Not implemented on this architecture: skip\n");
    return 0;
}

int cmd_fpu_exec(int argc, char **argv)
{
    printf("Not implemented on this architecture: skip\n");
    return 0;
}

int cmd_fpu_oom(int argc, char **argv)
{
    printf("Not implemented on this architecture: skip\n");
    return 0;
}

int cmd_fpu_sigh(int argc, char **argv)
{
    printf("Not implemented on this architecture: skip\n");
    return 0;
}

int cmd_fpu_frame(int argc, char **argv)
{
    printf("Not implemented on this architecture: skip\n");
    return 0;
}

#endif /* defined(__i386__) || defined(__riscv) */
