/* SPDX-License-Identifier: BSD-2-Clause */

#include "ramfs_int.h"

static int ramfs_ioctl(fs_handle h, ulong cmd, void *argp)
{
    return -EINVAL;
}

static offt
ramfs_dir_seek(struct ramfs_handle *rh, offt off, int whence)
{
    const offt new_pos = vfs_get_new_dir_pos(rh, off, whence);
    struct ramfs_inode *i = rh->inode;
    struct ramfs_entry *dpos;
    offt n = 0;

    /*
     * Do not look for the entry when already there: if some of the entries
     * before it have been removed, it is not the one number `dir_pos` anymore.
     */
    if (new_pos < 0 || new_pos == rh->dir_pos)
        return new_pos;

    list_for_each_ro(dpos, &i->entries_list, lnode) {

        if (n == new_pos)
            break;

        n++;
    }

    rh->dpos = dpos; /* the end of the list, if there is no such entry */
    rh->dir_pos = new_pos;
    return new_pos;
}

static offt
ramfs_file_seek(struct ramfs_handle *rh, offt off, int whence)
{
    struct ramfs_inode *i = rh->inode;
    offt new_pos;

    switch (whence) {

        case SEEK_SET:
            new_pos = off;
            break;

        case SEEK_CUR:
            new_pos = rh->h_fpos + off;
            break;

        case SEEK_END:
            new_pos = (offt)i->fsize + off;
            break;

        default:
            return -EINVAL;
    }

    if (new_pos < 0)
        return -EINVAL;

    rh->h_fpos = new_pos;
    return new_pos;
}

static offt ramfs_seek(fs_handle h, offt off, int whence)
{
    struct ramfs_handle *rh = h;
    offt ret;

    if (rh->inode->type == VFS_DIR) {

        /* The entries of a directory change with the exlock of the fs held */
        ramfs_shlock(rh->fs);
        {
            ret = ramfs_dir_seek(rh, off, whence);
        }
        ramfs_shunlock(rh->fs);
        return ret;
    }

    ramfs_file_shlock(h);
    {
        ret = ramfs_file_seek(rh, off, whence);
    }
    ramfs_file_shunlock(h);
    return ret;
}

/*
 * ramfs_unmap_past_eof_mappings()
 *
 * While reducing the size of a file with truncate(), there could be processes
 * where the part of the file now becoming "past-EOF" is memory-mapped.
 * In order to be consistent with Linux, we have to un-map, from all the virtual
 * space of all of these processes, the "past-EOF" pages. This way, when the
 * processes try to access these pages, they'll receive a SIGBUS signal, exactly
 * the same way as if they mapped in memory content past EOF.
 *
 * How this is done
 * ----------------------
 *
 * Each inode has a `mappings_list` with all the user_mappings referring to it.
 * Assuming that `rlen` is the new length of the file after truncate, rounded-up
 * to PAGE_SIZE, for each `struct user_mapping` there are 3 cases:
 *
 * 1) The mapping remains is in a safe zone, even after the truncate() call:
 *
 *    0 KB        4 KB        8 KB        12 KB       16 KB       20 KB
 *    +-----------+-----------+-----------+-----------+-----------+-----------+
 *    |###########|###########|###########|###########|           |           |
 *    |           |  mapped   |  mapped   |           |           |           |
 *    +-----------+-----------+-----------+-----------+-----------+-----------+
 *                ^                       ^           ^
 *              um->off            um->off+um->len  rlen
 *
 * 2) The part of the mapping remains in a safe zone, part of it doesn't.
 *
 *    0 KB        4 KB        8 KB        12 KB       16 KB       20 KB
 *    +-----------+-----------+-----------+-----------+-----------+-----------+
 *    |###########|###########|           |           |           |           |
 *    |           |  mapped   |  mapped   |  mapped   |  mapped   |           |
 *    +-----------+-----------+-----------+-----------+-----------+-----------+
 *                ^           ^                                   ^
 *              um->off      rlen                          um->off + um->len
 *
 * 3) The whole mapping is outside of the safe zone:
 *
 *    0 KB        4 KB        8 KB        12 KB       16 KB       20 KB
 *    +-----------+-----------+-----------+-----------+-----------+-----------+
 *    |###########|           |           |           |           |           |
 *    |           |           |  mapped   |  mapped   |  mapped   |           |
 *    +-----------+-----------+-----------+-----------+-----------+-----------+
 *                ^           ^                                   ^
 *               rlen       um->off                            off + um->len
 *
 * Case 1) must be checked and completely ignored, as the mapping cannot be
 * affected by the truncate() call.
 *
 * Case 2) requires us to unmap 3 pages, outside of the safe zone. In order to
 * do that, we need to calculate the starting address as:
 *
 *    um->vaddr + (rlen - um->off)
 *                \_____________/
 *                     voff
 *
 * After that, we just have to calculate `vend` as:
 *
 *    um->vaddr + um->len
 *
 * No matter where we started, the ending address of the mapping will be the
 * same and it will always be > `rlen`, because we're not in case 1).
 *
 * Case 3) is the same as case 2) with the exception that `voff` is just 0.
 */

