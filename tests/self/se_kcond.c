/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/sched.h>
#include <tilck/kernel/sync.h>
#include <tilck/kernel/timer.h>
#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/self_tests.h>

#define THREAD_COUNT                       (2)

static struct kcond cond = { 0 };
static struct kmutex cond_mutex = { 0 };
static atomic_int_t waiters_ready;

static void kcond_thread_test(void *arg)
{
    const int tn = (int)(ulong)arg;
    kmutex_lock(&cond_mutex);

    printk("[thread %i]: under lock, waiting for signal..\n", tn);

    /*
     * Increment under cond_mutex BEFORE kcond_wait. kcond_wait() adds
     * curr to the cond's wait_list before releasing the mutex, so when
     * the signal generator next acquires the mutex and reads
     * waiters_ready, every counted thread is guaranteed to be on the
     * wait_list. Without this barrier, the signal generator could
     * signal_all and exit before a slow-to-start waiter ever calls
     * kcond_wait(), leaving that waiter blocked forever.
     */
    atomic_fetch_add(&waiters_ready, 1);

    bool success = kcond_wait(&cond, &cond_mutex, KCOND_WAIT_FOREVER);

    if (success)
        printk("[thread %i]: under lock, signal received..\n", tn);
    else
        panic("[thread %i]: under lock, kcond_wait() FAILED\n", tn);

    kmutex_unlock(&cond_mutex);

    printk("[thread %i]: exit\n", tn);
}

static void kcond_thread_wait_ticks(void *unused)
{
    kmutex_lock(&cond_mutex);
    printk("[kcond wait ticks]: holding the lock, run wait()\n");

    bool success = kcond_wait(&cond, &cond_mutex, KRN_TIMER_HZ/2);

    if (!success)
        printk("[kcond wait ticks]: woke up due to timeout, as expected!\n");
    else
        panic("[kcond wait ticks] FAILED: kcond_wait() returned true.");

    kmutex_unlock(&cond_mutex);
}


static void kcond_thread_signal_generator(void *unused)
{
    int tid;

    /*
     * Wait until both kcond_thread_test instances are queued on the cond.
     * We acquire the mutex to read waiters_ready in the same critical
     * section that the waiters use to enqueue themselves; without this,
     * a waiter could still be blocked at kmutex_lock() when we signal,
     * miss the broadcast, and then wait forever in kcond_wait().
     */
    while (true) {
        kmutex_lock(&cond_mutex);
        {
            if (atomic_load(&waiters_ready) == THREAD_COUNT)
                break;
        }
        kmutex_unlock(&cond_mutex);
        kernel_sleep(1);
    }

    printk("[thread signal]: both waiters queued, signal_all!\n");

    kcond_signal_all(&cond);
    kmutex_unlock(&cond_mutex);

    printk("[thread signal]: exit\n");

    printk("Run thread kcond_thread_wait_ticks\n");

    if ((tid = kthread_create(&kcond_thread_wait_ticks, 0, NULL)) < 0)
        panic("Unable to create a thread for kcond_thread_wait_ticks()");

    kthread_join(tid, true);
}

void selftest_kcond(void)
{
    int tids[THREAD_COUNT + 1];
    kmutex_init(&cond_mutex, 0, LRANK_UNCHECKED);
    kcond_init(&cond);
    atomic_store(&waiters_ready, 0);

    for (u32 i = 0; i < THREAD_COUNT; i++) {
        tids[i] = kthread_create(&kcond_thread_test, 0, TO_PTR(i + 1));
        VERIFY(tids[i] > 0);
    }

    tids[THREAD_COUNT] =
        kthread_create(&kcond_thread_signal_generator, 0, NULL);
    VERIFY(tids[THREAD_COUNT] > 0);

    kthread_join_all(tids, ARRAY_SIZE(tids), true);
    kcond_destroy(&cond);
    se_regular_end();
}

REGISTER_SELF_TEST(kcond, se_short, &selftest_kcond)

static atomic_int_t atomic_test_event;

/* The test creates a thread with this lock held */
static struct preempt_lock atomic_test_lock =
    STATIC_PREEMPT_LOCK(LRANK_UNCHECKED);

static void kcond_atomic_thread(void *unused)
{
    atomic_store(&atomic_test_event, 1);
    kcond_signal_all(&cond);
}

/*
 * We have looked for the event of a thread and we are about to sleep, while
 * that thread is ready to run and to signal the condition. If it could do that
 * before the sleep, we would sleep until the timeout.
 */
void selftest_kcond_atomic(void)
{
    int tid;

    kcond_init(&cond);

    for (int i = 0; i < 100; i++) {

        atomic_store(&atomic_test_event, 0);
        preempt_lock_acquire(&atomic_test_lock);

        tid = kthread_create(&kcond_atomic_thread, 0, NULL);
        VERIFY(tid > 0);
        sched_set_need_resched();
        VERIFY(!atomic_load(&atomic_test_event));

        if (!kcond_wait_sig_atomic(&cond, &atomic_test_lock, KRN_TIMER_HZ))
            panic("[iteration %d]: the signal is lost", i);

        VERIFY(preempt_lock_is_held(&atomic_test_lock));
        preempt_lock_release(&atomic_test_lock);
        VERIFY(is_preemption_enabled());
        VERIFY(atomic_load(&atomic_test_event));
        kthread_join(tid, true);
    }

    kcond_destroy(&cond);
    se_regular_end();
}

REGISTER_SELF_TEST(kcond_atomic, se_short, &selftest_kcond_atomic)
