/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/interrupts.h>
#include <tilck/kernel/hal.h>

struct mappings_info;   /* forward declaration */

/* Internal stuff (used by process.c, process32.c, misc.c, sched.c, fork.c) */
extern char *kernel_initial_stack[KERNEL_STACK_SIZE];

/*
 * What the kernel leaves on the user stack when it makes a process run a signal
 * handler, and what rt_sigreturn() puts back when the handler returns. The FPU
 * registers of the interrupted code come right after it, if that uses the FPU:
 * `fpu_size` bytes, and then the padding up to USERMODE_STACK_ALIGN.
 */
struct sig_frame {
    regs_t regs;                              /* the interrupted registers */
    ulong mask[K_SIGACTION_MASK_WORDS];       /* the signals blocked then */
    ulong fpu_size;                           /* get_fpu_regs_size(), or 0 */
};

/* See the comments below in setup_sig_handler() */
#define SIG_HANDLER_ALIGN_ADJUST                                      \
    (                                                                 \
        (                                                             \
            + USERMODE_STACK_ALIGN                                    \
            - sizeof(struct sig_frame)                                \
            - sizeof(ulong)                /* signum */               \
        ) % USERMODE_STACK_ALIGN                                      \
    )

void switch_to_initial_kernel_stack(void);
int push_sig_frame(regs_t *r, const ulong *mask);
int pop_sig_frame(regs_t *r, ulong *mask);
ulong get_curr_task_fpu_size(void);
int push_curr_task_fpu(void *user_ptr);
int pop_curr_task_fpu(const void *user_ptr, ulong size);
void reset_curr_task_fpu(void);
void restore_interrupted_regs(regs_t *r, const regs_t *saved);
void free_common_task_allocs(struct task *ti);
void task_info_reset_kernel_stack(struct task *ti);
int setup_first_process(struct mappings_info *mi, struct task **ti_ref);
void finalize_usermode_task_setup(struct task *ti, regs_t *user_regs);
void setup_usermode_task_regs(regs_t *r, void *entry, void *stack_addr);
void kthread_create_init_regs_arch(regs_t *r, void *func);
void kthread_create_setup_initial_stack(struct task *ti, regs_t *r, void *arg);
void arch_usermode_task_switch(struct task *ti);
void save_curr_fpu_ctx_if_enabled(void);

static ALWAYS_INLINE void set_curr_task(struct task *ti)
{
    extern struct task *__current;

#ifndef UNIT_TEST_ENVIRONMENT
    DEBUG_ONLY(check_not_in_irq_handler());
    ASSERT(!are_interrupts_enabled());
#endif

    __current = ti;
}
