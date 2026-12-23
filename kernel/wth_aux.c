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
    struct worker_thread *curr_tt;
    int exp_state = TASK_STATE_SLEEPING;
    struct task *curr = get_curr_task();

    t->waiting_for_jobs = false;
    atomic_cas_strong(&t->task->state, &exp_state, TASK_STATE_RUNNABLE);
    /*
     * Note: we don't care whether the CAS succeeded or not. Reason:
     * if it didn't, an IRQ preempted us and made its state RUNNABLE.
     */

    curr_tt = curr->worker_thread;

    /*
     * A running worker with the same or a higher priority goes on, and calls
     * the scheduler as soon as it has no more jobs: `t` gets picked there.
     * That's true only while it's RUNNING: we could be in an IRQ that landed
     * after it went to sleep, inside do_schedule(), after the lookup of the
     * runnable workers. Then, `t` (which can be that same worker) has missed
     * the lookup, and without a request it would wait until the end of the
     * time slice of the task that do_schedule() is about to switch to.
     */
    if (!curr_tt                                    ||
        t->priority < curr_tt->priority             ||
        get_curr_task_state() != TASK_STATE_RUNNING)
    {
        sched_set_need_resched();
    }
}

void wth_wakeup_top(void)
{
    wth_wakeup(worker_threads[0]);
}
