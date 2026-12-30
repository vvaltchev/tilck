/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <tilck/common/basic_defs.h>
#include <tilck/common/string_util.h>
#include <tilck/kernel/kmalloc.h>
#include "sysfs_int.h"

static struct sysfs_inode *
sysfs_new_inode(struct sysfs_data *d)
{
    struct sysfs_inode *i = kzalloc_obj(struct sysfs_inode);

    if (!i)
        return NULL;

    i->ino = d->next_inode++;
    i->mtime.tv_sec = d->wrt_time;
    return i;
}

static void
sysfs_destroy_inode(struct sysfs_data *d, struct sysfs_inode *i)
{
    struct sysfs_entry *pos, *temp;

    ASSERT(get_ref_count(i) == 0);

    if (i->type == VFS_SYMLINK)
        kfree2(i->symlink.path, i->symlink.path_len + 1);

    if (i->type == VFS_DIR) {

        /* Just "." and "..", at most: see sysfs_create_inode_dir() */
        ASSERT(i->dir.num_entries <= 2);

        list_for_each(pos, temp, &i->dir.entries_list, lnode)
            sysfs_dir_remove_entry(i, pos);
    }

    kfree_obj(i, struct sysfs_inode);
}

static struct sysfs_inode *
sysfs_create_inode_dir(struct sysfs_data *d,
                       struct sysfs_inode *parent)
{
    struct sysfs_inode *i = sysfs_new_inode(d);

    if (!i)
        return NULL;

    i->type = VFS_DIR;
    i->perms = 0555;
    list_init(&i->dir.entries_list);

    if (!parent)
        parent = i;    /* root case */

    if (sysfs_dir_add_entry(i, ".", i, NULL) < 0       ||
        sysfs_dir_add_entry(i, "..", parent, NULL) < 0)
    {
        sysfs_destroy_inode(d, i);
        return NULL;
    }

    return i;
}

/* The permission bits that the file of a property has, until a chmod() */
static mode_t
sysfs_get_prop_perms(const struct sysobj_prop_type *pt)
{
    const mode_t to_read = pt && pt->load ? 0400 : 0;
    const mode_t to_write = pt && pt->store ? 0200 : 0;

    return to_read | to_write;
}

static struct sysfs_inode *
sysfs_create_inode_file(struct sysfs_data *d,
                        struct sysfs_inode *parent,
                        int prop_idx)
{
    ASSERT(parent->type == VFS_DIR);

    struct sysfs_inode *i = sysfs_new_inode(d);
    struct sysobj *obj = parent->dir.obj;
    void **prop_data_arr = obj->prop_data;

    if (!i)
        return NULL;

    i->type = VFS_FILE;
    i->file.obj = obj;

    if (obj->type) {
        i->file.prop = obj->type->properties[prop_idx];
        i->file.prop_data = prop_data_arr[prop_idx];
        i->perms = sysfs_get_prop_perms(i->file.prop->type);
    }

    return i;
}

static struct sysfs_inode *
sysfs_create_inode_symlink(struct sysfs_data *d,
                           struct sysfs_inode *parent,
                           const char *target)
{
    struct sysfs_inode *i = sysfs_new_inode(d);
    char *path;
    size_t pl;

    if (!i)
        return NULL;

    pl = strlen(target);

    if (!(path = kmalloc(pl + 1))) {
        sysfs_destroy_inode(d, i);
        return NULL;
    }

    memcpy(path, target, pl + 1);
    i->type = VFS_SYMLINK;
    i->perms = 0777;
    i->symlink.path_len = (u32)pl;
    i->symlink.path = path;
    return i;
}
