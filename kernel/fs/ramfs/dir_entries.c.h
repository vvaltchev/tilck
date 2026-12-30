/* SPDX-License-Identifier: BSD-2-Clause */

#include "ramfs_int.h"

static long ramfs_insert_remove_entry_cmp(const void *a, const void *b)
{
    const struct ramfs_entry *e1 = a;
    const struct ramfs_entry *e2 = b;
    return strcmp(e1->name, e2->name);
}

static long ramfs_find_entry_cmp(const void *obj, const void *valptr)
{
    const struct ramfs_entry *e = obj;
    const char *searched_str = valptr;
    return strcmp(e->name, searched_str);
}

/*
 * Tells whether the permissions of a directory allow its entries to change: by
 * adding, removing or replacing one. That takes the search permission too, but
 * the path walk has checked it already: see ramfs_can_search().
 */
static bool
ramfs_can_change_dir(const struct ramfs_inode *idir)
{
    ASSERT(idir->type == VFS_DIR);
    return !!(idir->mode & 0200);
}

/*
 * An entry of `idir` was added or removed. Who does that has the exlock of the
 * file system, but fstat() reads the times with just the lock of the inode.
 */
static void
ramfs_dir_set_modified(struct ramfs_inode *idir)
{
    rwlock_wp_exlock(&idir->rwlock);
    {
        ramfs_set_modified(idir);
    }
    rwlock_wp_exunlock(&idir->rwlock);
}

static int
ramfs_dir_add_entry(struct ramfs_inode *idir,
                    const char *iname,
                    size_t iname_len,
                    struct ramfs_inode *ie)
{
    struct ramfs_entry *e;
    size_t enl = iname_len + 1;

    ASSERT(idir->type == VFS_DIR);

    if (enl == 1)
        return -ENOENT;

    if (enl > sizeof(e->name))
        return -ENAMETOOLONG;

    if (!(e = kalloc_obj(struct ramfs_entry)))
        return -ENOSPC;

    bintree_node_init(&e->node);
    list_node_init(&e->lnode);

    e->inode = ie;
    memcpy(e->name, iname, iname_len);
    e->name[iname_len] = 0;
    e->name_len = (u8) enl;

    DEBUG_ONLY_UNSAFE(bool success =)
        bintree_insert(&idir->entries_tree_root,
                       e,
                       ramfs_insert_remove_entry_cmp,
                       struct ramfs_entry,
                       node);

    /* The name is free: the VFS looked it up, and still holds the exlock */
    ASSERT(success);
    list_add_tail(&idir->entries_list, &e->lnode);

    ie->nlink++;
    idir->num_entries++;
    ramfs_dir_set_modified(idir);
    return 0;
}

/* Adds an entry for `ie` named after the path `p`, in the directory of `p` */
static int
ramfs_dir_add_entry_at(struct vfs_path *p, struct ramfs_inode *ie)
{
    struct ramfs_inode *idir = p->fs_path.dir_inode;
    return ramfs_dir_add_entry(idir, p->last_comp, vfs_last_comp_len(p), ie);
}

static void
ramfs_dir_remove_entry(struct ramfs_inode *idir, struct ramfs_entry *e)
{
    struct ramfs_handle *pos;
    struct ramfs_inode *ie = e->inode;

    ASSERT(idir->type == VFS_DIR);

    /*
     * Before removing this entry, we have to check if, among the handles opened
     * for `idir`, there are any having dpos == e. For each one of them, we have
     * to move `dpos` forward, before removing the entry `e`.
     */

    list_for_each_ro(pos, &idir->handles_list, node) {

        if (pos->dpos == e)
            pos->dpos = list_next_obj(pos->dpos, lnode);
    }

    bintree_remove(&idir->entries_tree_root,
                   e,
                   ramfs_insert_remove_entry_cmp,
                   struct ramfs_entry,
                   node);

    list_remove(&e->lnode);

    ASSERT(ie->nlink > 0);
    ie->nlink--;
    idir->num_entries--;
    kfree_obj(e, struct ramfs_entry);
    ramfs_dir_set_modified(idir);
}

static struct ramfs_entry *
ramfs_dir_get_entry_by_name(struct ramfs_inode *idir,
                            const char *name,
                            ssize_t len)
{
    const size_t name_len = (size_t) len;
    char buf[RAMFS_ENTRY_MAX_LEN];

    /* No entry has a name that, with its final \0, does not fit `buf` */
    if (name_len >= sizeof(buf))
        return NULL;

    memcpy(buf, name, name_len);
    buf[name_len] = 0;

    return bintree_find(idir->entries_tree_root,
                        buf,
                        ramfs_find_entry_cmp,
                        struct ramfs_entry,
                        node);
}
