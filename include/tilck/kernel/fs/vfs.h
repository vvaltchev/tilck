/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

/*
 * Tilck's virtual file system
 *
 * As this project's goals are by far different from the Linux ones, this
 * layer is expected to different from Linux's.
 */

#include <tilck/common/basic_defs.h>
#include <tilck/common/string_util.h>

#include <tilck/kernel/fs/vfs_base.h>
#include <tilck/kernel/sys_types.h>
#include <tilck/kernel/hal_types.h>
#include <tilck/kernel/sync.h>

struct io_cursor;

struct vfs_dent64 {

    tilck_ino_t ino;
    enum vfs_entry_type type;
    u16 name_len;              /* NOTE: includes the final '\0': up to 256 */
    const char *name;
};

typedef int (*get_dents_func_cb) (struct vfs_dent64 *, void *);

/*
 * A flag that func_open can get, next to the O_* ones: the kernel opens the
 * file to execute it. That takes the permission to execute the file, and not
 * the one to read it, but the handle can read: no program must ever have it.
 * So, only vfs_open_exec() sets the flag, always with O_RDONLY, and vfs_open()
 * clears it, as its flags can come from a program.
 */
#define VFS_O_EXEC                                   (1 << 30)

/* fs ops */
typedef vfs_inode_ptr_t (*func_get_inode) (fs_handle);

typedef void    (*func_release)   (fs_handle);
typedef int     (*func_open)      (struct vfs_path *, fs_handle *, int, mode_t);
typedef int     (*func_getdents)  (fs_handle, get_dents_func_cb, void *);
typedef int     (*func_unlink)    (struct vfs_path *p);
typedef int     (*func_mkdir)     (struct vfs_path *p, mode_t);
typedef int     (*func_rmdir)     (struct vfs_path *p);
typedef int     (*func_symlink)   (const char *, struct vfs_path *);
typedef int     (*func_readlink)  (struct vfs_path *, char *);
typedef int     (*func_chmod)     (struct mnt_fs *, vfs_inode_ptr_t, mode_t);
typedef void    (*func_fslock_t)  (struct mnt_fs *);
typedef int     (*func_rr_inode)  (struct mnt_fs *, vfs_inode_ptr_t);
typedef bool    (*func_can_search)(struct mnt_fs *, vfs_inode_ptr_t);

/* If the tv_nsec of a time is UTIME_OMIT, that time does not change */
typedef int     (*func_futimens)  (struct mnt_fs *,
                                   vfs_inode_ptr_t,
                                   const struct k_timespec64 times[2]);

typedef int     (*func_2paths)    (struct mnt_fs *,
                                   struct vfs_path *,
                                   struct vfs_path *);

typedef         func_2paths       func_rename;
typedef         func_2paths       func_link;

typedef void    (*func_get_entry) (struct mnt_fs *fs,
                                   void *dir_inode,
                                   const char *name,
                                   ssize_t name_len,
                                   struct fs_path *fs_path);

/* mixed fs/file ops */
typedef int     (*func_stat)   (struct mnt_fs *,
                                vfs_inode_ptr_t,
                                struct k_stat64 *);

typedef int     (*func_trunc)  (struct mnt_fs *,
                                vfs_inode_ptr_t,
                                offt);

typedef int     (*func_exlock_noblk) (struct mnt_fs *, vfs_inode_ptr_t);

/* file ops */
typedef offt           (*func_seek)         (fs_handle, offt, int);
typedef int            (*func_ioctl)        (fs_handle, ulong, void *);

typedef int            (*func_mmap)         (struct user_mapping *,
                                             pdir_t *,
                                             int);

typedef int            (*func_munmap)       (struct user_mapping *,
                                             void *,
                                             size_t);

/*
 * For a file that keeps a list of its mappings, linked by their `inode_node`:
 * takes one away from there. It's the opposite of what mmap() does when it
 * registers one. The mapping might not be in the list: then, it does nothing.
 *
 * It's called when nobody can use the pages of the mapping anymore, before the
 * mapping is freed, and it must not sleep: the preemption can be disabled. No
 * lock of an address space is held, but its layout_lock.
 *
 * NOTE: fork() adds the copy of a mapping to the same list by itself.
 */
typedef void           (*func_unregister_mapping)(struct user_mapping *);

/*
 * Makes the page of a mapping at a virtual address usable for an access, which
 * is a write if the last parameter is true: the mapping allows that access.
 * Returns 0, -ENXIO if the file has nothing to show there, or -ENOMEM if there
 * is no memory for the page.
 *
 * What is mapped there now is not a parameter, as what the CPU found when it
 * faulted might not be true anymore: it's the function that has to look at it,
 * with the locks that guard it held. It's fine if the page is usable already.
 */
