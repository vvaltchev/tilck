/* SPDX-License-Identifier: BSD-2-Clause */
/* style_check: disable hex_literal_lowercase */

#include <tilck_gen_headers/config_mm.h>
#include <tilck_gen_headers/mod_fb.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/utils.h>

#include <tilck/kernel/paging.h>
#include <tilck/kernel/paging_hw.h>
#include <tilck/kernel/pageframe.h>
#include <tilck/kernel/irq.h>
#include <tilck/kernel/interrupts.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/user.h>
#include <tilck/kernel/elf_utils.h>
#include <tilck/kernel/system_mmap.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/fault_resumable.h>
#include <tilck/kernel/signal.h>
#include <tilck/kernel/process_mm.h>
#include <tilck/kernel/process.h>
#include <tilck/kernel/vdso.h>
#include <tilck/kernel/cmdline.h>

#include <tilck/mods/tracing.h>

#include "paging_int.h"
#include "../generic_x86/paging_generic_x86.h"

#include <sys/mman.h>      // system header

pdir_t *__kernel_pdir;
static char kpdir_buf[sizeof(pdir_t)] ALIGNED_AT(PAGE_SIZE);

static ALWAYS_INLINE page_table_t *
pdir_get_page_table(pdir_t *pdir, u32 i)
{
    return PA_TO_LIN_VA(pdir->entries[i].ptaddr << PAGE_SHIFT);
}

/* Free a page table or a page directory */
static ALWAYS_INLINE void free_ptable(void *pt)
{
    pf_free(LIN_VA_TO_PA(pt), PF_PTABLE);
}

/*
 * The ref-count of a page table of the user space is the number of the page
 * directories that point at it. The ones of the kernel have no count: every
 * page directory points at them, and they are never freed.
 */
static ALWAYS_INLINE void retain_user_ptable(page_table_t *pt)
{
    pf_ref_count_inc(LIN_VA_TO_PA(pt));
}

/* Returns the number of the page directories that still point at `pt` */
static ALWAYS_INLINE u32 release_user_ptable(page_table_t *pt)
{
    return pf_ref_count_dec(LIN_VA_TO_PA(pt));
}

/*
 * Makes `new_pt`, just allocated, a copy of the user page table `orig_pt`, for
 * another page directory. Both map the same pages from now on, and each of
 * them copies a private page before writing to it. The pages that could be
 * written until now go to `tlb`: `vaddr` is where the table begins.
 */
static void
clone_user_ptable(page_table_t *new_pt,
                  page_table_t *orig_pt,
                  ulong vaddr,
                  struct tlb_batch *tlb)
{
    /* Mark all the non-shared pages in that page-table as COW. */
    for (u32 i = 0; i < 1024; i++) {

        page_t *const p = &orig_pt->pages[i];

        if (!p->present)
            continue;

        const ulong orig_paddr = (ulong)p->pageAddr << PAGE_SHIFT;

        /* Sanity-check: if a mapped page has a ref-count, it's > 0 */
        ASSERT(!pf_has_ref_count(orig_paddr) ||
               pf_ref_count_get(orig_paddr) > 0);

        if (!(p->avail & PAGE_SHARED)) {

            ASSERT(pf_has_ref_count(orig_paddr));

            if (p->rw) {
                p->avail |= PAGE_COW_ORIG_RW;
                tlb_batch_add_page(tlb, vaddr + (i << PAGE_SHIFT));
            }

            p->rw = false;
        }

        pf_ref_count_inc(orig_paddr);
    }

    // copy the page table
    memcpy(new_pt, orig_pt, sizeof(page_table_t));
    retain_user_ptable(new_pt);
}

/*
 * Page tables shared by fork()
 * ------------------------------
 *
 * fork() does not copy the page tables of the user space: the child's page
 * directory points at the ones of the parent, and the entries of both become
 * read-only and PTABLE_COW. The CPU denies a write to a page if the entry of
 * the directory is read-only, whatever the entry of the page says, to the user
 * and to the kernel (CR0.WP is set). So, the first write in the 4 MB of a table
 * faults, and there the process gets a table of its own: a copy, made as
 * fork() did for every table, or, if nobody else uses the table any more, that
 * same table.
 *
 * The kernel writes to a page table through the linear mapping, where nothing
 * stops it. Therefore, all the code that changes an entry of a user page table
 * must look at PTABLE_COW first, and call make_ptable_private() if it is set.
 *
 * There is one exception: a table that maps, or has mapped, PAGE_SHARED pages,
 * which are the ones of files, is PTABLE_NO_COW, and fork() does copy it. File
 * systems change such a table also in the page directories of processes other
 * than the current one, where nothing can fail: see ramfs_show_new_block().
 */

/*
 * Guards the shared page tables: which ones are PTABLE_COW, in the entries of
 * the page directories, and their ref-counts. There is one lock for all of them
 * and not one for each address space, as who shares a table with us is another
 * address space.
 *
 * NOTE: map_page_int() sets the first reference of a new table, and
 * pdir_destroy() drops the one of its page directory, without acquiring it. To
 * drop it is a single, indivisible, step, and only who drops the last one
 * touches the table after that: nobody else has it then.
 */
static struct preempt_lock shared_ptables_lock =
    STATIC_PREEMPT_LOCK(LRANK_SHARED_PTABLES);

/*
 * Gives to the i-th entry of `pdir`, if it's PTABLE_COW, a page table that no
 * other page directory uses, and makes the entry writable. Returns false, with
 * nothing changed, if there is no memory for it.
 *
 * The callers have seen PTABLE_COW there, but it's checked again here. If one
 * of them can be preempted after its look, another thread of the same process
 * can write to a page of the same table in the meanwhile: then, the fault of
 * that page to copy on write has done all of this already.
 *
 * The other users of the table run this same code on it. With a preemption
 * between the check of the count and its decrement, the last two of them could
 * both make a copy, and the original would be left to nobody. Therefore, all of
 * this happens with shared_ptables_lock held, and so with the preemption
 * disabled. In the fault of a page to copy on write, it already is, see
 * fault_entry(); it is not in the one of a page of a file, and it might not be
 * in a system call, as when brk() makes the heap smaller. The interrupt
 * handlers do not touch the user space.
 *
 * After that, nobody else can share the table before the caller has changed it:
 * only a fork() in the address space that has `pdir` does that. If the address
 * space is the current one, the caller has its layout_lock, which a fork()
 * needs, or the preemption disabled. A file system changes the pages of others
 * just in tables that are never shared: see PTABLE_NO_COW, above.
 */
