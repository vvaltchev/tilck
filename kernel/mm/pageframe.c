/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>

#include <tilck/kernel/pageframe.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/kmalloc.h>

struct pageframe *pageframes;
ulong pageframes_first;
ulong pageframes_count;

bool init_pageframes(ulong paddr, size_t size)
{
    const size_t count = size >> PAGE_SHIFT;

    ASSERT(IS_PAGE_ALIGNED(paddr));
    ASSERT(IS_PAGE_ALIGNED(size));

    pageframes = kzalloc_array_obj(struct pageframe, count);

    if (!pageframes)
        return false;

    pageframes_first = paddr >> PAGE_SHIFT;
    pageframes_count = count;

    pf_ref_count_inc(KERNEL_VA_TO_PA(zero_page));
    return true;
}

void retain_pageframes_mapped_at(pdir_t *pdir, void *vaddrp, size_t len)
{
    ulong paddr;
    ulong vaddr = (ulong)vaddrp;
    const ulong vaddr_end = vaddr + len;

    ASSERT(IS_PAGE_ALIGNED(vaddrp));
    ASSERT(IS_PAGE_ALIGNED(len));

    for (; vaddr < vaddr_end; vaddr += PAGE_SIZE) {

        if (get_mapping2(pdir, (void *)vaddr, &paddr) < 0)
            continue; /* not mapped, that's fine */

        __pf_ref_count_inc(paddr);
    }
}

void release_pageframes_mapped_at(pdir_t *pdir, void *vaddrp, size_t len)
{
    ulong paddr;
    ulong vaddr = (ulong)vaddrp;
    const ulong vaddr_end = vaddr + len;

    ASSERT(IS_PAGE_ALIGNED(vaddrp));
    ASSERT(IS_PAGE_ALIGNED(len));

    for (; vaddr < vaddr_end; vaddr += PAGE_SIZE) {

        if (get_mapping2(pdir, (void *)vaddr, &paddr) < 0)
            continue; /* not mapped, that's fine */

        __pf_ref_count_dec(paddr);
    }
}
