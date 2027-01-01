/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/self_tests.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/sync.h>
#include <tilck/kernel/timer.h>
#include <tilck/kernel/errno.h>

static struct kcond conds[2];
static atomic_int_t mobj_se_test_signal_counter;
static bool mobj_se_test_assumption_failed;

static void mobj_waiter_sig_thread(void *arg)
{
    ulong n = (ulong) arg;
    u64 ticks_to_sleep = (u64)(n + 1) * KRN_TIMER_HZ / 2;

    printk("[thread %lu] sleep for %" PRIu64 " ticks\n", n, ticks_to_sleep);
    kernel_sleep(ticks_to_sleep);

    printk("[thread %lu] signal cond %ld\n", n, n);
    kcond_signal_one(&conds[n]);
    atomic_fetch_add(&mobj_se_test_signal_counter, 1);
}

static void mobj_waiter_wait_thread(void *arg)
{
    struct multi_obj_waiter *w;

    printk("[wait th] Start\n");

    if (atomic_load(&mobj_se_test_signal_counter) > 0) {
        printk("[wait th] Test timing assumption failed, re-try\n");
        mobj_se_test_assumption_failed = true;
        return;
    }

    w = allocate_mobj_waiter(ARRAY_SIZE(conds));
    VERIFY(w != NULL);

    for (int j = 0; j < ARRAY_SIZE(conds); j++)
        mobj_waiter_set(w, j, WOBJ_KCOND, &conds[j], &conds[j].wait_list);

    for (int i = 0; i < ARRAY_SIZE(conds); i++) {

        printk("[wait th]: going to sleep on waiter obj\n");

        disable_preemption();
        prepare_to_wait_on_multi_obj(w);
        enter_sleep_wait_state();

        printk("[wait th ] wake up #%u\n", i);

        for (int j = 0; j < w->count; j++) {

            struct mwobj_elem *me = &w->elems[j];

            if (me->type && !me->wobj.type) {
                printk("[wait th ]    -> condition #%u was signaled\n", j);
                mobj_waiter_reset(me);
            }
        }
    }

    free_mobj_waiter(w);
}

void selftest_mobj_waiter(void)
{
    int tids[ARRAY_SIZE(conds)];
    int w_tid;

retry:

    atomic_store(&mobj_se_test_signal_counter, 0);
    mobj_se_test_assumption_failed = false;

    for (int i = 0; i < ARRAY_SIZE(conds); i++) {
        kcond_init(&conds[i]);
        tids[i] = kthread_create(&mobj_waiter_sig_thread, 0, TO_PTR(i));
        VERIFY(tids[i] > 0);
    }

    w_tid = kthread_create(&mobj_waiter_wait_thread, 0, NULL);
    VERIFY(w_tid > 0);

    kthread_join_all(tids, ARRAY_SIZE(tids), true);
    kthread_join(w_tid, true);

    for (int i = 0; i < ARRAY_SIZE(conds); i++)
        kcond_destroy(&conds[i]);

    if (mobj_se_test_assumption_failed)
        goto retry;

    se_regular_end();
}

REGISTER_SELF_TEST(mobj_waiter, se_short, &selftest_mobj_waiter)

/* -------------------------------------------------- */
/*       multi-obj waiter: signaled_list / rearm      */
/* -------------------------------------------------- */

/*
 * Exercise the signaled_list bookkeeping that poll()/select() rely on to
 * survive a "wake up but nothing's ready" iteration.
 *
 * The check is synchronous on purpose — the test task itself drives every
 * step, so there's no scheduling race to worry about. The kcond_signal_int
 * MWO_ELEM path doesn't require `ti` to be SLEEPING; it only wakes the task
 * if it is, and otherwise just records the signal. That lets us "fire" a
 * signal from the same task that owns the waiter, observe the resulting
 * list state, rearm, and fire again.
 *
 * The property under test: after the rearm helper drains signaled_list, the
 * fired elem is back in its kcond's wait_list — so the NEXT signal on that
 * kcond reaches us instead of falling on an empty list. Without this, the
 * poll/select continue-and-resleep path is deaf to follow-up signals.
 */

static struct kcond rearm_test_cond_a;
static struct kcond rearm_test_cond_b;

