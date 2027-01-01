/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * preempt_lock_sleep() with the real scheduler: the unit tests, that check the
 * rest of the preempt_lock, have none.
 */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/sched.h>
#include <tilck/kernel/sync.h>
#include <tilck/kernel/timer.h>
#include <tilck/kernel/self_tests.h>

/*
 * It guards the two variables below, from the test and from the thread that it
 * creates at each turn. The test creates that thread with this lock held.
 */
static struct preempt_lock se_pl_lock = STATIC_PREEMPT_LOCK(LRANK_UNCHECKED);
static struct task *se_pl_waiter;      /* who waits for the event */
static bool se_pl_event;

static void se_preempt_lock_thread(void *unused)
{
    preempt_lock_acquire(&se_pl_lock);
    {
        se_pl_event = true;

        if (se_pl_waiter->wobj.type != WOBJ_NONE)
            wake_up(se_pl_waiter);
    }
    preempt_lock_release(&se_pl_lock);
}

/*
 * We have looked for the event of a thread and we are about to sleep, while
 * that thread is ready to run, to make the change and to wake us up. It must
 * not do that before the sleep, when there is nobody to wake up.
 */
static void se_preempt_lock_sleep_turn(int turn)
{
    struct task *const curr = get_curr_task();
    int tid;

    preempt_lock_acquire(&se_pl_lock);
    se_pl_waiter = curr;
    se_pl_event = false;

    tid = kthread_create(&se_preempt_lock_thread, 0, NULL);
    VERIFY(tid > 0);
    sched_set_need_resched();
    VERIFY(!se_pl_event);

    prepare_to_wait_on(WOBJ_TASK, TO_PTR(tid), NO_EXTRA, NULL);
    task_set_wakeup_timer(curr, KRN_TIMER_HZ);
    preempt_lock_sleep(&se_pl_lock);

    /* The lock is ours again, once, and nothing else disabled the preemption */
    VERIFY(se_pl_lock.count == 1);
    VERIFY(get_preempt_disable_count() == 1);
    task_cancel_wakeup_timer(curr);

    /* Who wakes us up resets our wait object, but the timer does not */
    if (wait_obj_reset(&curr->wobj))
        panic("[turn %d]: the wake-up is lost", turn);

    VERIFY(se_pl_event);
    preempt_lock_release(&se_pl_lock);
    VERIFY(is_preemption_enabled());
    kthread_join(tid, true);
}

void selftest_preempt_lock_sleep(void)
{
    for (int i = 0; i < 100; i++)
        se_preempt_lock_sleep_turn(i);

    se_regular_end();
}

REGISTER_SELF_TEST(preempt_lock_sleep, se_short, &selftest_preempt_lock_sleep)
