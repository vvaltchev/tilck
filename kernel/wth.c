/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * Worker threads ("wth"): bottom-half processing for the kernel.
 *
 * A worker thread is a long-lived kernel thread that consumes a queue
 * of {func, arg} jobs and goes back to sleep when the queue drains.
 * They exist so that IRQ handlers — which must stay short and can't
 * sleep — can defer the real work by enqueueing a job via
 * wth_enqueue_on() / wth_enqueue_anywhere(). The IRQ returns
 * immediately; the matching worker picks the job up later in task
 * context, where preemption is enabled and the full kernel API is
 * available.
 *
 * Worker threads are a *separate* kind of schedulable entity from
 * ordinary tasks. In particular:
 *
 *   - They live in worker_threads[] (sorted by priority), NOT in the
 *     scheduler's runnable tree. The scheduler picks them via a
 *     dedicated pass (wth_get_runnable_thread() in do_schedule) that
 *     runs BEFORE the regular runnable-tree lookup, so a runnable
 *     worker always wins against a runnable non-worker.
 *
 *   - They have no slice budget: sched_account_ticks() never sets
 *     need_resched for a running worker. A worker yields voluntarily
 *     when its queue drains, or gets preempted only by a
 *     higher-priority worker waking up.
 *
 *   - They are intentionally invisible to runnable_tasks_count, so
 *     code that polls it — yield_until_last(), idle's halt-loop
 *     check, sched_account_ticks()'s vruntime weighting — is
 *     worker-blind by design. Workers are bottom halves, not tasks
 *     competing for fairness.
 *
 * Convention: worker_threads[0] is the singleton "generic" worker
 * created at boot by init_worker_threads() at WTH_PRIO_HIGHEST.
 * Subsystems (acpi, e1000, serial, kb, ...) register their own
 * dedicated worker via wth_create_thread() at a strictly lower
 * priority — see the assert in wth_create_thread().
 */

#include <tilck/common/basic_defs.h>
#include <tilck/common/atomics.h>

#include <tilck/kernel/worker_thread.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/irq_lock.h>
#include <tilck/kernel/sync.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/timer.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/interrupts.h>
#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/sort.h>

#include "wth_int.h"

int worker_threads_cnt;
struct worker_thread *worker_threads[WTH_MAX_THREADS];

/*
 * It guards the decision of a worker thread to go to sleep: it has no jobs, so
 * it becomes SLEEPING, and `waiting_for_jobs` says why. The handlers give jobs
 * to the workers: one that came in the middle would find a worker that is not
 * SLEEPING yet, and the job would wait for the next wake-up.
 *
 * wth_wakeup() does not acquire it: it just clears `waiting_for_jobs` and then
 * it changes the state with an atomic operation. It's called also when an
 * expired timer has a job for a worker, with timers_lock held: that one comes
 * later in the order of the locks.
 */
static struct irq_lock wth_sleep_lock = STATIC_IRQ_LOCK(LRANK_WTH_SLEEP);

u32 wth_get_queue_size(struct worker_thread *wth)
{
    return wth->rb.max_elems;
}

struct task *wth_get_task(struct worker_thread *wth)
{
    return wth->task;
}

int wth_get_priority(struct worker_thread *wth)
{
    return wth->priority;
}

const char *
wth_get_name(struct worker_thread *wth)
{
    return wth->name;
}

static long wth_cmp_func(const void *a, const void *b)
{
    const struct worker_thread *const *wa = a;
    const struct worker_thread *const *wb = b;
    return (*wa)->priority - (*wb)->priority;
}

NODISCARD bool
wth_enqueue_on(struct worker_thread *t, void (*func)(void *), void *arg)
{
    bool success, was_empty;
    struct wjob new_job = {
        .func = func,
        .arg = arg,
    };

    ASSERT(t != NULL);

    disable_preemption();

    success = safe_ringbuf_write_elem(&t->rb, &new_job, &was_empty);

    if (success && was_empty && t->waiting_for_jobs) {
        wth_wakeup(t);
    }

    if (DEBUG_CHECKS && !success) {

        /*
         * The queue is full. A job can enqueue another one on the worker that
         * is running it: ACPICA does so, as the job running the method of a
         * GPE enqueues the one that re-enables the GPE. But, when there's no
         * room, a caller waiting in a loop for the enqueue to succeed would
         * wait forever, because the worker continues to empty its queue only
         * after the current job returns. Therefore, such an enqueue must not
         * fail. Exception: if we're in an IRQ handler that interrupted the
         * worker, we have to allow the failure. Simple example: a key press
         * generates an IRQ #1 which interrupts the worker thread #1 and wants
         * to enqueue a job there. That handler doesn't wait for the room.
         */
        if (get_curr_task() == t->task)
            check_in_irq_handler();
    }

    enable_preemption();
    return success;
}

NODISCARD bool
wth_enqueue_anywhere(int lowest_prio, void (*func)(void *), void *arg)
{
    struct worker_thread *wth;

    if (lowest_prio == WTH_PRIO_HIGHEST) /* shortcut: take the init worker */
        return wth_enqueue_on(worker_threads[0], func, arg);

    for (int i = worker_threads_cnt-1; i >= 0; i--) {

        wth = worker_threads[i];

        if (wth->name)
            continue;   /* skip dedicated worker threads */

        if (wth->priority > lowest_prio)
            continue;

        if (wth_enqueue_on(wth, func, arg))
            return true; /* success */
    }

    return false;
}

