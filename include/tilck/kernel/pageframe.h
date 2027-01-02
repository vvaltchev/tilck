/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <tilck/common/basic_defs.h>
#include <tilck/common/atomics.h>

#include <tilck/kernel/paging.h>

/*
 * The kind of owner of a pageframe.
 *
 * The default one is the heap: kmalloc() and kfree() do not touch the kind of
 * the frames that they give and take back. Only the code that turns a frame of
 * the heap into something else sets its kind, with pf_set_kind(), and it gives
 * the frame back with pf_free(). In a debug build, both check which owner the
 * frame had, and kfree() checks that its frames are of the heap: giving back a
 * frame that belongs to somebody else stops the kernel there.
 */
enum pf_kind {

    PF_HEAP = 0,      /* the heap: allocated, free, or never marked */
    PF_RAMDISK,       /* a page of the RAM disk: never freed */
    PF_ZERO_PAGE,     /* the zero page: never freed */
    PF_PTABLE,        /* a page table, of any level */
    PF_USER,          /* a page of a process: freed with its last mapping */
};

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
    u8 kind;                           /* enum pf_kind */
};

STATIC_ASSERT(sizeof(struct pageframe) == 8);

/* Use the functions below: these are here only because those are inline */
extern struct pageframe *pageframes;   /* NULL before init_pageframes() */
extern ulong pageframes_first;         /* the number of the first frame */
extern ulong pageframes_count;

/*
 * Create the array for the frames in [paddr, paddr + size), all of them with no
 * references except the zero page, which has one for good, and mark the ones of
 * the RAM disk. Return false if there is not enough memory.
 *
 * The page tables made before this call, the ones of the linear mapping where
 * the array itself is, stay PF_HEAP: they are never freed.
 */
bool init_pageframes(ulong paddr, size_t size);

/*
 * Panic if a frame in [paddr, paddr + size) has another owner than `expected`.
 * Does nothing in release builds.
 */
void pf_check_kind(ulong paddr, size_t size, enum pf_kind expected);

/* The owner of a frame, of the given kind, gives it back to the heap */
void pf_free(ulong paddr, enum pf_kind kind);

/*
 * An address space that goes away doesn't map the page `paddr` anymore: if that
 * was the last reference to the page, it's freed. A page without a ref-count is
 * memory of a device, and nothing happens.
 *
 * `shared` says that it was mapped as a page of a file. Such a page belongs to
 * the file, which has a reference of its own, and it's never freed here. If it
 * was the last reference, the file has given back a page that was still mapped:
 * by now, it might be of somebody else.
 */
void pf_release_user_page(ulong paddr, bool shared);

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
 *
 * The count of a page is the number of the mappings of it, plus one if somebody
 * else keeps it, like a file. A page table (PF_PTABLE) has a count only on the
 * architectures where fork() shares the page tables.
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

static ALWAYS_INLINE void
__pf_change_kind(ulong paddr, enum pf_kind from, enum pf_kind to)
{
    if (UNLIKELY(!pf_has_ref_count(paddr)))
        return;

    if (DEBUG_CHECKS)
        pf_check_kind(paddr, PAGE_SIZE, from);

    __pf_of(paddr)->kind = (u8)to;
}

/* A frame of the heap gets another owner */
static ALWAYS_INLINE void pf_set_kind(ulong paddr, enum pf_kind kind)
{
    __pf_change_kind(paddr, PF_HEAP, kind);
}
