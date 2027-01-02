/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/kernel/fs/flock.h>
#include <tilck/kernel/fs/vfs.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/bintree.h>

/*
 * The lock of a file, for a whole subsystem. It belongs to the open files that
 * the subsystem has: see the field `lf` of a handle.
 *
 * It finds the file by the address of its inode, and has no reference to it.
 * So, who has a reference to this object must have the inode in place too: an
 * open file does, as it releases first the lock and then the inode. The same is
 * true for who holds the lock of the file system, where a name leads to the
 * inode, as vfs_truncate().
 *
 * NOTE: with a reference to the inode here, the last release of this object
 * could have to destroy the inode. That takes the lock of the file system, and
 * some of the callers of release_subsys_flock() hold it.
 */
struct locked_file {

    REF_COUNTED_OBJECT;

    struct bintree_node node;
    enum subsystem owner;

    struct mnt_fs *fs;
    vfs_inode_ptr_t inode;
};

/*
 * Creates the lock object of a file that has none, owned by `subsys`.
 *
 * `pss_tree_lock` is held since the caller looked for the object: otherwise,
 * two tasks could both find none and create one each. It is held also from the
 * last release of an object to its removal from the tree: otherwise, a task
 * could find and retain an object that is about to be freed. Nothing in these
 * two steps sleeps: the real lock, if the FS has one, is never waited for.
 */
static int
create_subsys_flock(struct mnt_fs *fs,
                    vfs_inode_ptr_t i,
                    enum subsystem subsys,
                    struct locked_file **lock_ref)
{
    struct locked_file *lf;
    int rc;

    ASSERT(!is_preemption_enabled());

    /* There's no such lock object: let's try to grab the real lock */
    rc = vfs_exlock_noblock(fs, i);

    if (rc < 0 && UNLIKELY(rc != -ENOLCK)) {

        /*
         * Too bad: something else holds the lock.
         *
         * NOTE: this means we're accepting accepting the case where the call
         * failed with -ENOLCK, meaning that no per-file locking mechanism has
         * been implemented at fs-level. That's fine: it just means that the FS
         * cannot be a network FS, with its own locking logic beyond the current
         * machine. In this case, only the per-subsystem locking offered by this
         * code will be available.
         */
        return rc;
    }

    /* We've got it. Great! */
    lf = kzalloc_obj(struct locked_file);

    if (UNLIKELY(!lf)) {

        /* Oops, out of memory! */
        vfs_exunlock(fs, i);
        return -ENOMEM;
    }

    /* We're cool: setup the lock object and append it to the right list */
    lf->owner = subsys;
    lf->fs = fs;
    lf->inode = i;
    retain_obj(lf);
    retain_obj(lf->fs);

    DEBUG_ONLY_UNSAFE(bool success =)
        bintree_insert_ptr(&fs->pss_lock_root,
                           lf,
                           struct locked_file,
                           node,
                           inode);

    ASSERT(success);
    *lock_ref = lf;
    return 0;
}

int
acquire_subsys_flock(struct mnt_fs *fs,
                     vfs_inode_ptr_t i,
                     enum subsystem subsys,
                     struct locked_file **lock_ref)
{
    struct locked_file *lf;
    int rc = 0;

    preempt_lock_acquire(&fs->pss_tree_lock);
    {
        lf = bintree_find_ptr(fs->pss_lock_root,
                              i,
                              struct locked_file,
                              node,
                              inode);

        if (!lf) {

            rc = create_subsys_flock(fs, i, subsys, lock_ref);

        } else if (lf->owner == subsys) {

            *lock_ref = lf;     /* the subsystem already owns the exlock */
            retain_obj(lf);     /* retain the locked_file object */

        } else {

            rc = -ETXTBSY;      /* the lock is owned by another subsystem */
        }
    }
    preempt_lock_release(&fs->pss_tree_lock);
    return rc;
}

/* For who has the inode in place as well: see struct locked_file */
void
retain_subsys_flock(struct locked_file *lf)
{
    retain_obj(lf);
}

static void
destroy_subsys_flock(struct locked_file *lf)
{
    int rc;

    ASSERT(!is_preemption_enabled());

    /*
     * We have to destroy the lock object, but first we have to release the
     * actual per-file lock.
     */
    rc = vfs_exunlock(lf->fs, lf->inode);

    if (rc < 0 && UNLIKELY(rc != -ENOLCK)) {

        /*
         * Weird: something went wrong while trying to release the lock.
         * This MUST never happen, if the `lf` is a valid object, returned by
         * acquire_subsys_flock(), after acquiring the per-lock.
         * If we got here, there's a bug in filesystem's exlock/exunlock impl.
         *
         * NOTE: we're accepting accepting the case where the call failed with
         * -ENOLCK. See the comments in create_subsys_flock().
         */

        panic("Failed to release per-file lock with: %d", rc);
    }

    /* Now, remove the lock object from the list */
    bintree_remove_ptr(&lf->fs->pss_lock_root,
                       lf,
                       struct locked_file,
                       node,
                       inode);

    /* Release `lf->fs` and destroy the `lf` object itself */
    release_obj(lf->fs);
    kfree_obj(lf, struct locked_file);
}

void
release_subsys_flock(struct locked_file *lf)
{
    struct mnt_fs *const fs = lf->fs; /* `lf` might be freed below */

    /* A single step with the destruction: see create_subsys_flock() */
    preempt_lock_acquire(&fs->pss_tree_lock);
    {
        if (!release_obj(lf))
            destroy_subsys_flock(lf);
    }
    preempt_lock_release(&fs->pss_tree_lock);
}

int
acquire_subsys_flock_h(fs_handle h,
                       enum subsystem subsys,
                       struct locked_file **lock_ref)
{
    struct fs_handle_base *hb = h;
    struct mnt_fs *fs = hb->fs;
    vfs_inode_ptr_t i = fs->fsops->get_inode(hb);

    if (!i)
        return -EBADF;

    return acquire_subsys_flock(fs, i, subsys, lock_ref);
}