struct worker_thread *
wth_find_worker(int lowest_prio)
{
    struct worker_thread *wth;

    if (lowest_prio == WTH_PRIO_HIGHEST) /* shortcut: take the init worker */
        return worker_threads[0];

    for (int i = worker_threads_cnt-1; i >= 0; i--) {

        wth = worker_threads[i];

        if (wth->name)
            continue;   /* skip dedicated worker threads */

        if (wth->priority <= lowest_prio)
            return wth;
    }

    return worker_threads[0];
}

bool wth_process_single_job(struct worker_thread *t)
{
    bool success;
    struct wjob job_to_run;

    /*
     * wth 0 owns the drain of KTIMER_MODE_DEFERRED fires. Doing it
     * here — instead of going through the ring buffer — sidesteps the
     * slot-pressure problem an IRQ-driven enqueue would face: the
     * canonical queue is the deferred-fire list inside timer.c, this
     * pass just consumes it. Each callback runs with preemption
     * disabled (see run_pending_ktimers in kernel/timer.c).
     */
    if (t == worker_threads[0])
        run_pending_ktimers();

    success = safe_ringbuf_read_elem(&t->rb, &job_to_run);

    if (success) {
        /* Run the job with preemption enabled */
        job_to_run.func(job_to_run.arg);
    }

    return success;
}

void wth_run(void *arg)
{
    bool job_run;
    struct worker_thread *t = arg;

    ASSERT(t != NULL);
    DEBUG_SAVE_ESP()                    /* see debug_utils.h */

    while (true) {

        DEBUG_CHECK_ESP()                /* see debug_utils.h */
        t->waiting_for_jobs = false;

        do {

            job_run = wth_process_single_job(t);

        } while (job_run);

        irq_lock_acquire(&wth_sleep_lock);
        {
            /*
             * For wth 0, also consult the ktimer deferred-fire list:
             * the rb-empty check alone doesn't see a deferred ktimer
             * that landed between the drain in wth_process_single_job()
             * and this point. Without this, the matching wth_wakeup_top
             * from tick_all_timers() finds the worker in RUNNING state
             * and does nothing, then we set SLEEPING here and the fire
             * is stranded until the next unrelated wakeup.
             */
            const bool sleep_ok =
                safe_ringbuf_is_empty(&t->rb) &&
                (t != worker_threads[0] || !ktimer_has_pending_deferred());

            if (sleep_ok) {
                task_change_state(t->task, TASK_STATE_SLEEPING);
                t->waiting_for_jobs = true;

                /*
                 * Signal completion waiters with the lock held. Doing this
                 * after the release races with an IRQ-driven wth_wakeup()
                 * that would clear waiting_for_jobs in the same window —
                 * the signal would then be skipped and
                 * wth_wait_for_completion() would have to ride out its
                 * kcond_wait() timeout instead.
                 */
                kcond_signal_all(&t->completion);
            }
        }
        irq_lock_release(&wth_sleep_lock);

        if (t->waiting_for_jobs) {
            schedule();
        } else {

            DEBUG_ONLY(const int state = atomic_load(&t->task->state));

            /*
             * Race wakeup: an IRQ-driven wth_wakeup() between the
             * release of the lock above and here cleared
             * waiting_for_jobs and CASed our state SLEEPING -> RUNNABLE.
             * Normalize back to RUNNING before we loop to drain — the
             * scheduler's "curr is RUNNING" invariant is otherwise
             * violated, and sched_account_ticks() would keep setting
             * need_resched on every timer tick until the next
             * do_schedule() fixed it via the selected==curr branch.
             *
             * That fix by the scheduler can come at any moment before
             * ours: a tick preempts us (we are not RUNNING), do_schedule()
             * picks us again and makes us RUNNING itself. That's why the
             * test of the state and the change have to be one step, as
             * they are in task_change_state_idempotent(). Therefore, our
             * state is RUNNABLE only if that wakeup came and no scheduler
             * has run since: RUNNING otherwise, never SLEEPING, as
             * waiting_for_jobs is false.
             *
             * Note: doing the SLEEPING -> RUNNING transition in
             * wth_wakeup() instead — i.e. CASing to RUNNING when the
             * wakeup catches the worker as curr — would race with
             * do_schedule(), which has already captured curr_state into
             * a local: it would skip the RUNNING -> RUNNABLE downgrade
             * and switch_to_task() would assert curr->state != RUNNING.
             * Handling it here, in the worker, sidesteps that.
             */
            ASSERT(state == TASK_STATE_RUNNABLE ||
                   state == TASK_STATE_RUNNING);

            task_change_state_idempotent(t->task, TASK_STATE_RUNNING);
        }
    }
}

