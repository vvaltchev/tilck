/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/string_util.h>

#include <tilck/kernel/sync.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/interrupts.h>
#include <tilck/kernel/worker_thread.h>

void kcond_init(struct kcond *c)
{
    DEBUG_ONLY(check_not_in_irq_handler());
    list_init(&c->wait_list);
}

/*
 * The conditions in panic.
 *
 * With kopt_panic_kb, one task goes on after a panic, to run the debugger, and
 * there is no scheduler. The only interrupts are the ones of its input: the
 * keyboard or the serial port. Their handlers queue a job for a worker thread,
 * as always, but no thread will run it: the task does it, here. So, waiting
 * means running the jobs as they come, and halting the CPU when there are none.
 *
 * All that can change what the task waits for, and signal the condition, is in
 * those jobs. As they run only during a wait, nothing can happen between the
 * task's look at what it waits for and the wait.
 *
 * A signal does not have to find who waits: it's the task that is running the
 * job. The count of the signals, of all the conditions together, is how the
 * wait knows that a job has signalled one, and that the task has to look again.
 * Most of the jobs don't, as the one of a key in the middle of a line.
 */
static int panic_signals;

static void kcond_signal_in_panic(void)
{
    panic_signals++;
}

static void kcond_wait_in_panic(bool sig)
{
    const int old_signals = panic_signals;

    ASSERT(are_interrupts_enabled()); /* otherwise, no job can come */

    while (panic_signals == old_signals) {

        if (sig && pending_signals())
            break; /* Ctrl+C, for example: see kcond_wait_sig() */

        /*
         * No job can come between the check and the halt, as it's the halt that
         * enables the interrupts. One that comes later ends the halt.
         */
        disable_interrupts_forced();

        if (wth_has_queued_jobs())
            enable_interrupts_forced();
        else
            enable_interrupts_and_halt();

        wth_run_queued_jobs();
    }
}

/*
 * The wait itself. The caller has at most one of the two locks. With `l`, that
 * one is held, just once, and it's held again at the end. Without it, this is
 * called with the preemption disabled, just once, and returns with it enabled.
 * In panic, it returns always true: there is no timer.
 */
static ALWAYS_INLINE bool
kcond_wait_int(struct kcond *c,
               struct kmutex *m,
               struct preempt_lock *l,
               u32 timeout_ticks,
               bool sig)
{
    struct task *curr = get_curr_task();
    bool ret;

    DEBUG_ONLY(check_not_in_irq_handler());
    ASSERT(!is_preemption_enabled());
    ASSERT(!m || !l);
    ASSERT(!m || kmutex_is_curr_task_holding_lock(m));
    ASSERT(!l || preempt_lock_is_held(l));

    /*
     * On a recursive mutex held more than once, the single kmutex_unlock(m)
     * below only decrements lock_count and keeps the mutex held — the
     * signaler can't acquire m to update the predicate, and we'd deadlock.
     * Reject the configuration up front (POSIX leaves it undefined too).
     */
    ASSERT(!m || !(m->flags & KMUTEX_FL_RECURSIVE) || m->lock_count == 1);

    if (UNLIKELY(in_panic())) {

        /* The mutex, if any, stays locked: there is nobody else to take it */
        if (l)
            preempt_lock_release(l);
        else
            enable_preemption();

        kcond_wait_in_panic(sig);

        if (l)
            preempt_lock_acquire(l);

        return true;
    }

    if (sig && pending_signals()) {

        /*
         * A signal came before this point, when who sent it could not wake us
         * up: we were not sleeping. Therefore, we must not sleep now, as nobody
         * would wake us up for it later. For the caller, this is a wake-up as
         * any other: it checks the signals after it.
         */
        if (!l)
            enable_preemption();

        return true;
    }

    prepare_to_wait_on(WOBJ_KCOND, c, NO_EXTRA, &c->wait_list);

    if (timeout_ticks != KCOND_WAIT_FOREVER)
        task_set_wakeup_timer(curr, timeout_ticks);

    if (m) {
        kmutex_unlock(m);
    }

    /* Go to sleep until a signal is fired or timeout happens */
    if (l)
        preempt_lock_sleep(l);
    else
        enter_sleep_wait_state();

    /* ------------------- We've been woken up ------------------- */

    if (timeout_ticks != KCOND_WAIT_FOREVER)
        task_cancel_wakeup_timer(curr);

    /*
     * wait_obj_reset() returns the older value of wobj.ptr: in case it was
     * NULL, we'll return true (no timeout). Note: that happens (no wobj)
     * because in kcond_signal_int() we reset task's wobj before wakeing it up.
     *
     * In case `wobj.ptr` was != NULL, we woke up because of the timeout (which
     * doesn't reset the wobj), therefore return false.
     */

    ret = !wait_obj_reset(&curr->wobj);

    if (m) {
        kmutex_lock(m); // Re-acquire the lock [if any]
    }

    return ret;
}

