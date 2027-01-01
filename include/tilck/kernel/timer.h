/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck_gen_headers/config_sched.h>
#include <tilck/common/basic_defs.h>
#include <tilck/common/utils.h>

#include <tilck/kernel/bintree.h>
#include <tilck/kernel/list.h>

/*
 * The ticks to wait when a wait has no time limit: a time that never comes, and
 * that can be added to the current one without wrapping.
 */
#define WAIT_FOREVER           (UINT64_MAX / 2)

void kernel_sleep(u64 ticks);  /* sleep for `ticks` timer ticks (jiffies) */
void kernel_sleep_sig(u64 ticks); /* the same, unless a signal is pending */
void kernel_sleep_ms(u64 ms);  /* sleep for `ms` milliseconds */
void delay_us(u32 us);         /* busy-wait for `us` microseconds */

/* Rounded up: who waits for `ms` milliseconds must not wait less than that */
static ALWAYS_INLINE u64
ms_to_ticks(u64 ms)
{
    return div_round_up64(ms, 1000 / KRN_TIMER_HZ);
}

/* It guards the clock: see kernel/timer.c */
struct irq_lock;
extern struct irq_lock time_lock;

u64 get_ticks(void);
void init_timer(void);
bool timer_handle_nested_irq(void);

/*
 * ktimer: deadline-driven kernel timer object.
 *
 * Each task carries a primary_timer embedded in struct task; additional
 * timers (POSIX timer_create, kernel-internal deferred work, ...) are
 * heap-allocated and owned by the caller. Embedders typically recover
 * their wrapper struct from a ktimer * via CONTAINER_OF inside fire(),
 * but a generic ctx pointer is also passed in for callers that don't
 * want to wrap.
 *
 * Mode controls where fire() runs:
 *
 *   KTIMER_MODE_IRQ
 *      fire() is called from tick_all_timers() in timer-IRQ context,
 *      with timers_lock held: so, with the interrupts disabled. Must
 *      be brief and acquire nothing but the irq_locks that come after
 *      that one (see lock_rank.h): no blocking, no allocation. It can
 *      arm and cancel timers. This is the mode the primary timer uses
 *      to wake a sleeping task — the cheapest path.
 *
 *   KTIMER_MODE_DEFERRED
 *      tick_all_timers() chains the expired ktimer onto an internal
 *      list and wakes worker_threads[0]; fire() is then called from
 *      wth_process_single_job() in task context, with preemption
 *      disabled and interrupts enabled. Use when the callback is too
 *      heavy for IRQ context but still needs to run at the highest
 *      worker-thread priority (e.g. POSIX timer signal delivery). It
 *      cannot sleep: a callback that has to gives a job to a worker
 *      thread, with wth_enqueue_anywhere().
 *
 * To arm a timer that is armed already moves it to the new time, wherever
 * it waits. That's true also for a deferred one that has expired and waits
 * for the worker: its callback runs once, at the new time. Just an interrupt
 * handler can arm it when the worker has already taken it, to run its
 * callback: then, that one runs now and at the new time.
 *
 * Cancellation: ktimer_cancel() returns true if the timer was armed and
 * its callback had not started: now it will not run. False means that
 * there was nothing to cancel: the timer was never armed, it was cancelled
 * already, or its callback has run. In the last case, for who calls
 * ktimer_cancel() from a task, the callback has finished, it's never in the
 * middle:
 *
 *   - KTIMER_MODE_IRQ: the callback runs with the interrupts disabled. This
 *     is true for an interrupt handler too.
 *
 *   - KTIMER_MODE_DEFERRED: to take the timer out of the list and to run
 *     its callback is one step, with the preemption disabled around both.
 *     An interrupt handler can come in the middle of it: there, false does
 *     not mean that the callback has finished.
 *
 * So, after the call a task can free what the callback uses, and the timer
 * too. The only exception is the callback itself, when it cancels its own
 * timer: it gets false, while it's running.
 */

enum ktimer_mode {
    KTIMER_MODE_IRQ,
    KTIMER_MODE_DEFERRED,
};

struct ktimer {

    struct bintree_node tree_node;
    u64 wakeup_at_tick;                /* 0 = not in the AVL tree */

    void (*fire)(struct ktimer *, void *ctx);
    void *ctx;
    enum ktimer_mode mode;

    /* Linkage on the deferred-fire list (KTIMER_MODE_DEFERRED only) */
    struct list_node deferred_node;
};

void ktimer_init(struct ktimer *t,
                 void (*fire)(struct ktimer *, void *ctx),
                 void *ctx,
                 enum ktimer_mode mode);

void ktimer_arm(struct ktimer *t, u64 ticks_from_now);
bool ktimer_cancel(struct ktimer *t);
bool ktimer_is_armed(struct ktimer *t);

/*
 * Drain pending KTIMER_MODE_DEFERRED callbacks. Called from
 * wth_process_single_job() before reading the ring buffer, only for
 * worker_threads[0].
 */
void run_pending_ktimers(void);

/*
 * True iff at least one KTIMER_MODE_DEFERRED fire is queued and
 * awaiting its callback. wth_run() consults this with wth_sleep_lock
 * held, when it decides if the worker can sleep, to close the race
 * window between an empty list, the rb-empty sleep decision, and an
 * IRQ that arrives in between.
 */
bool ktimer_has_pending_deferred(void);

/*
 * Fire callback for a task's embedded primary_timer (KTIMER_MODE_IRQ):
 * wakes the task from sleep. Exposed here so init_task_lists() can
 * pass it to ktimer_init() without depending on a timer-internal header.
 */
struct task;
void task_primary_timer_fire(struct ktimer *t, void *ctx);
