/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/pageframe.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/system_mmap.h>

struct pageframe *pageframes;
ulong pageframes_first;
ulong pageframes_count;

void pf_check_kind(ulong paddr, size_t size, enum pf_kind expected)
{
    static const char *const names[] =
    {
        [PF_HEAP] = "heap",
        [PF_RAMDISK] = "RAM disk",
        [PF_ZERO_PAGE] = "zero page",
        [PF_PTABLE] = "page table",
        [PF_USER] = "user page",
    };

    if (!DEBUG_CHECKS)
        return;

    for (ulong off = 0; off < size; off += PAGE_SIZE) {

        const ulong pa = paddr + off;
        enum pf_kind kind = expected;

        if (pf_has_ref_count(pa))
            kind = __pf_of(pa)->kind;

        if (UNLIKELY(kind != expected)) {
            panic("Wrong owner of the pageframe %p: %s, expected: %s",
                  TO_PTR(pa), names[kind], names[expected]);
        }
    }
}

void pf_free(ulong paddr, enum pf_kind kind)
{
    __pf_change_kind(paddr, kind, PF_HEAP);
    kfree2(PA_TO_LIN_VA(paddr), PAGE_SIZE);
}

void pf_release_user_page(ulong paddr, bool shared)
{
    u32 ref_count;

    if (!pf_has_ref_count(paddr))
        return;

    ref_count = __pf_ref_count_dec(paddr);

    if (shared) {
        ASSERT(ref_count > 0);
        return;
    }

    if (!ref_count)
        pf_free(paddr, PF_USER);
}

static void mark_ramdisk_pageframes(void)
{
    struct mem_region r;

    for (int i = 0; i < get_mem_regions_count(); i++) {

        get_mem_region(i, &r);

        if (!(r.extra & MEM_REG_EXTRA_RAMDISK))
            continue;

        for (ulong off = 0; off < (ulong)r.len; off += PAGE_SIZE)
            pf_set_kind((ulong)r.addr + off, PF_RAMDISK);
    }
}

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
    pf_set_kind(KERNEL_VA_TO_PA(zero_page), PF_ZERO_PAGE);
    mark_ramdisk_pageframes();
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
