/* SPDX-License-Identifier: BSD-2-Clause */

#include "ramfs_int.h"

/*
 * A page of a mapping of a ramfs file shows the page of the file at its
 * offset: the block, writable if the mapping is, or the zero page for a hole,
 * read-only in any mapping. A write to the zero page, through a mapping that
 * allows it, faults: the fault gives the hole a block, and every mapping of
 * the file shows that block from then on, as it does when write() fills the
 * hole (ramfs_show_new_block()). A block that leaves the file leaves every
 * mapping too (ramfs_hide_block()), and past the end of the file a page is
 * absent: an access to it is a SIGBUS. mmap() maps every page that is inside
 * the file; the fault handler maps the pages that the file grows into later,
 * and those that a block left.
 */

static int ramfs_munmap(struct user_mapping *um, void *vaddrp, size_t len)
{
    return generic_fs_munmap(um, vaddrp, len);
}

/* From now on, a change of the file doesn't look at this mapping */
static void ramfs_unregister_mapping(struct user_mapping *um)
{
    struct ramfs_handle *rh = um->h;
    struct ramfs_inode *i = rh->inode;

    preempt_lock_acquire(&i->blocks_lock);
    {
        list_remove(&um->inode_node);
        list_node_init(&um->inode_node);
    }
    preempt_lock_release(&i->blocks_lock);
}

/*
 * Maps at `vaddr` the page of the file that the mapping `um` shows there: the
 * block `b`, writable if the mapping is, or the zero page, read-only, for a
 * hole. Both are shared pages, never copied on write: a write to the zero page
 * faults into ramfs_handle_fault(), which gives the hole its block. The caller
 * has the lock of the address space of `um`.
 */
static int
ramfs_map_file_page(pdir_t *pdir,
                    struct user_mapping *um,
                    void *vaddr,
                    struct ramfs_block *b)
{
    u32 pg_flags = PAGING_FL_US | PAGING_FL_SHARED;

    ASSERT(preempt_lock_is_held(&um->mi->aspace_lock));

    if (!b)
        return map_page(pdir, vaddr, KERNEL_VA_TO_PA(&zero_page), pg_flags);

    if (um->prot & PROT_WRITE)
        pg_flags |= PAGING_FL_RW;

    return map_page(pdir, vaddr, LIN_VA_TO_PA(b->vaddr), pg_flags);
}

/*
 * Tells if the mapping `um` shows the physical page `paddr` as the page of the
 * file at `off`, and at which address: `*vaddr`. The caller has the lock of the
 * address space of `um`, until it has finished with that page.
 */
static bool
ramfs_um_shows(struct user_mapping *um, offt off, ulong paddr, void **vaddr)
{
    const offt um_off = (offt)um->off;
    ulong curr;

    ASSERT(preempt_lock_is_held(&um->mi->aspace_lock));

    if (off < um_off || off - um_off >= (offt)um->len)
        return false;

    *vaddr = TO_PTR(um->vaddr + (ulong)(off - um_off));
    return !get_mapping2(um->mi->pdir, *vaddr, &curr) && curr == paddr;
}

/*
 * The block `b` leaves the file: no mapping of the file may show it any more.
 * Where one does, its page is unmapped, and the next access to it faults.
 * Called in the same step that removes `b` from the tree (see the top of
 * blocks.c.h).
 */
static void
ramfs_hide_block(struct ramfs_inode *i, struct ramfs_block *b)
{
    struct user_mapping *um;
    void *vaddr;
    const ulong paddr = LIN_VA_TO_PA(b->vaddr);

    ASSERT(!is_preemption_enabled());

    list_for_each_ro(um, &i->mappings_list, inode_node) {

        preempt_lock_acquire(&um->mi->aspace_lock);
        {
            if (ramfs_um_shows(um, b->offset, paddr, &vaddr))
                unmap_page(um->mi->pdir, vaddr, false);
        }
        preempt_lock_release(&um->mi->aspace_lock);
    }
}

/*
 * The hole at `b->offset` just got the block `b`: every mapping of the file
 * that shows the zero page there shows `b` from now on, writable if the
 * mapping is. A mapping with no page there maps `b` on its next access.
 * Called in the same step that adds `b` to the tree (see the top of
 * blocks.c.h).
 */
static void
ramfs_show_new_block(struct ramfs_inode *i, struct ramfs_block *b)
{
    struct user_mapping *um;
    void *vaddr;
    const ulong zero_paddr = KERNEL_VA_TO_PA(&zero_page);

    ASSERT(!is_preemption_enabled());

    list_for_each_ro(um, &i->mappings_list, inode_node) {

        preempt_lock_acquire(&um->mi->aspace_lock);
        {
            if (ramfs_um_shows(um, b->offset, zero_paddr, &vaddr)) {

                /*
                 * The page table is there, as the zero page was: mapping `b`
                 * needs no memory and cannot fail. If it did, the page would
                 * just be absent, and its next access would map `b`.
                 */
                unmap_page(um->mi->pdir, vaddr, false);
                ramfs_map_file_page(um->mi->pdir, um, vaddr, b);
            }
        }
        preempt_lock_release(&um->mi->aspace_lock);
    }
}

