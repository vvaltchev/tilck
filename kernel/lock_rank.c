/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/string_util.h>

#include <tilck/kernel/elf_utils.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/lock_rank.h>
#include <tilck/kernel/interrupts.h>
#include <tilck/kernel/sched.h>

/*
 * The records of the locks held, and the check of their order. The laws are in
 * lock_rank.h. All of this is only for the debug builds.
 *
 * A record is a list of ranks, in the order of the acquires. Because of the
 * first law, that's from the lowest rank to the highest one: so, to check a new
 * acquire is to compare its rank with the last one of the list. There is:
 *
 *    - One list for the whole kernel, for the preempt_locks. No task is
 *      switched to another one while it holds such a lock, so everything in the
 *      list is held by who runs now.
 *
 *    - Another one, for the irq_locks. Nothing interrupts who holds such a
 *      lock, so an interrupt handler always begins with this list empty: that's
 *      why what a handler acquires is checked too, in this case.
 *
 *    - One list in each task, for the locks that can wait: a task holds them
 *      also while it does not run. Only the task itself changes its list. Who
 *      releases a mutex gives it to the first task that waits for it: that's
 *      why a task records the lock before it waits.
 *
 * The locks can be released in any order: a rank leaves its list from wherever
 * it is. The free slots are LRANK_NONE, all at the end.
 *
 * There is always a current task: create_kernel_process() is a constructor, and
 * nothing can wait for a lock before it.
 */

#if DEBUG_CHECKS

/* The preempt_locks held now, by anybody */
static u16 held_nowait[12];

/* The irq_locks held now. Who changes the list has the interrupts disabled */
static u16 held_irq[8];

/*
 * Neither checked nor recorded:
 *
 *    - Everything, from a panic on. It can come with any lock held, and it has
 *      to print: a check that fails would lead to another panic.
 *
 *    - The locks of the tests that have to break the laws.
 */
static bool is_never_checked(u16 rank)
{
    return in_panic() || rank == LRANK_UNCHECKED;
}

/*
 * The same for what an interrupt handler acquires, except for the irq_locks. It
 * runs over any lock that the current task holds, and printk() acquires one.
 * But, nothing can wait there, and all is released before the task goes on.
 */
static bool is_out_of_ranking(u16 rank)
{
    return is_never_checked(rank) || in_irq();
}

static int count_ranks(const u16 *list, int slots)
{
    int count = 0;

    while (count < slots && list[count] != LRANK_NONE)
        count++;

    return count;
}

static u16 get_last_rank(const u16 *list, int slots)
{
    const int count = count_ranks(list, slots);
    return count > 0 ? list[count - 1] : LRANK_NONE;
}

static bool is_rank_in_list(const u16 *list, int slots, u16 rank)
{
    for (int i = 0; i < slots; i++) {
        if (list[i] == rank)
            return true;
    }

    return false;
}

/* Adds `rank` in its place: at the end, unless it comes from a try */
static void add_rank(u16 *list, int slots, u16 rank)
{
    int i = count_ranks(list, slots);
    ASSERT(i < slots); /* otherwise, the list is too short: see its size */

    for (; i > 0 && list[i - 1] > rank; i--)
        list[i] = list[i - 1];

    list[i] = rank;
}

static void remove_rank(u16 *list, int slots, u16 rank)
{
    int i = 0;

    while (i < slots && list[i] != rank)
        i++;

    ASSERT(i < slots); /* otherwise, nobody has acquired such a lock */

    for (; i < slots - 1; i++)
        list[i] = list[i + 1];

    list[slots - 1] = LRANK_NONE;
}

/* The first and the third law, for a lock acquired with `list` held */
static void check_order(const u16 *list, int slots, u16 rank)
{
    const u16 last = get_last_rank(list, slots);

    if (rank > last)
        return;

    if (rank == last && rank == LRANK_SEVERAL) {
        if (is_rank_in_list(list, slots, LRANK_SEVERAL_UNDER))
            return;
    }

    if (rank == last && rank == LRANK_ACPI_IRQ)
        return;

    panic("Lock ranking: acquiring rank %u with rank %u held", rank, last);
}

/* No rank at all, or one of the other kind of locks */
static void check_kind_wait(u16 rank)
{
    if (rank == LRANK_NONE || rank >= LRANK_BORDER)
        panic("Lock ranking: %u is no rank for a lock that can wait", rank);
}

