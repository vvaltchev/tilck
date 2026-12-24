/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * This file contains functions used by wth.c, but are NOT placed there
 * in order to allow unit tests to wrap them (with -Wl,--wrap).
 */

#include <tilck/common/basic_defs.h>
#include <tilck/common/atomics.h>

#include <tilck/kernel/worker_thread.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/errno.h>

#include "wth_int.h"

int wth_create_thread_for(struct worker_thread *t)
{
    const int tid = kthread_create(wth_run, KTH_WORKER_THREAD, t);

    if (tid < 0)
        return -ENOMEM;

    t->task = get_task(tid);
    return 0;
}

void wth_wakeup(struct worker_thread *t)
{
    int exp_state = TASK_STATE_SLEEPING;

    t->waiting_for_jobs = false;
    atomic_cas_strong(&t->task->state, &exp_state, TASK_STATE_RUNNABLE);
    /*
     * Note: we don't care whether the CAS succeeded or not. Reason:
     * if it didn't, an IRQ preempted us and made its state RUNNABLE.
     */

    /*
     * If a running worker does not leave the CPU to `t`, it calls the scheduler
     * as soon as it has no more jobs: `t` gets picked there.
     */
    if (task_runs_before_curr(t->task))
        sched_set_need_resched();
}

void wth_wakeup_top(void)
{
    struct worker_thread *const t = worker_threads[0];

    /*
     * If the worker is sleeping, but not because it waits for jobs, it's
     * running a job that waits for something else, like a mutex: the end of
     * that sleep is not our business. No wake-up is lost: see wth_run().
     */
    if (t->waiting_for_jobs)
        wth_wakeup(t);
}
