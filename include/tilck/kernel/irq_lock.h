/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/lock_rank.h>

/*
 * A lock made of the interrupts of the CPU. To acquire it disables them, and to
 * release it puts them back as they were: so it never waits, and while it's
 * held nothing else runs, whichever instance that is: no other task and no
 * interrupt handler.
 *
 * It's the lock for what the interrupt handlers use too. There, a preempt_lock
 * guards nothing: a handler runs also with the preemption disabled. Everybody
 * who uses the data acquires the lock, the handlers included: they run with the
 * interrupts enabled, and another handler can interrupt them.
 *
 * As for a preempt_lock, an instance adds a name for what is guarded, a place
 * in the order of all the locks and a count of its own: just who holds it can
 * release it, and can also acquire it again. The differences are:
 *
 *    - Hold it for a few instructions. Until the release, no interrupt is
 *      served, whatever its priority is: no lock of the kernel costs more.
 *
 *    - Who holds it cannot acquire a preempt_lock, and so it cannot allocate
 *      memory. Just printk() works: see lock_rank.h.
 *
 *    - To release it is not a preemption point. Who wakes up a task does that
 *      with the preemption disabled, and enables it again after the release.
 *
 * The interrupts are disabled by the first irq_lock acquired, and come back
 * with the last one released, in any order. If they were disabled already, they
 * stay so. Nobody can enable them in the meanwhile: see the ASSERTs in
 * irq_entry() and in debug_irq_lock_released().
 *
 * What is not a lock still disables the interrupts directly: the code that
 * enters or leaves an interrupt, that switches to another task and never comes
 * back, or that halts the machine.
 */
struct irq_lock {
    u16 count;                 /* How many times it is acquired now */
    u16 rank;                  /* Its place among the locks: see lock_rank.h */
};

#define STATIC_IRQ_LOCK(r)                                            \
    {                                                                 \
        .count = 0,                                                   \
        .rank = (r),                                                  \
    }

/*
 * For panic(), with the interrupts disabled: what was held, by whoever was
 * interrupted, will never be released. Forget it, or the next irq_lock would
 * not be the first one, and its release would leave the interrupts disabled.
 */
void irq_locks_reset(void);

void debug_irq_lock_acquired(struct irq_lock *l);
void debug_irq_lock_released(struct irq_lock *l);
bool is_any_irq_lock_held(void);

static ALWAYS_INLINE void
irq_lock_init(struct irq_lock *l, enum lock_rank rank)
{
    l->count = 0;
    l->rank = (u16)rank;
}

static ALWAYS_INLINE void
irq_lock_acquire(struct irq_lock *l)
{
    extern u32 __irq_locks_held;        /* see irq_lock.c */
    extern ulong __irq_locks_old_state; /* see irq_lock.c */
    ulong old_state;

    disable_interrupts(&old_state);

    if (!__irq_locks_held++)
        __irq_locks_old_state = old_state;

    l->count++;

    if (DEBUG_CHECKS)
        debug_irq_lock_acquired(l);
}

static ALWAYS_INLINE void
irq_lock_release(struct irq_lock *l)
{
    extern u32 __irq_locks_held;        /* see irq_lock.c */
    extern ulong __irq_locks_old_state; /* see irq_lock.c */

    ASSERT(l->count > 0);
    l->count--;

    if (DEBUG_CHECKS)
        debug_irq_lock_released(l);

    if (!--__irq_locks_held)
        enable_interrupts(&__irq_locks_old_state);
}

/* For the ASSERTs of the functions that need the lock from their caller */
static ALWAYS_INLINE bool
irq_lock_is_held(struct irq_lock *l)
{
    return l->count > 0;
}
