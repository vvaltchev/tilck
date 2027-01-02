/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/kernel/dbg.h>
#include <tilck/kernel/paging.h>

#include "paging_int.h"

/* NOTE: this file is also in the unit tests, on hosts that are not i386 */

bool arch_dbg_walk_ptables(ulong pdir, ulong vaddr, ulong *paddr)
{
    const ulong pd_index = vaddr >> BIG_PAGE_SHIFT;
    const ulong pt_index = (vaddr >> PAGE_SHIFT) & 1023;
    union x86_page_dir_entry e;
    union x86_page p;
    ulong pt;

    if (!dbg_read_phys(pdir + pd_index * sizeof(e), &e, sizeof(e)))
        return false;

    if (!e.present)
        return false;

    if (e.psize) {

        /* The bits of the address above 4 GB: nothing of ours is there */
        if (e.big_4mb_page.paddr_zero)
            return false;

        *paddr = (ulong)e.big_4mb_page.paddr << BIG_PAGE_SHIFT;
        *paddr |= vaddr & ((1u << BIG_PAGE_SHIFT) - 1);
        return true;
    }

    pt = (ulong)e.ptaddr << PAGE_SHIFT;

    if (!dbg_read_phys(pt + pt_index * sizeof(p), &p, sizeof(p)))
        return false;

    if (!p.present)
        return false;

    *paddr = (ulong)p.pageAddr << PAGE_SHIFT;
    *paddr |= vaddr & OFFSET_IN_PAGE_MASK;
    return true;
}