static void check_kind_nowait(u16 rank)
{
    if (rank < LRANK_BORDER || rank >= LRANK_IRQ_BORDER)
        panic("Lock ranking: %u is no rank for a preempt_lock", rank);
}

static void check_kind_irq(u16 rank)
{
    if (rank < LRANK_IRQ_BORDER)
        panic("Lock ranking: %u is no rank for an irq_lock", rank);
}

void lock_rank_check_wait(u16 rank)
{
    struct task *const curr = get_curr_task();

    if (is_out_of_ranking(rank))
        return;

    check_kind_wait(rank);
    check_order(held_irq, ARRAY_SIZE(held_irq), rank);
    check_order(held_nowait, ARRAY_SIZE(held_nowait), rank);
    check_order(curr->held_ranks, ARRAY_SIZE(curr->held_ranks), rank);
}

void lock_rank_acquire_wait(u16 rank)
{
    lock_rank_check_wait(rank);
    lock_rank_acquired_by_try(rank);
}

void lock_rank_acquired_by_try(u16 rank)
{
    struct task *const curr = get_curr_task();

    if (is_out_of_ranking(rank))
        return;

    check_kind_wait(rank);
    add_rank(curr->held_ranks, ARRAY_SIZE(curr->held_ranks), rank);
}

void lock_rank_release_wait(u16 rank)
{
    struct task *const curr = get_curr_task();

    if (!is_out_of_ranking(rank))
        remove_rank(curr->held_ranks, ARRAY_SIZE(curr->held_ranks), rank);
}

void lock_rank_acquire_nowait(u16 rank)
{
    if (is_never_checked(rank))
        return;

    check_kind_nowait(rank);

    /* With an irq_lock held, only printk() can acquire a preempt_lock */
    if (rank < LRANK_DRAWING)
        check_order(held_irq, ARRAY_SIZE(held_irq), rank);

    if (is_out_of_ranking(rank))
        return;

    check_order(held_nowait, ARRAY_SIZE(held_nowait), rank);
    add_rank(held_nowait, ARRAY_SIZE(held_nowait), rank);
}

void lock_rank_release_nowait(u16 rank)
{
    if (!is_out_of_ranking(rank))
        remove_rank(held_nowait, ARRAY_SIZE(held_nowait), rank);
}

void lock_rank_acquire_irq(u16 rank)
{
    ASSERT(!are_interrupts_enabled());

    if (is_never_checked(rank))
        return;

    check_kind_irq(rank);
    check_order(held_irq, ARRAY_SIZE(held_irq), rank);
    add_rank(held_irq, ARRAY_SIZE(held_irq), rank);
}

void lock_rank_release_irq(u16 rank)
{
    ASSERT(!are_interrupts_enabled());

    if (!is_never_checked(rank))
        remove_rank(held_irq, ARRAY_SIZE(held_irq), rank);
}

void lock_rank_reset_irq(void)
{
    bzero(held_irq, sizeof(held_irq));
}

void lock_rank_reset_task(struct task *ti)
{
    bzero(ti->held_ranks, sizeof(ti->held_ranks));
}

/* The rank of the last lock acquired, or LRANK_NONE if none is held */
static u16 get_innermost_rank_held(void)
{
    struct task *const curr = get_curr_task();
    u16 rank = get_last_rank(held_irq, ARRAY_SIZE(held_irq));

    if (rank == LRANK_NONE)
        rank = get_last_rank(held_nowait, ARRAY_SIZE(held_nowait));

    if (rank != LRANK_NONE)
        return rank;

    return get_last_rank(curr->held_ranks, ARRAY_SIZE(curr->held_ranks));
}

bool lock_rank_is_any_held(void)
{
    return get_innermost_rank_held() != LRANK_NONE;
}

void check_no_held_locks(void *syscall_func)
{
    const u16 rank = get_innermost_rank_held();
    const char *name;

    if (LIKELY(rank == LRANK_NONE))
        return;

    name = find_sym_at_addr((ulong)syscall_func, NULL, NULL);
    panic("The system call %s [%p] did not release a lock of rank %u",
          name ? name : "<unknown>", syscall_func, rank);
}

#endif /* DEBUG_CHECKS */