static void ramfs_unmap_past_eof_mappings(struct ramfs_inode *i, offt len)
{
    const u64 rlen = pow2_round_up_at64((u64)len, PAGE_SIZE);
    struct user_mapping *um;
    ulong va;

    ASSERT(!is_preemption_enabled());

    list_for_each_ro(um, &i->mappings_list, inode_node) {

        preempt_lock_acquire(&um->mi->aspace_lock);

        if (um->off + um->len > rlen) {

            const ulong voff = rlen >= um->off ? (ulong)(rlen - um->off) : 0;
            const ulong vend = um->vaddr + um->len;

            for (va = um->vaddr + voff; va < vend; va += PAGE_SIZE) {
                unmap_page_permissive(um->mi->pdir, (void *)va, false);
                invalidate_page(va);
            }
        }

        preempt_lock_release(&um->mi->aspace_lock);
    }
}

static int ramfs_inode_truncate(struct ramfs_inode *i, offt len)
{
    struct ramfs_block *b;

    ASSERT(rwlock_wp_holding_exlock(&i->rwlock));

    if (len < 0 || len >= i->fsize)
        return -EINVAL;

    if (i->type == VFS_DIR)
        return -EISDIR;

    /*
     * Truncate syscalls cannot get here unless the inode is a file or a
     * directory. In case of a symlink, we'll get here the corresponding file.
     * In case of special files instead, the VFS layer should have already
     * redirected the truncate call to a different layer.
     */
    ASSERT(i->type == VFS_FILE);

    /*
     * The new end first: from now on, the fault handler of a mapping finds
     * nothing past it, neither the pages unmapped here nor the blocks that go
     * below. See the top of blocks.c.h for why each change of the tree is made
     * with blocks_lock.
     */
    preempt_lock_acquire(&i->blocks_lock);
    {
        i->fsize = len;
        ramfs_unmap_past_eof_mappings(i, len);
    }
    preempt_lock_release(&i->blocks_lock);

    while (true) {

        preempt_lock_acquire(&i->blocks_lock);
        {
            b = bintree_get_last_obj(i->blocks_tree_root,
                                     struct ramfs_block,
                                     node);

            if (b && b->offset >= len) {
                bintree_remove(&i->blocks_tree_root,
                               b,
                               ramfs_insert_remove_block_cmp,
                               struct ramfs_block,
                               node);

                i->blocks_count--;
            }
        }
        preempt_lock_release(&i->blocks_lock);

        if (!b || b->offset < len)
            break;

        ramfs_destroy_block(b);
    }

    /*
     * The last block left might hold the new end of the file: zero its bytes
     * past it, as reads see zeros there when the file grows again.
     */
    if (b && len - b->offset < (offt)PAGE_SIZE) {
        const size_t off = (size_t)(len - b->offset);
        bzero(b->vaddr + off, PAGE_SIZE - off);
    }

    return 0;
}

static int
ramfs_inode_truncate_safe(struct ramfs_inode *i, offt len, bool no_perm_check)
{
    int rc;
    rwlock_wp_exlock(&i->rwlock);
    {
        if ((i->mode & 0200) == 0200 || no_perm_check) { /* write permission */

            if (len < i->fsize)
                rc = ramfs_inode_truncate(i, len);
            else if (len > i->fsize)
                rc = ramfs_inode_extend(i, len);
            else
                rc = 0; /* len == i->fsize */

            if (!rc)
                ramfs_set_modified(i); /* also with the same length */

        } else {
            rc = -EACCES;
        }
    }
    rwlock_wp_exunlock(&i->rwlock);
    return rc;
}

static int ramfs_truncate(struct mnt_fs *fs, vfs_inode_ptr_t i, offt len)
{
    return ramfs_inode_truncate_safe(i, len, false);
}

/*
 * Does a transfer of the bytes left in `c` at `pos` end past the greatest
 * position that a file can have? If so, it fails before it moves any of them.
 */
static bool
ramfs_ends_past_max_pos(struct io_cursor *c, offt pos)
{
    return c->left > (u64)(OFFT_MAX - pos);
}