static bool make_ptable_private(pdir_t *pdir, u32 i)
{
    struct tlb_batch tlb = {0};
    bool success = true;

    preempt_lock_acquire(&shared_ptables_lock);

    if (pdir->entries[i].avail & PTABLE_COW) {

        page_dir_entry_t e = pdir->entries[i];
        page_table_t *const orig_pt = pdir_get_page_table(pdir, i);

        ASSERT(e.present && !e.rw);
        ASSERT(e.avail == PTABLE_COW);
        ASSERT(!is_preemption_enabled());

        if (pf_ref_count_get(LIN_VA_TO_PA(orig_pt)) > 1) {

            page_table_t *const new_pt = kalloc_obj(page_table_t);

            if (LIKELY(new_pt != NULL)) {

                ASSERT(IS_PAGE_ALIGNED(new_pt));
                pf_set_kind(LIN_VA_TO_PA(new_pt), PF_PTABLE);
                clone_user_ptable(new_pt, orig_pt, i << BIG_PAGE_SHIFT, &tlb);
                release_user_ptable(orig_pt);
                e.ptaddr = SHR_BITS(LIN_VA_TO_PA(new_pt), PAGE_SHIFT, u32);

            } else {

                success = false;
            }
        }

        if (LIKELY(success)) {

            e.rw = true;
            e.avail = 0;
            pdir->entries[i].raw = e.raw;

            /*
             * The TLB might have, as read-only, any page of the 4 MB. A write
             * to one that is writable now is allowed to fault once more, on
             * some CPUs, and the page fault handler would see no reason for it.
             */
            tlb_batch_add_ptable(&tlb);
            tlb_batch_flush(&tlb, pdir);
        }
    }
    preempt_lock_release(&shared_ptables_lock);
    return success;
}

NODISCARD int
make_ptables_private(pdir_t *pdir, void *vaddrp, size_t len)
{
    const ulong vaddr = (ulong)vaddrp;
    const u32 first = vaddr >> BIG_PAGE_SHIFT;
    const u32 last = (vaddr + len - 1) >> BIG_PAGE_SHIFT;

    ASSERT(len > 0);
    ASSERT(last < BASE_VADDR_PD_IDX);

    for (u32 i = first; i <= last; i++) {

        if (!(pdir->entries[i].avail & PTABLE_COW))
            continue;

        if (!make_ptable_private(pdir, i))
            return -ENOMEM;
    }

    return 0;
}

enum cow_result handle_potential_cow(void *context)
{
    regs_t *r = context;
    pdir_t *const pdir = get_curr_pdir();
    page_table_t *pt;
    u32 vaddr;

    if ((r->err_code & PAGE_FAULT_FL_COW) != PAGE_FAULT_FL_COW)
        return COW_NOT_A_COW;

    asmVolatile("movl %%cr2, %0" : "=r"(vaddr));

    const u32 pt_index = (vaddr >> PAGE_SHIFT) & 1023;
    const u32 pd_index = (vaddr >> BIG_PAGE_SHIFT);
    const void *const page_vaddr = (void *)(vaddr & PAGE_MASK);
    pt = pdir_get_page_table(pdir, pd_index);

    if (pdir->entries[pd_index].avail & PTABLE_COW) {

        if (get_page_state(pdir, (void *)vaddr) != PAGE_STATE_COW)
            return COW_NOT_A_COW; /* A page that is just read-only */

        if (!make_ptable_private(pdir, pd_index))
            return COW_NO_MEM;

        pt = pdir_get_page_table(pdir, pd_index);

        if (pt->pages[pt_index].rw)
            return COW_RESOLVED; /* Only its page table was COW */
    }

    if (!(pt->pages[pt_index].avail & PAGE_COW_ORIG_RW))
        return COW_NOT_A_COW; /* Not a COW page */

    const u32 orig_page_paddr = (u32)
        pt->pages[pt_index].pageAddr << PAGE_SHIFT;

    if (pf_ref_count_get(orig_page_paddr) == 1) {

        /* This page is not shared anymore. No need for copying it. */

#if DEBUG_CHECKS
        const ulong paddr = (ulong)
            pt->pages[pt_index].pageAddr << PAGE_SHIFT;

        ASSERT(paddr != KERNEL_VA_TO_PA(&zero_page));
#endif

        pt->pages[pt_index].rw = true;
        pt->pages[pt_index].avail = 0;
        invalidate_page_hw(vaddr);
        return COW_RESOLVED;
    }

    // Allocate a new page.
    void *const new_page_vaddr = kmalloc(PAGE_SIZE);

    if (!new_page_vaddr) {

        /*
         * We could not allocate a page for the CoW copy. Report it distinctly
         * (COW_NO_MEM) and let the fault dispatcher recover it gracefully via
         * handle_cow_out_of_mem(), instead of disguising it as a plain fault.
         */
        return COW_NO_MEM;
    }

    ASSERT(IS_PAGE_ALIGNED(new_page_vaddr));

    // Copy page's contents
    memcpy32(new_page_vaddr, page_vaddr, PAGE_SIZE / 4);

    // Get the paddr of the new page
    const ulong paddr = LIN_VA_TO_PA(new_page_vaddr);

    // A just-allocated pageframe MUST have ref-count == 0
    ASSERT(pf_ref_count_get(paddr) == 0);

    // Increase the ref-count of the new pageframe
    pf_ref_count_inc(paddr);
    pf_set_kind(paddr, PF_USER);

    // Decrease the ref-count of the original pageframe.
    pf_ref_count_dec(orig_page_paddr);

