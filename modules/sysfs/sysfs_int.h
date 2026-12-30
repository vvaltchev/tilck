/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <tilck/kernel/fs/vfs.h>
#include <tilck/kernel/bintree.h>
#include <tilck/kernel/rwlock.h>
#include <tilck/kernel/sync.h>

#include <tilck/mods/sysfs.h>
#include <tilck/mods/sysfs_utils.h>

struct sysfs_inode;

#define SYSFS_ENTRY_SIZE                       128
#define SYSFS_ENTRY_MAX_LEN (                                         \
    SYSFS_ENTRY_SIZE                                                  \
    - sizeof(struct bintree_node)                                     \
    - sizeof(struct list_node)                                        \
    - sizeof(struct sysfs_inode *)                                    \
    - sizeof(u8)                                                      \
)

struct sysfs_entry {
    struct bintree_node node;
    struct list_node lnode;
    struct sysfs_inode *inode;
    u8 name_len;                     /* NOTE: includes the final \0 */
    char name[SYSFS_ENTRY_MAX_LEN];
};

STATIC_ASSERT(sizeof(struct sysfs_entry) == SYSFS_ENTRY_SIZE);

struct sysfs_inode {

    REF_COUNTED_OBJECT;

    enum vfs_entry_type type;
    u32 ino;                         /* see `next_inode` in sysfs_data */

    /* What chmod() and utimes() change */
    mode_t perms;                    /* the permission bits */
    struct k_timespec64 mtime;

    union {

        struct {

            struct sysobj *obj;
            struct sysobj_prop *prop;
            void *prop_data;

        } file;

        struct {

            offt num_entries;
            struct sysfs_entry *entries_tree_root;
            struct list entries_list;

        } dir;

        struct {

            u32 path_len;
            char *path;

        } symlink;
    };
};

/*
 * The blocks of kmalloc() have the size of a power of two: past 64 bytes, each
 * inode would take 128. There are many of them, as each property has one, and
 * they stay there forever.
 */
STATIC_ASSERT(sizeof(struct sysfs_inode) <= 64);

struct sysfs_data {

    struct sysfs_inode *root;
    struct sysobj *root_obj;         /* NULL until it's registered */

    struct rwlock_wp rwlock;
    u32 next_inode;                  /* counts the inodes ever created */
    time_t wrt_time;

    /*
     * Protects the buffers of the open SYSFS_BUF_BUFFERED files, that are in
     * their handles, and the list of the ones with something to store. sync()
     * gets there from the list, with no descriptor. The files of the other
     * kinds never take it.
     *
     * It comes after `rwlock`, which open() holds while it loads a buffer, and
     * after the lock of a handle, that read() and write() hold. Nothing here is
     * locked after it. The functions that register an object take no lock: that
     * happens at boot, and no object is ever removed.
     *
     * The property's load() and store() run with it held, and so does the copy
     * from and to the caller. That cannot get back here: a fault during a copy
     * never enters a file system. See io_cursor_prepare().
     */
    struct kmutex buf_lock;
    struct list dirty_handles;
};

struct sysfs_handle {

    /* struct fs_handle_base */
    FS_HANDLE_BASE_FIELDS

    enum vfs_entry_type type;
    struct sysfs_inode *inode;

    union {

        struct {

            offt data_max_len;

            /* SYSFS_BUF_BUFFERED: see `buf_lock` in struct sysfs_data */
            char *data;
            offt data_len;
            struct list_node dirty_node;

            /* SYSFS_BUF_ONESHOT: see sysfs_read_oneshot() */
            atomic_int_t text_len;

        } file;

        struct {

            struct sysfs_entry *dpos;

        } dir;
    };
};

STATIC_ASSERT(sizeof(struct sysfs_handle) <= MAX_FS_HANDLE_SIZE);

CREATE_FS_PATH_STRUCT(sysfs_path, struct sysfs_inode *, struct sysfs_entry *);

static int
sysfs_dir_add_entry(struct sysfs_inode *idir,
                    const char *iname,
                    struct sysfs_inode *ie,
                    struct sysfs_entry **entry_ref);

static void
sysfs_dir_remove_entry(struct sysfs_inode *idir, struct sysfs_entry *e);
