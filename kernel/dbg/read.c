/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/string_util.h>

#include <tilck/kernel/dbg.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/kernel_image.h>

bool dbg_read_phys(ulong paddr, void *dest, size_t len)
{
    if (!dbg_is_ram(paddr, len))
        return false;

    memcpy(dest, PA_TO_LIN_VA(paddr), len);
    return true;
}

static bool get_paddr(ulong pdir, ulong vaddr, ulong *paddr)
{
    /*
     * Where the kernel maps all the RAM, and its own image, the answer is the
     * same with any page tables: so, it doesn't matter if they are broken.
     */
    if (IN_RANGE(vaddr, BASE_VA, LINEAR_MAPPING_END)) {
        *paddr = LIN_VA_TO_PA(vaddr);
        return true;
    }

    if (IN_RANGE(vaddr, KERNEL_VADDR, (ulong)kimg_end)) {
        *paddr = KERNEL_VA_TO_PA(vaddr);
        return true;
    }

    return arch_dbg_walk_ptables(pdir, vaddr, paddr);
}

bool dbg_read(ulong pdir, ulong vaddr, void *dest, size_t len)
{
    char *d = dest;
    ulong paddr;

    if (len > 0 && vaddr + (len - 1) < vaddr)
        return false; /* it goes on after the last address */

    while (len > 0) {

        /* The next page can be anywhere, or nowhere */
        const size_t page_rem = PAGE_SIZE - (vaddr & OFFSET_IN_PAGE_MASK);
        const size_t n = MIN(len, page_rem);

        if (!get_paddr(pdir, vaddr, &paddr) || !dbg_read_phys(paddr, d, n))
            return false;

        d += n;
        vaddr += n;
        len -= n;
    }

    return true;
}

bool dbg_read_str(ulong pdir, ulong vaddr, char *dest, size_t size)
{
    size_t i;

    if (!size)
        return false;

    for (i = 0; i < size - 1; i++) {

        if (!dbg_read(pdir, vaddr + i, &dest[i], 1))
            break;

        if (!dest[i])
            return true;
    }

    dest[i] = 0;
    return i > 0;
}
