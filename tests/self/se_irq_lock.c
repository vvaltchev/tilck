/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * The irq_lock on a real CPU: while one is held no interrupt is served, and
 * after the last release they all come again. The unit tests check the rest,
 * with interrupts that are just a counter.
 */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/hal.h>
#include <tilck/kernel/irq_lock.h>
#include <tilck/kernel/timer.h>
#include <tilck/kernel/self_tests.h>

static struct irq_lock se_irq_lock_a = STATIC_IRQ_LOCK(LRANK_ACPI_HEAP);
static struct irq_lock se_irq_lock_b = STATIC_IRQ_LOCK(LRANK_IRQ_HANDLERS);

/*
 * For two ticks: so, the interrupt of at least one of them is pending for sure
 * at the end. If the host is so busy that the time here is not the one of the
 * timer, this proves less, but it does not fail.
 */
static void check_that_no_tick_comes(void)
{
    const u64 before = get_ticks();

    VERIFY(!are_interrupts_enabled());
    delay_us(2 * (1000 * 1000 / KRN_TIMER_HZ));
    VERIFY(get_ticks() == before);
}

/* If the ticks do not go on, this never ends */
static void wait_for_the_next_tick(void)
{
    const u64 before = get_ticks();

    VERIFY(are_interrupts_enabled());
    while (get_ticks() == before) { }
}

static void se_irq_lock_acquired_again(void)
{
    irq_lock_acquire(&se_irq_lock_a);
    irq_lock_acquire(&se_irq_lock_a);
    check_that_no_tick_comes();
    irq_lock_release(&se_irq_lock_a);
    check_that_no_tick_comes();
    irq_lock_release(&se_irq_lock_a);
    wait_for_the_next_tick();
}

static void
se_irq_lock_two_locks(struct irq_lock *first, struct irq_lock *second)
{
    irq_lock_acquire(&se_irq_lock_a);
    irq_lock_acquire(&se_irq_lock_b);
    check_that_no_tick_comes();
    irq_lock_release(first);
    check_that_no_tick_comes();
    irq_lock_release(second);
    wait_for_the_next_tick();
}

static void se_irq_lock_printk(void)
{
    irq_lock_acquire(&se_irq_lock_a);
    {
        printk("A message printed with an irq_lock held\n");
        check_that_no_tick_comes();
    }
    irq_lock_release(&se_irq_lock_a);
    wait_for_the_next_tick();
}

void selftest_irq_lock(void)
{
    wait_for_the_next_tick();
    se_irq_lock_acquired_again();
    se_irq_lock_two_locks(&se_irq_lock_a, &se_irq_lock_b);
    se_irq_lock_two_locks(&se_irq_lock_b, &se_irq_lock_a);
    se_irq_lock_printk();
    se_regular_end();
}

REGISTER_SELF_TEST(irq_lock, se_short, &selftest_irq_lock)