void selftest_mobj_waiter_rearm(void)
{
    struct multi_obj_waiter *w;

    kcond_init(&rearm_test_cond_a);
    kcond_init(&rearm_test_cond_b);

    w = allocate_mobj_waiter(2);
    VERIFY(w != NULL);

    mobj_waiter_set(w, 0, WOBJ_KCOND,
                    &rearm_test_cond_a, &rearm_test_cond_a.wait_list);
    mobj_waiter_set(w, 1, WOBJ_KCOND,
                    &rearm_test_cond_b, &rearm_test_cond_b.wait_list);

    /* Baseline: both elems registered, signaled_list empty. */
    VERIFY(!list_is_empty(&rearm_test_cond_a.wait_list));
    VERIFY(!list_is_empty(&rearm_test_cond_b.wait_list));
    VERIFY(list_is_empty(&w->signaled_list));

    /* Signal A: elem 0 moves to signaled_list, elem 1 is untouched. */
    kcond_signal_one(&rearm_test_cond_a);
    VERIFY(list_is_empty(&rearm_test_cond_a.wait_list));
    VERIFY(!list_is_empty(&rearm_test_cond_b.wait_list));
    VERIFY(!list_is_empty(&w->signaled_list));

    /* Signal B too: both elems are now in signaled_list. */
    kcond_signal_one(&rearm_test_cond_b);
    VERIFY(list_is_empty(&rearm_test_cond_a.wait_list));
    VERIFY(list_is_empty(&rearm_test_cond_b.wait_list));
    VERIFY(!list_is_empty(&w->signaled_list));

    /*
     * Rearm: signaled_list should drain, and each elem should be back in
     * the kcond it was originally registered against. This is exactly what
     * poll()/select() do before a re-sleep when the predicate re-check
     * comes back empty — the property we're guarding against regressing.
     */
    disable_preemption();
    mobj_waiter_rearm_signaled(w);
    enable_preemption();

    VERIFY(!list_is_empty(&rearm_test_cond_a.wait_list));
    VERIFY(!list_is_empty(&rearm_test_cond_b.wait_list));
    VERIFY(list_is_empty(&w->signaled_list));

    /* And a follow-up signal on A finds the rearmed elem. */
    kcond_signal_one(&rearm_test_cond_a);
    VERIFY(list_is_empty(&rearm_test_cond_a.wait_list));
    VERIFY(!list_is_empty(&w->signaled_list));

    free_mobj_waiter(w);
    kcond_destroy(&rearm_test_cond_a);
    kcond_destroy(&rearm_test_cond_b);

    se_regular_end();
}

REGISTER_SELF_TEST(mobj_waiter_rearm, se_short, &selftest_mobj_waiter_rearm)

/* -------------------------------------------------- */
/*     multi-obj waiter: asleep on a mutex meanwhile  */
/* -------------------------------------------------- */

/*
 * poll() and select() stay registered on their kconds while they look at the
 * files, and looking can put them to sleep on a mutex: pipe_write_ready() and
 * the others take the pipe's. A kcond signalled then must not wake the task
 * from the mutex: that would return it from kmutex_lock() without the lock.
 * The signal must only be recorded, for the waiter to find before it sleeps.
 *
 * The test task holds a mutex; a thread registers a waiter on a kcond, as
 * poll() does, and blocks on the mutex; the test task signals the kcond, then
 * releases the mutex. The thread must own the mutex when kmutex_lock()
 * returns, and find the signal in its signaled_list.
 */

static struct kmutex mwm_mutex;
static struct kcond mwm_cond;
static bool mwm_owned;
static bool mwm_recorded;

static void mobj_waiter_mutex_thread(void *unused)
{
    struct multi_obj_waiter *w = allocate_mobj_waiter(1);
    VERIFY(w != NULL);

    mobj_waiter_set(w, 0, WOBJ_KCOND, &mwm_cond, &mwm_cond.wait_list);

    kmutex_lock(&mwm_mutex);
    mwm_owned = mwm_mutex.owner_task == get_curr_task();

    if (mwm_owned)
        kmutex_unlock(&mwm_mutex);

    mwm_recorded = !list_is_empty(&w->signaled_list);
    free_mobj_waiter(w);
}

static bool mwm_is_anyone_waiting_on_mutex(void)
{
    bool ret;

    disable_preemption();
    {
        ret = !list_is_empty(&mwm_mutex.wait_list);
    }
    enable_preemption();
    return ret;
}

