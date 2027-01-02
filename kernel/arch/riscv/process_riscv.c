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

void asm_trap_entry_resume(void);

STATIC_ASSERT(
    OFFSET_OF(struct task, fault_resume_regs) == TI_F_RESUME_RS_OFF
);
STATIC_ASSERT(
    OFFSET_OF(struct task, faults_resume_mask) == TI_FAULTS_MASK_OFF
);

STATIC_ASSERT(sizeof(struct task_and_process) <= 2048);

int setup_sig_handler(regs_t *r,
                      const ulong *mask,
                      ulong user_func,
                      int signum)
{
    int rc;

    if ((rc = push_sig_frame(r, mask)))
        return rc;

    regs_set_ip(r, user_func);
    regs_set_usersp(r,
                    regs_get_usersp(r) -
                    SIG_HANDLER_ALIGN_ADJUST -
                    sizeof(ulong));
    set_return_register(r, signum);
    set_return_addr(r, post_sig_handler_user_vaddr);

    ASSERT((regs_get_usersp(r) & (USERMODE_STACK_ALIGN - 1)) == 0);
    return 0;
}

/*
 * Put back in `r` the registers that a signal handler has interrupted. `saved`
 * comes from the user stack: anything can be there. Therefore, take from it
 * just what user code can change by itself: the general registers and the
 * program counter. With a bad value, the process gets a fault in user mode.
 *
 * Everything else stays as it was when the task entered the kernel. In sstatus
 * there is the privilege level that the CPU returns to, and if the task owns
 * the FPU registers: it does since its first FPU instruction, even if that was
 * in the handler.
 */
void restore_interrupted_regs(regs_t *r, const regs_t *saved)
{
    const ulong kernel_sp = r->sp;

    /* From x0, which is always zero, to x31. The user's x2 is `usersp` */
    memcpy(r, saved, OFFSET_OF(regs_t, sepc));
    r->sp = kernel_sp;

    r->usersp = saved->usersp;
    r->sepc = saved->sepc;
}

void
kthread_create_init_regs_arch(regs_t *r, void *func)
{
    *r = (regs_t) {
        .kernel_resume_pc = (ulong)&asm_trap_entry_resume,
        .sepc = (ulong)func,
        .sstatus = SR_SPIE | SR_SPP | SR_SIE | SR_SUM,
    };
}

void
kthread_create_setup_initial_stack(struct task *ti, regs_t *r, void *arg)
{
    set_return_register(r, (ulong)arg);
    set_return_addr(r, (ulong)&kthread_exit);
    regs_set_sp(r, (ulong)ti->state_regs);
    ti->state_regs = (void *)ti->state_regs - sizeof(regs_t);
    memcpy(ti->state_regs, r, sizeof(*r));
}

void
setup_usermode_task_regs(regs_t *r, void *entry, void *stack_addr)
{
    *r = (regs_t) {
        .kernel_resume_pc = (ulong)&asm_trap_entry_resume,
        .sepc = (ulong)entry,
        .sp = 0,
        .usersp = (ulong)stack_addr,
        .sstatus = (ulong)SR_SPIE | SR_SUM, /* User mode, enable interrupt */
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
 * Note: that's not what SR_FS in ti->state_regs says. If the task was in the
 * kernel, those are the registers of the kernel.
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
        save_current_fpu_regs(false);
    }
}

void set_kernel_stack(ulong stack_ptr)
{
    /*
     * Do nothing, on RISCV.
     *
     * On some architectures like i368, this function sets the kernel stack
     * pointer that will be used when we return to kernel mode, immediately
     * before returning to a usermode task. On RISCV we don't need to implement
     * that.
     */
}

void
arch_usermode_task_switch(struct task *ti)
{
    DEBUG_ONLY(regs_t *state = ti->state_regs);
    ASSERT(!is_kernel_thread(ti));

    if (get_curr_pdir() != ti->pi->pdir) {
        set_curr_pdir(ti->pi->pdir);
    }

    ASSERT(running_in_kernel(ti) ||
           !(state->sstatus & SR_FS) == !is_fpu_enabled_for_task(ti));

    if (is_fpu_enabled_for_task(ti)) {
        restore_fpu_regs(ti, false);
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
    if (!parent)
        return;      /* we're done */

    pi->set_child_tid = NULL;
}

void
arch_specific_free_proc(struct process *pi)
{
    /* do nothing */
    return;
}

/*
 * The handlers below turn a fault of a program into a signal. The same fault in
 * kernel mode is a bug of the kernel, no matter which task is running: after a
 * signal, the same instruction would just fault again, forever. So, they panic.
 */
static void
handle_fatal_error(regs_t *r, int signum)
{
    send_signal(get_curr_tid(), signum, SIG_FL_PROCESS | SIG_FL_FAULT);
}

/* Access fault handler */
void handle_generic_fault_int(regs_t *r, const char *fault_name)
{
    if (!regs_in_usermode(r))
        panic("FAULT. Error: %s\n", fault_name);

    handle_fatal_error(r, SIGSEGV);
}

/* Instruction illegal fault handler */
void handle_inst_illegal_fault_int(regs_t *r, const char *fault_name)
{
    if (!regs_in_usermode(r))
        panic("FAULT. Error: %s\n", fault_name);

    handle_fatal_error(r, SIGILL);
}

/* Misaligned fault handler */
void handle_bus_fault_int(regs_t *r, const char *fault_name)
{
    if (!regs_in_usermode(r))
        panic("FAULT. Error: %s\n", fault_name);

    handle_fatal_error(r, SIGBUS);
}

/*
 * Breakpoint handler: a program ran `ebreak`. As on Linux, its program counter
 * remains there: if a signal handler doesn't change it, the program runs the
 * same instruction again. On x86, it's after that instruction already.
 */
void handle_breakpoint_int(regs_t *r, const char *fault_name)
{
    if (!regs_in_usermode(r))
        panic("FAULT. Error: %s\n", fault_name);

    handle_fatal_error(r, SIGTRAP);
}
