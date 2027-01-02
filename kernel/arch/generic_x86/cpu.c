/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_mm.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/utils.h>
#include <tilck/common/arch/generic_x86/cpu_features.h>

#include <tilck/kernel/process.h>
#include <tilck/kernel/fault_resumable.h>
#include <tilck/kernel/interrupts.h>
#include <tilck/kernel/hal.h>

extern const char *x86_exception_names[32];

void asm_enable_osxsave(void);
void asm_enable_sse(void);
void asm_enable_avx(void);
static void handle_no_coproc_fault(regs_t *r);

#define CPU_FXSAVE_AREA_SIZE       512
#define CPU_XSAVE_MAX_AREA_SIZE   1024
#define CPU_XSAVE_AREA_ALIGN        64          /* FXSAVE needs just 16 */

static char fpu_kernel_regs[CPU_XSAVE_MAX_AREA_SIZE]
    ALIGNED_AT(CPU_XSAVE_AREA_ALIGN);

/*
 * The size of the buffer where the FPU registers of a task are saved: the same
 * for all the tasks. With AVX, it's what the CPU says: see enable_avx().
 */
static u32 fpu_regs_size = CPU_FXSAVE_AREA_SIZE;

/* The beginning of the area that both FXSAVE and XSAVE use */
struct x86_fpu_area_head {
    u16 fcw;                     /* x87: control word */
    u16 unused[11];
    u32 mxcsr;                   /* SSE: control and status register */
    u32 mxcsr_mask;              /* the bits that the CPU has in `mxcsr` */
};

STATIC_ASSERT(OFFSET_OF(struct x86_fpu_area_head, mxcsr) == 24);

/* In the area of XSAVE, this comes after the part that FXSAVE uses too */
struct x86_xsave_header {
    u64 xstate_bv;               /* the states in the area: see XCR0 */
    u64 reserved[7];             /* 0, in the format that we use */
};

/* The bits of MXCSR that can be set: with any other one, a load is a fault */
static u32 mxcsr_mask;

static u32 get_mxcsr_mask(void)
{
    const struct x86_fpu_area_head *const head = (void *)fpu_kernel_regs;

    /* The first CPUs with SSE don't write the mask: this is the one of them */
    const u32 default_mask = 0xffbf;

    save_current_fpu_regs(true);
    return head->mxcsr_mask ? head->mxcsr_mask : default_mask;
}

static bool enable_sse(void)
{
    u32 res = fault_resumable_call(ALL_FAULTS_MASK, &asm_enable_sse, 0);

    if (res) {

        u32 n = get_first_set_bit_index32(res);

        printk("CPU: Enable SSE failed: fault %i [%s]\n",
               n, x86_exception_names[n]);

        return false;
    }

    const char *max_sse = "SSE 1";
    x86_cpu_features.can_use_sse = true;
    mxcsr_mask = get_mxcsr_mask();

    if (x86_cpu_features.edx1.sse2) {
        x86_cpu_features.can_use_sse2 = true;
        max_sse = "SSE 2";
    }

    if (x86_cpu_features.ecx1.sse3)
        max_sse = "SSE 3";

    if (x86_cpu_features.ecx1.ssse3)
        max_sse = "SSE 3+ (ssse 3)";

    if (x86_cpu_features.ecx1.sse4_1) {
        max_sse = "SSE 4.1";
        x86_cpu_features.can_use_sse4_1 = true;
    }

    if (x86_cpu_features.ecx1.sse4_2)
        max_sse = "SSE 4.2";

    printk("CPU: %s enabled\n", max_sse);
    return true;
}

static bool enable_osxsave(void)
{
    u32 res = fault_resumable_call(ALL_FAULTS_MASK, &asm_enable_osxsave, 0);

    if (res) {

        u32 n = get_first_set_bit_index32(res);

        printk("CPU: Enable OSXSAVE failed: fault %i [%s]\n",
               n, x86_exception_names[n]);

        return false;
    }

    return true;
}

/*
 * How many bytes XSAVE writes. It depends on the states that are enabled: three
 * of them here, x87, SSE and AVX, and they take 832 bytes.
 */
static u32 get_xsave_area_size(void)
{
    u32 a, b, c, d;

    cpuid(0xd, &a, &b, &c, &d);

    if (b <= CPU_FXSAVE_AREA_SIZE || b > CPU_XSAVE_MAX_AREA_SIZE)
        panic("CPU: unexpected size of the XSAVE area: %u", b);

    return b;
}

static bool enable_avx(void)
{
    u32 res = fault_resumable_call(ALL_FAULTS_MASK, &asm_enable_avx, 0);

    if (res) {

        u32 n = get_first_set_bit_index32(res);

        printk("CPU: Enable AVX failed: fault %i [%s]\n",
               n, x86_exception_names[n]);

        return false;
    }

    fpu_regs_size = get_xsave_area_size();
    x86_cpu_features.can_use_avx = true;

    if (x86_cpu_features.avx2) {
        x86_cpu_features.can_use_avx2 = true;
        printk("CPU: AVX 2 enabled\n");
    } else {
        printk("CPU: AVX 1 enabled\n");
    }

    return true;
}