void selftest_mobj_waiter_mutex(void)
{
    int tid;

    kmutex_init(&mwm_mutex, 0, LRANK_UNCHECKED);
    kcond_init(&mwm_cond);
    mwm_owned = mwm_recorded = false;

    kmutex_lock(&mwm_mutex);
    tid = kthread_create(&mobj_waiter_mutex_thread, 0, NULL);
    VERIFY(tid > 0);

    /* Let the thread register on the kcond and block on the mutex */
    for (int i = 0; i < KRN_TIMER_HZ && !mwm_is_anyone_waiting_on_mutex(); i++)
        kernel_sleep(1);

    VERIFY(mwm_is_anyone_waiting_on_mutex());

    kcond_signal_one(&mwm_cond);
    kmutex_unlock(&mwm_mutex);
    kthread_join(tid, true);

    VERIFY(mwm_owned);
    VERIFY(mwm_recorded);

    kcond_destroy(&mwm_cond);
    kmutex_destroy(&mwm_mutex);
    se_regular_end();
}

REGISTER_SELF_TEST(mobj_waiter_mutex, se_short, &selftest_mobj_waiter_mutex)

/* -------------------------------------------------- */
/*     multi-obj waiter: the sleep of poll()/select() */
/* -------------------------------------------------- */

/*
 * mobj_waiter_sleep() with two conditions, signalled before the sleep, during
 * the sleep, and not at all. In each case, all the conditions have to be set
 * again at the end: if one was not, the next signal there would be lost.
 */

#define MWS_TIMEOUT                       (5)     /* ticks */

static struct kcond mws_conds[2];
static struct task *mws_waiter_task;      /* the one that runs the test */

static void mws_signal_during_the_sleep(void *cond)
{
    bool asleep = false;

    for (int i = 0; i < KRN_TIMER_HZ && !asleep; i++) {
        kernel_sleep(1);
        asleep = mws_waiter_task->wobj.type == WOBJ_MWO_WAITER;
    }

    VERIFY(asleep);
    kcond_signal_one(cond);
}

/* Also the signal before the sleep: if it was lost, we would get -ETIME */
static void mws_check_that_all_are_set(struct multi_obj_waiter *w)
{
    /* Nothing is left of the signals that we know about already */
    VERIFY(mobj_waiter_sleep(w, get_ticks(), 1) == -ETIME);

    for (int i = 0; i < ARRAY_SIZE(mws_conds); i++) {
        kcond_signal_one(&mws_conds[i]);
        VERIFY(mobj_waiter_sleep(w, get_ticks(), KRN_TIMER_HZ) == 0);
    }
}

void selftest_mobj_waiter_sleep(void)
{
    struct multi_obj_waiter *w;
    u64 start;
    int tid;

    mws_waiter_task = get_curr_task();
    w = allocate_mobj_waiter(ARRAY_SIZE(mws_conds));
    VERIFY(w != NULL);

    for (int i = 0; i < ARRAY_SIZE(mws_conds); i++) {
        kcond_init(&mws_conds[i]);
        mobj_waiter_set(w, i, WOBJ_KCOND,
                        &mws_conds[i], &mws_conds[i].wait_list);
    }

    mws_check_that_all_are_set(w);
    mws_check_that_all_are_set(w);

    for (int i = 0; i < ARRAY_SIZE(mws_conds); i++) {

        tid = kthread_create(&mws_signal_during_the_sleep, 0, &mws_conds[i]);
        VERIFY(tid > 0);
        VERIFY(mobj_waiter_sleep(w, get_ticks(), 2 * KRN_TIMER_HZ) == 0);
        kthread_join(tid, true);
        mws_check_that_all_are_set(w);
    }

    start = get_ticks();
    VERIFY(mobj_waiter_sleep(w, start, MWS_TIMEOUT) == -ETIME);
    VERIFY(get_ticks() - start >= MWS_TIMEOUT);

    /* The same, but now the time has passed already: there is no sleep */
    VERIFY(mobj_waiter_sleep(w, start, MWS_TIMEOUT) == -ETIME);
    mws_check_that_all_are_set(w);

    free_mobj_waiter(w);

    for (int i = 0; i < ARRAY_SIZE(mws_conds); i++)
        kcond_destroy(&mws_conds[i]);

    se_regular_end();
}

REGISTER_SELF_TEST(mobj_waiter_sleep, se_short, &selftest_mobj_waiter_sleep)
