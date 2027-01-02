/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_debug.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/cmdline.h>
#include <tilck/kernel/interrupts.h>
#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/irq.h>
#include <tilck/kernel/irq_lock.h>
#include <tilck/kernel/hal.h>

void handle_syscall(regs_t *);
void handle_fault(regs_t *);
void arch_irq_handling(regs_t *r);

/*
 * Nested IRQ counter needed for in_irq().
 *
 * Note: the `__in_irq_count` mechanism tracks only nested IRQs and has NOTHING
 * to do with `KRN_TRACK_NESTED_INTERR` which is a debug util that tracks all
 * the interrupt types, including: syscalls, faults and IRQs.
 */
atomic_int_t __in_irq_count;

static ALWAYS_INLINE void inc_irq_count(void)
{
    atomic_fetch_add(&__in_irq_count, 1);
}

static ALWAYS_INLINE void dec_irq_count(void)
{
    DEBUG_ONLY_UNSAFE(int oldval =)
        atomic_fetch_sub(&__in_irq_count, 1);

    ASSERT(oldval > 0);
}

#if KRN_TRACK_NESTED_INTERR

static int nested_interrupts_count;
static int nested_interrupts[MAX_NESTED_INTERRUPTS] =
{
    [0 ... MAX_NESTED_INTERRUPTS-1] = -1,
};

inline void push_nested_interrupt(int int_num)
{
    ulong var;
    disable_interrupts(&var); /* under #if KRN_TRACK_NESTED_INTERR */
    {
        ASSERT(nested_interrupts_count < MAX_NESTED_INTERRUPTS);
        ASSERT(nested_interrupts_count >= 0);
        nested_interrupts[nested_interrupts_count++] = int_num;
    }
    enable_interrupts(&var);
}

inline void pop_nested_interrupt(void)
{
    ulong var;
    disable_interrupts(&var); /* under #if KRN_TRACK_NESTED_INTERR */
    {
        nested_interrupts_count--;
        ASSERT(nested_interrupts_count >= 0);
    }
    enable_interrupts(&var);
}

bool in_nested_irq_num(int irq_num)
{
    ASSERT(!are_interrupts_enabled());

    for (int i = nested_interrupts_count - 2; i >= 0; i--)
        if (int_to_irq(nested_interrupts[i]) == irq_num)
            return true;

    return false;
}

void check_not_in_irq_handler(void)
{
    if (!in_panic()) {
        if (in_irq())
            panic("NOT expected to be in an IRQ handler");
    }
}

void check_in_irq_handler(void)
{
    if (!in_panic()) {
        if (!in_irq())
            panic("Expected TO BE in an IRQ handler (but we're NOT)");
    }
}

void check_in_no_other_irq_than_timer(void)
{
    ulong var;

    if (in_panic())
        return;

    disable_interrupts(&var); /* under #if KRN_TRACK_NESTED_INTERR */
    {
        if (nested_interrupts_count > 0) {

            int n = nested_interrupts[nested_interrupts_count - 1];

            if (is_irq(n) && !is_timer_irq(n))
                panic("NOT expected to be in an IRQ handler != IRQ0 [timer]");
        }
    }
    enable_interrupts(&var);
}

static void DEBUG_check_not_same_interrupt_nested(int int_num)
{
    ASSERT(!are_interrupts_enabled());

    for (int i = nested_interrupts_count - 1; i >= 0; i--)
        if (nested_interrupts[i] == int_num) {

            if (int_num == 32) {

                /*
                 * Tolerate nested IRQ 0 for debug purposes: to make sure that
                 * the timer handler *never* gets so slow that IRQ #0 gets fired
                 * again before it finishes.
                 */
                return;
            }

            panic("Same interrupt (%i) twice in nested_interrupts[]", int_num);
        }
}


void nested_interrupts_drop_top_syscall(void)
{
    if (nested_interrupts_count > 0) {
        ASSERT(nested_interrupts_count == 1);
        ASSERT(nested_interrupts[0] == SYSCALL_SOFT_INTERRUPT);
        pop_nested_interrupt();
    }
}

void panic_dump_nested_interrupts(void)
{
    char buf[128];
    int written = 0;

    VERIFY(in_panic());

    if (!kopt_panic_kb) {
        ASSERT(!are_interrupts_enabled());
    }

    written += snprintk(buf + written, sizeof(buf), "Interrupts: [ ");

    for (int i = nested_interrupts_count - 1; i >= 0; i--) {
        written += snprintk(buf + written, sizeof(buf) - (u32)written,
                            "%i ", nested_interrupts[i]);
    }

    /* written += */ snprintk(buf+written, sizeof(buf) - (u32) written, "]\n");
    printk("%s", buf);
}

#else

static ALWAYS_INLINE void DEBUG_check_not_same_interrupt_nested(int n) { }

#endif // KRN_TRACK_NESTED_INTERR

static void irq_resched(regs_t *r)
{
    /* Check if we just disabled the preemption or it was disabled before */
    if (get_preempt_disable_count() == 1) {

        /* It wasn't disabled before: save the current state (registers) */
        save_current_task_state(r, true /* irq */);

        /* Re-enable the interrupts, keeping preemption disabled */
        enable_interrupts_forced();

        /* Call do_schedule() with preemption disabled, as mandatory */
        do_schedule();

        /* Disable the interrupts, if do_schedule() just returned */
        disable_interrupts_forced();
    }
}

