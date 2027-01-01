/* SPDX-License-Identifier: BSD-2-Clause */

#include <gtest/gtest.h>
#include "expect_panic.h"

extern "C" {
    #include <tilck/common/basic_defs.h>
    #include <tilck/kernel/hal.h>
    #include <tilck/kernel/irq_lock.h>
}

using namespace testing;

/* Each test begins and ends with the interrupts enabled and no lock held */
class irq_lock_test : public Test {

protected:

    void SetUp() override {
        ASSERT_TRUE(are_interrupts_enabled());
        ASSERT_FALSE(is_any_irq_lock_held());
    }

    void TearDown() override {
        ASSERT_TRUE(are_interrupts_enabled());
        ASSERT_FALSE(is_any_irq_lock_held());
    }
};

TEST_F(irq_lock_test, acquire_and_release)
{
    struct irq_lock l = STATIC_IRQ_LOCK(LRANK_UNCHECKED);

    ASSERT_FALSE(irq_lock_is_held(&l));

    irq_lock_acquire(&l);
    {
        ASSERT_TRUE(irq_lock_is_held(&l));
        ASSERT_EQ(l.count, 1u);
        ASSERT_FALSE(are_interrupts_enabled());
    }
    irq_lock_release(&l);

    ASSERT_FALSE(irq_lock_is_held(&l));
    ASSERT_EQ(l.count, 0u);
    ASSERT_TRUE(are_interrupts_enabled());
}

/* A lock that was in use is free again after irq_lock_init() */
TEST_F(irq_lock_test, init)
{
    struct irq_lock l;

    memset(&l, 0xff, sizeof(l));
    irq_lock_init(&l, LRANK_UNCHECKED);
    ASSERT_FALSE(irq_lock_is_held(&l));
    ASSERT_EQ(l.count, 0u);
}

/* Who holds it can acquire it again: it is free after as many releases */
TEST_F(irq_lock_test, acquired_again_by_its_holder)
{
    struct irq_lock l = STATIC_IRQ_LOCK(LRANK_UNCHECKED);

    irq_lock_acquire(&l);
    irq_lock_acquire(&l);
    irq_lock_acquire(&l);
    ASSERT_EQ(l.count, 3u);

    irq_lock_release(&l);
    irq_lock_release(&l);
    ASSERT_TRUE(irq_lock_is_held(&l));
    ASSERT_FALSE(are_interrupts_enabled());

    irq_lock_release(&l);
    ASSERT_FALSE(irq_lock_is_held(&l));
    ASSERT_TRUE(are_interrupts_enabled());
}

/* The interrupts come back with the last release, whichever lock that is */
TEST_F(irq_lock_test, two_instances)
{
    struct irq_lock a = STATIC_IRQ_LOCK(LRANK_UNCHECKED);
    struct irq_lock b = STATIC_IRQ_LOCK(LRANK_UNCHECKED);

    irq_lock_acquire(&a);
    irq_lock_acquire(&b);
    irq_lock_release(&b);
    ASSERT_TRUE(irq_lock_is_held(&a));
    ASSERT_FALSE(irq_lock_is_held(&b));
    ASSERT_FALSE(are_interrupts_enabled());
    irq_lock_release(&a);
    ASSERT_TRUE(are_interrupts_enabled());

    irq_lock_acquire(&a);
    irq_lock_acquire(&b);
    irq_lock_release(&a);
    ASSERT_FALSE(irq_lock_is_held(&a));
    ASSERT_TRUE(irq_lock_is_held(&b));
    ASSERT_FALSE(are_interrupts_enabled());
    irq_lock_release(&b);
    ASSERT_TRUE(are_interrupts_enabled());
}

/* What switch_to_task() and irq_entry() check: is any lock held, by anybody? */
TEST_F(irq_lock_test, any_lock_held)
{
    struct irq_lock a = STATIC_IRQ_LOCK(LRANK_UNCHECKED);
    struct irq_lock b = STATIC_IRQ_LOCK(LRANK_UNCHECKED);
    ulong var;

    irq_lock_acquire(&a);
    irq_lock_acquire(&b);
    ASSERT_TRUE(is_any_irq_lock_held());

    irq_lock_release(&a);
    ASSERT_TRUE(is_any_irq_lock_held());

    irq_lock_release(&b);
    ASSERT_FALSE(is_any_irq_lock_held());

    /* To disable the interrupts directly is not a lock */
    disable_interrupts(&var);
    {
        ASSERT_FALSE(is_any_irq_lock_held());
    }
    enable_interrupts(&var);
}

