/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/atomics.h>
#include <tilck/common/utils.h>

#include <tilck/kernel/worker_thread.h>
#include <tilck/kernel/sync.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/timer.h>
#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/self_tests.h>

static atomic_u32_t g_counter;
static u64 g_cycles_begin;

struct se_wth_ctx {
    struct worker_thread *wth;
    struct kmutex m;
    struct kcond c;
};

static void test_wth_func(void *arg)
{
    atomic_fetch_add(&g_counter, 1);
}

static void test_wth_func2(void *arg)
{
    atomic_fetch_add(&g_counter, 1);
    kernel_sleep_ms(50);
}

static void end_test(void *arg)
{
    struct se_wth_ctx *ctx = arg;

    const u32 max_jobs = wth_get_queue_size(ctx->wth);
    const u32 tot_iters = max_jobs * 10;

    u64 elapsed = RDTSC() - g_cycles_begin;

    VERIFY(atomic_load(&g_counter) == tot_iters);

    printk("[se_wth] Avg cycles per job "
           "(enqueue + execute): %" PRIu64 "\n",
           elapsed / atomic_load(&g_counter));

    printk("[se_wth] end_test() waiting to grab the lock\n");
    kmutex_lock(&ctx->m);
    {
        printk("[se_wth] end_test() holding the lock and signalling cond\n");
        kcond_signal_one(&ctx->c);
    }
    kmutex_unlock(&ctx->m);
    printk("[se_wth] end_test() func completed\n");
}

void selftest_wth(void)
{
    struct se_wth_ctx ctx;
    u32 last_counter_val;
    u32 counter_now;
    u32 attempts;
    u32 max_jobs;
    u32 tot_iters;
    bool added;
    const u32 attempts_check = 500 * 1000;
    u32 yields_count = 0;
    u64 tot_attempts = 0;

    ctx.wth = wth_find_worker(WTH_PRIO_LOWEST);
    VERIFY(ctx.wth != NULL);

    max_jobs = wth_get_queue_size(ctx.wth);
    tot_iters = max_jobs * 10;

    kcond_init(&ctx.c);
    kmutex_init(&ctx.m, 0, LRANK_UNCHECKED);
    atomic_store(&g_counter, 0);

    ASSERT(is_preemption_enabled());
    printk("[se_wth] BEGIN\n");

    g_cycles_begin = RDTSC();

    for (u32 i = 0; i < tot_iters; i++) {

        attempts = 1;
        last_counter_val = atomic_load(&g_counter);
        bool did_yield = false;

        do {

            added = wth_enqueue_on(ctx.wth, &test_wth_func, NULL);
            attempts++;

            if (!(attempts % attempts_check)) {

                counter_now = atomic_load(&g_counter);

                if (counter_now == last_counter_val) {

                    if (did_yield)
                        panic("It seems that jobs don't get executed");

                    did_yield = true;
                    yields_count++;
                    kernel_yield();
                }
            }

        } while (!added);

        tot_attempts += attempts;
    }

    last_counter_val = atomic_load(&g_counter);
    printk("[se_wth] Main test done\n");
    printk("[se_wth] AVG attempts: %u\n", (u32)(tot_attempts/tot_iters));
    printk("[se_wth] Yields:       %u\n", yields_count);
    printk("[se_wth] counter now:  %u\n", last_counter_val);
    printk("[se_wth] now wait for completion...\n");

    kernel_sleep(1);
    attempts = 0;

    do {

        counter_now = atomic_load(&g_counter);

        if (counter_now == last_counter_val) {

            /*
             * Note: we must keep in mind that we cannot rely that 100% of the
             * time after kernel_sleep() the worker thread will be able to run,
             * without being preempted and increment our `g_counter`. In theory
             * we might still get there first.
             */

            if (attempts++ >= 3)
                panic("It seems that jobs don't get executed");

            kernel_sleep(SCHED_LATENCY_TICKS);
            continue;
        }

        attempts = 0;
        last_counter_val = counter_now;
        kernel_sleep(1);

    } while (counter_now < tot_iters);

    printk("[se_wth] DONE, counter: %u\n", counter_now);
    printk("[se_wth] enqueue end_test()\n");
    kmutex_lock(&ctx.m);
    {
        printk("[se_wth] Under lock, before enqueue\n");

        do {
            added = wth_enqueue_on(ctx.wth, &end_test, &ctx);
        } while (!added);

        printk("[se_wth] Under lock, AFTER enqueue\n");
        printk("[se_wth] Now, wait on cond\n");
        kcond_wait(&ctx.c, &ctx.m, KCOND_WAIT_FOREVER);
    }
    kmutex_unlock(&ctx.m);
    kcond_destroy(&ctx.c);
    kmutex_destroy(&ctx.m);
    printk("[se_wth] END\n");
    se_regular_end();
}

