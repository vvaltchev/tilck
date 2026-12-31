/* SPDX-License-Identifier: BSD-2-Clause */

#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include "mocking.h"
#include "kernel_init_funcs.h"

extern "C" {
    #include <tilck/kernel/process.h>
    #include <tilck/kernel/process_int.h>
    #include <tilck/kernel/process_mm.h>
    #include <tilck/kernel/sched.h>
    #include <tilck/kernel/paging.h>
    #include <tilck/kernel/syscalls.h>
    #include <sys/mman.h>

    void set_map_page_limit(int pages);
}

using namespace std;
using namespace testing;

/*
 * Counts the sections of one preempt_lock, and checks that each one begins
 * with the preemption enabled: so, that it's not a part of a longer one.
 */
class sections_counter : public KernelSingleton {
public:

    struct preempt_lock *lock = nullptr;
    int sections = 0;
    int inside_another = 0;

    void debug_preempt_lock_acquired(struct preempt_lock *l) override {

        if (l == lock && l->count == 1) {

            sections++;

            /* Here, the preemption is disabled just by `l` itself */
            if (get_preempt_disable_count() != 1)
                inside_another++;
        }

        KernelSingleton::debug_preempt_lock_acquired(l);
    }
};

/* A process with an empty heap, as the current one */
class process_mm : public Test {
public:

    const ulong pg = PAGE_SIZE;
    char *const heap = (char *)(256 * MB);

    process pi = {};
    task ti = {};
    task *prev = nullptr;
    int saved_count = 0;

    void SetUp() override {

        init_kmalloc_for_tests();

        ti.tid = 100;
        ti.pi = &pi;
        pi.pid = 100;
        pi.mi = alloc_mappings_info();
        ASSERT_NE(pi.mi, nullptr);

        pi.mi->brk_region = new_user_mapping(&pi.mi->mappings,
                                             USER_MAPPING_HEAP,
                                             &pi,
                                             nullptr,
                                             heap,
                                             0,
                                             0,
                                             PROT_READ | PROT_WRITE);

        ASSERT_NE(pi.mi->brk_region, nullptr);
        pi.brk = pi.initial_brk = heap;

        prev = get_curr_task();
        set_curr_task(&ti);
        saved_count = get_preempt_disable_count();
        force_enable_preemption();         /* a task's context */
    }

    void TearDown() override {

        while (get_preempt_disable_count() < saved_count)
            disable_preemption();

        set_map_page_limit(-1);
        set_curr_task(prev);
        free_mappings_info(pi.mi);
    }

    bool mapped(void *va) {
        ulong pa;
        return !get_mapping2(nullptr, va, &pa);
    }

    size_t heap_len() {
        return pi.mi->brk_region->len;
    }

    /* As kmutex_is_curr_task_holding_lock(), which only debug builds have */
    bool layout_locked() {
        return pi.mi->layout_lock.owner_task == &ti;
    }
};

/*
 * brk() maps each page in a section of its own, and one more makes the region
 * longer: between two of them, anybody can run.
 */
TEST_F(process_mm, brk_grows_one_page_for_each_section)
{
    sections_counter counter;

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    counter.lock = &pi.mi->aspace_lock;

    ASSERT_EQ(sys_brk(heap + 8 * pg), heap + 8 * pg);
    EXPECT_EQ(counter.sections, 8 + 1);
    EXPECT_EQ(counter.inside_another, 0);
    EXPECT_TRUE(is_preemption_enabled());
    EXPECT_FALSE(layout_locked());
    EXPECT_EQ(heap_len(), 8 * pg);

    for (int i = 0; i < 8; i++)
        EXPECT_TRUE(mapped(heap + i * pg)) << "page " << i;

    EXPECT_FALSE(mapped(heap + 8 * pg));
}

/* The same when it un-maps them, after the region got shorter */
TEST_F(process_mm, brk_shrinks_one_page_for_each_section)
{
    sections_counter counter;

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    ASSERT_EQ(sys_brk(heap + 8 * pg), heap + 8 * pg);
    counter.lock = &pi.mi->aspace_lock;

    ASSERT_EQ(sys_brk(heap + 3 * pg), heap + 3 * pg);
    EXPECT_EQ(counter.sections, 1 + 5);
    EXPECT_EQ(counter.inside_another, 0);
    EXPECT_TRUE(is_preemption_enabled());
    EXPECT_EQ(heap_len(), 3 * pg);

    for (int i = 0; i < 8; i++)
        EXPECT_EQ(mapped(heap + i * pg), i < 3) << "page " << i;
}

/* With no memory for all the pages, the break stops at the last one mapped */
TEST_F(process_mm, brk_stops_where_the_memory_ends)
{
    set_map_page_limit(5);

    ASSERT_EQ(sys_brk(heap + 8 * pg), heap + 5 * pg);
    EXPECT_EQ(pi.brk, heap + 5 * pg);
    EXPECT_EQ(heap_len(), 5 * pg);
    EXPECT_TRUE(mapped(heap + 4 * pg));
    EXPECT_FALSE(mapped(heap + 5 * pg));
    EXPECT_TRUE(is_preemption_enabled());
    EXPECT_FALSE(layout_locked());
}

/* A page already there, above the break: the break doesn't move at all */
TEST_F(process_mm, brk_does_not_grow_over_a_mapped_page)
{
    ASSERT_EQ(map_page(nullptr, heap + 6 * pg, 16 * pg, 0), 0);

    ASSERT_EQ(sys_brk(heap + 8 * pg), heap);
    EXPECT_EQ(heap_len(), 0u);
    EXPECT_FALSE(mapped(heap));

    unmap_page(nullptr, heap + 6 * pg, false);
}
