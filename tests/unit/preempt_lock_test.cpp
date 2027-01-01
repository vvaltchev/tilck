/* SPDX-License-Identifier: BSD-2-Clause */

#include <gtest/gtest.h>
#include "expect_panic.h"

extern "C" {
    #include <tilck/common/basic_defs.h>
    #include <tilck/kernel/sched.h>
}

using namespace testing;

class preempt_lock_test : public Test {

protected:

    void SetUp() override {
        base = get_preempt_disable_count();
        ASSERT_FALSE(debug_is_any_preempt_lock_held());
    }

    void TearDown() override {
        ASSERT_EQ(get_preempt_disable_count(), base);
        ASSERT_FALSE(debug_is_any_preempt_lock_held());
    }

    /* How many sections are open now, over the ones before the test */
    int sections() {
        return get_preempt_disable_count() - base;
    }

    int base;
};

TEST_F(preempt_lock_test, acquire_and_release)
{
    struct preempt_lock l = STATIC_PREEMPT_LOCK(LRANK_UNCHECKED);

    ASSERT_FALSE(preempt_lock_is_held(&l));

    preempt_lock_acquire(&l);
    {
        ASSERT_TRUE(preempt_lock_is_held(&l));
        ASSERT_EQ(l.count, 1u);
        ASSERT_EQ(sections(), 1);
    }
    preempt_lock_release(&l);

    ASSERT_FALSE(preempt_lock_is_held(&l));
    ASSERT_EQ(l.count, 0u);
    ASSERT_EQ(sections(), 0);
}

/* A lock that was in use is free again after preempt_lock_init() */
TEST_F(preempt_lock_test, init)
{
    struct preempt_lock l;

    memset(&l, 0xff, sizeof(l));
    preempt_lock_init(&l, LRANK_UNCHECKED);
    ASSERT_FALSE(preempt_lock_is_held(&l));
    ASSERT_EQ(l.count, 0u);
}

/* Who holds it can acquire it again: it is free after as many releases */
TEST_F(preempt_lock_test, acquired_again_by_its_holder)
{
    struct preempt_lock l = STATIC_PREEMPT_LOCK(LRANK_UNCHECKED);

    preempt_lock_acquire(&l);
    preempt_lock_acquire(&l);
    preempt_lock_acquire(&l);
    ASSERT_EQ(l.count, 3u);
    ASSERT_EQ(sections(), 3);

    preempt_lock_release(&l);
    preempt_lock_release(&l);
    ASSERT_TRUE(preempt_lock_is_held(&l));
    ASSERT_EQ(sections(), 1);

    preempt_lock_release(&l);
    ASSERT_FALSE(preempt_lock_is_held(&l));
}

/* Each instance has its own count, and the order of the releases is free */
TEST_F(preempt_lock_test, two_instances)
{
    struct preempt_lock a = STATIC_PREEMPT_LOCK(LRANK_UNCHECKED);
    struct preempt_lock b = STATIC_PREEMPT_LOCK(LRANK_UNCHECKED);

    preempt_lock_acquire(&a);
    ASSERT_TRUE(preempt_lock_is_held(&a));
    ASSERT_FALSE(preempt_lock_is_held(&b));

    preempt_lock_acquire(&b);
    preempt_lock_acquire(&a);
    ASSERT_EQ(a.count, 2u);
    ASSERT_EQ(b.count, 1u);
    ASSERT_EQ(sections(), 3);

    preempt_lock_release(&a);
    preempt_lock_release(&b);
    ASSERT_TRUE(preempt_lock_is_held(&a));
    ASSERT_FALSE(preempt_lock_is_held(&b));
    ASSERT_EQ(sections(), 1);

    preempt_lock_release(&a);
    ASSERT_FALSE(preempt_lock_is_held(&a));
}

/* It ends its section as enable_preemption_nosched() does */
TEST_F(preempt_lock_test, release_ex_nosched)
{
    struct preempt_lock l = STATIC_PREEMPT_LOCK(LRANK_UNCHECKED);

    preempt_lock_acquire(&l);
    ASSERT_EQ(sections(), 1);

    preempt_lock_release_ex(&l, PREEMPT_LOCK_NOSCHED);
    ASSERT_FALSE(preempt_lock_is_held(&l));
    ASSERT_EQ(sections(), 0);
}

/* What switch_to_task() checks: is any lock held, by anybody? */
TEST_F(preempt_lock_test, any_lock_held)
{
    struct preempt_lock a = STATIC_PREEMPT_LOCK(LRANK_UNCHECKED);
    struct preempt_lock b = STATIC_PREEMPT_LOCK(LRANK_UNCHECKED);

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    preempt_lock_acquire(&a);
    preempt_lock_acquire(&b);
    ASSERT_TRUE(debug_is_any_preempt_lock_held());

    preempt_lock_release(&a);
    ASSERT_TRUE(debug_is_any_preempt_lock_held());

    preempt_lock_release(&b);
    ASSERT_FALSE(debug_is_any_preempt_lock_held());
}

/* It cannot be released by who does not hold it (debug builds) */
TEST_F(preempt_lock_test, release_when_free)
{
    struct preempt_lock l = STATIC_PREEMPT_LOCK(LRANK_UNCHECKED);

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    expect_panic("l->count > 0", [&]() {
        preempt_lock_release(&l);
    });

    /* Also with the preemption disabled by something else */
    disable_preemption();
    {
        expect_panic("l->count > 0", [&]() {
            preempt_lock_release(&l);
        });
    }
    enable_preemption();

    /* And once more than it was acquired */
    preempt_lock_acquire(&l);
    preempt_lock_release(&l);

    expect_panic("l->count > 0", [&]() {
        preempt_lock_release(&l);
    });
}

/* An instance does not release another one (debug builds) */
TEST_F(preempt_lock_test, release_of_another_instance)
{
    struct preempt_lock a = STATIC_PREEMPT_LOCK(LRANK_UNCHECKED);
    struct preempt_lock b = STATIC_PREEMPT_LOCK(LRANK_UNCHECKED);

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    preempt_lock_acquire(&a);
    {
        expect_panic("l->count > 0", [&]() {
            preempt_lock_release(&b);
        });

        /* The child process died: here `a` is still held, once */
        ASSERT_EQ(a.count, 1u);
    }
    preempt_lock_release(&a);
}

/* Who sleeps gives up the lock: it must have acquired it just once */
TEST_F(preempt_lock_test, sleep_with_the_lock_not_held_once)
{
    struct preempt_lock l = STATIC_PREEMPT_LOCK(LRANK_UNCHECKED);

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    expect_panic("l->count == 1", [&]() {
        preempt_lock_sleep(&l);
    });

    /* Twice: after one release, somebody else still needs the lock */
    preempt_lock_acquire(&l);
    preempt_lock_acquire(&l);
    {
        expect_panic("l->count == 1", [&]() {
            preempt_lock_sleep(&l);
        });

        /* The child process died: here the lock is still held, twice */
        ASSERT_EQ(l.count, 2u);
    }
    preempt_lock_release(&l);
    preempt_lock_release(&l);
}
