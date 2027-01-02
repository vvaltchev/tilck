/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_debug.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/atomics.h>
#include <tilck/common/color_defs.h>
#include <tilck/common/arch/generic_x86/cpu_features.h>

#include <tilck/kernel/cmdline.h>
#include <tilck/kernel/dbg.h>
#include <tilck/kernel/debugger.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/irq.h>
#include <tilck/kernel/irq_lock.h>
#include <tilck/kernel/process_int.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/term.h>
#include <tilck/kernel/tty.h>
#include <tilck/kernel/worker_thread.h>

#if KERNEL_PANIC_DEBUGGER

static void disable_fpu_features(void)
{
    x86_cpu_features.can_use_sse = false;
    x86_cpu_features.can_use_sse2 = false;
    x86_cpu_features.can_use_avx = false;
    x86_cpu_features.can_use_avx2 = false;
}

static int
stop_all_other_tasks(void *task, void *unused)
{
    struct task *ti = task;

    if (ti == get_curr_task())
        return 0;

    /*
     * Defensive freeze: with the interrupts enabled, to keep the keyboard
     * alive, something could wake a sleeping task or let the scheduler pick a
     * runnable one. Apply the correct freeze action per state:
     *
     *   - RUNNABLE: transition straight to STOPPED (out of the
     *     runnable tree).
     *   - SLEEPING: the same. A wake-up finds a task that does not
     *     sleep any more, and does nothing: see task_end_sleep(). But
     *     for a worker thread, whose wake-up is not that one: it is
     *     left as it is, as it always was here.
     *
     * Worker threads (managed separately) and the other
     * already-not-runnable states are left as-is.
     */
    const enum task_state s =
        (enum task_state) atomic_load(&ti->state);

    if (s == TASK_STATE_RUNNABLE)
        task_change_state(ti, TASK_STATE_STOPPED);
    else if (s == TASK_STATE_SLEEPING && !is_worker_thread(ti))
        task_change_state(ti, TASK_STATE_STOPPED);

    return 0;
}

/*
 * The terminals know nothing of the report, and they would draw over it at the
 * first line that scrolls. So, give it to the one on the screen, as any other
 * text. On the serial port it's just there, above.
 *
 * It goes away when the debugger has its prompt in the small world: see the
 * step 3 in docs/plans/debugger-design.md.
 */
static void show_report_on_terminal(void)
{
    const char *text;
    const size_t len = dbg_get_written_text(&text);

    if (!kopt_sercon)
        tty_write_raw(get_curr_tty(), text, len, DEFAULT_FG_COLOR);
}

/* The only interrupt that stays enabled: the one of its input */
int panic_get_debugger_irq(void)
{
    return kopt_sercon ? X86_PC_COM1_COM3_IRQ : X86_PC_KEYBOARD_IRQ;
}

/*
 * The debugger runs on the kernel as it is: here we prepare the little that it
 * needs of it. The task that has panicked is alone, with no scheduler, and just
 * the interrupt of its input.
 */
NORETURN void panic_run_debugger(void)
{
    extern volatile bool __in_panic_debugger;
    const int keep = panic_get_debugger_irq();

    disable_fpu_features();
    irq_locks_reset();

    for (int irq = 0; irq < 16; irq++) {
        if (irq != keep)
            irq_set_mask(irq);
    }

    disable_preemption();
    iterate_over_tasks(&stop_all_other_tasks, NULL);
    wth_drop_queued_jobs();
    enable_interrupts_forced();
    force_enable_preemption();   /* Set a predefined and sane state */

    /* This way, the terminal draws everything again */
    term_pause_output();
    tty_setup_for_panic(get_curr_tty());
    term_restart_output();
    show_report_on_terminal();

    __in_panic_debugger = true;
    panic_debugger();

    /* Halt the CPU forever */
    disable_interrupts_forced();
    while (true) { halt(); }
}

#endif // #if KERNEL_PANIC_DEBUGGER
