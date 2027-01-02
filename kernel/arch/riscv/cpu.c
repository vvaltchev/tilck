/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_mm.h>
#include <tilck/common/basic_defs.h>
#include <tilck/common/assert.h>
#include <tilck/common/printk.h>
#include <tilck/common/string_util.h>
#include <tilck/common/utils.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/fault_resumable.h>
#include <tilck/kernel/interrupts.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/kmalloc.h>

void handle_inst_illegal_fault_int(regs_t *r, const char *fault_name);
void asm_save_fpu(void *buf);
void asm_restore_fpu(void *buf);

struct riscv_fpu_regs {
    u64 f[32];
    u32 fcsr;
};

/* Among the others, the first FPU instruction of a task, since execve() */
static void handle_inst_illegal_fpu_fault(regs_t *r)
{
    const int int_num = r->int_num;
    struct task *curr = get_curr_task();
    arch_task_members_t *const arch_fields = get_task_arch_fields(curr);

    if (!regs_in_usermode(r))
        goto normal_illegal_fault;

    if (r->sstatus & SR_FS)
        goto normal_illegal_fault;

    if (!riscv_cpu_features.isa_exts.f &&
        !riscv_cpu_features.isa_exts.d &&
        !riscv_cpu_features.isa_exts.q)
        goto normal_illegal_fault;

    ASSERT(!is_preemption_enabled()); /* Thanks to fault_entry() */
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

    if (arch_fields->fpu_regs)
        goto normal_illegal_fault;

    /* If there is no memory, the task still does not use the FPU */
    if (!allocate_fpu_regs(arch_fields))
        return handle_user_out_of_mem(r);

#endif

    /*
     * The FPU has still what another task left there: load the initial state.
     * From now on, the registers belong to this task.
     */
    restore_current_fpu_regs(false);
    arch_fields->fpu_in_use = true;
    r->sstatus |= SR_FS;
    return;

normal_illegal_fault:
    handle_inst_illegal_fault_int(r, riscv_exception_names[int_num]);
}

void enable_cpu_features(void)
{
    get_cpu_features();
    hw_fpu_disable();
    set_fault_handler(EXC_INST_ILLEGAL, handle_inst_illegal_fpu_fault);
}

static struct riscv_fpu_regs fpu_kernel_regs;

u32 get_fpu_regs_size(void)
{
    return sizeof(struct riscv_fpu_regs);
}

void save_current_fpu_regs(bool in_kernel)
{
    arch_task_members_t *arch_fields;
    void *buf;

    if (UNLIKELY(in_panic()))
        return;

    arch_fields = get_task_arch_fields(get_curr_task());
    buf = in_kernel ? &fpu_kernel_regs : arch_fields->fpu_regs;

    ASSERT(buf != NULL);
    asm_save_fpu(buf);
}

void restore_fpu_regs(void *task, bool in_kernel)
{
    arch_task_members_t *arch_fields;
    void *buf;

    if (UNLIKELY(in_panic()))
        return;

    arch_fields = get_task_arch_fields((struct task *)task);
    buf = in_kernel ? &fpu_kernel_regs : arch_fields->fpu_regs;

    ASSERT(buf != NULL);
    asm_restore_fpu(buf);
}

void restore_current_fpu_regs(bool in_kernel)
{
    restore_fpu_regs(get_curr_task(), in_kernel);
}

/*
 * Set the initial state of the FPU registers, the one that a new program finds:
 * all of them are 0. In fcsr, that is to round to the nearest value.
 */
void reset_fpu_regs(arch_task_members_t *arch_fields)
{
    bzero(arch_fields->fpu_regs, sizeof(struct riscv_fpu_regs));
}

/*
 * Can the registers in the buffer, which come from a program, be loaded? Yes,
 * all the values are good for the CPU. In fcsr, a program can set the same bits
 * with an instruction, and the CPU ignores the ones that it doesn't have.
 */
bool can_load_fpu_regs(arch_task_members_t *arch_fields)
{
    return true;
}

bool allocate_fpu_regs(arch_task_members_t *arch_fields)
{
    ASSERT(arch_fields->fpu_regs == NULL);

    arch_fields->fpu_regs = kzalloc_obj(struct riscv_fpu_regs);

    if (!arch_fields->fpu_regs)
        return false;

    return true;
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

void init_fpu_memcpy(void)
{
    /* STUB function: do nothing */
}