/*
 * The jobs in panic
 *
 * With kopt_panic_kb, one task goes on after a panic, to run the debugger, and
 * no worker thread runs anymore. The interrupt handlers of the debugger's input
 * queue their jobs as always, and the task runs them each time that it waits:
 * see kcond_wait_in_panic(). So, a job never interrupts the code of the task,
 * and what they have in common needs no more care than out of panic.
 *
 * Who queues a job wakes up the thread too. That changes nothing there, as the
 * scheduler does not leave the current task: sched_should_return_immediately().
 */

/*
 * Called when a panic begins, with the interrupts disabled. The jobs that are
 * in the queues by then belong to a system that is gone, whoever queued them:
 * they must not run in the debugger. The queues are made new again, instead of
 * being read, as the panic could come in the middle of a write in one of them.
 *
 * A driver whose job is lost has to be able to go on. The one of the keyboard
 * keeps what it has read in a buffer, that the job of the next key will find.
 * The interrupt of a serial port stays off until its job turns it on again: for
 * that, there is tty_setup_for_panic().
 */
void wth_drop_queued_jobs(void)
{
    ASSERT(!are_interrupts_enabled());

    for (int i = 0; i < worker_threads_cnt; i++) {

        struct worker_thread *const t = worker_threads[i];
        safe_ringbuf_init(&t->rb, t->rb.max_elems, t->rb.elem_size, t->jobs);
    }
}

bool wth_has_queued_jobs(void)
{
    for (int i = 0; i < worker_threads_cnt; i++) {
        if (!safe_ringbuf_is_empty(&worker_threads[i]->rb))
            return true;
    }

    return false;
}

/*
 * Run all the queued jobs, in the current task. Only in panic: see above. The
 * timers with a deferred callback are not here, as there is no timer interrupt.
 */
void wth_run_queued_jobs(void)
{
    struct wjob job;

    ASSERT(in_panic());
    ASSERT(is_preemption_enabled());

    for (int i = 0; i < worker_threads_cnt; i++) {
        while (safe_ringbuf_read_elem(&worker_threads[i]->rb, &job))
            job.func(job.arg);
    }
}

struct task *wth_get_runnable_thread(void)
{
    struct worker_thread *selected = NULL;

    ASSERT(!is_preemption_enabled());

    for (int i = 0; i < worker_threads_cnt; i++) {

        struct worker_thread *t = worker_threads[i];

        if (atomic_load(&t->task->state) == TASK_STATE_RUNNABLE)
            if (!selected || t->priority < selected->priority)
                selected = t;
    }

    return selected ? selected->task : NULL;
}

struct worker_thread *
wth_create_thread(const char *name, int priority, u16 queue_size)
{
    struct worker_thread *t;
    int rc, idx;

    ASSERT(!is_preemption_enabled());
    DEBUG_ONLY(check_not_in_irq_handler());

    ASSERT(priority >= WTH_PRIO_HIGHEST && priority <= WTH_PRIO_LOWEST);

    /*
     * The first worker created must be the singleton init-time one, and
     * only that one may occupy WTH_PRIO_HIGHEST. Every later caller must
     * pass a strictly lower priority (= numerically higher), so
     * worker_threads[0] is always the init worker — the fast paths of
     * wth_enqueue_anywhere() and wth_find_worker() rely on this. If there
     * are no workers yet and the priority is a lower one, the caller runs
     * too early: before init_worker_threads(), see kmain().
     */
    ASSERT((worker_threads_cnt == 0) == (priority == WTH_PRIO_HIGHEST));

    if (worker_threads_cnt >= ARRAY_SIZE(worker_threads))
        return NULL; /* too many worker threads */

    t = kzalloc_obj(struct worker_thread);

    if (!t)
        return NULL;

    idx = worker_threads_cnt;
    t->name = name;
    t->priority = priority;
    t->jobs = kzalloc_array_obj(struct wjob, queue_size);

    if (!t->jobs) {
        kfree_obj(t, struct worker_thread);
        return NULL;
    }

    kcond_init(&t->completion);

    safe_ringbuf_init(&t->rb,
                      queue_size,
                      sizeof(struct wjob),
                      t->jobs);

    if ((rc = wth_create_thread_for(t))) {
        kfree_array_obj(t->jobs, struct wjob, queue_size);
        kfree_obj(t, struct worker_thread);
        return NULL;
    }

    worker_threads[idx] = t;

    /* Double-check that worker_threads_cnt did not change */
    ASSERT(idx == worker_threads_cnt);
    worker_threads_cnt++;

    /* Sort all the worker threads */
    insertion_sort_ptr(worker_threads, (u32)worker_threads_cnt, &wth_cmp_func);
    return t;
}

void
wth_wait_for_completion(struct worker_thread *wth)
{
    while (!wth->waiting_for_jobs)
        kcond_wait(&wth->completion, NULL, KRN_TIMER_HZ / 10);
}

static void
init_wth_create_worker_or_die(int prio, u16 queue_size)
{
    if (!wth_create_thread(NULL, prio, queue_size))
        panic("WTH: failed to create worker thread with prio %d", prio);
}

void init_worker_threads(void)
{
    init_wth_create_worker_or_die(WTH_PRIO_HIGHEST, WTH_MAX_PRIO_QUEUE_SIZE);
}
