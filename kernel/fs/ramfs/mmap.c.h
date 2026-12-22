/* SPDX-License-Identifier: BSD-2-Clause */

#include "ramfs_int.h"

static int ramfs_munmap(struct user_mapping *um, void *vaddrp, size_t len)
{
    return generic_fs_munmap(um, vaddrp, len);
}

static int
ramfs_mmap(struct user_mapping *um, pdir_t *pdir, int flags)
{
    struct bintree_walk_ctx ctx;
    struct ramfs_block *b;
    u32 pg_flags;
    int rc;
    struct ramfs_handle *rh = um->h;
    struct ramfs_inode *i = rh->inode;
    ulong vaddr = um->vaddr;

    const size_t off_begin = um->off;
    const size_t off_end = off_begin + um->len;

    ASSERT(IS_PAGE_ALIGNED(um->len));

    if (i->type != VFS_FILE)
        return -EACCES;

    if (flags & VFS_MM_DONT_MMAP)
        goto register_mapping;

    bintree_in_order_visit_start(&ctx,
                                 i->blocks_tree_root,
                                 struct ramfs_block,
                                 node,
                                 false);

    pg_flags = PAGING_FL_US | PAGING_FL_SHARED;

    if ((rh->fl_flags & O_RDWR) == O_RDWR)
        pg_flags |= PAGING_FL_RW;

    while ((b = bintree_in_order_visit_next(&ctx))) {

        if ((size_t)b->offset < off_begin)
            continue; /* skip this block */

        if ((size_t)b->offset >= off_end)
            break;

        rc = map_page(pdir,
                      (void *)vaddr,
                      LIN_VA_TO_PA(b->vaddr),
                      pg_flags);

        if (rc) {

            /* mmap failed, we have to unmap the pages already mapped */
            vaddr -= PAGE_SIZE;

            for (; vaddr >= um->vaddr; vaddr -= PAGE_SIZE) {
                unmap_page_permissive(pdir, (void *)vaddr, false);
            }

            return rc;
        }

        vaddr += PAGE_SIZE;
    }

register_mapping:
    if (!(flags & VFS_MM_DONT_REGISTER)) {
        list_add_tail(&i->mappings_list, &um->inode_node);
    }

    return 0;
}

/*
 * Maps at `vaddr` the page of the file that the mapping `um` shows there: the
 * block `b`, writable if the mapping is, or the zero page for a hole.
 */
static int
ramfs_map_file_page(pdir_t *pdir,
                    struct user_mapping *um,
                    void *vaddr,
                    struct ramfs_block *b)
{
    u32 pg_flags = PAGING_FL_US | PAGING_FL_SHARED;

    if (!b) {
        pg_flags |= PAGING_FL_RW;
        return map_page(pdir, vaddr, KERNEL_VA_TO_PA(&zero_page), pg_flags);
    }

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

static bool
ramfs_handle_fault_int(struct process *pi,
                       struct user_mapping *um,
                       void *vaddrp,
                       bool p,
                       bool rw)
{
    ulong abs_off;
    offt page;
    struct ramfs_block *block;
    struct ramfs_handle *rh = um->h;
    struct ramfs_inode *i = rh->inode;
    ulong vaddr = (ulong) vaddrp;

    ASSERT(um != NULL);

    if (p) {

        /*
         * The page is present, just is read-only and the user code tried to
         * write: there's nothing we can do.
         */

        ASSERT(rw);
        ASSERT((um->prot & PROT_WRITE) == 0);
        return false;
    }

    /* The page is *not* present */
    abs_off = um->off + (vaddr - um->vaddr);
    page = (offt)(abs_off & PAGE_MASK);

    if (abs_off >= (ulong)i->fsize)
        return false; /* Read/write past EOF */

    /* The block that the file has for this page, if any */
    block = bintree_find_ptr(i->blocks_tree_root,
                             page,
                             struct ramfs_block,
                             node,
                             offset);

    if (!block && rw) {

        /* A write to a hole: create on-the-fly a struct ramfs_block */
        if (!(block = ramfs_new_block(page)))
            panic("Out-of-memory: unable to alloc a ramfs_block. "
                  "No OOM killer");

        ramfs_append_new_block(i, block);
    }

    if (ramfs_map_file_page(pi->pdir, um, (void *)(vaddr & PAGE_MASK), block))
        panic("Out-of-memory: unable to map a ramfs_block. No OOM killer");

    invalidate_page(vaddr);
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
