/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/paging.h>

static ALWAYS_INLINE void set_curr_pdir(pdir_t *pdir)
{
    __set_curr_pdir(LIN_VA_TO_PA(pdir));
}

static ALWAYS_INLINE pdir_t *get_curr_pdir()
{
    return PA_TO_LIN_VA(__get_curr_pdir());
}

/*
 * The pages that have become read-only in a page directory, for who has to make
 * the CPU forget that they were writable.
 *
 * To forget one page costs about as much as to forget all of them, and then
 * each of the others that were still in use costs a miss. So, a few pages are
 * forgotten one by one. With more than that, or with an entry that points to a
 * page table, it's all of them. Such an entry stands for all the pages below
 * it, as the TLB keeps what the entries of all the levels allow together:
 * Intel's manual wants an INVLPG for each of those pages, and not just one.
 *
 * Nothing is necessary for a page that becomes writable, or present: at worst
 * there is a fault more.
 */
#define TLB_BATCH_MAX_PAGES                          8

struct tlb_batch {
    u32 count;                      /* above the max: all the pages */
    ulong pages[TLB_BATCH_MAX_PAGES];
};

static inline void tlb_batch_add_page(struct tlb_batch *b, ulong vaddr)
{
    if (b->count < TLB_BATCH_MAX_PAGES)
        b->pages[b->count] = vaddr;

    if (b->count <= TLB_BATCH_MAX_PAGES)
        b->count++;
}

static inline void tlb_batch_add_ptable(struct tlb_batch *b)
{
    b->count = TLB_BATCH_MAX_PAGES + 1;
}

/* To call before anybody can use `pdir`, if it's the current one */
static inline void tlb_batch_flush(struct tlb_batch *b, pdir_t *pdir)
{
    if (!b->count || pdir != get_curr_pdir())
        return;

    if (b->count > TLB_BATCH_MAX_PAGES) {
        set_curr_pdir(pdir);
        return;
    }

    for (u32 i = 0; i < b->count; i++)
        invalidate_page_hw(b->pages[i]);
}

/*
 * Tilck's entry point is in `_start` where the so-called "original"
 * page directory is set, using the `page_size_buf` as buffer. The original
 * page directory just linearly maps the first 8 MB of the physical memory to
 * BASE_VA. This function returns true if we're still using that page
 * directory (-> early_init_paging() has not been called yet).
 */
static ALWAYS_INLINE bool still_using_orig_pdir(void)
{
#ifndef UNIT_TEST_ENVIRONMENT
    /*
     * Use the lower-level __get_curr_pdir() function and compare the pdirs
     * using their physical address, in order to handle the case where
     * KRN32_LIN_VADDR is disabled.
     */
    return __get_curr_pdir() == KERNEL_VA_TO_PA(page_size_buf);
#else
    return false;
#endif
}
