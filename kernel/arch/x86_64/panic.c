/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_debug.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/cmdline.h>
#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/debugger.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/irq_lock.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/term.h>
#include <tilck/kernel/tty.h>

volatile bool __in_panic;
volatile bool __in_kernel_shutdown;
volatile bool __in_panic_debugger;

void init_console(void);         /* defined in main.c */

/*
 * The least that it can be, until this port has the small world of i386: see
 * dbg.h. Nothing is safe here.
 */
NORETURN void panic(const char *fmt, ...)
{
    va_list args;

    disable_interrupts_forced();
    irq_locks_reset();
    force_enable_preemption();

    if (!in_panic()) {

        __in_panic = true;

        if (!term_is_initialized())
            init_console();

        printk("\n");
        printk("********************** KERNEL PANIC **********************\n");

        va_start(args, fmt);
        vprintk(fmt, args);
        va_end(args);
        printk("\n");

        if (KERNEL_PANIC_DEBUGGER && kopt_panic_kb && get_curr_tty())
            panic_run_debugger();

        if (DEBUG_QEMU_EXIT_ON_PANIC)
            debug_qemu_turn_off_machine();
    }

    /* Halt the CPU forever */
    disable_interrupts_forced();
    while (true) { halt(); }
}