    // Re-map the vaddr to its new (writable) pageframe
    pt->pages[pt_index].pageAddr = SHR_BITS(paddr, PAGE_SHIFT, u32);
    pt->pages[pt_index].rw = true;
    pt->pages[pt_index].avail = 0;

    invalidate_page_hw(vaddr);
    return COW_RESOLVED;
}

static void kernel_page_fault_panic(regs_t *r, u32 vaddr, bool rw, bool p)
{
    long off = 0;
    const char *sym_name = find_sym_at_addr_safe(r->eip, &off, NULL);
    panic("PAGE FAULT in attempt to %s %p from %s%s\nEIP: %p [%s + %d]\n",
          rw ? "WRITE" : "READ",
          vaddr,
          "kernel",
          !p ? " (NON present)." : ".",
          r->eip, sym_name ? sym_name : "???", off);
}

void handle_page_fault_int(regs_t *r)
{
    u32 vaddr;
    bool p  = !!(r->err_code & PAGE_FAULT_FL_PRESENT);
    bool rw = !!(r->err_code & PAGE_FAULT_FL_RW);
    bool us = !!(r->err_code & PAGE_FAULT_FL_US);
    int rc;

    /* While the preemption is disabled: the next page fault changes it */
    asmVolatile("movl %%cr2, %0" : "=r"(vaddr));

    if (!us) {
        /*
         * Tilck does not support kernel-space page faults caused by the kernel,
         * while it allows user-space page faults caused by kernel (CoW pages).
         * Therefore, such a fault is necessary caused by a bug.
         * We have to panic.
         */
        kernel_page_fault_panic(r, vaddr, rw, p);
    }

    user_fault_enable_preemption(r);
    {
        rc = user_load_file_page(vaddr, rw);
    }
    user_fault_disable_preemption(r);

    if (!rc)
        return;

    if (rc == -ENOMEM)
        return handle_cow_out_of_mem(r);

    if (KRN_PAGE_FAULT_PRINTK) {

        printk("[%d] USER PAGE FAULT in attempt to %s %p%s\n",
               get_curr_pid(),
               rw ? "WRITE" : "READ", TO_PTR(vaddr),
               !p ? " (NON present)." : ".");

        printk("EIP: %p\n", TO_PTR(r->eip));

        if (get_curr_proc()->debug_cmdline)
            printk("Cmdline: %s\n", get_curr_proc()->debug_cmdline);
    }

    trace_printk(
        5, "USER PAGE FAULT in attempt to %s %p%s, EIP: %p, Cmdline: '%s'",
        rw ? "WRITE" : "READ", TO_PTR(vaddr),
        !p ? " (NON present)" : "",
        TO_PTR(r->eip),
        get_curr_proc()->debug_cmdline
    );

    /* A page that the file does not have is a SIGBUS */
    send_signal(get_curr_tid(),
                rc == -ENXIO ? SIGBUS : SIGSEGV,
                SIG_FL_PROCESS | SIG_FL_FAULT);
}

bool is_mapped(pdir_t *pdir, void *vaddrp)
{
    page_table_t *pt;
    const ulong vaddr = (ulong) vaddrp;
    const u32 pt_index = (vaddr >> PAGE_SHIFT) & 1023;
    const u32 pd_index = (vaddr >> BIG_PAGE_SHIFT);

    page_dir_entry_t *e = &pdir->entries[pd_index];

    if (!e->present)
        return false;

    if (e->psize) /* 4-MB page */
        return e->present;

    pt = PA_TO_LIN_VA(pdir->entries[pd_index].ptaddr << PAGE_SHIFT);
    return pt->pages[pt_index].present;
}

bool is_rw_mapped(pdir_t *pdir, void *vaddrp)
{
    page_table_t *pt;
    const ulong vaddr = (ulong) vaddrp;
    const u32 pt_index = (vaddr >> PAGE_SHIFT) & 1023;
    const u32 pd_index = (vaddr >> BIG_PAGE_SHIFT);

    page_dir_entry_t *e = &pdir->entries[pd_index];
    page_t page;

    if (!e->present)
        return false;

    if (e->psize) /* 4-MB page */
        return e->present && e->rw;

    pt = PA_TO_LIN_VA(pdir->entries[pd_index].ptaddr << PAGE_SHIFT);
    page = pt->pages[pt_index];

    return page.present && page.rw && e->rw;
}

enum page_state get_page_state(pdir_t *pdir, void *vaddrp)
{
    page_table_t *pt;
    const ulong vaddr = (ulong) vaddrp;
    const u32 pt_index = (vaddr >> PAGE_SHIFT) & 1023;
    const u32 pd_index = (vaddr >> BIG_PAGE_SHIFT);

    page_dir_entry_t *e = &pdir->entries[pd_index];
    page_t page;

    if (!e->present)
        return PAGE_STATE_ABSENT;

    if (e->psize) /* 4-MB page */
        return e->rw ? PAGE_STATE_RW : PAGE_STATE_RO;

    pt = PA_TO_LIN_VA(e->ptaddr << PAGE_SHIFT);
    page = pt->pages[pt_index];

    if (!page.present)
        return PAGE_STATE_ABSENT;

    if (page.rw)
        return (e->avail & PTABLE_COW) ? PAGE_STATE_COW : PAGE_STATE_RW;

    return (page.avail & PAGE_COW_ORIG_RW) ? PAGE_STATE_COW : PAGE_STATE_RO;
}

void set_page_rw(pdir_t *pdir, void *vaddrp, bool rw)
{
    page_table_t *pt;
    const ulong vaddr = (ulong) vaddrp;
    const u32 pt_index = (vaddr >> PAGE_SHIFT) & 1023;
    const u32 pd_index = (vaddr >> BIG_PAGE_SHIFT);

    pt = PA_TO_LIN_VA(pdir->entries[pd_index].ptaddr << PAGE_SHIFT);
    ASSERT(LIN_VA_TO_PA(pt) != 0);
    ASSERT(!(pdir->entries[pd_index].avail & PTABLE_COW));
    pt->pages[pt_index].rw = rw;

    if (!rw)
        pt->pages[pt_index].raw &= ~(PAGE_COW_ORIG_RW << PG_CUSTOM_B0_POS);

    invalidate_page_hw(vaddr);
}

