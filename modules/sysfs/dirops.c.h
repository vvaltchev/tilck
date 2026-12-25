/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <tilck/kernel/errno.h>
#include "sysfs_int.h"

static ssize_t
sysfs_dir_read(fs_handle h, struct io_cursor *c, offt *pos)
{
    return -EISDIR;
}

static ssize_t
sysfs_dir_write(fs_handle h, struct io_cursor *c, offt *pos)
{
    return -EISDIR;
}

static int
sysfs_dir_ioctl(fs_handle h, ulong request, void *arg)
{
    return -EINVAL;
}

static offt
sysfs_dir_seek(fs_handle h, offt off, int whence)
{
    const offt new_pos = vfs_get_new_dir_pos(h, off, whence);
    struct sysfs_handle *sh = h;
    struct sysfs_entry *pos;
    offt n = 0;

    if (new_pos < 0)
        return new_pos;

    list_for_each_ro(pos, &sh->inode->dir.entries_list, lnode) {

        if (n == new_pos)
            break;

        n++;
    }

    sh->dir.dpos = pos; /* the end of the list, if there is no such entry */
    sh->dir_pos = new_pos;
    return new_pos;
}

static const struct file_ops static_ops_dir_sysfs =
{
    .read = sysfs_dir_read,
    .write = sysfs_dir_write,
    .seek = sysfs_dir_seek,
    .ioctl = sysfs_dir_ioctl,
    .mmap = NULL,
    .munmap = NULL,
};

static int
sysfs_open_dir(struct mnt_fs *fs, struct sysfs_inode *pos, fs_handle *out)
{
    struct sysfs_handle *h;

    if (!(h = vfs_create_new_handle(fs, &static_ops_dir_sysfs)))
        return -ENOMEM;

    h->type = VFS_DIR;
    h->dir.dpos = list_first_obj(&pos->dir.entries_list,
                                 struct sysfs_entry,
                                 lnode);
    h->inode = pos;
    retain_obj(pos);

    *out = h;
    return 0;
}
