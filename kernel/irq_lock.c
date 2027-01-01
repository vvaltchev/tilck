/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>

#include <tilck/kernel/hal.h>
#include <tilck/kernel/irq_lock.h>
#include <tilck/kernel/lock_rank.h>

/*
 * How many times an irq_lock is acquired now, all the instances together, and
 * how the interrupts were before the first one. Only who has the interrupts
 * disabled changes them: so, there's no need for atomic operations.
 *
 * It's one state for the whole kernel, as it's for the preemption: nothing can
 * interrupt who holds an irq_lock, and no task is switched to another one while
 * it does. Therefore, whoever finds the count at 0 is the first one to acquire.
 */
u32 __irq_locks_held;
ulong __irq_locks_old_state;

bool is_any_irq_lock_held(void)
{
    return __irq_locks_held > 0;
}

void irq_locks_reset(void)
{
    ASSERT(!are_interrupts_enabled());
    __irq_locks_held = 0;
    lock_rank_reset_irq();
}

/* `l` has just been acquired: for the first time, if its count is 1 */
void debug_irq_lock_acquired(struct irq_lock *l)
{
    if (DEBUG_CHECKS) {
        if (l->count == 1)
            lock_rank_acquire_irq(l->rank);
    }
}

/* The opposite: if its count is 0, now `l` is free */
void debug_irq_lock_released(struct irq_lock *l)
{
    if (DEBUG_CHECKS) {

        /* Otherwise, somebody has enabled them while the lock was held */
        ASSERT(!are_interrupts_enabled());
        ASSERT(is_any_irq_lock_held());

        if (!l->count)
            lock_rank_release_irq(l->rank);
    }
}