typedef int            (*func_handle_fault) (struct user_mapping *,
                                             void *,
                                             bool);

typedef int            (*func_rwe_ready)    (fs_handle);
typedef struct kcond  *(*func_get_rwe_cond) (fs_handle);

typedef ssize_t        (*func_read)         (fs_handle,
                                             struct io_cursor *,
                                             offt *);

typedef ssize_t        (*func_write)        (fs_handle,
                                             struct io_cursor *,
                                             offt *);

typedef int            (*func_fsync)        (fs_handle);
typedef void           (*func_syncfs)       (struct mnt_fs *);

/*
 * Operations affecting the file system structure (directories, files, etc.).
 *
 * What are the fs-lock functions
 * ---------------------------------
 *
 * The four fs-lock funcs below are supposed to be implemented by each
 * struct mnt_fs in order to protect its tree structure from races, typically by
 * using a read-write lock under the hood. Yes, that means that for example two
 * creat() operations even in separate directories cannot happen at the same
 * time, on the same FS. But, given that Tilck does NOT support SMP, this
 * approach not only offers a great simplification, but it actually increases
 * the overall throughput of the system (fine-grain per-directory locking is
 * pretty expensive).
 */
struct fs_ops {

    func_get_entry get_entry;
    func_get_inode get_inode;

    /*
     * Tells whether the permissions of a directory allow a path to go through
     * it: vfs_resolve() asks before it looks up any name in the directory,
     * "." and ".." too. The file system does not have to check it anywhere
     * else. If NULL, all its directories can be searched.
     */
    func_can_search can_search;

    func_open open;

    /*
     * The end of an open file: the last of its descriptors is closed, its last
     * mapping is gone, no program runs from it, and no system call uses it. So,
     * that's not in each close(), and it can be somewhere else, as in a
     * munmap() or in a read().
     * Called in a task, with the preemption enabled: it can sleep.
     */
    func_release on_release;

    /*
     * After on_release(), the open file gives back its reference to the inode.
     * If nothing leads to the inode anymore, it's destroyed here: for who can
     * destroy it in another way, as unlink() does, the two have to be one step.
     * So, a file system that has names takes its lock here. release_inode()
     * cannot do that, as it's called also with that lock held, or where nobody
     * can wait for one: it just counts. If NULL, that's enough.
     */
    func_release release_handle_inode;
    func_getdents getdents;
    func_unlink unlink;
    func_stat stat;
    func_mkdir mkdir;
    func_rmdir rmdir;
    func_symlink symlink;
    func_readlink readlink;
    func_trunc truncate;
    func_chmod chmod;

    /*
     * Gives the file of an entry the name of another one, which might exist,
     * and is then not a name of the same file. The file system checks first
     * the permissions of the two directories, then the types of the two
     * entries, with vfs_rename_check_types().
     */
    func_rename rename;

    /*
     * Gives one more name, that is free, to the file of an entry. The file
     * system checks first the permissions of the new directory, and then that
     * the file is not a directory. If it is one, there's just its type to look
     * at: nobody keeps its inode in place.
     */
    func_link link;
    func_futimens futimens;
    func_rr_inode retain_inode;
    func_rr_inode release_inode;
    func_syncfs syncfs;

    /* file system structure lock funcs */
    func_fslock_t fs_exlock;
    func_fslock_t fs_exunlock;
    func_fslock_t fs_shlock;
    func_fslock_t fs_shunlock;

    /* per-file lock funcs */
    func_exlock_noblk exlock_noblk;     /* if NULL -> -ENOLOCK  */
    func_exlock_noblk exunlock;         /* if NULL -> 0         */
};

struct file_ops {

    /*
     * Main funcs, all optional. The read and the write are never given the
     * caller's memory: they move the bytes with io_copy_to() and
     * io_copy_from(), and return how many they moved (see io_cursor.h).
     */
    func_read read;                    /* if NULL -> -EBADF  */
    func_write write;                  /* if NULL -> -EBADF  */
    func_ioctl ioctl;                  /* if NULL -> -ENOTTY */
    func_seek seek;                    /* if NULL -> -ESPIPE */
    func_mmap mmap;                    /* if NULL -> -ENODEV */
    func_munmap munmap;                /* if NULL -> -ENODEV */
    func_unregister_mapping unregister_mapping;  /* if NULL -> nothing */
    func_fsync sync;                   /* if NULL -> -EROFS or 0 */
    func_fsync datasync;               /* if NULL -> -EROFS or 0 */
    func_handle_fault handle_fault;    /* if NULL -> -ENXIO  */

