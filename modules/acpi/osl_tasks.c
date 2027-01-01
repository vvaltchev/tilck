/* SPDX-License-Identifier: BSD-2-Clause */
/* style_check: disable function_def_no_style2 */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/sched.h>
#include <tilck/kernel/timer.h>
#include <tilck/kernel/datetime.h>
#include <tilck/kernel/worker_thread.h>
#include <tilck/mods/acpi.h>

#include "osl.h"
#include <3rd_party/acpi/acpi.h>
#include <3rd_party/acpi/accommon.h>

ACPI_MODULE_NAME("osl_tasks")

static struct worker_thread *wth_events;
static struct worker_thread *wth_main;
static struct worker_thread *wth_debug;

ACPI_STATUS
AcpiOsExecute(
    ACPI_EXECUTE_TYPE       Type,
    ACPI_OSD_EXEC_CALLBACK  Function,
    void                    *Context)
{
    struct worker_thread *wth;
    ACPI_FUNCTION_TRACE(__FUNC__);

    if (!Function)
        return_ACPI_STATUS(AE_BAD_PARAMETER);

    switch (Type) {

        case OSL_NOTIFY_HANDLER:
        case OSL_GPE_HANDLER:
            wth = wth_events;
            break;

        case OSL_DEBUGGER_MAIN_THREAD:
        case OSL_DEBUGGER_EXEC_THREAD:
            wth = wth_debug;
            break;

        case OSL_GLOBAL_LOCK_HANDLER: /* fall-through */
        case OSL_EC_POLL_HANDLER:     /* fall-through */
        case OSL_EC_BURST_HANDLER:    /* fall-through */
        default:
            wth = wth_main;
            break;
    }

    if (!wth_enqueue_on(wth, Function, Context))
        panic("AcpiOsExecute: unable to enqueue job");

    return_ACPI_STATUS(AE_OK);
}

/*
 * Runs `func` in a worker thread. It's for our functions that ACPICA calls in
 * its interrupt handler, when they have more to do than a handler can: wait for
 * a mutex, allocate memory, sleep. It can be called in a handler, and with an
 * irq_lock held.
 *
 * The worker is "acmain" and not "acevents", the one where AcpiOsExecute() runs
 * the jobs of ACPICA's events. That's because `func` can run a method of the
 * firmware that waits for something that one of those jobs does: behind `func`
 * in the same queue, that job would never run. ACPICA itself has no jobs for
 * "acmain": it enqueues only the ones of its events and of its debugger.
 *
 * It panics when the queue is full, as AcpiOsExecute() does. Therefore, each
 * caller must have a limit for how many jobs it can have in the queue.
 */
void
osl_run_in_worker(void (*func)(void *), void *arg)
{
    if (!wth_enqueue_on(wth_main, func, arg))
        panic("osl_run_in_worker: unable to enqueue job");
}

/*
 * Waits for all the jobs that AcpiOsExecute() has enqueued for the events. The
 * worker of the debugger has none of them: it exists only if the debugger does,
 * and it runs the loop of its commands, which ends only with the debugger.
 */
void
AcpiOsWaitEventsComplete(void)
{
    ACPI_FUNCTION_TRACE(__FUNC__);

    wth_wait_for_completion(wth_events);
    wth_wait_for_completion(wth_main);
}

static struct worker_thread *
osl_create_worker_or_die(const char *name, int prio, u16 queue_size)
{
    struct worker_thread *wth;

    if (!(wth = wth_create_thread(name, prio, queue_size)))
        panic("ACPI: unable to create worker thread '%s'", name);

    return wth;
}

ACPI_STATUS
osl_init_tasks(void)
{
    wth_events = osl_create_worker_or_die("acevents", 1, 64);
    wth_main = osl_create_worker_or_die("acmain", 2, 64);

    if (ACPI_DEBUGGER_ENABLED)
        wth_debug = osl_create_worker_or_die("acdebug", 3, 64);

    return AE_OK;
}