static inline int
__unmap_page(pdir_t *pdir, void *vaddrp, bool free_pageframe, bool permissive)
{
    page_table_t *pt;
    const ulong vaddr = (ulong) vaddrp;
    const u32 pt_index = (vaddr >> PAGE_SHIFT) & 1023;
    const u32 pd_index = (vaddr >> BIG_PAGE_SHIFT);

    pt = PA_TO_LIN_VA(pdir->entries[pd_index].ptaddr << PAGE_SHIFT);

    if (permissive) {

        if (LIN_VA_TO_PA(pt) == 0)
            return -EINVAL;

        if (!pt->pages[pt_index].present)
            return -EINVAL;

    } else {
        ASSERT(LIN_VA_TO_PA(pt) != 0);
        ASSERT(pt->pages[pt_index].present);
    }

    const ulong paddr = (ulong)
        pt->pages[pt_index].pageAddr << PAGE_SHIFT;

    /*
     * Nothing can be unmapped from a page table that others may use. Whoever
     * unmaps something else than what it has just mapped, or the page of a
     * file, calls make_ptables_private() first, as that can fail.
     */
    ASSERT(!(pdir->entries[pd_index].avail & PTABLE_COW));

    /* The pages that the kernel maps for itself, as vmalloc(), stay PF_HEAP */
    const enum pf_kind kind = pt->pages[pt_index].us ? PF_USER : PF_HEAP;

    pt->pages[pt_index].raw = 0;
    invalidate_page_hw(vaddr);

    if (!pf_ref_count_dec(paddr) && free_pageframe)
        pf_free(paddr, kind);

    return 0;
}

void
unmap_page(pdir_t *pdir, void *vaddrp, bool free_pageframe)
{
    __unmap_page(pdir, vaddrp, free_pageframe, false);
}

int
unmap_page_permissive(pdir_t *pdir, void *vaddrp, bool free_pageframe)
{
    return __unmap_page(pdir, vaddrp, free_pageframe, true);
}

void
unmap_pages(pdir_t *pdir,
            void *vaddr,
            size_t page_count,
            bool do_free)
{
    for (size_t i = 0; i < page_count; i++) {
        unmap_page(pdir, (char *)vaddr + (i << PAGE_SHIFT), do_free);
    }
}

size_t
unmap_pages_permissive(pdir_t *pdir,
                       void *vaddr,
                       size_t page_count,
                       bool do_free)
{
    int rc;
    size_t unmapped_pages = 0;

    for (size_t i = 0; i < page_count; i++) {
        rc = unmap_page_permissive(
            pdir,
            (char *)vaddr + (i << PAGE_SHIFT),
            do_free
        );
        unmapped_pages += (rc == 0);
    }

    return unmapped_pages;
}

ulong get_mapping(pdir_t *pdir, void *vaddrp)
{
    page_table_t *pt;
    const ulong vaddr = (ulong)vaddrp;
    const u32 pt_index = (vaddr >> PAGE_SHIFT) & 0x3FF;
    const u32 pd_index = (vaddr >> BIG_PAGE_SHIFT) & 0x3FF;
    page_dir_entry_t e;
    page_t p;

    /*
     * This function shall be never called for the linear-mapped zone of the
     * the kernel virtual memory.
     */
    ASSERT(vaddr < BASE_VA || vaddr >= LINEAR_MAPPING_END);

    e.raw = pdir->entries[pd_index].raw;
    ASSERT(e.present);
    ASSERT(e.ptaddr != 0);

    pt = PA_TO_LIN_VA(e.ptaddr << PAGE_SHIFT);
    p.raw = pt->pages[pt_index].raw;
    ASSERT(p.present);

    return ((ulong) p.pageAddr << PAGE_SHIFT) | (vaddr & OFFSET_IN_PAGE_MASK);
}

int get_mapping2(pdir_t *pdir, void *vaddrp, ulong *pa_ref)
{
    page_table_t *pt;
    const ulong vaddr = (ulong)vaddrp;
    const u32 pt_index = (vaddr >> PAGE_SHIFT) & 0x3FF;
    const u32 pd_index = (vaddr >> BIG_PAGE_SHIFT) & 0x3FF;
    page_dir_entry_t e;
    page_t p;

    /* Get page directory's entry for this vaddr */
    e.raw = pdir->entries[pd_index].raw;

    if (!e.present)
        return -EFAULT;

    if (!e.psize) {

        /* Regular entry, pointing to a page table */

        ASSERT(e.ptaddr != 0);

        /* Get the page table */
        pt = PA_TO_LIN_VA(e.ptaddr << PAGE_SHIFT);

        /* Get the page entry for `vaddr` within the page table */
        p.raw = pt->pages[pt_index].raw;

        if (!p.present)
            return -EFAULT;

        *pa_ref = ((ulong) p.pageAddr << PAGE_SHIFT) |
                  (vaddr & OFFSET_IN_PAGE_MASK);

    } else {

        /* Big page (4 MB) entry */

        *pa_ref = ((ulong) e.big_4mb_page.paddr << BIG_PAGE_SHIFT) |
                  (vaddr & (4 * MB - 1));
    }

    return 0;
}