void irq_entry(regs_t *r)
{
    ASSERT(get_curr_task() != NULL);
    DEBUG_check_not_same_interrupt_nested(regs_intnum(r));

    /* We expect here that the CPU disabled the interrupts */
    ASSERT(!are_interrupts_enabled());

    /* Otherwise, somebody has enabled them while holding an irq_lock */
    ASSERT(!is_any_irq_lock_held());

    /* Disable the preemption */
    disable_preemption();

    /* Increase the always-enabled in_irq_count counter */
    inc_irq_count();

    /* Call the arch-dependent IRQ handling logic */
    arch_irq_handling(r);

    /* Decrease the always-enabled in_irq_count counter */
    dec_irq_count();

    /* Check that arch_irq_handling restored the interrupts state to disabled */
    ASSERT(!are_interrupts_enabled());

    /* Check that the preemption is disabled as well */
    ASSERT(!is_preemption_enabled());

    /* Run the scheduler if necessary (it will enable interrupts) */
    if (need_reschedule())
        irq_resched(r);

    /*
     * In case do_schedule() returned or there was no need for resched, just
     * re-enable the preemption and return.
     */
    enable_preemption_nosched();
}

void syscall_entry(regs_t *r)
{
    /*
     * Interrupts are disabled in order to have a slightly better tracking of
     * the nested interrupts (debug feature). The preemption must always be
     * enabled here.
     */
    ASSERT(!are_interrupts_enabled());
    ASSERT(is_preemption_enabled());

    push_nested_interrupt(SYSCALL_SOFT_INTERRUPT);
    disable_preemption();
    enable_interrupts_forced();
    {
        handle_syscall(r);
    }
    disable_interrupts_forced();
    enable_preemption_nosched();
    pop_nested_interrupt();

    ASSERT(is_preemption_enabled());
}

/*
 * The handler of a fault runs with the preemption disabled, as a fault can come
 * from anywhere. One that comes from user mode can wait as well, like a system
 * call: the task has nothing else to do in the kernel, and it holds no lock.
 * Its handler enables the preemption with this function, and it disables it
 * again with the next one before it returns.
 *
 * In the middle other tasks run, and they have faults too. What the CPU says
 * about ours, and is not in `r`, has to be read before: see CR2, on x86.
 */
void user_fault_enable_preemption(regs_t *r)
{
    ASSERT(regs_in_usermode(r));
    ASSERT(get_curr_task()->running_in_kernel == 1);
    ASSERT(get_preempt_disable_count() == 1);

    /*
     * There is one list of the nested interrupts for all the tasks, and others
     * can run from now on. For a system call, switch_to_task() does that.
     */
    pop_nested_interrupt();
    enable_preemption();
}

void user_fault_disable_preemption(regs_t *r)
{
    disable_preemption();
    push_nested_interrupt(regs_intnum(r));
}

/*
 * A task that goes back to user mode, from a task switch, comes here first if
 * it has signals to take: see context_switch_take_signals(). It's the current
 * task already, on its own kernel stack, and there is nothing there but its
 * registers: as at the end of a fault that comes from user mode. So, this does
 * the same.
 */
void usermode_take_signals(regs_t *r)
{
    struct task *const curr = get_curr_task();

    ASSERT(!are_interrupts_enabled());
    ASSERT(is_preemption_enabled());
    ASSERT(regs_in_usermode(r));
    ASSERT(!curr->running_in_kernel);

    curr->running_in_kernel++;
    disable_preemption();
    enable_interrupts_forced();

    process_signals(curr, sig_in_usermode, r);

    /* As in fault_entry(): nobody can send a signal from now on */
    disable_interrupts_forced();
    enable_preemption_nosched();
    curr->running_in_kernel--;
}

void fault_entry(regs_t *r)
{
    /*
     * Here preemption could be either enabled or disabled. Typically is
     * enabled, but it's totally possible for example a page fault to occur in
     * the kernel while preemption is disabled.
     */
    ASSERT(!are_interrupts_enabled());

    get_curr_task()->running_in_kernel++;
    push_nested_interrupt(regs_intnum(r));
    disable_preemption();
    enable_interrupts_forced();

    handle_fault(r);

    /*
     * Pop the nested interrupt and process signals while preemption is
     * still disabled.
     *
     * Just for a fault that comes from user mode: the signals are delivered by
     * changing the registers that the task has there. The kernel can fault out
     * of a system call as well, when it writes the frame of a signal on a page
     * to copy on write: then, `r` has its own registers.
     */
    pop_nested_interrupt();

    if (regs_in_usermode(r))
        process_signals(get_curr_task(), sig_in_fault, r);

    /*
     * As in syscall_entry(), nobody can preempt us between the check above and
     * the return to user space: a stop signal sent there would be missed.
     */
    disable_interrupts_forced();
    enable_preemption_nosched();
    get_curr_task()->running_in_kernel--;
}

