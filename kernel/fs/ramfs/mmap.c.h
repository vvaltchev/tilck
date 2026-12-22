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

/*
 * Maps at `vaddr` the page of the file that the mapping `um` shows there: the
 * block `b`, writable if the mapping is, or the zero page, read-only, for a
 * hole. Both are shared pages, never copied on write: a write to the zero page
 * faults into ramfs_handle_fault(), which gives the hole its block.
 */
static int
ramfs_map_file_page(pdir_t *pdir,
                    struct user_mapping *um,
                    void *vaddr,
                    struct ramfs_block *b)
{
    u32 pg_flags = PAGING_FL_US | PAGING_FL_SHARED;

    if (!b)
        return map_page(pdir, vaddr, KERNEL_VA_TO_PA(&zero_page), pg_flags);

    if (um->prot & PROT_WRITE)
        pg_flags |= PAGING_FL_RW;

    return map_page(pdir, vaddr, LIN_VA_TO_PA(b->vaddr), pg_flags);
}

/*
 * Tells if the mapping `um` shows the physical page `paddr` as the page of the
 * file at `off`, and at which address: `*vaddr`.
 */
static bool
ramfs_um_shows(struct user_mapping *um, offt off, ulong paddr, void **vaddr)
{
    const size_t page_off = (size_t)off;
    ulong curr;

    if (page_off < um->off || page_off - um->off >= um->len)
        return false;

    *vaddr = TO_PTR(um->vaddr + (page_off - um->off));
    return !get_mapping2(um->pi->pdir, *vaddr, &curr) && curr == paddr;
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
        if (ramfs_um_shows(um, b->offset, paddr, &vaddr))
            unmap_page(um->pi->pdir, vaddr, false);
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

        if (!ramfs_um_shows(um, b->offset, zero_paddr, &vaddr))
            continue;

        /*
         * The page table is there, as the zero page was: mapping `b` needs no
         * memory and cannot fail. If it did, the page would just be absent,
         * and its next access would map `b`.
         */
        unmap_page(um->pi->pdir, vaddr, false);
        ramfs_map_file_page(um->pi->pdir, um, vaddr, b);
    }
}

/*
 * Maps every page of `um` that is inside the file, as ramfs_map_file_page()
 * says, and registers `um` in the list of the mappings of the file, unless
 * `flags` say otherwise. The mapping is registered first, so that a hole that
 * gets a block while the pages are mapped shows the block here as well (see
 * ramfs_show_new_block()), and each page is mapped in its own step, with
 * preemption disabled, for the same reason as in the fault handler (see the
 * top of blocks.c.h). A hole is mapped here too, not left to the fault
 * handler, as it could not serve an unregistered mapping (the ELF loader's).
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
        disable_preemption();
        {
            list_add_tail(&i->mappings_list, &um->inode_node);
        }
        enable_preemption();
    }

    if (flags & VFS_MM_DONT_MMAP)
        return 0;

    for (vaddr = um->vaddr; vaddr < vend; vaddr += PAGE_SIZE) {

        const offt page = (offt)(um->off + (vaddr - um->vaddr));
        bool in_file;

        disable_preemption();
        {
            in_file = page < i->fsize;

            if (in_file) {

                b = bintree_find_ptr(i->blocks_tree_root,
                                     page,
                                     struct ramfs_block,
                                     node,
                                     offset);

                rc = ramfs_map_file_page(pdir, um, TO_PTR(vaddr), b);
            }
        }
        enable_preemption();

        if (!in_file || rc)
            break; /* past the end of the file, or out of memory */
    }

    if (rc) {

        /* Un-map the pages mapped so far, and forget the mapping */
        unmap_pages_permissive(pdir,
                               TO_PTR(um->vaddr),
                               (vaddr - um->vaddr) >> PAGE_SHIFT,
                               false);

        if (reg) {
            disable_preemption();
            {
                list_remove(&um->inode_node);
                list_node_init(&um->inode_node);
            }
            enable_preemption();
        }
    }

    return rc;
}

static bool
ramfs_handle_fault_int(struct process *pi,
                       struct user_mapping *um,
                       void *vaddrp,
                       bool p,
                       bool rw)
{
    offt page;
    struct ramfs_block *block;
    struct ramfs_handle *rh = um->h;
    struct ramfs_inode *i = rh->inode;
    void *page_vaddr = TO_PTR((ulong)vaddrp & PAGE_MASK);

    ASSERT(um != NULL);
    ASSERT(!rw || (um->prot & PROT_WRITE));

    page = (offt)(um->off + ((ulong)page_vaddr - um->vaddr));

    if (page >= i->fsize)
        return false; /* Read/write past EOF */

    /* The block that the file has for this page, if any */
    block = bintree_find_ptr(i->blocks_tree_root,
                             page,
                             struct ramfs_block,
                             node,
                             offset);

    if (p) {

        /*
         * A write to a page that is there read-only, through a mapping that
         * allows writing: the zero page of a hole. It makes room for the
         * block of the page.
         */
        ASSERT(rw);
        unmap_page(pi->pdir, page_vaddr, false);
    }

    if (!block && rw) {

        /* A write to a hole: create on-the-fly a struct ramfs_block */
        if (!(block = ramfs_new_block(page)))
            panic("Out-of-memory: unable to alloc a ramfs_block. "
                  "No OOM killer");

        /* Every other mapping that shows the hole shows the block from now */
        ramfs_append_new_block(i, block);
    }

    if (ramfs_map_file_page(pi->pdir, um, page_vaddr, block))
        panic("Out-of-memory: unable to map a ramfs_block. No OOM killer");

    return true;
}


static bool
ramfs_handle_fault(struct user_mapping *um, void *vaddrp, bool p, bool rw)
{
    bool ret;
    struct process *pi = get_curr_proc();

    disable_preemption();
    {
        ret = ramfs_handle_fault_int(pi, um, vaddrp, p, rw);
    }
    enable_preemption();
    return ret;
}