    /*
     * Optional, r/w/e ready funcs, for select() and poll()
     *
     * NOTE[1]: a file without the read or the write one is always ready for
     * that operation, whatever the mode it was opened with, as the regular
     * files are on Linux. So, a file has to implement the func of an operation
     * that can wait, or that it does not have, like the write on the read end
     * of a pipe.
     *
     * NOTE[2]: `except` here stands for `unfetched exceptional condition`: the
     * func returns the events that poll() reports without being asked, POLLERR
     * and POLLHUP. The other two say nothing of them: poll() and select() put
     * the three answers together, each one with its own rules.
     */
    func_rwe_ready read_ready;         /* if NULL, return true */
    func_rwe_ready write_ready;        /* if NULL, return true */
    func_rwe_ready except_ready;       /* if NULL, return false */

    func_get_rwe_cond get_rready_cond; /* if NULL, return NULL */
    func_get_rwe_cond get_wready_cond; /* if NULL, return NULL */
    func_get_rwe_cond get_except_cond; /* if NULL, return NULL */
};

int vfs_stat64(const char *path, struct k_stat64 *statbuf, bool res_last_sl);
int vfs_access(const char *path, mode_t mode);
int vfs_open(const char *path, fs_handle *out, int flags, mode_t mode);
int vfs_open_exec(const char *path, fs_handle *out);
int vfs_unlink(const char *path);
int vfs_mkdir(const char *path, mode_t mode);
int vfs_rmdir(const char *path);
int vfs_truncate(const char *path, s64 len);
int vfs_symlink(const char *target, const char *linkpath);
int vfs_readlink(const char *path, char *buf);
int vfs_chown(const char *path, int owner, int group, bool reslink);
int vfs_chmod(const char *path, mode_t mode);
int vfs_rename(const char *oldpath, const char *newpath);
int vfs_link(const char *oldpath, const char *newpath);
int vfs_utimens(const char *path, const struct k_timespec64 times[2]);

int vfs_ftruncate(fs_handle h, s64 len);
int vfs_ioctl(fs_handle h, ulong request, void *argp);
int vfs_fstat64(fs_handle h, struct k_stat64 *statbuf);
int vfs_getdents64(fs_handle h, struct linux_dirent64 *dirp, u32 bs);
int vfs_fchmod(fs_handle h, mode_t mode);
int vfs_fchown(fs_handle h, int owner, int group);
int vfs_futimens(fs_handle h, const struct k_timespec64 times[2]);
int vfs_fsync(fs_handle h);
int vfs_fdatasync(fs_handle h);
offt vfs_seek(fs_handle h, offt off, int whence);

/* For the seek funcs of the file systems: see the comment in vfs.c */
offt vfs_get_new_dir_pos(fs_handle h, offt off, int whence);

int vfs_read_ready(fs_handle h);
int vfs_write_ready(fs_handle h);
int vfs_except_ready(fs_handle h);
struct kcond *vfs_get_rready_cond(fs_handle h);
struct kcond *vfs_get_wready_cond(fs_handle h);
struct kcond *vfs_get_except_cond(fs_handle h);

/* The data path: the caller's memory is described by a cursor */
ssize_t vfs_read_io(fs_handle h, struct io_cursor *c);
ssize_t vfs_write_io(fs_handle h, struct io_cursor *c);
ssize_t vfs_pread_io(fs_handle h, struct io_cursor *c, offt off);
ssize_t vfs_pwrite_io(fs_handle h, struct io_cursor *c, offt off);

/* For kernel callers: the same, for a buffer in kernel memory */
ssize_t vfs_read(fs_handle h, void *buf, size_t buf_size);
ssize_t vfs_write(fs_handle h, void *buf, size_t buf_size);
ssize_t vfs_pread(fs_handle h, void *buf, size_t buf_size, offt off);
ssize_t vfs_pwrite(fs_handle h, void *buf, size_t buf_size, offt off);

int vfs_exlock_noblock(struct mnt_fs *fs, vfs_inode_ptr_t i);
int vfs_exunlock(struct mnt_fs *fs, vfs_inode_ptr_t i);

/*
 * The error of a rename() for the types of its two entries, or 0: a new one
 * that exists must be a directory if and only if the old one is.
 */
int vfs_rename_check_types(struct vfs_path *oldp, struct vfs_path *newp);

static inline void vfs_retain_inode(struct mnt_fs *fs, vfs_inode_ptr_t inode)
{
    fs->fsops->retain_inode(fs, inode);
}

static inline void vfs_release_inode(struct mnt_fs *fs, vfs_inode_ptr_t inode)
{
    fs->fsops->release_inode(fs, inode);
}

static inline void vfs_retain_inode_at(struct vfs_path *p)
{
    vfs_retain_inode(p->fs, p->fs_path.inode);
}