static ssize_t
ramfs_read_nolock(struct ramfs_handle *rh, struct io_cursor *c, offt *pos)
{
    struct ramfs_inode *inode = rh->inode;
    offt tot_read = 0;

    if (inode->type == VFS_DIR)
        return -EISDIR;

    ASSERT(inode->type == VFS_FILE);

    if (ramfs_ends_past_max_pos(c, *pos))
        return -EINVAL;

    while (c->left > 0 && *pos < inode->fsize) {

        struct ramfs_block *block;
        const offt page_off = *pos & (offt)OFFSET_IN_PAGE_MASK;
        const offt page     = *pos - page_off;
        const offt page_rem = (offt)PAGE_SIZE - page_off;
        const offt file_rem = inode->fsize - *pos;
        const size_t to_read = (size_t)MIN3(page_rem, (offt)c->left, file_rem);
        size_t n;

        /* The block stays there after this: see the top of blocks.c.h */
        preempt_lock_acquire(&inode->blocks_lock);
        {
            block = ramfs_find_block(inode, page);
        }
        preempt_lock_release(&inode->blocks_lock);

        if (block)
            n = io_copy_to(c, block->vaddr + page_off, to_read);
        else
            n = io_write_zero(c, to_read);   /* reading a hole */

        tot_read += (offt)n;
        *pos += (offt)n;

        if (n < to_read)
            break;   /* the caller's memory took fewer bytes: stop here */
    }

    return (ssize_t) tot_read;
}

static ssize_t ramfs_read(fs_handle h, struct io_cursor *c, offt *pos)
{
    struct ramfs_handle *rh = h;
    ssize_t ret;

    ramfs_file_shlock(h);
    {
        ret = ramfs_read_nolock(rh, c, pos);
    }
    ramfs_file_shunlock(h);
    return ret;
}

/*
 * The copy from the caller stopped short in `b`, after `n` of the `to_write`
 * bytes due at `page_off`. That happens only when a page of the caller's
 * memory went away during the write (another process truncated the file that
 * the caller's buffer maps): the copy stops at the first access to that page,
 * though some of its bytes may have reached the block before the fault. The
 * file has to hold exactly the bytes reported as written: a block allocated
 * for this write that got none of them is removed, and the rest of the piece
 * is cleared where it was a hole or past the end of the file. Bytes that the
 * piece overwrote inside the file cannot be restored.
 */
static void
ramfs_write_stopped_short(struct ramfs_inode *inode,
                          struct ramfs_block *b,
                          bool new_block,
                          offt page_off,
                          size_t n,
                          size_t to_write)
{
    const offt end = page_off + (offt)to_write;
    offt from = page_off + (offt)n;

    if (new_block && !n) {
        ramfs_remove_block(inode, b);
        return;
    }

    if (!new_block)
        from = MAX(from, inode->fsize - b->offset);

    if (from < end)
        bzero(b->vaddr + from, (size_t)(end - from));
}

static ssize_t
ramfs_write_nolock(struct ramfs_handle *rh, struct io_cursor *c, offt *pos)
{
    struct ramfs_inode *inode = rh->inode;
    offt tot_written = 0;
    bool no_space = false;

    /* We can be sure it's a file because dirs cannot be open for writing */
    ASSERT(inode->type == VFS_FILE);

    if (ramfs_ends_past_max_pos(c, *pos))
        return -EINVAL;

    if (vfs_get_fl_flags(rh) & O_APPEND) {

        if (ramfs_ends_past_max_pos(c, inode->fsize))
            return -EFBIG;

        *pos = inode->fsize;
    }

    /* As on Linux: a write of nothing changes no time, one that fails does */
    if (c->left > 0)
        ramfs_set_modified(inode);

    while (c->left > 0) {

        struct ramfs_block *block;
        bool new_block = false;
        const offt page_off = *pos & (offt)OFFSET_IN_PAGE_MASK;
        const offt page     = *pos - page_off;
        const offt page_rem = (offt)PAGE_SIZE - page_off;
        const size_t to_write = (size_t)MIN(page_rem, (offt)c->left);
        size_t n;

        /*
         * Find the block, or add it, in one step for the fault handler: a
         * block it adds meanwhile is found here (see the top of blocks.c.h).
         */
        preempt_lock_acquire(&inode->blocks_lock);
        {
            block = ramfs_find_block(inode, page);

            if (!block && (block = ramfs_new_block(page))) {
                ramfs_append_new_block(inode, block);
                new_block = true;
            }
        }
        preempt_lock_release(&inode->blocks_lock);

        if (!block) {
            no_space = true;
            break;
        }

        n = io_copy_from(c, block->vaddr + page_off, to_write);
        tot_written += (offt)n;
        *pos += (offt)n;

        if (*pos > inode->fsize)
            ramfs_inode_extend(inode, *pos);

        if (n < to_write) {

            ramfs_write_stopped_short(inode,
                                      block,
                                      new_block,
                                      page_off,
                                      n,
                                      to_write);
            break;
        }
    }

    if (no_space && !tot_written)
        return -ENOSPC;

    return (ssize_t)tot_written;
}

static ssize_t ramfs_write(fs_handle h, struct io_cursor *c, offt *pos)
{
    struct ramfs_handle *rh = h;
    ssize_t ret;

    ramfs_file_exlock(h);
    {
        ret = ramfs_write_nolock(rh, c, pos);
    }
    ramfs_file_exunlock(h);
    return ret;
}
