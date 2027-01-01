/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_mm.h>
#include <tilck_gen_headers/config_debug.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/utils.h>
#include <tilck/common/unaligned.h>

#include <tilck/kernel/sched.h>
#include <tilck/kernel/process.h>
#include <tilck/kernel/process_mm.h>
#include <tilck/kernel/process_int.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/worker_thread.h>
#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/signal.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/syscalls.h>
#include <tilck/kernel/paging_hw.h>
#include <tilck/kernel/irq.h>
#include <tilck/kernel/user.h>
#include <tilck/kernel/vdso.h>
#include <tilck/kernel/switch.h>

#include <tilck/mods/tracing.h>

#include "gdt_int.h"

void soft_interrupt_resume(void);

//#define DEBUG_printk printk
#define DEBUG_printk(...)

STATIC_ASSERT(
    OFFSET_OF(struct task, fault_resume_regs) == TI_F_RESUME_RS_OFF
);
STATIC_ASSERT(
    OFFSET_OF(struct task, faults_resume_mask) == TI_FAULTS_MASK_OFF
);

STATIC_ASSERT(sizeof(struct task_and_process) <= 1024);

int setup_sig_handler(regs_t *r,
                      const ulong *mask,
                      ulong user_func,
                      int signum)
{
    /* As the instruction `call` leaves the stack: return address, argument */
    const ulong call_frame[2] = { post_sig_handler_user_vaddr, (ulong)signum };
    int rc;

    if ((rc = push_sig_frame(r, mask)))
        return rc;

    r->eip = user_func;

    /* Every C function expects DF clear, and no trap comes in a handler */
    r->eflags &= ~(EFLAGS_DF | EFLAGS_TF);
    r->useresp -= SIG_HANDLER_ALIGN_ADJUST + sizeof(call_frame);
    rc = copy_to_user(TO_PTR(r->useresp), call_frame, sizeof(call_frame));
    if (rc)
        return rc;

    /*
     * Check that the stack pointer + 4 is aligned at a 16-bytes boundary.
     * The reason for that +4 (word size) is that the stack must be aligned
     * BEFORE the call instruction, not after it. So, at the first instruction,
     * the callee will see its ESP in hex ending with a "c", like this:
     *
     *    0xbfffce2c             # if we add +4, it's aligned at 16
     *
     * and NOT like this:
     *
     *    0xbfffce20             # it's already aligned at 16
     */
    ASSERT(((r->useresp + sizeof(ulong)) & (USERMODE_STACK_ALIGN - 1)) == 0);
    return 0;
}

/*
 * Put back in `r` the registers that a signal handler has interrupted. `saved`
 * comes from the user stack: anything can be there. Therefore, take from it
 * just what user code can change by itself:
 *
 *  - the general registers, the instruction pointer and the stack pointer:
 *    with a bad value, the process gets a fault in user mode;
 *
 *  - the flags that the instructions set and test, the direction flag and the
 *    trap flag. Not the ones that give privileges (IOPL), nor any other.
 *
 * Everything else stays as it was when the task entered the kernel. For the
 * segment registers, that's what the process has now: they are loaded in kernel
 * mode, where a bad selector is a fault of the kernel. And custom_flags tells
 * if the task owns the FPU registers: it does since its first FPU instruction,
 * even if that was in the handler.
 */
void restore_interrupted_regs(regs_t *r, const regs_t *saved)
{
    const u32 fl_mask =
        EFLAGS_CF | EFLAGS_PF | EFLAGS_AF | EFLAGS_ZF | EFLAGS_SF | EFLAGS_TF |
        EFLAGS_DF | EFLAGS_OF;

    r->edi = saved->edi;
    r->esi = saved->esi;
    r->ebp = saved->ebp;
    r->ebx = saved->ebx;
    r->edx = saved->edx;
    r->ecx = saved->ecx;
    r->eax = saved->eax;

    r->eip = saved->eip;
    r->useresp = saved->useresp;
    r->eflags = (r->eflags & ~fl_mask) | (saved->eflags & fl_mask);
}

