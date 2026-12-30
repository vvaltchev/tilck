/* SPDX-License-Identifier: BSD-2-Clause */

#include "ramfs_int.h"
#include "getdents.c.h"
#include "locking.c.h"
#include "dir_entries.c.h"
#include "inodes.c.h"
#include "stat.c.h"
#include "blocks.c.h"
#include "mmap.c.h"
#include "rw_ops.c.h"
#include "open.c.h"
#include "mkdir.c.h"

static int ramfs_unlink(struct vfs_path *p)
{
    struct ramfs_path *rp = (struct ramfs_path *) &p->fs_path;
    struct ramfs_data *d = p->fs->device_data;
    struct ramfs_inode *i = rp->inode;
    struct ramfs_inode *idir = rp->dir_inode;

    ASSERT(rwlock_wp_holding_exlock(&d->rwlock));

    if (!ramfs_can_change_dir(idir))
        return -EACCES;

    if (i->type == VFS_DIR)
        return -EISDIR;

    /*
     * The only case when `rp->e` is NULL is when path == "/", but we have just
     * checked the directory case. Therefore, `rp->e` must be valid.
     */
    ASSERT(rp->dir_entry != NULL);

    /* Remove the dir entry */
    ramfs_dir_remove_entry(idir, rp->dir_entry);

    /*
     * Truncate and delete the inode, if it's not used. Otherwise, the close of
     * its last handle does that: see ramfs_release_handle_inode().
     */
    if (!i->nlink && !get_ref_count(i)) {

        if (i->type == VFS_FILE) {
            DEBUG_ONLY_UNSAFE(int rc =)
                ramfs_inode_truncate_safe(i, 0, true /* no_perm_check */);

            ASSERT(rc == 0);
        }

        ramfs_destroy_inode(d, i);
    }

    return 0;
}

static void ramfs_on_release(fs_handle h)
{
    struct ramfs_handle *rh = h;
    struct ramfs_inode *i = rh->inode;

    if (i->type == VFS_DIR) {

        /*
         * Remove this handle from h->inode->handles_list. Who removes an entry
         * walks that list with this lock: see ramfs_dir_remove_entry().
         */
        ramfs_exlock(rh->fs);
        {
            list_remove(&rh->node);
        }
        ramfs_exunlock(rh->fs);
    }
}

/*
 * The inode goes away with the last thing that leads to it: its last name, in
 * ramfs_unlink(), or its last open file, here. The names change only with the
 * exlock of the file system. So, with the shared one, nobody can remove the
 * last name between the release of our reference and the look at the names.
 * Who does that comes either before, and leaves the inode to us because of our
 * reference, or after, and the inode is not ours to touch anymore.
 *
 * NOTE: who resolves a path retains the inodes in it too, but a file only with
 * that lock held, and because a name leads there: it never has to destroy it.
 */
static void ramfs_release_handle_inode(fs_handle h)
{
    struct ramfs_handle *rh = h;
    struct ramfs_inode *i = rh->inode;
    bool unreachable;

    ramfs_shlock(rh->fs);
    {
        unreachable = !release_obj(i) && !i->nlink;
    }
    ramfs_shunlock(rh->fs);

    if (unreachable) {

        /*
         * No handle and no dir entry refer to this inode: its last name has
         * been removed while the current task was keeping it open. Now, nobody
         * can get to it anymore. We have to destroy it, and we need no lock.
         */

        if (i->type == VFS_FILE)
            ramfs_inode_truncate_safe(i, 0, true);

        ramfs_destroy_inode(rh->fs->device_data, i);
    }
}

/*
 * This function is supposed to be called ONLY by ramfs_create() in its error
 * path, as a clean-up. It is *not* a proper way to destroy a whole ramfs
 * instance after unmounting it.
 */
static void ramfs_err_case_destroy(struct mnt_fs *fs)
{
    struct ramfs_data *d = fs->device_data;

    if (d) {

        if (d->root) {
            ramfs_destroy_inode(d, d->root);
        }

        rwlock_wp_destroy(&d->rwlock);
        kfree_obj(d, struct ramfs_data);
    }

    destory_fs_obj(fs);
}

static void
ramfs_get_entry(struct mnt_fs *fs,
                void *dir_inode,
                const char *name,
                ssize_t name_len,
                struct fs_path *fs_path)
{
    struct ramfs_entry *re;
    struct ramfs_data *d = fs->device_data;
    struct ramfs_inode *idir = dir_inode;

