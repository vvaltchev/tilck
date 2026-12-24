/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <tilck/common/basic_defs.h>
#include <tilck/common/atomics.h>

#include <tilck/kernel/paging.h>

/*
 * What the kernel knows about one pageframe.
 *
 * There is one of these for each frame of the memory in the linear mapping,
 * where kmalloc() works: a single range of physical memory, that the
 * architecture code gives to init_pageframes(). The memory of a device, like a
 * framebuffer, is not there: it is never allocated nor freed, and a user page
 * of it is always a shared one.
 */
struct pageframe {
    atomic_u32_t ref_count;
};

/* Use the functions below: these are here only because those are inline */
extern struct pageframe *pageframes;   /* NULL before init_pageframes() */
extern ulong pageframes_first;         /* the number of the first frame */
extern ulong pageframes_count;

/*
 * Create the array for the frames in [paddr, paddr + size), all of them with no
 * references except the zero page, which has one for good. Return false if
 * there is not enough memory.
 */
bool init_pageframes(ulong paddr, size_t size);

void retain_pageframes_mapped_at(pdir_t *pdir, void *vaddr, size_t len);
void release_pageframes_mapped_at(pdir_t *pdir, void *vaddr, size_t len);

/* The position of a frame in the array, or a value past its end */
static ALWAYS_INLINE ulong __pf_index(ulong paddr)
{
    return (paddr >> PAGE_SHIFT) - pageframes_first;
}

static ALWAYS_INLINE struct pageframe *__pf_of(ulong paddr)
{
    return &pageframes[__pf_index(paddr)];
}

/*
 * The ref-counts of the pageframes.
 *
 * execve() and mmap() map pages with preemption enabled, and the tasks that run
 * meanwhile can change the count of the same page, when it is a shared one: a
 * page of a file or the zero page. Therefore, each change of a count must be a
 * single, indivisible, step: with a load and a separate store, a preemption
 * between the two would lose the changes of the others. What to do after a
 * change depends only on the value that it returns.
 */

/* Return the new value */
static ALWAYS_INLINE u32 __pf_ref_count_inc(ulong paddr)
{
    return atomic_fetch_add(&__pf_of(paddr)->ref_count, 1) + 1;
}

/* Return the new value */
static ALWAYS_INLINE u32 __pf_ref_count_dec(ulong paddr)
{
    const u32 old = atomic_fetch_sub(&__pf_of(paddr)->ref_count, 1);
    ASSERT(old > 0);
    return old - 1;
}

/* Is the frame in the array? See struct pageframe. */
static ALWAYS_INLINE bool pf_has_ref_count(ulong paddr)
{
    return __pf_index(paddr) < pageframes_count;
}

static ALWAYS_INLINE u32 pf_ref_count_inc(ulong paddr)
{
    if (UNLIKELY(!pf_has_ref_count(paddr)))
        return 0;

    return __pf_ref_count_inc(paddr);
}

static ALWAYS_INLINE u32 pf_ref_count_dec(ulong paddr)
{
    if (UNLIKELY(!pf_has_ref_count(paddr)))
        return 0;

    return __pf_ref_count_dec(paddr);
}

static ALWAYS_INLINE u32 pf_ref_count_get(ulong paddr)
{
    if (UNLIKELY(!pf_has_ref_count(paddr)))
        return 0;

    return atomic_load(&__pf_of(paddr)->ref_count);
}
