/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>
#include <tilck/common/atomics.h>

#include <tilck/kernel/list.h>
#include <tilck/kernel/sync.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/hal_types.h>

/* Forward declarations */
struct user_mapping;
struct fs_ops;
struct locked_file;

/*
 * Opaque type for file handles.
 *
 * The only requirement for such handles is that they must have at their
 * beginning all the members of fs_handle_base. Therefore, a fs_handle MUST
 * always be castable to fs_handle_base *.
 */
typedef void *fs_handle;


/* Directory entry types */
enum vfs_entry_type {

    VFS_NONE       = 0,
    VFS_FILE       = 1,
    VFS_DIR        = 2,
    VFS_SYMLINK    = 3,
    VFS_CHAR_DEV   = 4,
    VFS_BLOCK_DEV  = 5,
    VFS_PIPE       = 6,
};


/*
 * VFS opaque inode pointer.
 *
 * It is the primary member the struct fs_path and it's used by functions like
 * (stat, fstat), (truncate, ftruncate) in order to have a common implementation
 * in the FS layer.
 */
typedef void *vfs_inode_ptr_t;

#define CREATE_FS_PATH_STRUCT(name, inode_type, fs_entry_type)        \
                                                                      \
    STATIC_ASSERT(sizeof(inode_type) == sizeof(vfs_inode_ptr_t));     \
    STATIC_ASSERT(sizeof(fs_entry_type) == sizeof(void *));           \
                                                                      \
    struct name {                                                     \
        inode_type inode;                                             \
        inode_type dir_inode;                                         \
        fs_entry_type dir_entry;                                      \
        enum vfs_entry_type type;                                     \
    }                                                                 \

CREATE_FS_PATH_STRUCT(fs_path, vfs_inode_ptr_t, void *);

struct vfs_path {

    struct mnt_fs *fs;
    struct fs_path fs_path;

    /* other fields */
    const char *last_comp;
};

#define VFS_FS_RW             (1 << 0)  /* struct mnt_fs mounted in RW mode */
#define VFS_FS_RQ_DE_SKIP     (1 << 1)  /* FS requires vfs dents skip */

/* This struct is Tilck's analogue of Linux's "superblock" */
struct mnt_fs {

    REF_COUNTED_OBJECT;

    struct preempt_lock pss_tree_lock; /* Guards the tree below: see flock.c */
    struct locked_file *pss_lock_root; /* Per SubSystem lock tree root */
    const char *fs_type_name;          /* Statically allocated: do NOT free() */
    u32 device_id;
    u32 flags;
    void *device_data;
    const struct fs_ops *fsops;
};


/*
 * Each fs_handle struct should contain at its beginning the fields of the
 * following base struct [a rough attempt to emulate inheritance in C].
 *
 * The handle is an open file, and it's there as long as somebody has a
 * reference to it: the slot of a descriptor, a mapping of the file, or a system
 * call that is using the handle. See vfs_retain_handle(), get_fs_handle() and
 * vfs_close().
 *
 * Any number of tasks can use one handle at the same time. Its fields, and the
 * ones that a file system adds, are of four kinds:
 *
 *  - The ones that never change after the open: most of them.
 *
 *  - The position, and what goes along with it, as FAT's cluster of the last
 *    read. They are for who holds `lock`, and the VFS takes that: read(),
 *    write(), lseek() and getdents() are whole. Without the lock, a call
 *    neither writes nor reads them: pread() and pwrite() have a position of
 *    their own.
 *
 *  - The ones that others change too, with no descriptor: they have a lock of
 *    their file system. In ramfs, unlink() moves forward the entry where a
 *    directory's handle is. In sysfs, sync() stores the buffers of the files.
 *
 *  - The ones that are a single word, where an operation has to look just once:
 *    `fl_flags`, that fcntl() changes, and `text_len` in sysfs.
 *
 * A file has a position if it has a seek function. The others are streams, as
 * pipes and ttys: a read() there can wait forever, so they never take `lock`.
 *
 * The order: `lock` first, then what the file system takes. Nobody takes it
 * with a lock of a file system held.
 */

#define FS_HANDLE_BASE_FIELDS                                         \
    REF_COUNTED_OBJECT;                                               \
    struct mnt_fs *fs;                                                \
    const struct file_ops *fops;                                      \
    int fl_flags;                                                     \
    u16 spec_flags;                                                   \
    struct locked_file *lf;                                           \
    struct kmutex lock;                                               \
    union {                                                           \
        offt h_fpos;               /* file offset  */                 \
        offt dir_pos;              /* dir position */                 \
    };

struct fs_handle_base {
    FS_HANDLE_BASE_FIELDS
};

#define MAX_FS_HANDLE_SIZE        (32 * sizeof(void *))  /* 128 or 256 bytes */

/* File handle's special flags (spec_flags) */
#define VFS_SPFL_MMAP_SUPPORTED                (1 << 1)
#define VFS_SPFL_NO_LF                         (1 << 2)

/*
 * The file is a plain region of memory, copied to or from the caller with no
 * lock held but the one of the handle: one call moves as much as the caller
 * asks, and IO_MAX_PER_CALL does not apply.
 */
#define VFS_SPFL_RAW_MEMORY                    (1 << 3)

/*
 * vfs_mmap()'s flags
 *
 * By default the mmap() function (called by vfs_mmap) is expected to both do
 * the actual memory-map and to register the user mapping in inode's
 * mappings_list (not all file-systems do that, e.g. ramfs does, fat doesn't).
 * For more about where the mappings_list play a role in ramfs, see the func
 * ramfs_unmap_past_eof_mappings().
 *
 * However, in certain contexts, like partial un-mapping we might want to just
 * register the new user-mapping, without actually doing it. That's where the
 * VFS_MM_DONT_MMAP flag play a role. At the same way, in other exceptional
 * situations we might not want the FS to register the mapping, but to do it
 * anyway.
 */
#define VFS_MM_DONT_MMAP            (1 << 0)
#define VFS_MM_DONT_REGISTER        (1 << 1)

int vfs_mmap(struct user_mapping *um, pdir_t *pdir, int flags);
int vfs_munmap(struct user_mapping *um, void *vaddr, size_t len);
bool vfs_handle_fault(struct user_mapping *um, void *va, bool p, bool rw);
void vfs_close(fs_handle h);
fs_handle get_fs_handle(int fd);
void put_fs_handle(fs_handle h);
void put_fs_handles(fs_handle *handles);
void check_no_held_handles(void *syscall_func);

/* Takes one more reference to an open file: vfs_close() gives it back */
static ALWAYS_INLINE void
vfs_retain_handle(fs_handle h)
{
    struct fs_handle_base *hb = (struct fs_handle_base *)h;
    retain_obj(hb);
}

static ALWAYS_INLINE bool
is_mmap_supported(fs_handle h)
{
    struct fs_handle_base *hb = (struct fs_handle_base *)h;
    return !!(hb->spec_flags & VFS_SPFL_MMAP_SUPPORTED);
}