    if (!dir_inode) {

        *fs_path = (struct fs_path) {
            .inode = d->root,
            .dir_inode = d->root,
            .dir_entry = NULL,
            .type = VFS_DIR,
        };

        return;
    }

    re = ramfs_dir_get_entry_by_name(idir, name, name_len);

    *fs_path = (struct fs_path) {
        .inode      = re ? re->inode : NULL,
        .dir_inode  = idir,
        .dir_entry  = re,
        .type       = re ? re->inode->type : VFS_NONE,
    };
}

static bool ramfs_can_search(struct mnt_fs *fs, vfs_inode_ptr_t dir_inode)
{
    const struct ramfs_inode *const idir = dir_inode;

    ASSERT(idir->type == VFS_DIR);
    return !!(idir->mode & 0100);
}

static vfs_inode_ptr_t ramfs_getinode(fs_handle h)
{
    return ((struct ramfs_handle *)h)->inode;
}

static int ramfs_symlink(const char *target, struct vfs_path *lp)
{
    struct ramfs_inode *n;
    struct ramfs_data *d = lp->fs->device_data;
    int rc;

    if (!ramfs_can_change_dir(lp->fs_path.dir_inode))
        return -EACCES;

    if (!(n = ramfs_create_inode_symlink(d, target)))
        return -ENOSPC;

    if ((rc = ramfs_dir_add_entry_at(lp, n)))
        ramfs_destroy_inode(d, n);

    return rc;
}

/* NOTE: `buf` is guaranteed to have room for at least MAX_PATH chars */
static int ramfs_readlink(struct vfs_path *p, char *buf)
{
    struct ramfs_inode *i = p->fs_path.inode;

    if (i->type != VFS_SYMLINK)
        return -EINVAL;

    memcpy(buf, i->path, i->path_len); /* skip final \0 */
    return (int) i->path_len;
}

static int ramfs_retain_inode(struct mnt_fs *fs, vfs_inode_ptr_t inode)
{
    ASSERT(inode != NULL);

    if (!(fs->flags & VFS_FS_RW))
        return 1;

    return retain_obj((struct ramfs_inode *)inode);
}

static int ramfs_release_inode(struct mnt_fs *fs, vfs_inode_ptr_t inode)
{
    ASSERT(inode != NULL);

    if (!(fs->flags & VFS_FS_RW))
        return 1;

    return release_obj((struct ramfs_inode *)inode);
}

static int ramfs_chmod(struct mnt_fs *fs, vfs_inode_ptr_t inode, mode_t mode)
{
    int rc;
    struct ramfs_inode *i = inode;

    rwlock_wp_exlock(&i->rwlock);
    {
        const mode_t special_bits = mode & (mode_t)~0777;
        const mode_t curr_spec_bits = i->mode & (mode_t)~0777;

        if (!special_bits || special_bits == curr_spec_bits) {

            i->mode = curr_spec_bits | (mode & 0777);
            rc = 0;

        } else {

            /* Special bits (e.g. sticky bit etc.) are not supported by Tilck */
            rc = -EPERM;
        }
    }
    rwlock_wp_exunlock(&i->rwlock);
    return rc;
}

/*
 * Make the ".." entry of the directory `i` point to `new_parent`, moving the
 * link it counts from the old parent to the new one.
 */
static void
ramfs_dir_set_parent(struct ramfs_inode *i, struct ramfs_inode *new_parent)
{
    struct ramfs_entry *dotdot = ramfs_dir_get_entry_by_name(i, "..", 2);

    ASSERT(dotdot != NULL);

    dotdot->inode->nlink--;
    dotdot->inode = new_parent;
    new_parent->nlink++;
}