REGISTER_SELF_TEST(wth, se_short, &selftest_wth)

void selftest_wth2(void)
{
    struct worker_thread *wth;
    bool added;
    int cnt = 0;

    atomic_store(&g_counter, 0);
    wth = wth_find_worker(WTH_PRIO_LOWEST);
    ASSERT(wth != NULL);

    printk("[se_wth] enqueue 10 jobs\n");

    while (cnt < 10) {

        added = wth_enqueue_on(wth, &test_wth_func2, NULL);

        if (added)
            cnt++;
    }

    printk("[se_wth] done\n");
    printk("[se_wth] wait for completion\n");
    wth_wait_for_completion(wth);

    if (atomic_load(&g_counter) != 10)
        panic("[se_wth] counter (%d) != 10", atomic_load(&g_counter));

    printk("[se_wth] everything is OK\n");
}

REGISTER_SELF_TEST(wth2, se_short, &selftest_wth2)

void selftest_wth_perf(void)
{
    bool added;
    u64 start, elapsed;
    u32 n = 0;
    struct worker_thread *wth = wth_find_worker(WTH_PRIO_LOWEST);

    /*
     * Suppress the producer/worker race for the duration of the
     * measurement by holding preemption disabled across the loop. The
     * first wth_enqueue_on() triggers wth_wakeup(), which sets
     * need_resched; with preemption disabled here, the matching
     * enable_preemption() inside wth_enqueue_on() can't yield to the
     * worker (we're nested), so the queue actually fills to its
     * capacity and the loop terminates deterministically on the first
     * `!added`. Without this scaffolding, the test relied on the
     * producer happening to out-pace the worker — a timing-dependent
     * assumption that doesn't hold when the worker drains as fast as
     * the producer enqueues (the queue stays at 0–1 items forever).
     *
     * What we end up measuring is the raw cost of a successful
     * wth_enqueue_on() call when the queue has room — which is what
     * "enqueue cycles" should mean here. enable_preemption() at the
     * end honors the pending need_resched and finally yields to the
     * worker to drain.
     */
    disable_preemption();
    {
        start = RDTSC();

        do {

            added = wth_enqueue_on(wth, &test_wth_func, NULL);

            if (added)
                n++;

        } while (added);

        elapsed = RDTSC() - start;
    }
    enable_preemption();

    ASSERT(n > 0); // SA: avoid division by zero warning
    printk("Avg. job enqueue cycles: %" PRIu64 " [%i jobs]\n", elapsed/n, n);
    se_regular_end();
}

REGISTER_SELF_TEST(wth_perf, se_short, &selftest_wth_perf)

struct se_wth_all_ctx {
    struct task *workers[WTH_MAX_THREADS];
    int count;
};

static int get_worker_tasks_cb(void *obj, void *arg)
{
    struct task *ti = obj;
    struct se_wth_all_ctx *ctx = arg;

    if (is_worker_thread(ti)) {
        VERIFY(ctx->count < ARRAY_SIZE(ctx->workers));
        ctx->workers[ctx->count++] = ti;
    }

    return 0;
}

