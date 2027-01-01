/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/kernel/fs/vfs_base.h>
#include <tilck/kernel/sys_types.h>
#include <tilck/kernel/list.h>

typedef int (*func_create_per_handle_extra)(int minor, void *extra);
typedef void (*func_destroy_per_handle_extra)(int minor, void *extra);
typedef void (*func_on_open)(int minor, int fl);

#define DEVFS_EXTRA_SIZE            (7 * sizeof(void *))

struct devfs_file_info {

    const struct file_ops *fops;
    u16 spec_flags;

    func_create_per_handle_extra create_extra;
    func_destroy_per_handle_extra destroy_extra;
    func_on_open on_open;         /* a process has opened the file */
};

/* What chmod() and utimes() change, in a file and in the directory */
struct devfs_attrs {

    mode_t perms;                 /* the permission bits */
    struct k_timespec64 mtime;
};

struct devfs_file {

    enum vfs_entry_type type;     /* Must be FIRST, because of devfs_dir */
    struct devfs_attrs attrs;

    struct list_node dir_node;
    struct devfs_file_info nfo;

    u16 dev_major;
    u16 dev_minor;
    const char *name;
    tilck_ino_t inode;
};

struct devfs_handle {

    /* struct fs_handle_base */
    FS_HANDLE_BASE_FIELDS

    /* devfs-specific fields */
    enum vfs_entry_type type;

    union {

        struct devfs_file *dpos;             /* valid only if type == VFS_DIR */

        struct {
            struct devfs_file *file;         /* valid only if type != VFS_DIR */
            char extra[DEVFS_EXTRA_SIZE] ALIGNED_AT(sizeof(void *));
        };
    };

};

STATIC_ASSERT(sizeof(struct devfs_handle) <= MAX_FS_HANDLE_SIZE);

typedef int
(*func_create_device_file)(int minor,
                           enum vfs_entry_type *type,
                           struct devfs_file_info *nfo);

struct driver_info {

    u16 major;
    const char *name;
    func_create_device_file create_dev_file;
};


struct mnt_fs *create_devfs(void);
void init_devfs(void);
int register_driver(struct driver_info *info, int major);

int create_dev_file(const char *filename, u16 major, u16 minor, void **devfile);
struct mnt_fs *get_devfs(void);
struct driver_info *get_driver_info(u16 major);

/*
 * Special interface for in-kernel use of devfs handles
 *
 * `devfile` is what create_dev_file() has given. A device file is never removed
 * once it's registered: so, that pointer is good forever, and there is no lock
 * nor reference to take for it. The new handle is of the caller: nobody else
 * can reach it, and it exists until devfs_kernel_destory_handle(). All of this
 * is true in a panic too, where the handle comes from a small static array.
 */
int devfs_kernel_create_handle_for(void *devfile, fs_handle *out);
void devfs_kernel_destory_handle(fs_handle h);
