/* SPDX-License-Identifier: BSD-2-Clause */

#include "ramfs_int.h"

static const struct file_ops static_ops_ramfs =
{
    .read = ramfs_read,
    .write = ramfs_write,
    .seek = ramfs_seek,
    .ioctl = ramfs_ioctl,
    .mmap = ramfs_mmap,
    .munmap = ramfs_munmap,
    .unregister_mapping = ramfs_unregister_mapping,
    .handle_fault = ramfs_handle_fault,
};

static int
ramfs_open_int(struct mnt_fs *fs,
               struct ramfs_inode *inode,
               fs_handle *out,
               int fl)
{
    struct ramfs_handle *h;

    if (!(h = vfs_create_new_handle(fs, &static_ops_ramfs)))
        return -ENOMEM;

    h->inode = inode;
    h->spec_flags = VFS_SPFL_MMAP_SUPPORTED;
    retain_obj(inode);

    if (inode->type == VFS_DIR) {

        /*
         * If we're opening a directory, register its handle in inode's handles
         * list so that if unlink() is called on an entry E and there are open
         * handles to E's parent-dir where h->dpos == E, their dpos is moved
         * forward. This is a VERY CORNER CASE, but it *MUST BE* handled.
         */
        list_node_init(&h->node);
        list_add_tail(&inode->handles_list, &h->node);
        h->dpos =
            list_first_obj(&inode->entries_list, struct ramfs_entry, lnode);

    } else {

        if (fl & O_TRUNC) {

            DEBUG_ONLY_UNSAFE(int rc =)
                ramfs_inode_truncate_safe(inode, 0, false);

            ASSERT(rc == 0);
        }
    }

    *out = h;
    return 0;
}

static int ramfs_open_existing_checks(int fl, struct ramfs_inode *i)
{
    const mode_t to_read = fl & VFS_O_EXEC ? 0100 : 0400;

    /* Before the permissions: they are those of a file that is not wanted */
    if ((fl & O_CREAT) && (fl & O_EXCL))
        return -EEXIST;

    if (!(fl & O_WRONLY) && (i->mode & to_read) != to_read)
        return -EACCES;

    if ((fl & O_WRONLY) && (i->mode & 0200) != 0200)
        return -EACCES;

    if ((fl & O_RDWR) && (i->mode & 0600) != 0600)
        return -EACCES;

    if ((fl & O_DIRECTORY) && (i->type != VFS_DIR))
        return -ENOTDIR;

    /*
     * On some systems O_TRUNC | O_RDONLY has undefined behavior and on some
     * the file might actually be truncated. On Tilck, that is simply NOT
     * allowed.
     */
    if ((fl & O_TRUNC) && !(fl & (O_WRONLY | O_RDWR)))
        return -EINVAL;

    return 0;
}

static int
ramfs_open(struct vfs_path *p, fs_handle *out, int fl, mode_t mod)
{
    int rc;
    struct ramfs_path *rp = (struct ramfs_path *) &p->fs_path;
    struct ramfs_data *d = p->fs->device_data;
    struct ramfs_inode *i = rp->inode;
    struct ramfs_inode *idir = rp->dir_inode;
    struct locked_file *lf = NULL;

    if (!i) {

        if (!(fl & O_CREAT))
            return -ENOENT;

        if (!ramfs_can_change_dir(idir))
            return -EACCES;

        if (!(i = ramfs_create_inode_file(d, mod)))
            return -ENOSPC;

        rc = acquire_subsys_flock(p->fs, i, SUBSYS_VFS, &lf);

        if (rc) {
            ramfs_destroy_inode(d, i);
            return rc;
        }

        if ((rc = ramfs_dir_add_entry_at(p, i))) {
            release_subsys_flock(lf);
            ramfs_destroy_inode(d, i);
            return rc;
        }

    } else {

        if ((rc = ramfs_open_existing_checks(fl, i)))
            return rc;

        if (i->type == VFS_FILE && (fl & (O_WRONLY | O_RDWR))) {

            rc = acquire_subsys_flock(p->fs, i, SUBSYS_VFS, &lf);

            if (rc)
                return rc;
        }
    }

    rc = ramfs_open_int(p->fs, i, out, fl);

    if (LIKELY(!rc)) {

        /* Success: now set the `lf` field in the file handle */
        ((struct fs_handle_base *) *out)->lf = lf;

    } else {

        /* Open failed: we have to release the lock obj (if any) */

        if (lf)
            release_subsys_flock(lf);
    }

    return rc;
}
