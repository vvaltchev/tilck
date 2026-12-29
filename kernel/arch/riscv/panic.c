/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_debug.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/atomics.h>

#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/process.h>
#include <tilck/kernel/term.h>
#include <tilck/kernel/elf_utils.h>
#include <tilck/kernel/tty.h>
#include <tilck/kernel/cmdline.h>
#include <tilck/kernel/process_int.h>
#include <tilck/kernel/fault_resumable.h>
#include <tilck/kernel/irq.h>
#include <tilck/kernel/syscalls.h>
#include <tilck/kernel/system_mmap.h>
#include <tilck/kernel/worker_thread.h>

#include "paging_generic.h"

volatile bool __in_panic;
volatile bool __in_double_fault;
volatile bool __in_kernel_shutdown;
volatile bool __in_panic_debugger;

void init_console(void);         /* defined in main.c */
void panic_save_current_state(void); /* defined in kernel_yield.S */
regs_t panic_state_regs;

/* Called by the assembly function panic_save_current_state() */
void panic_save_current_task_state(regs_t *r)
{
    struct task *curr;

    /*
     * Since in panic we need just to save the state without doing a context
     * switch, just saving the ESP in state_regs won't work, because
     * we'll going to continue using the same stack. In this particular corner
     * case, just store the regs in a static regs_t instance.
     */
    memcpy(&panic_state_regs, r, sizeof(regs_t));
    curr = get_curr_task();

    if (curr)
        curr->state_regs = &panic_state_regs;
}

static void disable_fpu_features(void)
{
    riscv_cpu_features.isa_exts.f = false;
    riscv_cpu_features.isa_exts.d = false;
    riscv_cpu_features.isa_exts.q = false;
}

static void panic_print_task_info(struct task *curr)
{
    const char *str;

    if (curr && curr != kernel_process && curr->tid != -1) {

        if (!is_kernel_thread(curr)) {

            printk("Current task [USER]: tid: %i, pid: %i\n",
                   curr->tid, curr->pi->pid);

        } else {

            str = curr->kthread_name;
            printk("Current task [KERNEL]: tid: %i [%s]\n",
                   curr->tid, str ? str : "???");
        }
    } else {
        printk("Current task: NONE\n");
    }
}

static int
stop_all_other_tasks(void *task, void *unused)
{
    struct task *ti = task;

    if (ti == get_curr_task())
        return 0;

    /*
     * Defensive freeze used in the kopt_panic_kb branch: re-enabling
     * interrupts to keep the keyboard alive could wake a sleeping
     * task or let the scheduler pick a runnable one. Apply the
     * correct freeze action per state:
     *
     *   - RUNNABLE: transition straight to STOPPED (out of the
     *     runnable tree).
     *   - SLEEPING: the same. A wake-up finds a task that does not
     *     sleep any more, and does nothing: see task_end_sleep(). But
     *     for a worker thread, whose wake-up is not that one: it is
     *     left as it is, as it always was here.
     *
     * Interrupts are forced off in the caller, so we can use the
     * unsafe variant.
     */
    const enum task_state s =
        (enum task_state) atomic_load(&ti->state);

    if (s == TASK_STATE_RUNNABLE)
        task_change_state_unsafe(ti, TASK_STATE_STOPPED);
    else if (s == TASK_STATE_SLEEPING && !is_worker_thread(ti))
        task_change_state_unsafe(ti, TASK_STATE_STOPPED);

    return 0;
}

NORETURN void panic(const char *fmt, ...)
{
    static bool first_printk_ok;
    static const char *saved_fmt;
    static va_list saved_args;

    ulong rc;
    va_list args;
    struct task *curr;

    if (!(csr_read(CSR_SATP) & SATP_MODE)) {

        /*
         * The paging is still off: we have been called by one of the C
         * functions that _start calls to prepare it. All the pointers in the
         * kernel's data are virtual addresses, so not even printk() works, and
         * there are no terminals: it's the constructors that register them.
         * This goes first, as they expect the preemption to be disabled.
         */
        failsafe_enable_paging();
        call_kernel_global_ctors();
    }

    if (kopt_panic_kb && !term_is_initialized()) {

        /* Too early: nothing to scroll and no driver for the keyboard */
        kopt_panic_kb = false;
    }

    if (!kopt_panic_kb) {

        /* No interrupts: we're in a panic state */
        disable_interrupts_forced();

    } else {

        /*
         * While it's a good idea to disable ALL the interrupts during panic(),
         * sometimes the panic code path does not affect screen scrolling nor
         * the console, nor the PS/2 driver. Therefore, in those cases, it's
         * great to reproduce the bug and being able to scroll.
         *
         * Therefore, let's mask all the IRQs except the IRQ for the PS/2
         * keyboard.
         */
        disable_interrupts_forced();

        for (int irq = 16; irq < MAX_IRQ_NUM; irq++) {

            extern int console_irq;
            extern int plic_irq;

            if (irq != console_irq && irq != plic_irq)
                irq_set_mask(irq);
        }

        disable_preemption();
        iterate_over_tasks(&stop_all_other_tasks, NULL);
        wth_drop_queued_jobs();
        enable_interrupts_forced();
    }

    force_enable_preemption();   /* Set a predefined and sane state */

    if (__in_panic) {

        /* Ouch, nested panic! */
        if (first_printk_ok)
            printk("[panic] Got panic while in panic state. Halt.\n");

        goto end;
    }

    __in_panic = true;
    va_start(args, fmt);

    if (!saved_fmt) {

        saved_fmt = fmt;
        va_copy(saved_args, args);
    }

    disable_fpu_features();
    panic_save_current_state();
    curr = get_curr_task();

    if (term_is_initialized()) {

        if (get_curr_tty() != NULL)
            tty_setup_for_panic(get_curr_tty());

        /* In case the video output has been paused, we MUST restart it */
        term_restart_output();

    } else {

        init_console();
    }

    /* Hopefully, we can show something on the screen */
    printk("\n********************** KERNEL PANIC **********************\n");

    /*
     * Register the fact that the first printk() succeeded: in case of panic
     * in panic, at least we know that we can show something on the screen.
     */
    first_printk_ok = true;

    /* print the arguments in a fault-safe way */
    rc = fault_resumable_call(ALL_FAULTS_MASK, vprintk, 2, fmt, args);

    if (rc != 0) {
        printk("[panic] Got fault %d while trying to print "
               "the panic message.", get_fault_num(rc));
    }

    va_end(args);
    printk("\n");

    panic_print_task_info(curr);
    panic_dump_nested_interrupts();

    if (kopt_panic_regs)
        dump_regs(&panic_state_regs);

    if (!kopt_panic_nobt) {
        dump_stacktrace(
            regs_get_frame_ptr(&panic_state_regs),
            curr ? curr->pi->pdir : NULL
        );
    }

    if (kopt_panic_mmap)
        dump_memory_map();

    if (DEBUG_QEMU_EXIT_ON_PANIC && !kopt_panic_kb)
        debug_qemu_turn_off_machine();

    if (kopt_panic_kb) {
        __in_panic_debugger = true;
        sys_tilck_cmd(TILCK_CMD_DEBUGGER_TOOL, 0, 0, 0, 0);
    }

end:
    /* Halt the CPU forever */
    disable_interrupts_forced();
    while (true) { halt(); }
}