void
kthread_create_init_regs_arch(regs_t *r, void *func)
{
    *r = (regs_t) {
        .kernel_resume_eip = (ulong)&soft_interrupt_resume,
        .custom_flags = 0,
        .gs = X86_KERNEL_DATA_SEL,
        .fs = X86_KERNEL_DATA_SEL,
        .es = X86_KERNEL_DATA_SEL,
        .ds = X86_KERNEL_DATA_SEL,
        .edi = 0, .esi = 0, .ebp = 0, .esp = 0,
        .ebx = 0, .edx = 0, .ecx = 0, .eax = 0,
        .int_num = 0,
        .err_code = 0,
        .eip = (ulong)func,
        .cs = X86_KERNEL_CODE_SEL,
        .eflags = 0x2 /* reserved, should be always set */ | EFLAGS_IF,
        .useresp = 0,
        .ss = X86_KERNEL_DATA_SEL,
    };
}

void
kthread_create_setup_initial_stack(struct task *ti, regs_t *r, void *arg)
{
    /*
     * 1) Push into the stack, function's argument, `arg`.
     *
     * 2) Push the address of kthread_exit() into thread's stack in order to it
     *    to be called after thread's function returns. It's AS IF kthread_exit
     *    called the thread `func` with a CALL instruction before doing anything
     *    else. That allows the RET by `func` to jump at the begging of
     *    kthread_exit().
     *
     * 3) Reserve space for the regs on the stack
     * 4) Copy the actual regs to the new stack
     */

    push_on_stack((ulong **)&ti->state_regs, (ulong)arg);
    push_on_stack((ulong **)&ti->state_regs, (ulong)&kthread_exit);
    ti->state_regs = (void *)ti->state_regs - sizeof(regs_t) + 8;
    memcpy(ti->state_regs, r, sizeof(*r) - 8);
}

void
setup_usermode_task_regs(regs_t *r, void *entry, void *stack_addr)
{
    *r = (regs_t) {
        .kernel_resume_eip = (ulong)&soft_interrupt_resume,
        .custom_flags = 0,
        .gs = X86_USER_DATA_SEL,
        .fs = X86_USER_DATA_SEL,
        .es = X86_USER_DATA_SEL,
        .ds = X86_USER_DATA_SEL,
        .edi = 0, .esi = 0, .ebp = 0, .esp = 0,
        .ebx = 0, .edx = 0, .ecx = 0, .eax = 0,
        .int_num = 0,
        .err_code = 0,
        .eip = (ulong)entry,
        .cs = X86_USER_CODE_SEL,
        .eflags = 0x2 /* reserved, should be always set */ | EFLAGS_IF,
        .useresp = (ulong)stack_addr,
        .ss = X86_USER_DATA_SEL,
    };
}

/*
 * Sched functions that are here because of arch-specific statements.
 */

/*
 * Does `ti` use the FPU? It does since its first FPU instruction, or since its
 * creation if its parent did, until it calls execve(). If so, the FPU registers
 * are a part of its state as the other ones: they have to be saved and restored
 * at each switch, also if it was in a system call. The kernel does not change
 * them there, but the task that runs next can.
 *
 * Note: that's not what REGS_FL_FPU_ENABLED in ti->state_regs says. If the task
 * was in the kernel, those are the registers of the kernel.
 */
static inline bool
is_fpu_enabled_for_task(struct task *ti)
{
    return get_task_arch_fields(ti)->fpu_in_use;
}

void
save_curr_fpu_ctx_if_enabled(void)
{
    if (is_fpu_enabled_for_task(get_curr_task())) {
        hw_fpu_enable();
        save_current_fpu_regs(false);
        hw_fpu_disable();
    }
}

