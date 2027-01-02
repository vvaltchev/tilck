/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/syscall.h>

#include "devshell.h"
#include "test_common.h"

/*
 * The FPU registers of a process, included the ones that control the rounding
 * and the exceptions: no matter what the other processes and the kernel do with
 * the FPU, a process finds there what it left. The code that the compiler emits
 * uses those registers too. So, each test sets all of them, makes a system call
 * and reads them back, all in a single block of assembly. These tests pass on
 * Linux too.
 */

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

static NO_INLINE long
fpu_syscall(const struct fpu_state *before,
            struct fpu_state *after,
            long n,
            long a1,
            const void *a2,
            long a3)
{
    asmVolatile("fxrstor (%%esi)\n\t"
                "cmpl $0, 640(%%esi)\n\t"
                "je 1f\n\t"
                FPU_ALL_YMM(FPU_LOAD_YMM)
                "1:\n\t"
                "int $0x80\n\t"
                "fxsave (%%edi)\n\t"
                "cmpl $0, 640(%%esi)\n\t"
                "je 2f\n\t"
                FPU_ALL_YMM(FPU_SAVE_YMM)
                "2:\n\t"
                : "+a" (n)
                : "b" (a1), "c" (a2), "d" (a3), "S" (before), "D" (after)
                : "memory", "cc");

    fpu_reset();
    return n;
}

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

static NO_INLINE long
fpu_syscall(const struct fpu_state *before,
            struct fpu_state *after,
            long n,
            long a1,
            const void *a2,
            long a3)
{
    register long r_a0 __asm__("a0") = a1;
    register const void *r_a1 __asm__("a1") = a2;
    register long r_a2 __asm__("a2") = a3;
    register long r_a7 __asm__("a7") = n;
    register const struct fpu_state *r_s2 __asm__("s2") = before;
    register struct fpu_state *r_s3 __asm__("s3") = after;

    asmVolatile("mv t0, s2\n\t"
                FPU_ALL_REGS("fld")
                "ld t1, 256(t0)\n\t"
                "fscsr t1\n\t"
                "ecall\n\t"
                "mv t0, s3\n\t"
                FPU_ALL_REGS("fsd")
                "frcsr t1\n\t"
                "sd t1, 256(t0)\n\t"
                "fscsr zero\n\t"
                : "+r" (r_a0)
                : "r" (r_a1), "r" (r_a2), "r" (r_a7), "r" (r_s2), "r" (r_s3)
                : "memory", "t0", "t1",
                  "f0", "f1", "f2", "f3", "f4", "f5", "f6", "f7",
                  "f8", "f9", "f10", "f11", "f12", "f13", "f14", "f15",
                  "f16", "f17", "f18", "f19", "f20", "f21", "f22", "f23",
                  "f24", "f25", "f26", "f27", "f28", "f29", "f30", "f31");

    return r_a0;
}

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

#endif /* defined(__i386__) || defined(__riscv) */