void init_pat(void)
{
    u64 pat = rdmsr(MSR_IA32_PAT);
    u8 *entries = (u8 *)&pat;

    entries[7] = MEM_TYPE_WC;

    wrmsr(MSR_IA32_PAT, pat);
    printk("CPU: PAT initialized\n");
}

void enable_cpu_features(void)
{
    if (!x86_cpu_features.initialized)
        get_cpu_features();

    if (x86_cpu_features.edx1.sse && x86_cpu_features.edx1.fxsr) {
        if (!enable_sse())
            goto out;
    }

    if (x86_cpu_features.ecx1.xsave) {

        if (!enable_osxsave())
            goto out;

        if (x86_cpu_features.ecx1.avx)
            if (!enable_avx())
                goto out;
    }

out:
    /*
     * Disable the FPU (any access to any x87 FPU/MMX/SSE/AVX register).
     *
     *    1. This prevents the kernel to access any such register
     *       unintentionally (without using fpu_context_begin/fpu_context_end to
     *       save the regs).
     *
     *    2. This prevents user space to access any such register without the
     *       kernel knowing about it. When FPU regs are used with TS = 0, the
     *       CPU triggers a "No coprocessor" fault. If the kernel wants to allow
     *       this to happen[1], it will set a flag in the struct task struct,
     *       enable the FPU and resume the process (thread) as if nothing
     *       happened (like for the COW case). Otherwise, the kernel will send
     *       a SIGFPE to the "guilty" process.
     *
     * NOTES
     * ----------------
     * [1] In Tilck, we'll allow user space FPU only in the case at least FXSAVE
     * is available (=> SSE is available). This makes Tilck simpler allowing us
     * to not having to save the "legacy x87 FPU" context using the "legacy FPU"
     * instructions. The newer FXSAVE and XSAVE save everything, including the
     * "legacy x87 FPU" state.
     */
    hw_fpu_disable();
    set_fault_handler(FAULT_NO_COPROC, handle_no_coproc_fault);

    if (x86_cpu_features.edx1.mtrr)
        enable_mtrr();

    if (x86_cpu_features.edx1.pat)
        init_pat();

    printk("CPU: Physical addr bits: %u\n", x86_cpu_features.phys_addr_bits);
}

u32 get_fpu_regs_size(void)
{
    return fpu_regs_size;
}

void save_current_fpu_regs(bool in_kernel)
{
    arch_task_members_t *arch_fields;
    void *buf;

    if (UNLIKELY(!x86_cpu_features.can_use_sse))
        return;

    if (UNLIKELY(in_panic()))
        return;

    arch_fields = get_task_arch_fields(get_curr_task());
    buf = in_kernel ? fpu_kernel_regs : arch_fields->fpu_regs;

    ASSERT(buf != NULL);

    if (x86_cpu_features.can_use_avx) {

        /*
         * In eax:edx we're supposed to specific which reg sets to save/restore
         * using a bitmask. Setting all bits to 1 works well to save/restore
         * "everything".
         */

        asmVolatile("xsave (%0)"
                    : /* no output */
                    : "r" (buf), "a" (-1), "d" (-1)
                    : /* no clobber */);
    } else {

        asmVolatile("fxsave (%0)"
                    : /* no output */
                    : "r" (buf)
                    : /* no clobber */);
    }
}

void restore_fpu_regs(void *task, bool in_kernel)
{
    arch_task_members_t *arch_fields;
    void *buf;

    if (UNLIKELY(!x86_cpu_features.can_use_sse))
        return;

    if (UNLIKELY(in_panic()))
        return;

    arch_fields = get_task_arch_fields((struct task *)task);
    buf = in_kernel ? fpu_kernel_regs : arch_fields->fpu_regs;

    ASSERT(buf != NULL);

    if (x86_cpu_features.can_use_avx) {

        asmVolatile("xrstor (%0)"
                    : /* no output */
                    : "r" (buf), "a" (-1), "d" (-1)
                    : /* no clobber */);

    } else {

        asmVolatile("fxrstor (%0)"
                    : /* no output */
                    : "r" (buf)
                    : /* no clobber */);
    }
}

void restore_current_fpu_regs(bool in_kernel)
{
    restore_fpu_regs(get_curr_task(), in_kernel);
}

/*
 * Set the initial state of the FPU registers, the one that a new program finds:
 * all of them are 0, except for the two that control the FPU: with a 0 there,
 * no exception would be masked. Their values are the ones that FNINIT sets in
 * the control word and that MXCSR has after a reset.
 */
void reset_fpu_regs(arch_task_members_t *arch_fields)
{
    struct x86_fpu_area_head *const head = arch_fields->fpu_regs;

    bzero(arch_fields->fpu_regs, fpu_regs_size);
    head->fcw = 0x37f;
    head->mxcsr = 0x1f80;
}