/* Wait up to 1 second for the jobs to bring `g_counter` to `value` */
static bool wait_for_counter(u32 value)
{
    for (int i = 0; i < KRN_TIMER_HZ && atomic_load(&g_counter) != value; i++)
        kernel_sleep(1);

    return atomic_load(&g_counter) == value;
}

static void test_wth_all_func(void *arg)
{
    VERIFY(get_curr_task() == arg);
    atomic_fetch_add(&g_counter, 1);
}

/*
 * Check that each worker thread in the system, no matter who created it and
 * when, runs the jobs enqueued on it. The workers are found among the tasks,
 * and not in the array that the scheduler looks at: a worker missing there
 * would never run.
 */
void selftest_wth_all(void)
{
    static struct se_wth_all_ctx ctx;

    ctx.count = 0;
    disable_preemption();
    {
        iterate_over_tasks(&get_worker_tasks_cb, &ctx);
    }
    enable_preemption();
    VERIFY(ctx.count > 0);

    for (int i = 0; i < ctx.count; i++) {

        struct task *const ti = ctx.workers[i];
        struct worker_thread *const wth = ti->worker_thread;
        const char *const name = wth_get_name(wth);

        printk("[se_wth] worker '%s', prio: %d, tid: %d\n",
               name ? name : "generic", wth_get_priority(wth), ti->tid);

        atomic_store(&g_counter, 0);
        VERIFY(wth_enqueue_on(wth, &test_wth_all_func, ti));

        if (!wait_for_counter(1))
            panic("[se_wth] the worker didn't run its job in 1 second");
    }

    se_regular_end();
}

REGISTER_SELF_TEST(wth_all, se_short, &selftest_wth_all)

static void test_wth_self_func(void *arg)
{
    struct worker_thread *wth = arg;

    VERIFY(get_curr_task() == wth_get_task(wth));
    VERIFY(wth_enqueue_on(wth, &test_wth_func, NULL));
    atomic_fetch_add(&g_counter, 1);
}

/* Check that a job can enqueue another job on the worker that is running it */
void selftest_wth_self(void)
{
    struct worker_thread *wth = wth_find_worker(WTH_PRIO_LOWEST);

    atomic_store(&g_counter, 0);
    VERIFY(wth_enqueue_on(wth, &test_wth_self_func, wth));

    if (!wait_for_counter(2))
        panic("[se_wth] jobs run: %u, expected: 2", atomic_load(&g_counter));

    printk("[se_wth] both jobs run\n");
    se_regular_end();
}

REGISTER_SELF_TEST(wth_self, se_short, &selftest_wth_self)

struct se_wth_order_ctx {

    struct worker_thread *high;
    struct worker_thread *low;
    struct ksem sem;
    bool signal_sem;           /* the long job has to signal `sem` */
    atomic_int_t job_running;  /* the long job is not over yet */
    atomic_int_t in_time;      /* the woken task found it as expected */
    atomic_int_t spins;        /* counted by the spinner, when it runs */
    atomic_int_t stop_spinner;
    bool displaced;            /* the spinner ran during the long job */
};

/* A job that keeps the CPU for 20 ticks */
static void test_wth_long_job(void *arg)
{
    struct se_wth_order_ctx *ctx = arg;
    const int spins = atomic_load(&ctx->spins);
    const u64 end = get_ticks() + 20;

    if (ctx->signal_sem)
        ksem_signal(&ctx->sem, 1);

    while (get_ticks() < end) { }

    ctx->displaced = atomic_load(&ctx->spins) != spins;
    atomic_store(&ctx->job_running, 0);
}

static void test_wth_run_long_job(struct se_wth_order_ctx *ctx)
{
    atomic_store(&ctx->job_running, 1);
    VERIFY(wth_enqueue_on(ctx->low, &test_wth_long_job, ctx));
    wth_wait_for_completion(ctx->low);
}