void
arch_usermode_task_switch(struct task *ti)
{
    regs_t *state = ti->state_regs;
    ASSERT(!is_kernel_thread(ti));

    if (get_curr_pdir() != ti->pi->pdir) {

        arch_proc_members_t *arch = get_proc_arch_fields(ti->pi);
        set_curr_pdir(ti->pi->pdir);

        if (UNLIKELY(arch->ldt != NULL))
            load_ldt(arch->ldt_index_in_gdt, arch->ldt_size);
    }

    if (!ti->running_in_kernel) {
        ASSERT(!(state->custom_flags & REGS_FL_FPU_ENABLED) ==
               !is_fpu_enabled_for_task(ti));
        process_signals(ti, sig_in_usermode, state);
    }

    if (is_fpu_enabled_for_task(ti)) {
        hw_fpu_enable();
        restore_fpu_regs(ti, false);
        /* leave FPU enabled */
    }
}

bool
arch_specific_new_task_setup(struct task *ti, struct task *parent)
{
    return setup_task_fpu(ti, parent);
}

void
arch_specific_free_task(struct task *ti)
{
    free_task_fpu(ti);
}

void
arch_specific_new_proc_setup(struct process *pi, struct process *parent)
{
    arch_proc_members_t *arch = get_proc_arch_fields(pi);

    if (!parent)
        return;      /* we're done */

    memcpy(&pi->pi_arch, &parent->pi_arch, sizeof(pi->pi_arch));

    if (arch->ldt)
        gdt_entry_inc_ref_count(arch->ldt_index_in_gdt);

    for (int i = 0; i < ARRAY_SIZE(arch->gdt_entries); i++)
        if (arch->gdt_entries[i])
            gdt_entry_inc_ref_count(arch->gdt_entries[i]);

    pi->set_child_tid = NULL;
}

void
arch_specific_free_proc(struct process *pi)
{
    arch_proc_members_t *arch = get_proc_arch_fields(pi);

    if (arch->ldt) {
        gdt_clear_entry(arch->ldt_index_in_gdt);
        arch->ldt = NULL;
    }

    for (int i = 0; i < ARRAY_SIZE(arch->gdt_entries); i++) {
        if (arch->gdt_entries[i]) {
            gdt_clear_entry(arch->gdt_entries[i]);
            arch->gdt_entries[i] = 0;
        }
    }
}

static void
handle_fatal_error(regs_t *r, int signum)
{
    send_signal(get_curr_tid(), signum, SIG_FL_PROCESS | SIG_FL_FAULT);
}

/* General protection fault handler */
void handle_gpf(regs_t *r)
{
    if (!get_curr_task() || is_kernel_thread(get_curr_task()))
        panic("General protection fault. Error: %p\n", r->err_code);

    handle_fatal_error(r, SIGSEGV);
}

/* Illegal instruction fault handler */
void handle_ill(regs_t *r)
{
    if (!get_curr_task() || is_kernel_thread(get_curr_task()))
        panic("Illegal instruction fault. Error: %p\n", r->err_code);

    handle_fatal_error(r, SIGILL);
}

/* Division by zero fault handler */
void handle_div0(regs_t *r)
{
    if (!get_curr_task() || is_kernel_thread(get_curr_task()))
        panic("Division by zero fault. Error: %p\n", r->err_code);

    handle_fatal_error(r, SIGFPE);
}

/* Coproc fault handler */
void handle_cpf(regs_t *r)
{
    if (!get_curr_task() || is_kernel_thread(get_curr_task()))
        panic("Co-processor (fpu) fault. Error: %p\n", r->err_code);

    handle_fatal_error(r, SIGFPE);
}

static inline bool is_fault_in_user_mode(regs_t *r)
{
    return (r->cs & 3) == 3;
}

/* Debug fault handler: a program has the trap flag set, or it ran `int1` */
void handle_debug(regs_t *r)
{
    if (!is_fault_in_user_mode(r))
        panic("Debug fault in kernel mode. EIP: %p\n", TO_PTR(r->eip));

    handle_fatal_error(r, SIGTRAP);
}

/* Bad TSS fault handler: a program ran `iret` with the NT flag set */
void handle_bad_tss(regs_t *r)
{
    if (!is_fault_in_user_mode(r))
        panic("Bad TSS fault in kernel mode. EIP: %p\n", TO_PTR(r->eip));

    handle_fatal_error(r, SIGSEGV);
}