NODISCARD int
map_page_int(pdir_t *pdir, void *vaddrp, ulong paddr, ulong hw_flags)
{
    page_table_t *pt;
    const u32 vaddr = (u32) vaddrp;
    const u32 pt_index = (vaddr >> PAGE_SHIFT) & 1023;
    const u32 pd_index = (vaddr >> BIG_PAGE_SHIFT);

    ASSERT(!(vaddr & OFFSET_IN_PAGE_MASK)); // the vaddr must be page-aligned
    ASSERT(!(paddr & OFFSET_IN_PAGE_MASK)); // the paddr must be page-aligned

    /*
     * A user page of the zero page is never writable: it is copied on its
     * first write (map_zero_page()), or replaced by the page of its owner (a
     * hole of a mapped file). The kernel's linear mapping has it writable.
     */
    ASSERT(!(hw_flags & PG_US_BIT) || !(hw_flags & PG_RW_BIT) ||
           paddr != KERNEL_VA_TO_PA(&zero_page));

    pt = PA_TO_LIN_VA(pdir->entries[pd_index].ptaddr << PAGE_SHIFT);
    ASSERT(IS_PAGE_ALIGNED(pt));

    if (UNLIKELY(LIN_VA_TO_PA(pt) == 0)) {

        // we have to create a page table for mapping 'vaddr'.
        pt = kzalloc_obj(page_table_t);

        if (UNLIKELY(!pt))
            return -ENOMEM;

        ASSERT(IS_PAGE_ALIGNED(pt));
        pf_set_kind(LIN_VA_TO_PA(pt), PF_PTABLE);

        if (pd_index < BASE_VADDR_PD_IDX)
            retain_user_ptable(pt);

        pdir->entries[pd_index].raw =
            PG_PRESENT_BIT          |
            PG_RW_BIT               |
            (hw_flags & PG_US_BIT)  |
            (hw_flags & PG_CD_BIT)  |
            LIN_VA_TO_PA(pt);
    }

    if (pt->pages[pt_index].present)
        return -EADDRINUSE;

    if (pdir->entries[pd_index].avail & PTABLE_COW) {

        if (!make_ptable_private(pdir, pd_index))
            return -ENOMEM;

        pt = pdir_get_page_table(pdir, pd_index);
    }

    if (hw_flags & (PAGE_SHARED << PG_CUSTOM_B0_POS))
        pdir->entries[pd_index].avail |= PTABLE_NO_COW;

    pt->pages[pt_index].raw = PG_PRESENT_BIT | hw_flags | paddr;
    pf_ref_count_inc(paddr);
    invalidate_page_hw(vaddr);
    return 0;
}

NODISCARD size_t
map_pages_int(pdir_t *pdir,
              void *vaddr,
              ulong paddr,
              size_t page_count,
              bool big_pages_allowed,
              ulong hw_flags)
{
    u32 big_page_flags;
    int rc;
    size_t pages = 0;
    size_t big_pages = 0;
    size_t rem_pages = page_count;

    ASSERT(!((ulong)vaddr & OFFSET_IN_PAGE_MASK));
    ASSERT(!(paddr & OFFSET_IN_PAGE_MASK));

    if (big_pages_allowed && rem_pages >= 1024) {

        for (; pages < rem_pages; pages++) {

            if (!((ulong)vaddr & (4*MB - 1)) && !(paddr & (4*MB - 1)))
                break;

            rc = map_page_int(pdir, vaddr, paddr, hw_flags);

            if (UNLIKELY(rc < 0))
                goto out;

            vaddr += PAGE_SIZE;
            paddr += PAGE_SIZE;
        }

        rem_pages -= pages;
        big_page_flags = hw_flags | PG_4MB_BIT | PG_PRESENT_BIT;
        big_page_flags &= ~PG_GLOBAL_BIT;

        for (; big_pages < (rem_pages >> 10); big_pages++) {
            map_4mb_page_int(pdir, vaddr, paddr, big_page_flags);
            vaddr += (4 * MB);
            paddr += (4 * MB);
        }

        rem_pages -= (big_pages << 10);
    }

    for (size_t i = 0; i < rem_pages; i++, pages++) {

        rc = map_page_int(pdir, vaddr, paddr, hw_flags);

        if (UNLIKELY(rc < 0))
            goto out;

        vaddr += PAGE_SIZE;
        paddr += PAGE_SIZE;
    }

out:
    return (big_pages << 10) + pages;
}

NODISCARD int
map_page(pdir_t *pdir, void *vaddrp, ulong paddr, u32 pg_flags)
{
    const bool rw = !!(pg_flags & PAGING_FL_RW);
    const bool us = !!(pg_flags & PAGING_FL_US);
    const bool cd = !!(pg_flags & PAGING_FL_CD);
    u32 avail_bits = 0;
    int rc;

    if (pg_flags & PAGING_FL_SHARED)
        avail_bits |= PAGE_SHARED;

    if (pg_flags & PAGING_FL_DO_ALLOC) {

        void *va;
        ASSERT(paddr == 0);

        if (!(va = kmalloc(PAGE_SIZE)))
            return -ENOMEM;

        if (pg_flags & PAGING_FL_ZERO_PG)
            bzero(va, PAGE_SIZE);

        paddr = LIN_VA_TO_PA(va);

    } else {

        /* PAGING_FL_ZERO_PG cannot be used without PAGING_FL_DO_ALLOC */
        ASSERT(~pg_flags & PAGING_FL_ZERO_PG);
    }

    rc =
        map_page_int(pdir,
                     vaddrp,
                     paddr,
                     (u32)(avail_bits << PG_CUSTOM_B0_POS) |
                     (u32)(us << PG_US_BIT_POS)            |
                     (u32)(rw << PG_RW_BIT_POS)            |
                     (u32)(cd << PG_CD_BIT_POS)            |
                     (u32)((!us) << PG_GLOBAL_BIT_POS));
                     /* Kernel pages are global */

    if (pg_flags & PAGING_FL_DO_ALLOC) {

        if (UNLIKELY(rc != 0))
            kfree2(PA_TO_LIN_VA(paddr), PAGE_SIZE);
        else if (us)
            pf_set_kind(paddr, PF_USER);
    }

    return rc;
}

NODISCARD int
map_zero_page(pdir_t *pdir, void *vaddrp, u32 pg_flags)
{
    u32 avail_bits = 0;
    const bool us = !!(pg_flags & PAGING_FL_US);

    /* Zero pages are always private */
    ASSERT(!(pg_flags & PAGING_FL_SHARED));

    if (pg_flags & PAGING_FL_RW)
        avail_bits |= PAGE_COW_ORIG_RW;

    return
        map_page_int(pdir,
                     vaddrp,
                     KERNEL_VA_TO_PA(&zero_page),
                     (u32)(us << PG_US_BIT_POS)              |
                     (u32)(avail_bits << PG_CUSTOM_B0_POS)   |
                     (u32)((!us) << PG_GLOBAL_BIT_POS));
                     /* Kernel pages are global */
}