bool kcond_wait(struct kcond *c, struct kmutex *m, u32 timeout_ticks)
{
    disable_preemption();
    return kcond_wait_int(c, m, NULL, timeout_ticks, false);
}

/*
 * As kcond_wait(), for a wait that a signal sent to the current task has to
 * end: it does not sleep at all if such a signal is pending already. The check
 * and the sleep are one step, and no other task can send a signal in the
 * middle: checking with pending_signals() before calling kcond_wait() is not
 * the same, as the signal can come between the two.
 *
 * After it, the caller checks pending_signals() as after kcond_wait().
 */
bool kcond_wait_sig(struct kcond *c, struct kmutex *m, u32 timeout_ticks)
{
    disable_preemption();
    return kcond_wait_int(c, m, NULL, timeout_ticks, true);
}

/*
 * As kcond_wait_sig(), for what is guarded by a preempt_lock and not by a
 * mutex. The caller acquires `l`, just once, looks at what it waits for, and
 * calls this function, that gives up the lock and sleeps, in one step. Who
 * changes that signals the condition after the change. So, no signal is lost:
 * either the change comes before the look, that sees it, or the change and the
 * signal come both when the caller sleeps already.
 *
 * It returns with `l` held, and the caller looks again.
 */
bool kcond_wait_sig_atomic(struct kcond *c,
                           struct preempt_lock *l,
                           u32 timeout_ticks)
{
    return kcond_wait_int(c, NULL, l, timeout_ticks, true);
}

static void
kcond_signal_int(struct kcond *c, struct wait_obj *wo)
{
    struct task *ti;

    ASSERT(!is_preemption_enabled());
    DEBUG_ONLY(check_not_in_irq_handler());

    ti = wo->type != WOBJ_MWO_ELEM
        ? CONTAINER_OF(wo, struct task, wobj)
        : CONTAINER_OF(wo, struct mwobj_elem, wobj)->ti;

    if (wo->type == WOBJ_MWO_ELEM) {

        /*
         * Multi-obj path (poll/select). Always remove the elem from
         * c->wait_list via wait_obj_reset() and stash it in
         * waiter->signaled_list, so the wakee can later identify which kcond(s)
         * fired in O(num_signaled) instead of scanning the whole elems[] array.
         *
         * Recording the signal is unconditional: even if `ti` is no longer
         * SLEEPING (e.g. the timer already woke it, or a previous signal did),
         * the waiter may choose to re-sleep when it discovers nothing is ready
         * — in that case mobj_waiter_rearm_signaled() will drain signaled_list
         * and re-attach the elems. wake_up() itself is only called when the
         * task is still SLEEPING, since otherwise it's a no-op anyway.
         *
         * And only when it sleeps on its multi-obj waiter. The elems stay in
         * the kconds' lists while poll() and select() check the files, which
         * can put the task to sleep on a kmutex (pipe_write_ready() takes the
         * pipe's): waking it from there would make kmutex_lock() return
         * without the lock. The signal recorded above is enough: the waiter
         * looks at signaled_list before it goes to sleep.
         */

        struct mwobj_elem *e = CONTAINER_OF(wo, struct mwobj_elem, wobj);
        ASSERT(e->type == WOBJ_KCOND);

        wait_obj_reset(wo);
        list_add_tail(&e->waiter->signaled_list, &e->signaled_node);

        if (ti                                             &&
            atomic_load(&ti->state) == TASK_STATE_SLEEPING &&
            ti->wobj.type == WOBJ_MWO_WAITER)
        {
            wake_up(ti);
        }

        return;
    }

    /* Single-obj path: traditional kcond wait. */
    if (!ti || atomic_load(&ti->state) != TASK_STATE_SLEEPING) {
        /* the signal is lost, that's typical for conditions */
        return;
    }

    ASSERT(wo->type == WOBJ_KCOND);
    wait_obj_reset(wo);
    wake_up(ti);
}

void kcond_signal_one(struct kcond *c)
{
    if (UNLIKELY(in_panic())) {
        kcond_signal_in_panic();
        return;
    }

    disable_preemption();
    {
        DEBUG_ONLY(check_not_in_irq_handler());

        if (!list_is_empty(&c->wait_list)) {

            struct wait_obj *wobj =
                list_first_obj(&c->wait_list, struct wait_obj, wait_list_node);

            kcond_signal_int(c, wobj);
        }
    }
    enable_preemption();
}

void kcond_signal_all(struct kcond *c)
{
    struct wait_obj *wo_pos, *temp;

    if (UNLIKELY(in_panic())) {
        kcond_signal_in_panic();
        return;
    }

    disable_preemption();
    {
        DEBUG_ONLY(check_not_in_irq_handler());

        list_for_each(wo_pos, temp, &c->wait_list, wait_list_node) {
            kcond_signal_int(c, wo_pos);
        }
    }
    enable_preemption();
}

void kcond_destroy(struct kcond *c)
{
    ASSERT(list_is_empty(&c->wait_list));
    bzero(c, sizeof(struct kcond));
}
