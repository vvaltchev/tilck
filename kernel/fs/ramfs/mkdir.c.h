/* SPDX-License-Identifier: BSD-2-Clause */

#include "ramfs_int.h"

/* Destroys a directory with nothing but the two entries it was created with */
static void
ramfs_destroy_empty_dir(struct ramfs_data *d, struct ramfs_inode *i)
{
    ASSERT(i->num_entries == 2);

    ASSERT(i->entries_tree_root != NULL);
    ramfs_dir_remove_entry(i, i->entries_tree_root);   // drop .

    ASSERT(i->entries_tree_root != NULL);
    ramfs_dir_remove_entry(i, i->entries_tree_root);   // drop ..

    ASSERT(i->num_entries == 0);
    ASSERT(i->entries_tree_root == NULL);
    ramfs_destroy_inode(d, i);
}

static int ramfs_mkdir(struct vfs_path *p, mode_t mode)
{
    struct ramfs_path *rp = (struct ramfs_path *) &p->fs_path;
    struct ramfs_data *d = p->fs->device_data;
    struct ramfs_inode *new_dir;
    int rc;

    if (rp->inode)
        return -EEXIST;

    if ((rp->dir_inode->mode & 0300) != 0300) /* write + execute */
        return -EACCES;

    if (!(new_dir = ramfs_create_inode_dir(d, mode, rp->dir_inode)))
        return -ENOSPC;

    if ((rc = ramfs_dir_add_entry_at(p, new_dir)))
        ramfs_destroy_empty_dir(d, new_dir);

    return rc;
}

static int ramfs_rmdir(struct vfs_path *p)
{
    struct ramfs_path *rp = (struct ramfs_path *) &p->fs_path;
    struct ramfs_data *d = p->fs->device_data;
    struct ramfs_inode *i = rp->inode;

    ASSERT(rwlock_wp_holding_exlock(&d->rwlock));

    if (rp->type != VFS_DIR)
        return -ENOTDIR;

    if ((rp->dir_inode->mode & 0200) != 0200) /* write permission */
        return -EACCES;

    if (!rp->dir_entry)
        return -EINVAL; /* root dir case */

    if (p->last_comp[0] == '.' && !p->last_comp[1])
        return -EINVAL; /* trying to delete /a/b/c/. */

    if (i->num_entries > 2)
        return -ENOTEMPTY; /* empty dirs have two entries: '.' and '..' */

    if (get_ref_count(i) > 0) {

        /*
         * For the moment, we won't support deleting a directory opened
         * somewhere as this is allowed by POSIX. Linux typically allowed that,
         * both for files and for directories. On Tilck let's try to keep that
         * allowed only for files. TODO: consider supporting removal of
         * in-use directories.
         */
        return -EBUSY;
    }

    /* Remove the dir entry */
    ramfs_dir_remove_entry(rp->dir_inode, rp->dir_entry);

    /* Destroy the inode, with its "." and ".." */
    ramfs_destroy_empty_dir(d, i);
    return 0;
}
