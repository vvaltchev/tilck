/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * A wait with a timeout arms the wake-up timer of the task. If anything else
 * ends that wait, the timer must go away with it: otherwise, it would end the
 * next wait of the same task, whatever it waits for.
 *
 * A thread does two waits. The first one has a timeout, and it's ended before
 * that. The second one has none, or it's longer: it has to go on past the time
 * of the first one, until somebody ends it.
 */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/atomics.h>

#include <tilck/kernel/sched.h>
#include <tilck/kernel/sync.h>
#include <tilck/kernel/timer.h>
#include <tilck/kernel/self_tests.h>

#define WT_TIMEOUT                 (KRN_TIMER_HZ / 20)  /* of the first wait */
#define WT_LONG_TIMEOUT            (KRN_TIMER_HZ * 10)

enum wt_first_wait {
    WT_KERNEL_SLEEP,
    WT_KCOND,
    WT_KSEM,
    WT_FIRST_WAITS_COUNT,
};

enum wt_second_wait {
    WT_KCOND_FOREVER,
    WT_KCOND_LONGER,
    WT_SPIN_THEN_KCOND,
    WT_KMUTEX,
    WT_KSEM_FOREVER,
    WT_SECOND_WAITS_COUNT,
};

static const char *const wt_first_wait_str[WT_FIRST_WAITS_COUNT] =
{
    [WT_KERNEL_SLEEP] = "kernel_sleep()",
    [WT_KCOND]        = "kcond_wait()",
    [WT_KSEM]         = "ksem_wait()",
};

static const char *const wt_second_wait_str[WT_SECOND_WAITS_COUNT] =
{
    [WT_KCOND_FOREVER]   = "kcond_wait()",
    [WT_KCOND_LONGER]    = "kcond_wait(), long timeout",
    [WT_SPIN_THEN_KCOND] = "no wait for a while, then kcond_wait()",
    [WT_KMUTEX]          = "kmutex_lock()",
    [WT_KSEM_FOREVER]    = "ksem_wait()",
};

static struct kcond wt_cond;
static struct kmutex wt_mutex;
static struct ksem wt_sem;

static enum wt_first_wait wt_first;
static enum wt_second_wait wt_second;

static atomic_int_t wt_first_done;     /* the thread is past the first wait */
static atomic_int_t wt_released;       /* the second wait can end now */
static int wt_failures;

static void wt_do_first_wait(void)
{
    switch (wt_first) {

        case WT_KERNEL_SLEEP:
            kernel_sleep(WT_TIMEOUT);
            break;

        case WT_KCOND:
            kcond_wait(&wt_cond, NULL, WT_TIMEOUT);
            break;

        case WT_KSEM:
            ksem_wait(&wt_sem, 1, WT_TIMEOUT);
            break;

        default:
            NOT_REACHED();
    }
}

/* Returns true if the wait says that it was not a timeout */
static bool wt_do_second_wait(void)
{
    const u64 start = get_ticks();
    bool res = true;

    switch (wt_second) {

        case WT_KCOND_FOREVER:
            res = kcond_wait(&wt_cond, NULL, KCOND_WAIT_FOREVER);
            break;

        case WT_KCOND_LONGER:
            res = kcond_wait(&wt_cond, NULL, WT_LONG_TIMEOUT);
            break;

        case WT_SPIN_THEN_KCOND:

            /* The timer of the first wait would expire while we're running */
            while (get_ticks() - start < WT_TIMEOUT) { }
            res = kcond_wait(&wt_cond, NULL, KCOND_WAIT_FOREVER);
            break;

        case WT_KMUTEX:
            kmutex_lock(&wt_mutex);
            kmutex_unlock(&wt_mutex);
            break;

        case WT_KSEM_FOREVER:
            res = ksem_wait(&wt_sem, 1, KSEM_WAIT_FOREVER) == 0;
            break;

        default:
            NOT_REACHED();
    }

    return res;
}

static void wt_thread(void *unused)
{
    bool res;

    wt_do_first_wait();
    atomic_store(&wt_first_done, 1);
    res = wt_do_second_wait();

    if (!res || !atomic_load(&wt_released)) {

        printk("    FAILED: the second wait ended too early, returning %s\n",
               res ? "true" : "false");

        wt_failures++;
    }
}

/* End the wait of the thread, the first one or the second one */
static void wt_signal_object(bool sem)
{
    if (sem)
        ksem_signal(&wt_sem, 1);
    else
        kcond_signal_all(&wt_cond);
}

/*
 * End the first wait. If the host is so slow that its timeout has expired, do
 * nothing: nothing is tested, and that's fine.
 */
static void wt_end_first_wait(int tid, bool by_signal)
{
    struct task *ti;

    disable_preemption();
    {
        ti = get_task(tid);

        if (ti && atomic_load(&ti->state) == TASK_STATE_SLEEPING &&
            !atomic_load(&wt_first_done))
        {
            if (by_signal)
                wake_up(ti);     /* as a signal does: signal_wakeup_task() */
            else
                wt_signal_object(wt_first == WT_KSEM);
        }
    }
    enable_preemption();
}

static void
wt_run(enum wt_first_wait first, enum wt_second_wait second, bool by_signal)
{
    int tid;

    printk("%s ended by %s, then: %s\n",
           wt_first_wait_str[first],
           by_signal ? "a signal" : "what it waits for",
           wt_second_wait_str[second]);

    wt_first = first;
    wt_second = second;
    atomic_store(&wt_first_done, 0);
    atomic_store(&wt_released, 0);

    kcond_init(&wt_cond);
    kmutex_init(&wt_mutex, 0, LRANK_UNCHECKED);
    ksem_init(&wt_sem, 0, KSEM_NO_MAX);
    kmutex_lock(&wt_mutex);

    if ((tid = kthread_create(&wt_thread, 0, NULL)) < 0)
        panic("Unable to create the thread");

    kernel_sleep(2);
    wt_end_first_wait(tid, by_signal);

    /* The timer of the first wait expires in the meanwhile, if it's armed */
    kernel_sleep(2 * WT_TIMEOUT);

    atomic_store(&wt_released, 1);
    kmutex_unlock(&wt_mutex);
    wt_signal_object(second == WT_KSEM_FOREVER);
    kthread_join(tid, true);

    kmutex_destroy(&wt_mutex);
    kcond_destroy(&wt_cond);
    ksem_destroy(&wt_sem);
}

void selftest_wait_timer(void)
{
    wt_failures = 0;

    for (int i = 0; i < WT_SECOND_WAITS_COUNT; i++) {
        wt_run(WT_KERNEL_SLEEP, i, true);
        wt_run(WT_KCOND, i, true);
        wt_run(WT_KCOND, i, false);
        wt_run(WT_KSEM, i, false);
    }

    VERIFY(wt_failures == 0);
    se_regular_end();
}

REGISTER_SELF_TEST(wait_timer, se_med, &selftest_wait_timer)