NODISCARD size_t
map_pages(pdir_t *pdir,
          void *vaddr,
          ulong paddr,
          size_t page_count,
          u32 pg_flags)
{
    const bool us = !!(pg_flags & PAGING_FL_US);
    const bool rw = !!(pg_flags & PAGING_FL_RW);
    const bool big_pages = !!(pg_flags & PAGING_FL_BIG_PAGES_ALLOWED);
    u32 avail_bits = 0;

    if (pg_flags & PAGING_FL_SHARED)
        avail_bits |= PAGE_SHARED;

    if (pg_flags & PAGING_FL_DO_ALLOC)
        NOT_IMPLEMENTED();

    return
        map_pages_int(pdir,
                      vaddr,
                      paddr,
                      page_count,
                      big_pages,
                      (u32)(avail_bits << PG_CUSTOM_B0_POS) |
                      (u32)(us << PG_US_BIT_POS)            |
                      (u32)(rw << PG_RW_BIT_POS)            |
                      (u32)((!us) << PG_GLOBAL_BIT_POS));
}

/*
 * How much work a step can do. To share a page table is the change of an entry
 * in two page directories. To copy one is a look at 1024 pages.
 */
#define CLONE_STEP_WORK                             64
#define CLONE_WORK_SHARED_PTABLE                     1
#define CLONE_WORK_COPIED_PTABLE                    32

/*
 * The page tables are shared or copied: see "Page tables shared by fork()". For
 * a small program all of them are in a single step, with one flush of the TLB.
 */
int pdir_clone_step(pdir_t *new_pdir, pdir_t *pdir, ulong *vaddr)
{
    struct tlb_batch tlb = {0};
    u32 i = *vaddr >> BIG_PAGE_SHIFT;
    int work = 0;
    int rc = 0;

    ASSERT(!(*vaddr & (4*MB - 1)));
    preempt_lock_acquire(&shared_ptables_lock);

    for (; i < BASE_VADDR_PD_IDX && work < CLONE_STEP_WORK; i++) {

        page_dir_entry_t e = pdir->entries[i];

        if (!e.present)
            continue;

        /* User-space cannot use 4-MB pages */
        ASSERT(!e.psize);

        if (e.avail & PTABLE_NO_COW) {

            page_table_t *const new_pt = kalloc_obj(page_table_t);

            if (!new_pt) {
                rc = -ENOMEM;
                break;
            }

            ASSERT(IS_PAGE_ALIGNED(new_pt));
            pf_set_kind(LIN_VA_TO_PA(new_pt), PF_PTABLE);
            clone_user_ptable(new_pt,
                              pdir_get_page_table(pdir, i),
                              i << BIG_PAGE_SHIFT,
                              &tlb);

            e.ptaddr = SHR_BITS(LIN_VA_TO_PA(new_pt), PAGE_SHIFT, u32);
            work += CLONE_WORK_COPIED_PTABLE;

        } else {

            if (e.rw)
                tlb_batch_add_ptable(&tlb);

            e.rw = false;
            e.avail = PTABLE_COW;
            pdir->entries[i].raw = e.raw;
            retain_user_ptable(pdir_get_page_table(pdir, i));
            work += CLONE_WORK_SHARED_PTABLE;
        }

        new_pdir->entries[i].raw = e.raw;
    }

    /* Before the preemption: another thread could write where it can't now */
    tlb_batch_flush(&tlb, pdir);
    preempt_lock_release(&shared_ptables_lock);

    *vaddr = i < BASE_VADDR_PD_IDX ? i << BIG_PAGE_SHIFT : USERMODE_VADDR_END;
    return rc;
}

/* Returns the page table of `vaddr` in `pdir`, a new one if there is none */
static page_table_t *get_or_add_user_ptable(pdir_t *pdir, ulong vaddr, u32 raw)
{
    const u32 i = vaddr >> BIG_PAGE_SHIFT;
    page_table_t *pt;

    if (pdir->entries[i].present)
        return pdir_get_page_table(pdir, i);

    if (!(pt = kzalloc_obj(page_table_t)))
        return NULL;

    ASSERT(IS_PAGE_ALIGNED(pt));
    pf_set_kind(LIN_VA_TO_PA(pt), PF_PTABLE);
    retain_user_ptable(pt);

    pdir->entries[i].raw = raw;
    pdir->entries[i].ptaddr = SHR_BITS(LIN_VA_TO_PA(pt), PAGE_SHIFT, u32);
    return pt;
}

/* Where the next page is that is mapped in the user space, from `vaddr` on */
static ulong find_next_user_page(pdir_t *pdir, ulong vaddr)
{
    u32 i = vaddr >> BIG_PAGE_SHIFT;
    u32 j = (vaddr >> PAGE_SHIFT) & 1023;

    for (; i < BASE_VADDR_PD_IDX; i++, j = 0) {

        /* User-space cannot use 4-MB pages */
        ASSERT(!pdir->entries[i].psize);

        if (!pdir->entries[i].present)
            continue;

        for (; j < 1024; j++) {
            if (pdir_get_page_table(pdir, i)->pages[j].present)
                return (i << BIG_PAGE_SHIFT) + (j << PAGE_SHIFT);
        }
    }

    return USERMODE_VADDR_END;
}