/* An ordinary task whose sleep ends in the middle of the long job */
static void test_wth_sleeper(void *arg)
{
    struct se_wth_order_ctx *ctx = arg;

    kernel_sleep(10);
    atomic_store(&ctx->in_time, !atomic_load(&ctx->job_running));
}

/* An ordinary task that is always ready to run, and counts when it does */
static void test_wth_spinner(void *arg)
{
    struct se_wth_order_ctx *ctx = arg;

    while (!atomic_load(&ctx->stop_spinner))
        atomic_fetch_add(&ctx->spins, 1);
}

/* A job that waits for the long job, run by another worker, to signal `sem` */
static void test_wth_sem_job(void *arg)
{
    struct se_wth_order_ctx *ctx = arg;

    VERIFY(ksem_wait(&ctx->sem, 1, KSEM_WAIT_FOREVER) == 0);
    atomic_store(&ctx->in_time, atomic_load(&ctx->job_running));
}

/*
 * Check what displaces a running worker thread: not the wake-up of an ordinary
 * task, nor one that is ready to run all the time, but the wake-up of a worker
 * with a higher priority, also when it waits inside a job, and when it is the
 * running worker that wakes it up.
 */
void selftest_wth_order(void)
{
    static struct se_wth_all_ctx all;
    static struct se_wth_order_ctx ctx;
    int tid;

    all.count = 0;
    disable_preemption();
    {
        iterate_over_tasks(&get_worker_tasks_cb, &all);
    }
    enable_preemption();

    ctx.high = wth_find_worker(WTH_PRIO_HIGHEST);
    ctx.low = ctx.high;

    for (int i = 0; i < all.count; i++) {

        struct worker_thread *const wth = all.workers[i]->worker_thread;

        if (wth_get_priority(wth) > wth_get_priority(ctx.low))
            ctx.low = wth;
    }

    printk("[se_wth] the sleep of an ordinary task ends during a job\n");
    tid = kthread_create(&test_wth_sleeper, 0, &ctx);
    VERIFY(tid > 0);
    kernel_sleep(1); /* let it go to sleep */
    test_wth_run_long_job(&ctx);
    kthread_join(tid, true);

    if (!atomic_load(&ctx.in_time))
        panic("[se_wth] an ordinary task displaced a running worker");

    printk("[se_wth] an ordinary task is ready to run during the jobs\n");
    atomic_store(&ctx.stop_spinner, 0);
    ctx.displaced = false;
    tid = kthread_create(&test_wth_spinner, 0, &ctx);
    VERIFY(tid > 0);

    for (int i = 0; i < 5 && !ctx.displaced; i++)
        test_wth_run_long_job(&ctx);

    atomic_store(&ctx.stop_spinner, 1);
    kthread_join(tid, true);

    if (ctx.displaced)
        panic("[se_wth] a task that was ready displaced a running worker");

    if (ctx.low == ctx.high) {
        printk("[se_wth] only one worker: skip the rest of the test\n");
        se_regular_end();
        return;
    }

    printk("[se_wth] a job wakes up a worker with a higher priority\n");
    ksem_init(&ctx.sem, 0, 1);
    ctx.signal_sem = true;
    VERIFY(wth_enqueue_on(ctx.high, &test_wth_sem_job, &ctx));
    kernel_sleep(1); /* let it wait */
    test_wth_run_long_job(&ctx);
    wth_wait_for_completion(ctx.high);
    ksem_destroy(&ctx.sem);

    if (!atomic_load(&ctx.in_time))
        panic("[se_wth] a worker waited for one with a lower priority");

    se_regular_end();
}

REGISTER_SELF_TEST(wth_order, se_short, &selftest_wth_order)

static bool mutex_released;

static void test_wth_mutex_job(void *arg)
{
    struct se_wth_ctx *ctx = arg;

    kmutex_lock(&ctx->m);
    VERIFY(mutex_released);
    kmutex_unlock(&ctx->m);
}