/*
 * Can the registers in the buffer, which come from a program, be loaded? With a
 * value that the CPU refuses, the load is a fault of the kernel. As on Linux,
 * these are not good:
 *
 *  - in MXCSR, a bit that the CPU doesn't have. XRSTOR loads it even if
 *    `xstate_bv` says that the area does not have the state of SSE;
 *
 *  - in the header of XSAVE, a state that is not enabled in XCR0, and anything
 *    but 0 in the rest. The CPU doesn't look at all of it, but it's reserved.
 *
 * All the other registers can have any value.
 */
bool can_load_fpu_regs(arch_task_members_t *arch_fields)
{
    const void *const fpu_regs = arch_fields->fpu_regs;
    const struct x86_fpu_area_head *const head = fpu_regs;
    const struct x86_xsave_header *const xsave =
        fpu_regs + CPU_FXSAVE_AREA_SIZE;

    if (head->mxcsr & ~mxcsr_mask)
        return false;

    if (!x86_cpu_features.can_use_avx)
        return true; /* FXSAVE: there is no header */

    if (xsave->xstate_bv & ~(u64)XCR0_ALL_USED)
        return false;

    for (int i = 0; i < ARRAY_SIZE(xsave->reserved); i++) {
        if (xsave->reserved[i])
            return false;
    }

    return true;
}

bool allocate_fpu_regs(arch_task_members_t *arch_fields)
{
    ASSERT(arch_fields->fpu_regs == NULL);

    arch_fields->fpu_regs =
        aligned_kmalloc(fpu_regs_size, CPU_XSAVE_AREA_ALIGN);

    if (!arch_fields->fpu_regs)
        return false;

    reset_fpu_regs(arch_fields);
    return true;
}

/* The first FPU instruction of a task, since the last execve() */
static void
handle_no_coproc_fault(regs_t *r)
{
    arch_task_members_t *const arch_fields =
        get_task_arch_fields(get_curr_task());

    if (!regs_in_usermode(r)) {
        panic("FPU instructions used in kernel outside an fpu_context!");
    }

    if (!x86_cpu_features.can_use_sse) {
        /*
         * TODO: send to the current process SIGFPE in this case.
         *
         * Probably for a long time, we won't support the use of legacy x87 FPU
         * instructions, in case the CPU is so old that it does not have SSE.
         * The reason is just to avoid implementing save/restore FPU registers
         * with x87 instructions. We already need to have 2 implementations:
         * for SSE (FXSAVE) and for AVX (XSAVE). Better avoid a 3rd one useful
         * only for machines produced before 1998.
         */

        panic("x87 FPU instructions not supported on CPUs without SSE");
    }

    ASSERT(!is_preemption_enabled()); /* Thanks to fault_entry() */
    ASSERT(!(r->custom_flags & REGS_FL_FPU_ENABLED));
    ASSERT(!arch_fields->fpu_in_use);

#if FORK_NO_COW

    ASSERT(arch_fields->fpu_regs != NULL);

    /*
     * With the current implementation, even when the fpu_regs are
     * pre-allocated tasks cannot by default use the FPU. This approach has PROs
     * and CONs.
     *
     *    PROs:
     *       - the kernel doesn't have to save/restore unnecessarily the FPU ctx
     *       - tasks using the FPU can be distinguished from the others
     *       - it is simpler to make fpu_regs pre-allocated work this way
     *
     *    CONs:
     *       - paying the overhead of a not-strictly necessary fault, once.
     */

#else

    /*
     * We can hit this fault at MOST once in the lifetime of a task. These
     * sanity checks ensures that, in no case, we allocated the fpu_regs
     * and then, for any reason, we scheduled the task with FPU disabled.
     */

    ASSERT(arch_fields->fpu_regs == NULL);

    /* If there is no memory, the task still does not use the FPU */
    if (!allocate_fpu_regs(arch_fields))
        return handle_user_out_of_mem(r);

#endif

    /*
     * The FPU has still what another task left there: load the initial state.
     * From now on, the registers belong to this task.
     */
    hw_fpu_enable();
    restore_current_fpu_regs(false);
    arch_fields->fpu_in_use = true;
    r->custom_flags |= REGS_FL_FPU_ENABLED;
}

/*
 * Guards the FPU registers while the kernel uses them, and `fpu_kernel_regs`,
 * where the values of the current task wait meanwhile: a task switch does not
 * save the ones of the kernel.
 */
static struct preempt_lock fpu_context_lock =
    STATIC_PREEMPT_LOCK(LRANK_FPU_CONTEXT);

static volatile bool in_fpu_context;

void fpu_context_begin(void)
{
    preempt_lock_acquire(&fpu_context_lock);

    /* NOTE: nested FPU contexts are NOT allowed (unless we're in panic) */

    if (LIKELY(!in_panic())) {
        ASSERT(!in_fpu_context);
    }

    in_fpu_context = true;
    hw_fpu_enable();
    save_current_fpu_regs(true);
}

void fpu_context_end(void)
{
    ASSERT(in_fpu_context);

    restore_current_fpu_regs(true);
    hw_fpu_disable();

    in_fpu_context = false;
    preempt_lock_release(&fpu_context_lock);
}