/* A step is one page */
int pdir_deep_clone_step(pdir_t *new_pdir, pdir_t *pdir, ulong *vaddr)
{
    const ulong va = find_next_user_page(pdir, *vaddr);
    const u32 i = va >> BIG_PAGE_SHIFT;
    const u32 j = (va >> PAGE_SHIFT) & 1023;
    page_table_t *new_pt;
    page_t page;
    ulong paddr;
    void *copy;

    if (va == USERMODE_VADDR_END) {
        *vaddr = va;
        return 0;
    }

    ASSERT(!is_preemption_enabled());
    new_pt = get_or_add_user_ptable(new_pdir, va, pdir->entries[i].raw);

    if (!new_pt)
        return -ENOMEM;

    page = pdir_get_page_table(pdir, i)->pages[j];
    paddr = (ulong)page.pageAddr << PAGE_SHIFT;

    /* A shared page, as of a file mapping: the child maps it too */
    if (!(page.avail & PAGE_SHARED)) {

        ASSERT(pf_has_ref_count(paddr));

        if (!(copy = kmalloc(PAGE_SIZE)))
            return -ENOMEM;

        ASSERT(IS_PAGE_ALIGNED(copy));
        memcpy32(copy, PA_TO_LIN_VA(paddr), PAGE_SIZE / 4);

        paddr = LIN_VA_TO_PA(copy);
        ASSERT(pf_ref_count_get(paddr) == 0);
        pf_set_kind(paddr, PF_USER);
        page.pageAddr = SHR_BITS(paddr, PAGE_SHIFT, u32);
    }

    pf_ref_count_inc(paddr);
    new_pt->pages[j] = page;
    *vaddr = va + PAGE_SIZE;
    return 0;
}

static pdir_t *
pdir_clone_int(pdir_t *pdir, int (*step)(pdir_t *, pdir_t *, ulong *))
{
    const u32 user_size = BASE_VADDR_PD_IDX * sizeof(page_dir_entry_t);
    pdir_t *const new_pdir = kalloc_obj(pdir_t);
    ulong vaddr = 0;

    if (!new_pdir)
        return NULL;

    ASSERT(IS_PAGE_ALIGNED(new_pdir));
    pf_set_kind(LIN_VA_TO_PA(new_pdir), PF_PTABLE);

    /*
     * Each user entry of the new pdir is empty until it points at a page table
     * that the new pdir uses. This way, if we run out of memory, pdir_destroy()
     * undoes what we did and nothing else.
     */
    bzero(new_pdir, user_size);
    memcpy32(&new_pdir->entries[BASE_VADDR_PD_IDX],
             &pdir->entries[BASE_VADDR_PD_IDX],
             1024 - BASE_VADDR_PD_IDX);

    /* The kernel's page directory has no user part: nothing to look for */
    if (pdir == __kernel_pdir)
        return new_pdir;

    while (vaddr != USERMODE_VADDR_END) {
        if (step(new_pdir, pdir, &vaddr)) {
            pdir_destroy(new_pdir);
            return NULL;
        }
    }

    return new_pdir;
}

pdir_t *pdir_clone(pdir_t *pdir)
{
    return pdir_clone_int(pdir, &pdir_clone_step);
}

pdir_t *pdir_deep_clone(pdir_t *pdir)
{
    return pdir_clone_int(pdir, &pdir_deep_clone_step);
}

/*
 * Nobody uses `pdir` anymore, neither the CPU nor any task. But the others that
 * share its page tables and its pages can run in the meanwhile: this can be
 * called with the preemption enabled, and then it can be preempted anywhere.
 */
void pdir_destroy(pdir_t *pdir)
{
    // Kernel's pdir cannot be destroyed!
    ASSERT(pdir != __kernel_pdir);
    ASSERT(pdir != get_curr_pdir());

    for (u32 i = 0; i < BASE_VADDR_PD_IDX; i++) {

        if (!pdir->entries[i].present)
            continue;

        page_table_t *const pt = pdir_get_page_table(pdir, i);

        if (release_user_ptable(pt) > 0)
            continue; /* Others use it, and the pages that it maps */

        for (u32 j = 0; j < 1024; j++) {

            if (!pt->pages[j].present)
                continue;

            const ulong paddr = (ulong)pt->pages[j].pageAddr << PAGE_SHIFT;
            pf_release_user_page(paddr, pt->pages[j].avail & PAGE_SHARED);
        }

        // We freed all the pages, now free the whole page-table.
        free_ptable(pt);
    }

    // We freed all pages and all the page-tables, now free pdir.
    free_ptable(pdir);
}


void map_4mb_page_int(pdir_t *pdir,
                      void *vaddrp,
                      ulong paddr,
                      u32 flags)
{
    const u32 vaddr = (u32) vaddrp;
    const u32 pd_index = (vaddr >> BIG_PAGE_SHIFT);

    ASSERT(!(vaddr & (4*MB - 1))); // the vaddr must be 4MB-aligned
    ASSERT(!(paddr & (4*MB - 1))); // the paddr must be 4MB-aligned

    // Check that the entry has not been used.
    ASSERT(!pdir->entries[pd_index].present);

    // Check that there is no page table associated with this entry.
    ASSERT(!pdir->entries[pd_index].ptaddr);

    pdir->entries[pd_index].raw = flags | paddr;
}

static inline bool in_big_4mb_page(pdir_t *pdir, void *vaddrp)
{
    const u32 vaddr = (u32) vaddrp;
    const u32 pd_index = (vaddr >> BIG_PAGE_SHIFT);

    page_dir_entry_t *e = &pdir->entries[pd_index];

    return e->present && e->psize;
}

static void set_big_4mb_page_pat_wc(pdir_t *pdir, void *vaddrp)
{
    const u32 vaddr = (u32) vaddrp;
    const u32 pd_index = (vaddr >> BIG_PAGE_SHIFT);
    page_dir_entry_t *e = &pdir->entries[pd_index];

    // 111 => entry[7] in the PAT MSR. See init_pat()
    e->big_4mb_page.pat = 1;
    e->big_4mb_page.cd = 1;
    e->big_4mb_page.wt = 1;

    invalidate_page_hw(vaddr);
}

static void set_4kb_page_pat_wc(pdir_t *pdir, void *vaddrp)
{
    page_table_t *pt;
    const u32 vaddr = (u32) vaddrp;
    const u32 pt_index = (vaddr >> PAGE_SHIFT) & 1023;
    const u32 pd_index = (vaddr >> BIG_PAGE_SHIFT);

    ASSERT(!(vaddr & OFFSET_IN_PAGE_MASK)); // the vaddr must be page-aligned

    pt = PA_TO_LIN_VA(pdir->entries[pd_index].ptaddr << PAGE_SHIFT);
    ASSERT(IS_PAGE_ALIGNED(pt));
    ASSERT(pt != NULL);
    ASSERT(!(pdir->entries[pd_index].avail & PTABLE_COW));

    // 111 => entry[7] in the PAT MSR. See init_pat()
    pt->pages[pt_index].pat = 1;
    pt->pages[pt_index].cd = 1;
    pt->pages[pt_index].wt = 1;

    invalidate_page_hw(vaddr);
}

