/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <tilck_gen_headers/config_mm.h>
#include <tilck_gen_headers/mod_fb.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/utils.h>
#include <tilck/common/atomics.h>

#include <tilck/kernel/paging.h>
#include <tilck/kernel/paging_hw.h>

/* ---------------------------------------------- */
#define MEM_LOW ((ulong)__mem_lower_kb << 10)

extern char zero_page[PAGE_SIZE] ALIGNED_AT(PAGE_SIZE);
extern u32 __mem_lower_kb;

extern atomic_u32_t *pageframes_refcount;
extern ulong phys_mem_lim;
extern struct kmalloc_heap *hi_vmem_heap;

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
static ALWAYS_INLINE atomic_u32_t *__pf_ref_count_of(ulong paddr)
{
    return &pageframes_refcount[(paddr - MEM_LOW) >> PAGE_SHIFT];
}

/* Return the new value */
static ALWAYS_INLINE u32 __pf_ref_count_inc(ulong paddr)
{
    return atomic_fetch_add(__pf_ref_count_of(paddr), 1) + 1;
}

/* Return the new value */
static ALWAYS_INLINE u32 __pf_ref_count_dec(ulong paddr)
{
    const u32 old = atomic_fetch_sub(__pf_ref_count_of(paddr), 1);
    ASSERT(old > 0);
    return old - 1;
}

/*
 * Only the memory in the linear mapping, where kmalloc() works, has ref-counts.
 * The memory of a device, like a framebuffer, has none: it is never allocated
 * nor freed, and a user page of it is always a shared one.
 */
static ALWAYS_INLINE bool pf_has_ref_count(ulong paddr)
{
    return (paddr - MEM_LOW) < phys_mem_lim;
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

    return atomic_load(__pf_ref_count_of(paddr));
}

void init_hi_vmem_heap(void);
void *failsafe_map_framebuffer(ulong paddr, ulong size);
int virtual_read_unsafe(pdir_t *pdir, void *extern_va, void *dest, size_t len);
int virtual_write_unsafe(pdir_t *pdir, void *extern_va, void *src, size_t len);

size_t
map_zero_pages(pdir_t *pdir,
               void *vaddrp,
               size_t page_count,
               u32 pg_flags);

void handle_page_fault_int(regs_t *r);
void handle_page_fault(regs_t *r);
