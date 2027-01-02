/* SPDX-License-Identifier: BSD-2-Clause */

#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cassert>
#include <iostream>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <random>

using namespace std;

extern "C" {

#include <tilck/common/utils.h>

#include <tilck/kernel/system_mmap.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/pageframe.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/kmalloc.h>
#include <kernel/kmalloc/kmalloc_heap_struct.h> // kmalloc private header
#include <kernel/kmalloc/kmalloc_block_node.h>  // kmalloc private header
#include <tilck/kernel/test/mem_regions.h>
#include <tilck/kernel/test/kmalloc.h>

extern bool suppress_printk;

void *base_va = nullptr;
static unordered_map<ulong, ulong> mappings;
static unordered_set<ulong> rw_mappings;    /* the writable ones of them */
static unordered_set<ulong> cow_mappings;   /* the copy-on-write ones */
static unordered_map<ulong, pdir_t *> user_pages;      /* see map_page() */
static int map_page_limit = -1;

static const size_t test_mem_size = 256 * MB;

void initialize_test_kernel_heap()
{
    if (base_va != nullptr) {
        bzero(base_va, test_mem_size);
        mappings.clear();
        rw_mappings.clear();
        cow_mappings.clear();
        user_pages.clear();
        return;
    }

    base_va = aligned_alloc(MB, test_mem_size);
    bzero(base_va, test_mem_size);

    mem_regions_count = 1;
    mem_regions[0] = (struct mem_region) {
        .addr = 0,
        .len = test_mem_size,
        .type = MULTIBOOT_MEMORY_AVAILABLE,
        .extra = 0,
    };
}

void init_kmalloc_for_tests()
{
    bzero(&kmalloc_initialized, sizeof(kmalloc_initialized));
    bzero((void *)&first_heap_struct, sizeof(first_heap_struct));
    bzero(&heaps, sizeof(heaps));
    bzero(&used_heaps, sizeof(used_heaps));
    bzero(&max_tot_heap_mem_free, sizeof(max_tot_heap_mem_free));

    initialize_test_kernel_heap();
    suppress_printk = true;
    early_init_kmalloc();
    init_kmalloc();
    suppress_printk = false;

    /* What init_paging() does in the kernel: it needs kmalloc() */
    VERIFY(init_pageframes(0, test_mem_size));
}

void set_map_page_limit(int pages)
{
    map_page_limit = pages;
}

/*
 * As the real functions, the ones below fail if they map a page of the user
 * where there is one already, or unmap one that is not there. For the addresses
 * of the kernel they don't check, as each test makes the heap again.
 *
 * There is one address space for everybody. But each page of the user belongs
 * to the page directory that it was mapped with, for pdir_destroy().
 */
int map_page(pdir_t *pdir, void *vaddr, ulong paddr, u32 pg_flags)
{
    ASSERT(!((ulong)vaddr & OFFSET_IN_PAGE_MASK)); // check page-aligned
    ASSERT(!(paddr & OFFSET_IN_PAGE_MASK)); // check page-aligned

    if ((ulong)vaddr < BASE_VA && is_mapped(nullptr, vaddr))
        return -EADDRINUSE;

    if (!map_page_limit)
        return -ENOMEM;

    if (map_page_limit > 0)
        map_page_limit--;

    mappings[(ulong)vaddr] = paddr;
    rw_mappings.erase((ulong)vaddr);
    cow_mappings.erase((ulong)vaddr);

    if (pg_flags & PAGING_FL_RW)
        rw_mappings.insert((ulong)vaddr);

    if ((ulong)vaddr < BASE_VA)
        user_pages[(ulong)vaddr] = pdir;

    return 0;
}

/* The copy of a shared page table needs memory: see set_map_page_limit() */
int make_ptables_private(pdir_t *, void *vaddr, size_t len)
{
    return map_page_limit ? 0 : -ENOMEM;
}

bool is_rw_mapped(pdir_t *, void *vaddrp)
{
    return rw_mappings.find((ulong)vaddrp & PAGE_MASK) != rw_mappings.end();
}

size_t
map_pages(pdir_t *pdir,
          void *vaddr,
          ulong paddr,
          size_t page_count,
          u32 pg_flags)
{
    for (size_t i = 0; i < page_count; i++) {
        int rc = map_page(pdir,
                          (char *)vaddr + (i << PAGE_SHIFT),
                          paddr + (i << PAGE_SHIFT),
                          pg_flags);
        if (rc)
            return i;
    }

    return page_count;
}

/* Each page goes through map_page(): so, its limit holds here too */
size_t
map_zero_pages(pdir_t *pdir, void *vaddrp, size_t page_count, u32 pg_flags)
{
    const ulong zero_pa = KERNEL_VA_TO_PA(&zero_page);

    for (size_t i = 0; i < page_count; i++) {

        char *const va = (char *)vaddrp + (i << PAGE_SHIFT);

        if (map_page(pdir, va, zero_pa, pg_flags & ~PAGING_FL_RW))
            return i;

        /* A writable one is copied at its first write */
        if (pg_flags & PAGING_FL_RW)
            cow_mappings.insert((ulong)va);
    }

    return page_count;
}

void set_page_rw(pdir_t *pdir, void *vaddrp, bool rw)
{
    ASSERT(is_mapped(pdir, vaddrp));

    rw_mappings.erase((ulong)vaddrp);
    cow_mappings.erase((ulong)vaddrp);

    if (rw)
        rw_mappings.insert((ulong)vaddrp);
}

enum page_state get_page_state(pdir_t *pdir, void *vaddrp)
{
    if (!is_mapped(pdir, vaddrp))
        return PAGE_STATE_ABSENT;

    if (cow_mappings.find((ulong)vaddrp & PAGE_MASK) != cow_mappings.end())
        return PAGE_STATE_COW;

    return is_rw_mapped(pdir, vaddrp) ? PAGE_STATE_RW : PAGE_STATE_RO;
}

void unmap_page(pdir_t *, void *vaddrp, bool free_pageframe)
{
    ASSERT((ulong)vaddrp >= BASE_VA || is_mapped(nullptr, vaddrp));

    mappings[(ulong)vaddrp] = INVALID_PADDR;
    rw_mappings.erase((ulong)vaddrp);
    cow_mappings.erase((ulong)vaddrp);
    user_pages.erase((ulong)vaddrp);
}

int unmap_page_permissive(pdir_t *, void *vaddrp, bool free_pageframe)
{
    if ((ulong)vaddrp < BASE_VA && !is_mapped(nullptr, vaddrp))
        return -EINVAL;

    unmap_page(nullptr, vaddrp, free_pageframe);
    return 0;
}

void
unmap_pages(pdir_t *pdir,
            void *vaddr,
            size_t count,
            bool do_free)
{
    for (size_t i = 0; i < count; i++) {
        unmap_page(pdir, (char *)vaddr + (i << PAGE_SHIFT), do_free);
    }
}

size_t unmap_pages_permissive(pdir_t *pd, void *va, size_t count, bool do_free)
{
    for (size_t i = 0; i < count; i++) {
        unmap_page_permissive(pd, (char *)va + (i << PAGE_SHIFT), do_free);
    }

    return count;
}

/* No page of `pdir` is mapped anymore */
void __wrap_pdir_destroy(pdir_t *pdir)
{
    vector<ulong> pages;

    for (const auto &[va, owner] : user_pages) {
        if (owner == pdir)
            pages.push_back(va);
    }

    for (const ulong va : pages)
        unmap_page(pdir, TO_PTR(va), false);
}

bool is_mapped(pdir_t *, void *vaddrp)
{
    ulong vaddr = (ulong)vaddrp & PAGE_MASK;

    /* The linear mapping of the kernel: all of it is always there */
    if (vaddr >= BASE_VA && vaddr + PAGE_SIZE < LINEAR_MAPPING_END)
        return true;

    const auto it = mappings.find(vaddr);
    return it != mappings.end() && it->second != INVALID_PADDR;
}

ulong get_mapping(pdir_t *, void *vaddrp)
{
    return mappings[(ulong)vaddrp];
}

int get_mapping2(pdir_t *, void *vaddrp, ulong *pa_ref)
{
    const auto it = mappings.find((ulong)vaddrp & PAGE_MASK);

    if (it == mappings.end() || it->second == INVALID_PADDR)
        return -EFAULT;

    *pa_ref = it->second | ((ulong)vaddrp & OFFSET_IN_PAGE_MASK);
    return 0;
}

int virtual_read(pdir_t *pdir, void *extern_va, void *dest, size_t len)
{
    memcpy(dest, extern_va, len);
    return 0;
}

int virtual_write(pdir_t *pdir, void *extern_va, void *src, size_t len)
{
    memcpy(extern_va, src, len);
    return 0;
}

/*
 * High-virtual-memory reservation. In the real kernel this carves
 * address space out of a top-of-memory range for the isolated
 * kernel-stack mapping (see alloc_kernel_isolated_stack in
 * kernel/process.c). For tests we hand out a page-aligned malloc'd
 * buffer per call -- map_pages above doesn't dereference the
 * address, it just records the va->pa mapping by key, so any
 * unique non-null pointer works.
 *
 * Release-side complication: vfree2() in kernel/kmalloc/kmalloc.c
 * routes ANY freed pointer at or above LINEAR_MAPPING_END through
 * hi_vmem_release, including kmalloc'd ptrs that happen to land
 * there (the test heap is 256 MB while LINEAR_MAPPING_SIZE is
 * 128 MB, so the upper half of the heap matches "high address").
 * Track our own allocations explicitly and ignore anything else --
 * those ptrs belong to the kmalloc fake heap and would crash if
 * passed to free().
 */
static std::unordered_set<void *> hi_vmem_owned;

void *hi_vmem_reserve(size_t size)
{
    void *p = aligned_alloc(PAGE_SIZE, size);
    assert(p != nullptr);
    hi_vmem_owned.insert(p);
    return p;
}

void hi_vmem_release(void *ptr, size_t size)
{
    if (hi_vmem_owned.erase(ptr))
        free(ptr);
    /* else: not our allocation -- vfree2 misroute from a
     * kmalloc'd high-address ptr. Leak silently. */
}

} // extern "C"
