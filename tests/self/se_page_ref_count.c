/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/self_tests.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/timer.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/kmalloc_debug.h>

#define REF_COUNT_THREADS                         4
#define REF_COUNT_PAGES                           4
#define REF_COUNT_TICKS          (2 * KRN_TIMER_HZ)
#define REF_COUNT_VADDR                  0x08000000

static ulong shared_pages[REF_COUNT_PAGES];   /* physical addresses */

static void *ref_count_va(u32 n)
{
    return TO_PTR(REF_COUNT_VADDR + n * PAGE_SIZE);
}

/* Maps the shared pages and un-maps them, in a page directory of its own */
static void ref_count_thread(void *arg)
{
    const u64 end = get_ticks() + REF_COUNT_TICKS;
    const u32 fl = PAGING_FL_US | PAGING_FL_SHARED;
    pdir_t *const pdir = arg;

    while (get_ticks() < end && !se_is_stop_requested()) {

        for (u32 i = 0; i < REF_COUNT_PAGES; i++)
            VERIFY(map_page(pdir, ref_count_va(i), shared_pages[i], fl) == 0);

        for (u32 i = 0; i < REF_COUNT_PAGES; i++)
            unmap_page(pdir, ref_count_va(i), false);
    }
}

/* The last mapping of a page goes away: is the page free now? */
static bool is_page_freed_by_unmap(pdir_t *pdir, u32 n)
{
    size_t before, after;

    disable_preemption();
    {
        before = debug_kmalloc_get_used_mem();
        unmap_page(pdir, ref_count_va(n), true);
        after = debug_kmalloc_get_used_mem();
    }
    enable_preemption();
    return before - after == PAGE_SIZE;
}

/*
 * Several tasks map and un-map the same pages, as the pages of a program that
 * they all run, and get preempted at any point, as execve() does. No change of
 * a page's ref-count may get lost: in the end, the count is one again, for the
 * mapping of this task, and removing that mapping frees the page.
 */
void selftest_page_ref_count(void)
{
    const u32 fl = PAGING_FL_RWUS | PAGING_FL_SHARED | PAGING_FL_DO_ALLOC;
    pdir_t *pdirs[REF_COUNT_THREADS];
    int tids[REF_COUNT_THREADS];
    pdir_t *pdir;

    pdir = pdir_clone(get_kernel_pdir());
    VERIFY(pdir != NULL);

    for (u32 i = 0; i < REF_COUNT_PAGES; i++) {
        VERIFY(map_page(pdir, ref_count_va(i), 0, fl) == 0);
        shared_pages[i] = get_mapping(pdir, ref_count_va(i));
    }

    for (int i = 0; i < REF_COUNT_THREADS; i++) {
        pdirs[i] = pdir_clone(get_kernel_pdir());
        VERIFY(pdirs[i] != NULL);
        tids[i] = kthread_create(&ref_count_thread, 0, pdirs[i]);
        VERIFY(tids[i] > 0);
    }

    kthread_join_all(tids, ARRAY_SIZE(tids), true);

    for (int i = 0; i < REF_COUNT_THREADS; i++)
        pdir_destroy(pdirs[i]);

    for (u32 i = 0; i < REF_COUNT_PAGES; i++)
        VERIFY(is_page_freed_by_unmap(pdir, i));

    pdir_destroy(pdir);

    if (se_is_stop_requested())
        se_interrupted_end();
    else
        se_regular_end();
}

REGISTER_SELF_TEST(page_ref_count, se_med, &selftest_page_ref_count)