static void test_wth_deferred_timer(struct ktimer *t, void *unused)
{
    atomic_fetch_add(&g_counter, 1);
}

/*
 * Make a deferred timer expire while the worker that has to run its callback is
 * sleeping inside a job, until the caller releases the mutex. At the return of
 * this function, the timer waits for the worker.
 */
static void
test_wth_expire_during_job(struct se_wth_ctx *ctx, struct ktimer *timer)
{
    atomic_store(&g_counter, 0);
    mutex_released = false;

    VERIFY(wth_enqueue_on(ctx->wth, &test_wth_mutex_job, ctx));
    kernel_sleep(1); /* let the job wait for the mutex */
    ktimer_arm(timer, 2);
    kernel_sleep(5);
    VERIFY(atomic_load(&g_counter) == 0);
}

/*
 * A deferred timer expires while the worker that has to run its callback is
 * sleeping inside a job: it must not end that sleep. The callback runs after
 * the job.
 */
void selftest_wth_deferred(void)
{
    static struct ktimer timer;
    struct se_wth_ctx ctx;

    ctx.wth = wth_find_worker(WTH_PRIO_HIGHEST);
    kmutex_init(&ctx.m, 0, LRANK_UNCHECKED);
    ktimer_init(&timer,
                &test_wth_deferred_timer,
                NULL,
                KTIMER_MODE_DEFERRED);

    kmutex_lock(&ctx.m);
    {
        test_wth_expire_during_job(&ctx, &timer);
        mutex_released = true;
    }
    kmutex_unlock(&ctx.m);

    if (!wait_for_counter(1))
        panic("[se_wth] the timer's callback didn't run in 1 second");

    kmutex_destroy(&ctx.m);
    se_regular_end();
}

REGISTER_SELF_TEST(wth_deferred, se_short, &selftest_wth_deferred)

/*
 * Arm again a deferred timer that has expired and waits for the worker: that
 * has to replace the run that was about to come, as for a timer that has not
 * expired yet.
 */
void selftest_wth_rearm(void)
{
    static struct ktimer timer;
    struct se_wth_ctx ctx;

    ctx.wth = wth_find_worker(WTH_PRIO_HIGHEST);
    kmutex_init(&ctx.m, 0, LRANK_UNCHECKED);
    ktimer_init(&timer,
                &test_wth_deferred_timer,
                NULL,
                KTIMER_MODE_DEFERRED);

    /* Far in the future, and then cancelled: the callback never runs */
    kmutex_lock(&ctx.m);
    {
        test_wth_expire_during_job(&ctx, &timer);
        ktimer_arm(&timer, 3600 * KRN_TIMER_HZ);
        VERIFY(atomic_load(&g_counter) == 0);
        VERIFY(ktimer_cancel(&timer));
        mutex_released = true;
    }
    kmutex_unlock(&ctx.m);
    wth_wait_for_completion(ctx.wth);
    VERIFY(atomic_load(&g_counter) == 0);

    /* It expires again before the worker looks at it: the callback runs once */
    kmutex_lock(&ctx.m);
    {
        test_wth_expire_during_job(&ctx, &timer);
        ktimer_arm(&timer, 2);
        kernel_sleep(5);
        VERIFY(atomic_load(&g_counter) == 0);
        mutex_released = true;
    }
    kmutex_unlock(&ctx.m);
    wth_wait_for_completion(ctx.wth);
    VERIFY(atomic_load(&g_counter) == 1);

    /* The worker is still able to run a job */
    VERIFY(wth_enqueue_on(ctx.wth, &test_wth_func, NULL));
    wth_wait_for_completion(ctx.wth);
    VERIFY(atomic_load(&g_counter) == 2);

    kmutex_destroy(&ctx.m);
    se_regular_end();
}

REGISTER_SELF_TEST(wth_rearm, se_short, &selftest_wth_rearm)