void set_pages_pat_wc(pdir_t *pdir, void *vaddr, size_t size)
{
    ASSERT(!((ulong)vaddr & OFFSET_IN_PAGE_MASK));
    ASSERT(IS_PAGE_ALIGNED(size));

    const void *end = vaddr + size;

    while (vaddr < end) {

        if (in_big_4mb_page(pdir, vaddr)) {
            set_big_4mb_page_pat_wc(pdir, vaddr);
            vaddr += 4 * MB;
            continue;
        }

        set_4kb_page_pat_wc(pdir, vaddr);
        vaddr += PAGE_SIZE;
    }
}

void early_init_paging(void)
{
    set_fault_handler(FAULT_PAGE_FAULT, handle_page_fault);
    __kernel_pdir = PA_TO_LIN_VA(KERNEL_VA_TO_PA(kpdir_buf));
    set_kernel_process_pdir(__kernel_pdir);
    printk("kernel base va:    %p\n", TO_PTR(KERNEL_BASE_VA));
    printk("kernel vaddr:      %p\n", TO_PTR(KERNEL_VADDR));
    printk("base va:           %p\n", TO_PTR(BASE_VA));
    printk("linear mapping:    %lu MB\n", LINEAR_MAPPING_MB);
    printk("\n");

    if (KRN32_LIN_VADDR) {
        /* We're all set up */
        return;
    }

    /*
     * We need to map the kernel's binary into its new pdir.
     *
     * TODO: replace the 8 * MB literal with a well-defined constant.
     */
    size_t kernel_tot_pages = (8 * MB) >> PAGE_SHIFT;
    size_t count =
        map_pages(__kernel_pdir,
                  TO_PTR(KERNEL_BASE_VA),
                  0,
                  kernel_tot_pages,
                  PAGING_FL_BIG_PAGES_ALLOWED | PAGING_FL_RW);

    if (count != kernel_tot_pages) {
        panic("Unable to map the kernel pages into the new pdir");
    }
}

void init_hi_vmem_heap(void)
{
    u32 hi_vmem_start_pidx;
    u32 hi_vmem_end_pidx;

    if (LINEAR_MAPPING_END > HI_VMEM_START) {
        panic("LINEAR_MAPPING_MB (%d) is too big", LINEAR_MAPPING_MB);
    }

    hi_vmem_start_pidx = HI_VMEM_START >> BIG_PAGE_SHIFT;
    hi_vmem_end_pidx = hi_vmem_start_pidx + (HI_VMEM_SIZE >> BIG_PAGE_SHIFT);

    hi_vmem_heap = kmalloc_create_regular_heap(HI_VMEM_START,
                                               HI_VMEM_SIZE,
                                               4 * PAGE_SIZE); // min_block_size

    if (!hi_vmem_heap)
        panic("Failed to create the hi vmem heap");

    for (u32 i = hi_vmem_start_pidx; i < hi_vmem_end_pidx; i++) {

        page_table_t *pt;
        page_dir_entry_t *e = &__kernel_pdir->entries[i];

        ASSERT(!e->present);

        if (!(pt = kzalloc_obj(page_table_t)))
            panic("Unable to alloc ptable for hi_vmem at %p",
                  i << BIG_PAGE_SHIFT);

        ASSERT(IS_PAGE_ALIGNED(pt));
        pf_set_kind(LIN_VA_TO_PA(pt), PF_PTABLE);
        e->raw = PG_PRESENT_BIT | PG_RW_BIT | PG_US_BIT | LIN_VA_TO_PA(pt);
    }
}

void *failsafe_map_framebuffer(ulong paddr, ulong size)
{
    /*
     * Paging has not been initialized yet: probably we're in panic.
     * At this point, the kernel can still use page_size_buf as pdir, with only
     * the first 4 MB of the physical mapped at BASE_VA, or already its own one:
     * see linear_map_mem_region(). Just use the current one.
     */

    ulong vaddr = FAILSAFE_FB_VADDR;
    __kernel_pdir = get_curr_pdir();

    const u32 big_pages_to_use = pow2_round_up_at(size, 4 * MB) / (4 * MB);

    for (u32 i = 0; i < big_pages_to_use; i++) {
        map_4mb_page_int(__kernel_pdir,
                         (void *)vaddr + i * 4 * MB,
                         paddr + i * 4 * MB,
                         PG_PRESENT_BIT | PG_RW_BIT | PG_4MB_BIT);
    }

    return (void *)vaddr;
}

int
virtual_read_unsafe(pdir_t *pdir, void *extern_va, void *dest, size_t len)
{
    ulong pgoff, pa;
    size_t tot, to_read;
    void *va;

    ASSERT(len <= INT32_MAX);

    for (tot = 0; tot < len; extern_va += to_read, tot += to_read) {

        if (get_mapping2(pdir, extern_va, &pa) < 0)
            return -EFAULT;

        pgoff = ((ulong)extern_va) & OFFSET_IN_PAGE_MASK;
        to_read = MIN(PAGE_SIZE - pgoff, len - tot);

        va = PA_TO_LIN_VA(pa);
        memcpy(dest + tot, va, to_read);
    }

    return (int)tot;
}

int
virtual_write_unsafe(pdir_t *pdir, void *extern_va, void *src, size_t len)
{
    ulong pgoff, pa;
    size_t tot, to_write;
    void *va;

    ASSERT(len <= INT32_MAX);

    for (tot = 0; tot < len; extern_va += to_write, tot += to_write) {

        if (get_mapping2(pdir, extern_va, &pa) < 0)
            return -EFAULT;

        pgoff = ((ulong)extern_va) & OFFSET_IN_PAGE_MASK;
        to_write = MIN(PAGE_SIZE - pgoff, len - tot);

        va = PA_TO_LIN_VA(pa);
        memcpy(va, src + tot, to_write);
    }

    return (int)tot;
}