/* If the interrupts were disabled before the first acquire, they stay so */
TEST_F(irq_lock_test, with_the_interrupts_disabled_already)
{
    struct irq_lock a = STATIC_IRQ_LOCK(LRANK_UNCHECKED);
    struct irq_lock b = STATIC_IRQ_LOCK(LRANK_UNCHECKED);
    ulong var;

    disable_interrupts(&var);
    {
        irq_lock_acquire(&a);
        irq_lock_acquire(&b);
        irq_lock_release(&a);
        irq_lock_release(&b);
        ASSERT_FALSE(are_interrupts_enabled());
    }
    enable_interrupts(&var);
    ASSERT_TRUE(are_interrupts_enabled());

    /* That was not remembered for the next time */
    irq_lock_acquire(&a);
    irq_lock_release(&a);
    ASSERT_TRUE(are_interrupts_enabled());
}

/* The opposite: who holds the lock calls code that disables them directly */
TEST_F(irq_lock_test, the_interrupts_disabled_by_its_holder)
{
    struct irq_lock l = STATIC_IRQ_LOCK(LRANK_UNCHECKED);
    ulong var;

    irq_lock_acquire(&l);
    {
        disable_interrupts(&var);
        enable_interrupts(&var);
        ASSERT_FALSE(are_interrupts_enabled());
    }
    irq_lock_release(&l);
    ASSERT_TRUE(are_interrupts_enabled());
}

/* It cannot be released by who does not hold it (debug builds) */
TEST_F(irq_lock_test, release_when_free)
{
    struct irq_lock a = STATIC_IRQ_LOCK(LRANK_UNCHECKED);
    struct irq_lock b = STATIC_IRQ_LOCK(LRANK_UNCHECKED);

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    expect_panic("l->count > 0", [&]() {
        irq_lock_release(&a);
    });

    /* Also while another instance is held */
    irq_lock_acquire(&b);
    {
        expect_panic("l->count > 0", [&]() {
            irq_lock_release(&a);
        });
    }
    irq_lock_release(&b);

    /* And once more than it was acquired */
    irq_lock_acquire(&a);
    irq_lock_release(&a);

    expect_panic("l->count > 0", [&]() {
        irq_lock_release(&a);
    });
}

/* Nobody can enable the interrupts while it's held (debug builds) */
TEST_F(irq_lock_test, the_interrupts_enabled_by_its_holder)
{
    struct irq_lock l = STATIC_IRQ_LOCK(LRANK_UNCHECKED);

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    irq_lock_acquire(&l);
    {
        expect_panic("!are_interrupts_enabled", [&]() {
            enable_interrupts_forced();
            irq_lock_release(&l);
        });
    }
    irq_lock_release(&l);
}

/*
 * What panic() does, when it comes with a lock held: the lock will never be
 * released. After that, any lock gives the interrupts back as always, also the
 * one that was held.
 */
TEST_F(irq_lock_test, reset)
{
    struct irq_lock left = STATIC_IRQ_LOCK(LRANK_UNCHECKED);
    struct irq_lock other = STATIC_IRQ_LOCK(LRANK_UNCHECKED);

    irq_lock_acquire(&left);
    irq_locks_reset();
    ASSERT_FALSE(is_any_irq_lock_held());
    enable_interrupts_forced();

    irq_lock_acquire(&other);
    ASSERT_FALSE(are_interrupts_enabled());
    irq_lock_release(&other);
    ASSERT_TRUE(are_interrupts_enabled());

    irq_lock_acquire(&left);
    ASSERT_FALSE(are_interrupts_enabled());
    irq_lock_release(&left);
    ASSERT_TRUE(are_interrupts_enabled());
}
