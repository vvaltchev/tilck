/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <tilck/common/basic_defs.h>
#include <tilck/common/fat32_base.h>

#include <tilck/kernel/sync.h>
#include <tilck/kernel/datetime.h>
#include <tilck/kernel/fs/vfs_base.h>

struct fat_fs_device_data {

    struct fat_volume vol;
    u32 cluster_size;
    bool mmap_support;

    /*
     * An entry for the root directory, made by the mount: any other directory
     * has one in its parent, but the root has none in the volume. As a file is
     * identified by the address of its entry, this makes the root different
     * from all the files. In particular, from the one in the first slot of the
     * root directory, when the volume does not have a label there. It is as the
     * ".." of a directory in the root, the only entry that leads to the root.
     */
    struct fat_entry root_entry;
};

struct fatfs_handle {

    /* struct fs_handle_base */
    FS_HANDLE_BASE_FIELDS

    /* fs-specific members */
    struct fat_entry *e;
    struct fat_chain chain;   /* the cluster of the last read, zeroed if none */
};

STATIC_ASSERT(sizeof(struct fatfs_handle) <= MAX_FS_HANDLE_SIZE);

int
fat_goto_cluster(struct fatfs_handle *h, struct fat_chain *chain, u32 idx);

struct mnt_fs *fat_mount_ramdisk(void *vaddr, size_t rd_size, u32 flags);
void fat_umount_ramdisk(struct mnt_fs *fs);

struct datetime
fat_datetime_to_regular_datetime(u16 date, u16 time, u8 hundredths);

/*
 * On FAT, there are no inodes and dir entries. Just dir entries.
 * Therefore, what is called `inode` in VFS will be a `entry` here.
 * The `dir_entry` instead will be unused.
 */

#define inode        entry
#define dir_inode    parent_entry
#define dir_entry    unused

CREATE_FS_PATH_STRUCT(fat_fs_path, struct fat_entry *, void *);

#undef inode
#undef dir_inode
#undef dir_entry