/*
 * Maps every page of `um` that is inside the file, as ramfs_map_file_page()
 * says, and registers `um` in the list of the mappings of the file, unless
 * `flags` say otherwise. The mapping is registered first, so that a hole that
 * gets a block while the pages are mapped shows the block here as well (see
 * ramfs_show_new_block()), and each page is mapped in its own step: the file
 * doesn't change between the look at the block and the page that shows it. A
 * hole is mapped here too, not left to the fault handler, as it could not serve
 * an unregistered mapping (the ELF loader's).
 */
static int
ramfs_mmap(struct user_mapping *um, pdir_t *pdir, int flags)
{
    struct ramfs_block *b;
    ulong vaddr;
    int rc = 0;
    struct ramfs_handle *rh = um->h;
    struct ramfs_inode *i = rh->inode;
    const bool reg = !(flags & VFS_MM_DONT_REGISTER);
    const ulong vend = um->vaddr + um->len;

    ASSERT(IS_PAGE_ALIGNED(um->len));

    if (i->type != VFS_FILE)
        return -EACCES;

    if (reg) {
        preempt_lock_acquire(&i->blocks_lock);
        {
            list_add_tail(&i->mappings_list, &um->inode_node);
        }
        preempt_lock_release(&i->blocks_lock);
    }

    if (flags & VFS_MM_DONT_MMAP)
        return 0;

    for (vaddr = um->vaddr; vaddr < vend; vaddr += PAGE_SIZE) {

        const offt page = (offt)(um->off + (vaddr - um->vaddr));
        bool in_file;

        preempt_lock_acquire(&i->blocks_lock);
        {
            in_file = page < i->fsize;

            if (in_file) {

                b = ramfs_find_block(i, page);

                preempt_lock_acquire(&um->mi->aspace_lock);
                {
                    rc = ramfs_map_file_page(pdir, um, TO_PTR(vaddr), b);
                }
                preempt_lock_release(&um->mi->aspace_lock);
            }
        }
        preempt_lock_release(&i->blocks_lock);

        if (!in_file || rc)
            break; /* past the end of the file, or out of memory */
    }

    if (rc) {

        /* Un-map the pages mapped so far, and forget the mapping */
        user_unmap_file_pages(um,
                              pdir,
                              um->vaddr,
                              (vaddr - um->vaddr) >> PAGE_SHIFT);

        if (reg)
            ramfs_unregister_mapping(um);
    }

    return rc;
}

static bool
ramfs_handle_fault_int(struct user_mapping *um, void *page_vaddr, bool rw)
{
    struct ramfs_handle *const rh = um->h;
    struct ramfs_inode *const i = rh->inode;
    pdir_t *const pdir = um->mi->pdir;
    const offt page = (offt)(um->off + ((ulong)page_vaddr - um->vaddr));
    struct ramfs_block *block;
    int rc;

    ASSERT(!rw || (um->prot & PROT_WRITE));

    if (page >= i->fsize)
        return false; /* Read/write past EOF */

    /* The block that the file has for this page, if any */
    block = ramfs_find_block(i, page);

    if (!block && rw) {

        /* A write to a hole: create on-the-fly a struct ramfs_block */
        if (!(block = ramfs_new_block(page)))
            panic("Out-of-memory: unable to alloc a ramfs_block. "
                  "No OOM killer");

        /* Every mapping that shows the hole shows the block from now */
        ramfs_append_new_block(i, block);
    }

    /*
     * Map what the file has there, in place of what the page shows now. That's
     * often nothing, but it can be the zero page of a hole that got its block,
     * or even the right page: since the access that faulted, other tasks might
     * have done the same for this page, or have changed the file.
     */
    preempt_lock_acquire(&um->mi->aspace_lock);
    {
        unmap_page_permissive(pdir, page_vaddr, false);
        rc = ramfs_map_file_page(pdir, um, page_vaddr, block);
    }
    preempt_lock_release(&um->mi->aspace_lock);

    if (rc)
        panic("Out-of-memory: unable to map a ramfs_block. No OOM killer");

    return true;
}

static bool
ramfs_handle_fault(struct user_mapping *um, void *vaddrp, bool rw)
{
    void *const page_vaddr = TO_PTR((ulong)vaddrp & PAGE_MASK);
    struct ramfs_handle *rh = um->h;
    struct ramfs_inode *i = rh->inode;
    bool ret;

    preempt_lock_acquire(&i->blocks_lock);
    {
        ret = ramfs_handle_fault_int(um, page_vaddr, rw);
    }
    preempt_lock_release(&i->blocks_lock);
    return ret;
}