static inline void vfs_release_inode_at(struct vfs_path *p)
{
    vfs_release_inode(p->fs, p->fs_path.inode);
}

static ALWAYS_INLINE struct mnt_fs *get_fs(fs_handle h)
{
    ASSERT(h != NULL);
    return ((struct fs_handle_base *)h)->fs;
}

static ALWAYS_INLINE void
vfs_get_entry(struct mnt_fs *fs,
              vfs_inode_ptr_t inode,
              const char *name,
              ssize_t name_len,
              struct fs_path *fs_path)
{
    fs->fsops->get_entry(fs, inode, name, name_len, fs_path);
}

static ALWAYS_INLINE bool
vfs_can_search(struct mnt_fs *fs, vfs_inode_ptr_t dir_inode)
{
    const func_can_search func = fs->fsops->can_search;
    return !func || func(fs, dir_inode);
}

static ALWAYS_INLINE void
vfs_get_root_entry(struct mnt_fs *fs, struct fs_path *fs_path)
{
    vfs_get_entry(fs, NULL, NULL, 0, fs_path);
}

/*
 * Returns the length of the last component of `p`. As vfs_resolve() points
 * `last_comp` into the resolved path, the component might be followed there
 * by one or more slashes: for "/a/b//", `last_comp` is "b//" and its length 1.
 */
static inline size_t
vfs_last_comp_len(const struct vfs_path *p)
{
    size_t len = 0;

    while (!slash_or_nul(p->last_comp[len]))
        len++;

    return len;
}

/*
 * Tells whether the last component of `p` is followed by a slash, as in "a/b/":
 * then, the path names a directory, existing or to be made.
 */
static inline bool
vfs_last_comp_has_slash(const struct vfs_path *p)
{
    return p->last_comp[vfs_last_comp_len(p)] == '/';
}

/*
 * Tells whether the last component of `p` is the name of an entry. It is not in
 * a path ending with "." or "..", nor in "/", which has no component at all:
 * such a path leads to a directory that exists, without naming it.
 */
static inline bool
vfs_last_comp_is_name(const struct vfs_path *p)
{
    const size_t len = vfs_last_comp_len(p);
    return len && !is_dot_or_dotdot(p->last_comp, (int)len);
}

/* Whole-struct mnt_fs locks */
void vfs_fs_exlock(struct mnt_fs *fs);
void vfs_fs_exunlock(struct mnt_fs *fs);
void vfs_fs_shlock(struct mnt_fs *fs);
void vfs_fs_shunlock(struct mnt_fs *fs);
/* --- */

int
compute_abs_path(const char *path, const char *str_cwd, char *dest, u32 dest_s);

u32
vfs_get_new_device_id(void);

struct mnt_fs *
create_fs_obj(const char *type,
              const struct fs_ops *fsops,
              void *device_data,
              u32 flags);

void destory_fs_obj(struct mnt_fs *fs);

void vfs_free_handle(fs_handle h);
fs_handle vfs_create_new_handle(struct mnt_fs *fs, const struct file_ops *fops);
void vfs_syncfs(struct mnt_fs *fs);
void vfs_sync(void);

/* ------------ Current mount point interface ------------- */

/*
 * How vfs_resolve() treats the last component of a path. A symlink there is
 * followed with VFS_RES_FOLLOW. Slashes after it, as in "a/b/", mean that it
 * names a directory: it is then followed, and must be one, as any other
 * component followed by a slash. With VFS_RES_ENTRY, for an operation that
 * creates, removes or renames the entry with that name, the slashes do not
 * change which entry that is: the operation gives them their meaning itself
 * (see vfs_last_comp_has_slash()). With both, the entry is the one a symlink
 * leads to, existing or to be made: `last_comp` is then its name, the last
 * component of the symlink's target, while in all the other cases it is the
 * last component of the path given.
 */
#define VFS_RES_FOLLOW                                (1 << 0)
#define VFS_RES_ENTRY                                 (1 << 1)

/*
 * Resolves `path` and returns in `rp` the corresponding VFS path with the
 * struct mnt_fs retained and locked, in case of success (return 0).
 *
 * In case of failure, it returns a value < 0 and the it does *not* require
 * any further clean-up.
 */
int
vfs_resolve(const char *path,
            struct vfs_path *rp,
            bool exlock,
            int res_flags);

int mp_init(struct mnt_fs *root_fs);
int mp_add(struct mnt_fs *fs, const char *target_path);
int mp_remove(const char *target_path);

struct mnt_fs *
mp_get_retained_at(struct mnt_fs *host_fs,
                   vfs_inode_ptr_t inode);

struct mnt_fs *mp_get_root(void);