static int
ramfs_rename(struct mnt_fs *fs, struct vfs_path *voldp, struct vfs_path *vnewp)
{
    int rc;
    struct ramfs_path *oldp = (void *)&voldp->fs_path;
    struct ramfs_path *newp = (void *)&vnewp->fs_path;
    const bool new_parent = oldp->dir_inode != newp->dir_inode;

    DEBUG_ONLY_UNSAFE(struct ramfs_data *d = fs->device_data);

    ASSERT(rwlock_wp_holding_exlock(&d->rwlock));

    if (!ramfs_can_change_dir(oldp->dir_inode))
        return -EACCES;

    if (!ramfs_can_change_dir(newp->dir_inode))
        return -EACCES;

    if ((rc = vfs_rename_check_types(voldp, vnewp)))
        return rc;

    /* A directory that gets a new parent changes too: its ".." entry does */
    if (oldp->type == VFS_DIR && new_parent)
        if (!ramfs_can_change_dir(oldp->inode))
            return -EACCES;

    if (newp->inode != NULL) {

        if (newp->type == VFS_DIR) {

            if (newp->inode->num_entries > 2)
                return -ENOTEMPTY;

            if ((rc = ramfs_rmdir(vnewp)))
                return rc;

        } else {

            if ((rc = ramfs_unlink(vnewp)))
                return rc;
        }
    }

    rc = ramfs_dir_add_entry_at(vnewp, oldp->inode);

    if (rc) {

        /*
         * Note: the only way this last call could fail is OOM case because of a
         * race condition exactly between the rmdir/unlink operation and the
         * creation of the new entry. In that case, the rename syscall will fail
         * and the destination path (if existing) would be deleted. This is a
         * rare case of failing syscall having a side-effect. The eventual
         * problem could be fixed by disabling the preemption here or by
         * avoiding the destruction of the entry object and then resuing it.
         * Both of these solutions aren't very elegant and it seems like it's
         * not worth to implement either of them, at least at the moment; in the
         * future the trade-off might change.
         */
        return rc;
    }

    /* Finally, this operation cannot fail. */
    ramfs_dir_remove_entry(oldp->dir_inode, oldp->dir_entry);

    if (oldp->type == VFS_DIR && new_parent)
        ramfs_dir_set_parent(oldp->inode, newp->dir_inode);

    return 0;
}

static int
ramfs_link(struct mnt_fs *fs, struct vfs_path *voldp, struct vfs_path *vnewp)
{
    struct ramfs_path *oldp = (void *)&voldp->fs_path;
    struct ramfs_path *newp = (void *)&vnewp->fs_path;

    if (!ramfs_can_change_dir(newp->dir_inode))
        return -EACCES;

    /* Only a directory cannot have more names: a symlink can, as a file */
    if (oldp->type == VFS_DIR)
        return -EPERM;

    if (newp->inode != NULL)
        return -EEXIST;

    return ramfs_dir_add_entry_at(vnewp, oldp->inode);
}

/* The owner of a file can always set its times, whatever its mode is */
int ramfs_futimens(struct mnt_fs *fs,
                   vfs_inode_ptr_t inode,
                   const struct k_timespec64 times[2])
{
    struct ramfs_inode *i = inode;

    if (times[1].tv_nsec == UTIME_OMIT)
        return 0;

    rwlock_wp_exlock(&i->rwlock);
    {
        i->mtime = times[1];
    }
    rwlock_wp_exunlock(&i->rwlock);
    return 0;
}

static const struct fs_ops static_fsops_ramfs =
{
    .get_inode = ramfs_getinode,
    .can_search = ramfs_can_search,
    .open = ramfs_open,
    .on_release = ramfs_on_release,
    .release_handle_inode = ramfs_release_handle_inode,
    .getdents = ramfs_getdents,
    .unlink = ramfs_unlink,
    .mkdir = ramfs_mkdir,
    .rmdir = ramfs_rmdir,
    .truncate = ramfs_truncate,
    .stat = ramfs_stat,
    .symlink = ramfs_symlink,
    .readlink = ramfs_readlink,
    .chmod = ramfs_chmod,
    .get_entry = ramfs_get_entry,
    .rename = ramfs_rename,
    .link = ramfs_link,
    .futimens = ramfs_futimens,
    .retain_inode = ramfs_retain_inode,
    .release_inode = ramfs_release_inode,

    .fs_exlock = ramfs_exlock,
    .fs_exunlock = ramfs_exunlock,
    .fs_shlock = ramfs_shlock,
    .fs_shunlock = ramfs_shunlock,
};

struct mnt_fs *ramfs_create(void)
{
    struct mnt_fs *fs;
    struct ramfs_data *d;

    if (!(d = kzalloc_obj(struct ramfs_data)))
        return NULL;

    fs = create_fs_obj("ramfs", &static_fsops_ramfs, d, VFS_FS_RW);

    if (!fs) {
        kfree_obj(d, struct ramfs_data);
        return NULL;
    }

    rwlock_wp_init(&d->rwlock, false, LRANK_FS);
    d->next_inode_num = 1;
    d->root = ramfs_create_inode_dir(d, 0777, NULL);

    if (!d->root) {
        ramfs_err_case_destroy(fs);
        return NULL;
    }

    return fs;
}

