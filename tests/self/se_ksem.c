/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_debug.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/utils.h>

#include <tilck/kernel/process.h>
#include <tilck/kernel/sync.h>
#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/self_tests.h>
#include <tilck/kernel/timer.h>

static struct ksem test_sem;

enum sem_test_state {

    NOT_STARTED,
    BLOCKED,
    DONE,
};

struct sem_test_data {

    int units;
    atomic_int_t state;
    int tid;
};

static struct sem_test_data sem_test_waiters[] =
{
    { .units =  1, .state = { .v = NOT_STARTED }, .tid = -1 },
    { .units =  3, .state = { .v = NOT_STARTED }, .tid = -1 },
    { .units =  5, .state = { .v = NOT_STARTED }, .tid = -1 },
    { .units = 10, .state = { .v = NOT_STARTED }, .tid = -1 },
};

static void ksem_test_wait_thread(void *arg)
{
    struct sem_test_data *ctx = arg;
    int rc;

    printk("ksem wait thread %d, wait: %d\n", get_curr_tid(), ctx->units);

    rc = ksem_wait(&test_sem, ctx->units, KSEM_WAIT_FOREVER);

    if (rc != 0) {
        panic("ksem_wait() failed with: %d\n", rc);
    }

    printk("wait(%d) done, rem_counter: %d\n", ctx->units, test_sem.counter);
    atomic_store(&ctx->state, DONE);
}

/*
 * Create a waiter and return when it is asleep in ksem_wait().
 *
 * ksem_signal() serves the waiters in the order of the semaphore's wait list,
 * which is the order of their arrival, and the checks in selftest_ksem() depend
 * on it. When many threads are ready, the scheduler decides which one arrives
 * first: so, the waiters are created one at a time, each one only when the one
 * before it is already in the list.
 */
static void
ksem_test_create_waiter(struct sem_test_data *ctx)
{
    struct task *task;

    disable_preemption();
    {
        ctx->tid = kthread_create(ksem_test_wait_thread, 0, ctx);
        VERIFY(ctx->tid > 0);
    }
    enable_preemption();
    yield_until_last();

    disable_preemption();
    {
        task = get_task(ctx->tid);
        VERIFY(task != NULL);
        VERIFY(atomic_load(&task->state) == TASK_STATE_SLEEPING);
    }
    enable_preemption();
    atomic_store(&ctx->state, BLOCKED);
}

static void
ksem_test_check_sem_counter(int expected)
{
    disable_preemption();

    if (test_sem.counter == expected)
        goto out;

    printk("FAIL: counter: %d != expected: %d\n", test_sem.counter, expected);

    for (u32 i = 0; i < ARRAY_SIZE(sem_test_waiters); i++) {

        struct task *task = get_task(sem_test_waiters[i].tid);

        printk("waiter[%u, tid: %d]: units: %d, state: %d, task state: %s\n",
               i, sem_test_waiters[i].tid,
               sem_test_waiters[i].units,
               atomic_load(&sem_test_waiters[i].state),
               task ? task_state_str[atomic_load(&task->state)] : "N/A");
    }

    panic("ksem test failure");

out:
    enable_preemption();
}

void selftest_ksem(void)
{
    int rc;
    ksem_init(&test_sem, 0, 1000);

    printk("Running the wait threads...\n");

    for (u32 i = 0; i < ARRAY_SIZE(sem_test_waiters); i++)
        ksem_test_create_waiter(&sem_test_waiters[i]);

    VERIFY(atomic_load(&sem_test_waiters[0].state) == BLOCKED);
    VERIFY(atomic_load(&sem_test_waiters[1].state) == BLOCKED);
    VERIFY(atomic_load(&sem_test_waiters[2].state) == BLOCKED);
    VERIFY(atomic_load(&sem_test_waiters[3].state) == BLOCKED);
    ksem_test_check_sem_counter(0);

    printk("signal(2)\n");
    rc = ksem_signal(&test_sem, 2);
    VERIFY(rc == 0);
    yield_until_last();

    ksem_test_check_sem_counter(1);
    VERIFY(atomic_load(&sem_test_waiters[0].state) == DONE);
    VERIFY(atomic_load(&sem_test_waiters[1].state) == BLOCKED);
    VERIFY(atomic_load(&sem_test_waiters[2].state) == BLOCKED);
    VERIFY(atomic_load(&sem_test_waiters[3].state) == BLOCKED);

    printk("signal(9)\n");
    rc = ksem_signal(&test_sem, 9);
    VERIFY(rc == 0);
    yield_until_last();

    ksem_test_check_sem_counter(2);
    VERIFY(atomic_load(&sem_test_waiters[0].state) == DONE);
    VERIFY(atomic_load(&sem_test_waiters[1].state) == DONE);
    VERIFY(atomic_load(&sem_test_waiters[2].state) == DONE);
    VERIFY(atomic_load(&sem_test_waiters[3].state) == BLOCKED);

    printk("signal(5)\n");
    rc = ksem_signal(&test_sem, 5);
    VERIFY(rc == 0);
    yield_until_last();

    ksem_test_check_sem_counter(2+5);
    VERIFY(atomic_load(&sem_test_waiters[0].state) == DONE);
    VERIFY(atomic_load(&sem_test_waiters[1].state) == DONE);
    VERIFY(atomic_load(&sem_test_waiters[2].state) == DONE);
    VERIFY(atomic_load(&sem_test_waiters[3].state) == BLOCKED);

    printk("signal(3)\n");
    rc = ksem_signal(&test_sem, 3);
    VERIFY(rc == 0);
    yield_until_last();

    ksem_test_check_sem_counter(0);
    VERIFY(atomic_load(&sem_test_waiters[0].state) == DONE);
    VERIFY(atomic_load(&sem_test_waiters[1].state) == DONE);
    VERIFY(atomic_load(&sem_test_waiters[2].state) == DONE);
    VERIFY(atomic_load(&sem_test_waiters[3].state) == DONE);

    printk("Done\n");
    ksem_destroy(&test_sem);

    if (se_is_stop_requested())
        se_interrupted_end();
    else
        se_regular_end();
}

REGISTER_SELF_TEST(ksem, se_short, &selftest_ksem)
