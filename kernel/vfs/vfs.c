/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/string_util.h>

#include <tilck/kernel/fs/vfs.h>
#include <tilck/kernel/fs/flock.h>
#include <tilck/kernel/io_cursor.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/interrupts.h>
#include <tilck/kernel/process.h>
#include <tilck/kernel/process_mm.h>
#include <tilck/kernel/user.h>
#include <tilck/kernel/debug_utils.h>

#include <dirent.h> // system header

#include "vfs_mp.c.h"
#include "vfs_locking.c.h"
#include "vfs_resolve.c.h"
#include "vfs_getdents.c.h"
#include "vfs_op_ready.c.h"

static u32 next_device_id;

/* ------------ handle-based functions ------------- */

/*
 * Closes an open file: nobody has a reference to it anymore. That can sleep and
 * take any lock of the file system. So, it runs in a task, with the preemption
 * enabled, and without the lock on the descriptors of the process.
 */
static void vfs_release_handle(fs_handle h)
{
    struct mnt_fs *fs;
    const struct fs_ops *fsops;
    struct fs_handle_base *hb = h;

    DEBUG_ONLY(check_not_in_irq_handler());
    NO_TEST_ASSERT(is_preemption_enabled());
    ASSERT(!kmutex_is_curr_task_holding_lock(&get_curr_proc()->fslock));

    fs = hb->fs;
    fsops = fs->fsops;

    if (fsops->on_release)
        fsops->on_release(h);

    /*
     * The lock goes before the inode: it finds the file by the address of its
     * inode, and that one might be destroyed below. After that, the same
     * address can be the one of a new file, which is not locked.
     */
    if (hb->lf)
        release_subsys_flock(hb->lf);

    ASSERT(fsops->release_inode);
    ASSERT(fsops->get_inode);

    if (fsops->release_handle_inode)
        fsops->release_handle_inode(h);
    else
        fsops->release_inode(fs, fsops->get_inode(h));

    vfs_free_handle(h);
    release_obj(fs);

    /* the minimum ref-count that a mounted fs can have is 1 */
    ASSERT(get_ref_count(fs) > 0);
}

/*
 * Gives back a reference to an open file: vfs_open() returns the first one. The
 * last one closes the file, whoever has it.
 */
void vfs_close(fs_handle h)
{
    struct fs_handle_base *hb = h;
    ASSERT(h != NULL);

    if (release_obj(hb) == 0)
        vfs_release_handle(h);
}

/*
 * The data path. The memory of a user cursor is made ready by the upfront walk
 * before the file is called, and before any lock is taken. Then the file moves
 * the bytes with the cursor; it returns how many it moved or its own error, and
 * a count of zero after a failed copy becomes the copy's error.
 */
static ssize_t
vfs_begin_read(struct fs_handle_base *hb, struct io_cursor *c)
{
    NO_TEST_ASSERT(is_preemption_enabled());
    ASSERT(hb != NULL);

    if (!hb->fops->read)
        return -EBADF;

    if ((vfs_get_fl_flags(hb) & O_ACCMODE) == O_WRONLY)
        return -EBADF; /* file not opened for reading */

    return c->user ? io_cursor_prepare(c, true) : 0;
}

static ssize_t
vfs_begin_write(struct fs_handle_base *hb, struct io_cursor *c)
{
    NO_TEST_ASSERT(is_preemption_enabled());
    ASSERT(hb != NULL);

    if (!hb->fops->write)
        return -EBADF;

    if (!(vfs_get_fl_flags(hb) & (O_WRONLY | O_RDWR)))
        return -EBADF; /* file not opened for writing */

    return c->user ? io_cursor_prepare(c, false) : 0;
}

ssize_t vfs_read_io(fs_handle h, struct io_cursor *c)
{
    struct fs_handle_base *hb = h;
    ssize_t rc;

    if ((rc = vfs_begin_read(hb, c)))
        return rc;

    vfs_lock_pos(hb);
    {
        rc = hb->fops->read(hb, c, &hb->h_fpos);
    }
    vfs_unlock_pos(hb);
    return rc ? rc : c->err;
}

ssize_t vfs_write_io(fs_handle h, struct io_cursor *c)
{
    struct fs_handle_base *hb = h;
    ssize_t rc;

    if ((rc = vfs_begin_write(hb, c)))
        return rc;

    vfs_lock_pos(hb);
    {
        rc = hb->fops->write(hb, c, &hb->h_fpos);
    }
    vfs_unlock_pos(hb);
    return rc ? rc : c->err;
}

/*
 * The position is the caller's: these two do not need the lock. They are not
 * for a file that has no position, as a pipe or a tty: no offset is good there,
 * not even 0. As on Linux, that comes before the direction the file is open
 * for.
 */
ssize_t vfs_pread_io(fs_handle h, struct io_cursor *c, offt off)
{
    struct fs_handle_base *hb = h;
    ssize_t rc;

    if (!hb->fops->seek)
        return -ESPIPE;

    if ((rc = vfs_begin_read(hb, c)))
        return rc;

    rc = hb->fops->read(hb, c, &off);
    return rc ? rc : c->err;
}

ssize_t vfs_pwrite_io(fs_handle h, struct io_cursor *c, offt off)
{
    struct fs_handle_base *hb = h;
    ssize_t rc;

    if (!hb->fops->seek)
        return -ESPIPE;

    if ((rc = vfs_begin_write(hb, c)))
        return rc;

    rc = hb->fops->write(hb, c, &off);
    return rc ? rc : c->err;
}

ssize_t vfs_read(fs_handle h, void *buf, size_t buf_size)
{
    struct io_cursor c;

    io_cursor_kernel(&c, buf, buf_size);
    return vfs_read_io(h, &c);
}

ssize_t vfs_write(fs_handle h, void *buf, size_t buf_size)
{
    struct io_cursor c;

    io_cursor_kernel(&c, buf, buf_size);
    return vfs_write_io(h, &c);
}

ssize_t vfs_pread(fs_handle h, void *buf, size_t buf_size, offt off)
{
    struct io_cursor c;

    io_cursor_kernel(&c, buf, buf_size);
    return vfs_pread_io(h, &c, off);
}

ssize_t vfs_pwrite(fs_handle h, void *buf, size_t buf_size, offt off)
{
    struct io_cursor c;

    io_cursor_kernel(&c, buf, buf_size);
    return vfs_pwrite_io(h, &c, off);
}

offt vfs_seek(fs_handle h, offt off, int whence)
{
    struct fs_handle_base *hb = (struct fs_handle_base *) h;
    offt rc;

    NO_TEST_ASSERT(is_preemption_enabled());
    ASSERT(h != NULL);

    if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END)
        return -EINVAL; /* Tilck does NOT support SEEK_DATA and SEEK_HOLE */

    if (!hb->fops->seek)
        return -ESPIPE;

    vfs_lock_pos(hb);
    {
        rc = hb->fops->seek(h, off, whence);
    }
    vfs_unlock_pos(hb);
    return rc;
}

/*
 * The position where a seek on a directory goes, or -EINVAL: the file systems
 * call it in their seek funcs, and then move there on their own.
 *
 * As on Linux, any position from 0 on is a good one: past the last entry,
 * getdents() just finds nothing. SEEK_END is refused, as by Linux's tmpfs: the
 * positions are not offsets in something with a size, but opaque values.
 */
offt vfs_get_new_dir_pos(fs_handle h, offt off, int whence)
{
    struct fs_handle_base *hb = h;
    offt pos;

    switch (whence) {

        case SEEK_SET:
            pos = off;
            break;

        case SEEK_CUR:
            pos = hb->dir_pos + off;
            break;

        default:
            return -EINVAL;
    }

    return pos >= 0 ? pos : -EINVAL;
}

int vfs_ioctl(fs_handle h, ulong request, void *argp)
{
    struct fs_handle_base *hb = (struct fs_handle_base *) h;

    NO_TEST_ASSERT(is_preemption_enabled());
    ASSERT(h != NULL);

    if (!hb->fops->ioctl)
        return -ENOTTY; // Yes, ENOTTY *IS* the right error. See the man page.

    return hb->fops->ioctl(h, request, argp);
}

int vfs_ftruncate(fs_handle h, s64 len)
{
    struct fs_handle_base *hb = (struct fs_handle_base *) h;
    const struct fs_ops *fsops = hb->fs->fsops;

    /* Not open for writing, as any directory, or not a regular file */
    if (!(vfs_get_fl_flags(hb) & (O_WRONLY | O_RDWR)) || !fsops->truncate)
        return -EINVAL;

    if (len > OFFT_MAX)
        return -EFBIG;

    return fsops->truncate(hb->fs, fsops->get_inode(h), (offt)len);
}

int vfs_fstat64(fs_handle h, struct k_stat64 *statbuf)
{
    struct mnt_fs *fs;
    const struct fs_ops *fsops;
    struct fs_handle_base *hb = (struct fs_handle_base *) h;

    NO_TEST_ASSERT(is_preemption_enabled());
    ASSERT(h != NULL);

    fs = hb->fs;
    fsops = fs->fsops;

    return fsops->stat(fs, fsops->get_inode(h), statbuf);
}

int vfs_fsync(fs_handle h)
{
    int rc = 0;
    struct fs_handle_base *hb = h;

    ASSERT(is_preemption_enabled());

    if (~hb->fs->flags & VFS_FS_RW)
        return -EROFS;

    if (hb->fops->sync)
        rc = hb->fops->sync(h);

    return rc;
}

int vfs_fdatasync(fs_handle h)
{
    int rc = 0;
    struct fs_handle_base *hb = h;

    ASSERT(is_preemption_enabled());

    if (~hb->fs->flags & VFS_FS_RW)
        return -EROFS;

    if (hb->fops->datasync)

        rc = hb->fops->datasync(h);

    else if (hb->fops->sync)

        rc = hb->fops->sync(h);

    return rc;
}

/* ----------- path-based functions -------------- */

/* The file system of the entry that a path names: see the code below */
static struct mnt_fs *vfs_get_entry_fs(struct vfs_path *p);

typedef int (*vfs_func_impl)(struct mnt_fs *,
                             struct vfs_path *,
                             ulong, ulong, ulong);

static ALWAYS_INLINE int
__vfs_path_funcs_wrapper(const char *path,
                         bool exlock,
                         int res_flags,
                         vfs_func_impl func,
                         ulong a1, ulong a2, ulong a3)
{
    struct vfs_path p;
    int rc;

    NO_TEST_ASSERT(is_preemption_enabled());

    if ((rc = vfs_resolve(path, &p, exlock, res_flags)) < 0)
        return rc;

    ASSERT(p.fs != NULL);
    rc = func(p.fs, &p, a1, a2, a3);

    vfs_smart_fs_unlock(p.fs, exlock);
    release_obj(p.fs);
    return rc;
}

/*
 * An argument for `func`, that the wrapper takes as an ulong. A larger one does
 * not compile, as it would lose its high half: give a pointer to it instead, as
 * vfs_truncate() does. The `+ 0` is for the parameters declared as arrays, that
 * are pointers: a compiler warns about the sizeof() of one of them.
 */
#define VFS_FUNC_ARG(a)                                               \
    ({                                                                \
        STATIC_ASSERT(sizeof((a) + 0) <= sizeof(ulong));              \
        (ulong)(a);                                                   \
    })

#define vfs_path_funcs_wrapper(path, exlock, res, func, a1, a2, a3)   \
    __vfs_path_funcs_wrapper(path,                                    \
                             exlock,                                  \
                             res,                                     \
                             (vfs_func_impl)(void *)func,             \
                             VFS_FUNC_ARG(a1),                        \
                             VFS_FUNC_ARG(a2),                        \
                             VFS_FUNC_ARG(a3))

static ALWAYS_INLINE int
vfs_open_impl(struct mnt_fs *fs, struct vfs_path *p,
              fs_handle *out, int flags, mode_t mode)
{
    const enum vfs_entry_type type = p->fs_path.type;
    int rc;

    ASSERT(!(flags & VFS_O_EXEC) || flags == (O_RDONLY | VFS_O_EXEC));

    /* A name followed by a slash is a directory's: not one to create */
    if ((flags & O_CREAT) && vfs_last_comp_is_name(p))
        if (vfs_last_comp_has_slash(p))
            return -EISDIR;

    if (flags & O_DIRECTORY) {

        if (!p->fs_path.inode)
            return -ENOENT;

        if (type != VFS_DIR)
            return -ENOTDIR;
    }

    if (type == VFS_DIR) {

        /* Whatever its fs is, open() does not create, write or truncate it */
        if ((flags & O_CREAT) && (flags & O_EXCL))
            return -EEXIST;

        if (flags & (O_CREAT | O_WRONLY | O_RDWR | O_TRUNC))
            return -EISDIR;
    }

    /* A symlink that vfs_open() did not follow: see there */
    if (type == VFS_SYMLINK)
        return (flags & O_CREAT) && (flags & O_EXCL) ? -EEXIST : -ELOOP;

    if ((rc = fs->fsops->open(p, out, flags, mode)))
        return rc;

    {
        struct fs_handle_base *hb = *out;

        /* open() succeeded, the FS is already retained */
        vfs_init_fl_flags(hb, flags & OPEN_FILE_FL);

        if (type == VFS_FILE && (fs->flags & VFS_FS_RW)) {
            if (flags & (O_WRONLY | O_RDWR)) {
                if (~hb->spec_flags & VFS_SPFL_NO_LF)
                    ASSERT(hb->lf != NULL);
            }
        }
    }

    /* file handles retain their struct mnt_fs */
    retain_obj(fs);
    return 0;
}

int vfs_open(const char *path, fs_handle *out, int flags, mode_t mode)
{
    /* With O_CREAT, open() works on the entry with the name, as mkdir() does */
    int res = flags & O_CREAT ? VFS_RES_ENTRY : 0;

    /* To a program, this bit means nothing, as any that open() ignores */
    flags &= ~VFS_O_EXEC;

    /* As on Linux, whatever the path is: open() does not create directories */
    if ((flags & O_CREAT) && (flags & O_DIRECTORY))
        return -EINVAL;

    /*
     * A symlink there is followed, and might lead to a file to create, unless
     * O_NOFOLLOW forbids it, or O_EXCL wants that very entry to be a new one.
     */
    if (!(flags & O_NOFOLLOW) && !((flags & O_CREAT) && (flags & O_EXCL)))
        res |= VFS_RES_FOLLOW;

    return vfs_path_funcs_wrapper(
        path,
        true,             /* exlock */
        res,
        &vfs_open_impl,
        out,
        flags,
        mode
    );
}

/* Opens a program for its loader: see VFS_O_EXEC */
int vfs_open_exec(const char *path, fs_handle *out)
{
    return vfs_path_funcs_wrapper(
        path,
        true,             /* exlock */
        VFS_RES_FOLLOW,
        &vfs_open_impl,
        out,
        O_RDONLY | VFS_O_EXEC,
        0
    );
}

static ALWAYS_INLINE int
vfs_stat64_impl(struct mnt_fs *fs,
                struct vfs_path *p,
                struct k_stat64 *statbuf,
                bool res_last_sl,
                ulong unused1)
{
    if (!p->fs_path.inode)
        return -ENOENT;

    return fs->fsops->stat(fs, p->fs_path.inode, statbuf);
}

int vfs_stat64(const char *path, struct k_stat64 *statbuf, bool res_last_sl)
{
    return vfs_path_funcs_wrapper(
        path,
        false,               /* exlock */
        res_last_sl ? VFS_RES_FOLLOW : 0,
        &vfs_stat64_impl,
        statbuf,
        res_last_sl,
        0
    );
}

/*
 * Every process runs as root, which owns every file, and the permission bits
 * apply to it as to any owner: the answer is the one that open() gives. On a
 * read-only file system, nothing can be written, whatever the bits are.
 */
static ALWAYS_INLINE int
vfs_access_impl(struct mnt_fs *fs, struct vfs_path *p, mode_t mode)
{
    /* R_OK, W_OK and X_OK are the permission bits of a class of users */
    const mode_t needed = mode << 6;
    struct k_stat64 statbuf;
    int rc;

    if (!p->fs_path.inode)
        return -ENOENT;

    if ((mode & W_OK) && !(fs->flags & VFS_FS_RW))
        return -EROFS;

    if ((rc = fs->fsops->stat(fs, p->fs_path.inode, &statbuf)))
        return rc;

    return (statbuf.st_mode & needed) == needed ? 0 : -EACCES;
}

int vfs_access(const char *path, mode_t mode)
{
    return vfs_path_funcs_wrapper(
        path,
        false,            /* exlock */
        VFS_RES_FOLLOW,
        vfs_access_impl,
        mode,
        0, 0
    );
}

static ALWAYS_INLINE int
vfs_mkdir_impl(struct mnt_fs *fs,
               struct vfs_path *p,
               mode_t mode,
               ulong x, ulong y)
{
    if (p->fs_path.inode)
        return -EEXIST;

    if (!(fs->flags & VFS_FS_RW))
        return -EROFS;

    if (!fs->fsops->mkdir)
        return -EPERM;

    return fs->fsops->mkdir(p, mode);
}

int vfs_mkdir(const char *path, mode_t mode)
{
    return vfs_path_funcs_wrapper(
        path,
        true,             /* exlock */
        VFS_RES_ENTRY,
        vfs_mkdir_impl,
        mode,
        0,
        0
    );
}

static ALWAYS_INLINE int
vfs_rmdir_impl(struct mnt_fs *fs,
               struct vfs_path *p,
               ulong u1, ulong u2, ulong u3)
{
    const struct mnt_fs *entry_fs;

    /* As on Linux: the errors for "/", for "." and for ".." */
    if (!vfs_last_comp_is_name(p)) {
        const size_t len = vfs_last_comp_len(p);
        return !len ? -EBUSY : (len == 1 ? -EINVAL : -ENOTEMPTY);
    }

    entry_fs = vfs_get_entry_fs(p);

    if (!(entry_fs->flags & VFS_FS_RW))
        return -EROFS;

    if (!p->fs_path.inode)
        return -ENOENT;

    if (entry_fs != fs)
        return -EBUSY; /* a mount point is in use */

    if (!fs->fsops->rmdir)
        return p->fs_path.type == VFS_DIR ? -EPERM : -ENOTDIR;

    return fs->fsops->rmdir(p);
}

int vfs_rmdir(const char *path)
{
    return vfs_path_funcs_wrapper(
        path,
        true,             /* exlock */
        VFS_RES_ENTRY,
        vfs_rmdir_impl,
        0, 0, 0
    );
}

static ALWAYS_INLINE int
vfs_unlink_impl(struct mnt_fs *fs,
                struct vfs_path *p,
                ulong u1, ulong u2, ulong u3)
{
    const struct mnt_fs *entry_fs;

    /* A path that ends with no name is that of a directory */
    if (!vfs_last_comp_is_name(p))
        return -EISDIR;

    entry_fs = vfs_get_entry_fs(p);

    if (!(entry_fs->flags & VFS_FS_RW))
        return -EROFS;

    if (!p->fs_path.inode)
        return -ENOENT;

    /*
     * So is one that ends with a slash: unlink() fails, and it does so whatever
     * the permissions of the parent are. The file system, which checks them, is
     * not asked.
     */
    if (vfs_last_comp_has_slash(p))
        return p->fs_path.type == VFS_DIR ? -EISDIR : -ENOTDIR;

    if (entry_fs != fs)
        return -EISDIR; /* a mount point is a directory */

    if (!fs->fsops->unlink)
        return -EPERM;

    return fs->fsops->unlink(p);
}

int vfs_unlink(const char *path)
{
    return vfs_path_funcs_wrapper(
        path,
        true,             /* exlock */
        VFS_RES_ENTRY,
        vfs_unlink_impl,
        0, 0, 0
    );
}

/*
 * `len` is a pointer because the arguments that go through the wrapper are of
 * the size of an ulong: on 32-bit systems, that is half of the length.
 */
static ALWAYS_INLINE int
vfs_truncate_impl(struct mnt_fs *fs,
                  struct vfs_path *p,
                  const s64 *len, ulong x, ulong y)
{
    int rc;
    struct locked_file *lf = NULL;

    if (!p->fs_path.inode)
        return -ENOENT;

    /* Only a regular file has a size to change, whatever its file system is */
    if (p->fs_path.type != VFS_FILE)
        return p->fs_path.type == VFS_DIR ? -EISDIR : -EINVAL;

    if (!fs->fsops->truncate)
        return -EROFS;

    if (!(fs->flags & VFS_FS_RW))
        return -EROFS;

    if (*len > OFFT_MAX)
        return -EFBIG;

    rc = acquire_subsys_flock(fs,
                              p->fs_path.inode,
                              SUBSYS_VFS,
                              &lf);

    if (rc)
        return rc; /* We couldn't acquire the lock */

    /* Got the lock, great. Now do truncate the file */
    rc = fs->fsops->truncate(fs, p->fs_path.inode, (offt)*len);

    /* Release the lock */
    release_subsys_flock(lf);
    return rc;
}

int vfs_truncate(const char *path, s64 len)
{
    return vfs_path_funcs_wrapper(
        path,
        false,               /* exlock */
        VFS_RES_FOLLOW,
        vfs_truncate_impl,
        &len,
        0, 0
    );
}

static ALWAYS_INLINE int
vfs_symlink_impl(struct mnt_fs *fs,
                 struct vfs_path *p, const char *target, ulong u1, ulong u2)
{
    if (p->fs_path.inode)
        return -EEXIST; /* the linkpath already exists! */

    /* A path ending with a slash names a directory: not a symlink to make */
    if (vfs_last_comp_has_slash(p))
        return -ENOENT;

    if (!(fs->flags & VFS_FS_RW))
        return -EROFS;

    if (!fs->fsops->symlink)
        return -EPERM;

    return fs->fsops->symlink(target, p);
}

int vfs_symlink(const char *target, const char *linkpath)
{
    return vfs_path_funcs_wrapper(
        linkpath,
        true,             /* exlock */
        VFS_RES_ENTRY,
        vfs_symlink_impl,
        target,
        0, 0
    );
}

static ALWAYS_INLINE int
vfs_readlink_impl(struct mnt_fs *fs,
                  struct vfs_path *p,
                  char *buf,
                  ulong u1,
                  ulong u2)
{
    if (!p->fs_path.inode)
        return -ENOENT;

    if (!fs->fsops->readlink) {
        /*
         * If there's no readlink(), symlinks are not supported by the FS, ergo
         * the last component of `path` cannot be referring to a symlink.
         */
        return -EINVAL;
    }

    return fs->fsops->readlink(p, buf);
}

/* NOTE: `buf` is guaranteed to have room for at least MAX_PATH chars */
int vfs_readlink(const char *path, char *buf)
{
    return vfs_path_funcs_wrapper(
        path,
        false,               /* exlock */
        0,                   /* the symlink itself */
        vfs_readlink_impl,
        buf,
        0, 0
    );
}

/*
 * Every file is root's, and it stays so: the only ids that chown() takes are 0
 * and -1, for each of the two. The latter means to leave the one that is there.
 */
static int
vfs_check_new_owner(struct mnt_fs *fs, int owner, int group)
{
    if (!(fs->flags & VFS_FS_RW))
        return -EROFS;

    if ((owner != 0 && owner != -1) || (group != 0 && group != -1))
        return -EPERM;

    return 0;
}

static ALWAYS_INLINE int
vfs_chown_impl(struct mnt_fs *fs,
               struct vfs_path *p,
               int owner,
               int group,
               bool reslink)
{
    if (!p->fs_path.inode)
        return -ENOENT;

    return vfs_check_new_owner(fs, owner, group);
}

int vfs_chown(const char *path, int owner, int group, bool reslink)
{
    return vfs_path_funcs_wrapper(
        path,
        false,            /* exlock */
        reslink ? VFS_RES_FOLLOW : 0,
        vfs_chown_impl,
        owner,
        group,
        reslink
    );
}

static ALWAYS_INLINE int
vfs_chmod_impl(struct mnt_fs *fs, struct vfs_path *p, mode_t mode)
{
    if (!p->fs_path.inode)
        return -ENOENT;

    if (!(fs->flags & VFS_FS_RW))
        return -EROFS;

    if (!fs->fsops->chmod)
        return -EPERM;

    return fs->fsops->chmod(fs, p->fs_path.inode, mode);
}

int vfs_chmod(const char *path, mode_t mode)
{
    return vfs_path_funcs_wrapper(
        path,
        false,            /* exlock */
        VFS_RES_FOLLOW,
        vfs_chmod_impl,
        mode,
        0, 0
    );
}

static ALWAYS_INLINE int
vfs_utimens_impl(struct mnt_fs *fs,
                 struct vfs_path *p,
                 const struct k_timespec64 ts[2])
{
    if (!p->fs_path.inode)
        return -ENOENT;

    if (!fs->fsops->futimens)
        return -EROFS;

    return fs->fsops->futimens(fs, p->fs_path.inode, ts);
}

int vfs_utimens(const char *path, const struct k_timespec64 times[2])
{
    return vfs_path_funcs_wrapper(
        path,
        true,            /* exlock */
        VFS_RES_FOLLOW,
        vfs_utimens_impl,
        times,
        0, 0
    );
}

/* Tells whether `p` is the root of its file system: "/" or a mount point */
static bool
vfs_is_fs_root(struct vfs_path *p)
{
    struct fs_path root;

    vfs_get_root_entry(p->fs, &root);
    return p->fs_path.inode == root.inode;
}

/*
 * Looks up again the last component of `p` in the directory it was found in,
 * and refreshes `p->fs_path` with what it names now. Used after the file system
 * has been unlocked for a while, with just the directory retained: the entry
 * might be gone, and then there's no inode, or it might name another file now,
 * of any type.
 *
 * NOTE: as the path leads to the new file, that's as good as the first one. But
 * nothing that was true for the first one is true for it: whatever the caller
 * needs from the file, as its type, has to be checked after this.
 */
static void
vfs_lookup_again(struct vfs_path *p)
{
    ssize_t len;

    /* The root of a file system has no entry with a name to look up */
    if (vfs_is_fs_root(p))
        return;

    len = (ssize_t)vfs_last_comp_len(p);
    vfs_get_entry(p->fs, p->fs_path.dir_inode, p->last_comp, len, &p->fs_path);
}

/* The error of an operation on two paths that resolved to different fs */
typedef int (*vfs_func_xdev_err)(struct vfs_path *, struct vfs_path *);

/*
 * The error of an operation on two paths when the old one, resolved, names
 * nothing. The new one is not resolved yet: it is given as it is.
 */
typedef int (*vfs_func_missing_err)(struct vfs_path *, const char *);

static int
vfs_rename_or_link(const char *oldpath,
                   const char *newpath,
                   int old_res,
                   func_2paths func,
                   vfs_func_xdev_err xdev_err,
                   vfs_func_missing_err missing_err)
{
    struct mnt_fs *fs;
    struct vfs_path oldp, newp;
    vfs_inode_ptr_t old_dir;
    int rc;

    NO_TEST_ASSERT(is_preemption_enabled());

    /* First, just resolve the old path using a shared lock */
    if ((rc = vfs_resolve(oldpath, &oldp, false, old_res)) < 0)
        return rc;

    ASSERT(oldp.fs != NULL);
    fs = oldp.fs;

    if (!oldp.fs_path.inode) {

        /* The old path does not exist: the operation tells with which error */
        vfs_smart_fs_unlock(fs, false);
        rc = missing_err(&oldp, newpath);
        release_obj(fs);
        return rc;
    }

    /*
     * Everything was fine: now retain the directory of the file, and release
     * the lock. Retaining the directory keeps it in place for looking up again
     * the old path's entry, later: nobody can remove it.
     *
     * The file is not retained, because that would not keep its entry. And if
     * another task removes its last name in the meanwhile, that task has to
     * destroy the file too: it does not, if the file is retained, as it leaves
     * that to the close of the last handle. We don't have one.
     */
    old_dir = oldp.fs_path.dir_inode;
    vfs_retain_inode(fs, old_dir);
    vfs_smart_fs_unlock(fs, false);

    /* Now, resolve the new path grabbing an exclusive lock */
    if ((rc = vfs_resolve(newpath, &newp, true, VFS_RES_ENTRY)) < 0) {

        /*
         * Oops, something when wrong: release the oldpath's directory and fs.
         * Note: no need for release anything about the new path since the func
         * already does that in the error cases.
         */
        vfs_release_inode(fs, old_dir);
        release_obj(fs);
        return rc;
    }

    ASSERT(newp.fs != NULL);

    /*
     * OK, now we're at a crucial point: check if the two files belong to the
     * same struct mnt_fs.
     */

    if (newp.fs != fs) {

        /*
         * They do *not* belong to the same fs. It's impossible to continue:
         * the operation tells with which error. Then, we have to release: the
         * exlock and the retain count of the new fs plus the retain count of
         * old's directory and its struct mnt_fs.
         */

        rc = xdev_err(&oldp, &newp);

        vfs_smart_fs_unlock(newp.fs, true);
        release_obj(newp.fs);

        vfs_release_inode(fs, old_dir);
        release_obj(fs);
        return rc;
    }

    /*
     * Great! They *do* belong to the same fs. Now we have to just release one
     * fs retain count and the one of the old directory as well. Note: we're
     * still holding an exlock on fs.
     */
    release_obj(fs);
    vfs_release_inode(fs, old_dir);

    /*
     * Finally, we can do the actual operation. While fs was unlocked, the old
     * path's entry might have been removed or replaced: the operation has to
     * look it up again, before it uses it.
     */
    rc = func(fs, &oldp, &newp);

    /* We're done, release fs's exlock and its retain count */
    vfs_smart_fs_unlock(fs, true);
    release_obj(fs);
    return rc;
}

/*
 * Tells whether the directory `dir` is `root` or one of its descendants, by
 * walking up through the ".." entries until the root of the file system,
 * whose ".." leads to itself.
 */
static bool
vfs_is_dir_in_subtree(struct mnt_fs *fs,
                      vfs_inode_ptr_t dir,
                      vfs_inode_ptr_t root)
{
    struct fs_path parent;

    while (dir != root) {
        vfs_get_entry(fs, dir, "..", 2, &parent);

        if (!parent.inode || parent.inode == dir)
            return false;

        dir = parent.inode;
    }

    return true;
}

/* Tells whether the last component of `p` is "." or ".." */
static bool
vfs_is_dot_or_dotdot(const struct vfs_path *p)
{
    return is_dot_or_dotdot(p->last_comp, (int)vfs_last_comp_len(p));
}

/*
 * The file system holding the entry named by the last component of `p`: that
 * of `p`, except in two cases. When `p` names a mount point, like "/dev", from
 * the file system it is mounted on, vfs_resolve() goes into the file system
 * mounted there, whose root has no entry: the entry with that name is in the
 * host one. When `p` leaves a mounted file system, like "/dev/..", the ".." is
 * that of its root, while vfs_resolve() goes on in the host, from the directory
 * it is mounted on.
 */
static struct mnt_fs *
vfs_get_entry_fs(struct vfs_path *p)
{
    struct mountpoint *mp;
    struct mnt_fs *host_fs, *mounted_fs;

    if (vfs_is_dot_or_dotdot(p)) {

        if (!(mounted_fs = mp_get_retained_at(p->fs, p->fs_path.dir_inode)))
            return p->fs;

        release_obj(mounted_fs);
        return mounted_fs;
    }

    if (p->fs == mp_get_root() || !vfs_is_fs_root(p))
        return p->fs;

    mp = mp_get_retained_mp_of(p->fs);
    ASSERT(mp != NULL);

    host_fs = mp->host_fs;
    release_obj(mp);
    return host_fs;
}

/* With a slash at the end of either path, the old one must be a directory */
static int
vfs_rename_check_slashes(struct vfs_path *oldp, struct vfs_path *newp)
{
    if (oldp->fs_path.type != VFS_DIR) {
        if (vfs_last_comp_has_slash(oldp) || vfs_last_comp_has_slash(newp))
            return -ENOTDIR;
    }

    return 0;
}

int vfs_rename_check_types(struct vfs_path *oldp, struct vfs_path *newp)
{
    const bool old_is_dir = oldp->fs_path.type == VFS_DIR;
    const bool new_is_dir = newp->fs_path.type == VFS_DIR;

    if (!newp->fs_path.inode)
        return 0;

    if (old_is_dir && !new_is_dir)
        return -ENOTDIR;

    if (!old_is_dir && new_is_dir)
        return -EISDIR;

    return 0;
}

/* The first errors of rename(), in the order that Linux checks for them */
static int
vfs_rename_check_entries(struct vfs_path *oldp, struct vfs_path *newp)
{
    /* The fs of the entries: not always the ones that the two paths lead to */
    const struct mnt_fs *const fs = vfs_get_entry_fs(oldp);

    if (vfs_get_entry_fs(newp) != fs)
        return -EXDEV;

    /* Neither path can be "/", nor end with "." or ".." */
    if (!vfs_last_comp_is_name(oldp) || !vfs_last_comp_is_name(newp))
        return -EBUSY;

    if (!(fs->flags & VFS_FS_RW))
        return -EROFS;

    if (!oldp->fs_path.inode)
        return -ENOENT;

    return 0;
}

static int
vfs_rename_impl(struct mnt_fs *fs,
                struct vfs_path *oldp,
                struct vfs_path *newp)
{
    int rc;

    vfs_lookup_again(oldp);

    if ((rc = vfs_rename_check_entries(oldp, newp)))
        return rc;

    /* Two names of the mount point of `fs`: the same entry, nothing to do */
    if (vfs_get_entry_fs(oldp) != fs)
        return 0;

    /* A directory cannot be moved inside itself or one of its descendants */
    if (oldp->fs_path.type == VFS_DIR) {
        const vfs_inode_ptr_t dir = oldp->fs_path.inode;

        if (vfs_is_dir_in_subtree(fs, newp->fs_path.dir_inode, dir))
            return -EINVAL;
    }

    /* Nor can anything replace a directory that it is in, at any depth */
    if (newp->fs_path.type == VFS_DIR) {
        const vfs_inode_ptr_t dir = newp->fs_path.inode;

        if (vfs_is_dir_in_subtree(fs, oldp->fs_path.dir_inode, dir))
            return -ENOTEMPTY;
    }

    if ((rc = vfs_rename_check_slashes(oldp, newp)))
        return rc;

    /*
     * The two paths name the same file (the same entry, or two hard links to
     * it): POSIX requires rename() to do nothing and succeed.
     */
    if (oldp->fs_path.inode == newp->fs_path.inode)
        return 0;

    if (!fs->fsops->rename)
        return -EPERM;

    return fs->fsops->rename(fs, oldp, newp);
}

/*
 * A rename() whose paths resolved to different file systems might still have
 * both entries in one, when a path names a mount point from its host: then, as
 * on Linux, the mount point is in use, and can be neither moved nor replaced.
 */
static int
vfs_rename_xdev_err(struct vfs_path *oldp, struct vfs_path *newp)
{
    int rc;

    if ((rc = vfs_rename_check_entries(oldp, newp)))
        return rc;

    if ((rc = vfs_rename_check_slashes(oldp, newp)))
        return rc;

    if ((rc = vfs_rename_check_types(oldp, newp)))
        return rc;

    return -EBUSY;
}

/*
 * As on Linux, a rename() with no old path fails with -ENOENT only if the new
 * path can be resolved and none of the errors that come before applies: see
 * vfs_rename_check_entries().
 */
static int
vfs_rename_missing_err(struct vfs_path *oldp, const char *newpath)
{
    struct vfs_path newp;
    int rc;

    if ((rc = vfs_resolve(newpath, &newp, false, VFS_RES_ENTRY)) < 0)
        return rc;

    rc = vfs_rename_check_entries(oldp, &newp);
    ASSERT(rc != 0);

    vfs_smart_fs_unlock(newp.fs, false);
    release_obj(newp.fs);
    return rc;
}

/*
 * The errors of link() that depend only on the new path: as on Linux, they come
 * before any other, also when the old path is on another file system.
 */
static int
vfs_link_check_new(struct vfs_path *newp)
{
    if (newp->fs_path.inode)
        return -EEXIST;

    /* A path ending with a slash names a directory: not a link to make */
    if (vfs_last_comp_has_slash(newp))
        return -ENOENT;

    if (!(newp->fs->flags & VFS_FS_RW))
        return -EROFS;

    return 0;
}

static int
vfs_link_impl(struct mnt_fs *fs,
              struct vfs_path *oldp,
              struct vfs_path *newp)
{
    int rc;

    if ((rc = vfs_link_check_new(newp)))
        return rc;

    if (!fs->fsops->link)
        return -EPERM;

    /*
     * A directory is not looked up again: the file system refuses it, whatever
     * happened to it since we found it. And we might not have its name: when a
     * symlink leads to it, because of a slash at the end of the path, the last
     * name in the path is the one of the symlink.
     */
    if (oldp->fs_path.type != VFS_DIR) {

        vfs_lookup_again(oldp);

        if (!oldp->fs_path.inode)
            return -ENOENT;
    }

    return fs->fsops->link(fs, oldp, newp);
}

static int
vfs_link_xdev_err(struct vfs_path *oldp, struct vfs_path *newp)
{
    const int rc = vfs_link_check_new(newp);
    return rc ? rc : -EXDEV;
}

/* As on Linux, link() looks at the new path only once it has the old one */
static int
vfs_link_missing_err(struct vfs_path *oldp, const char *newpath)
{
    return -ENOENT;
}

int vfs_rename(const char *oldpath, const char *newpath)
{
    return vfs_rename_or_link(oldpath,
                              newpath,
                              VFS_RES_ENTRY,
                              &vfs_rename_impl,
                              &vfs_rename_xdev_err,
                              &vfs_rename_missing_err);
}

int vfs_link(const char *oldpath, const char *newpath)
{
    return vfs_rename_or_link(oldpath,
                              newpath,
                              0,              /* a symlink, not its target */
                              &vfs_link_impl,
                              &vfs_link_xdev_err,
                              &vfs_link_missing_err);
}

int vfs_fchmod(fs_handle h, mode_t mode)
{
    struct fs_handle_base *hb = h;
    const struct fs_ops *fsops = hb->fs->fsops;

    if (!fsops->chmod)
        return -EPERM;

    return fsops->chmod(hb->fs, fsops->get_inode(h), mode);
}

int vfs_fchown(fs_handle h, int owner, int group)
{
    struct fs_handle_base *hb = h;
    return vfs_check_new_owner(hb->fs, owner, group);
}

int vfs_mmap(struct user_mapping *um, pdir_t *pdir, int flags)
{
    struct fs_handle_base *hb = um->h;
    const struct file_ops *fops = hb->fops;

    if (!fops->mmap)
        return -ENODEV;

    ASSERT(fops->munmap != NULL);
    return fops->mmap(um, pdir, flags);
}

int vfs_munmap(struct user_mapping *um, void *vaddr, size_t len)
{
    struct fs_handle_base *hb = um->h;
    const struct file_ops *fops = hb->fops;

    if (!fops->munmap)
        return -ENODEV;

    ASSERT(fops->mmap != NULL);
    return fops->munmap(um, vaddr, len);
}

void vfs_unregister_mapping(struct user_mapping *um)
{
    struct fs_handle_base *hb = um->h;
    const struct file_ops *fops = hb->fops;

    if (fops->unregister_mapping)
        fops->unregister_mapping(um);
}

int vfs_handle_fault(struct user_mapping *um, void *va, bool rw)
{
    struct fs_handle_base *hb = um->h;
    const struct file_ops *fops = hb->fops;

    if (!fops->handle_fault)
        return -ENXIO;

    return fops->handle_fault(um, va, rw);
}

int vfs_futimens(fs_handle h, const struct k_timespec64 times[2])
{
    struct fs_handle_base *hb = h;
    const struct fs_ops *fsops = hb->fs->fsops;

    if (!fsops->futimens)
        return -EROFS;

    return fsops->futimens(hb->fs, fsops->get_inode(h), times);
}

u32 vfs_get_new_device_id(void)
{
    return next_device_id++;
}

struct mnt_fs *
create_fs_obj(const char *type,
              const struct fs_ops *fsops,
              void *device_data,
              u32 flags)
{
    struct mnt_fs *fs = kzalloc_obj(struct mnt_fs);

    if (!fs)
        return NULL;

    preempt_lock_init(&fs->pss_tree_lock, LRANK_PSS_TREE);
    fs->pss_lock_root = NULL;
    fs->fs_type_name = type;
    fs->fsops = fsops;
    fs->device_data = device_data;
    fs->flags = flags;
    fs->device_id = vfs_get_new_device_id();

    return fs;
}

void destory_fs_obj(struct mnt_fs *fs)
{
    ASSERT(!fs->pss_lock_root);
    kfree_obj(fs, struct mnt_fs);
}

int vfs_exlock_noblock(struct mnt_fs *fs, vfs_inode_ptr_t i)
{
    int rc;

    if (!(fs->flags & VFS_FS_RW))
        return 0; /* always succeed for read-only mounted filesystems */

    if (!fs->fsops->exlock_noblk) {
        /* Make sure its counterpart function neither exists */
        ASSERT(!fs->fsops->exunlock);
        return -ENOLCK;
    }

    /* Make sure its counterpart function do exists as well */
    ASSERT(fs->fsops->exunlock != NULL);

    /* Retain the fs, the inode and finally try to grab the exlock */
    retain_obj(fs);
    vfs_retain_inode(fs, i);
    rc = fs->fsops->exlock_noblk(fs, i);

    if (rc != 0) {
        /* error case: we must release the inode and the fs obj */
        vfs_release_inode(fs, i);
        release_obj(fs);
    }

    return rc;
}

int vfs_exunlock(struct mnt_fs *fs, vfs_inode_ptr_t i)
{
    int rc;

    if (!(fs->flags & VFS_FS_RW))
        return 0; /* always succeed for read-only mounted filesystems */

    if (!fs->fsops->exunlock) {
        /* Make sure its counterpart function neither exists */
        ASSERT(!fs->fsops->exlock_noblk);
        return -ENOLCK;
    }

    /* Make sure its counterpart function do exists as well */
    ASSERT(fs->fsops->exlock_noblk != NULL);
    rc = fs->fsops->exunlock(fs, i);

    if (!rc) {
        /* success case: release the inode and the fs obj */
        vfs_release_inode(fs, i);
        release_obj(fs);
    }

    return rc;
}

#define PANIC_HANDLES      4

static char
panic_handles[PANIC_HANDLES][MAX_FS_HANDLE_SIZE] ALIGNED_AT(MAX_FS_HANDLE_SIZE);

static bool
panic_handles_used[PANIC_HANDLES];

static fs_handle vfs_alloc_handle(void)
{
    if (UNLIKELY(in_panic())) {

        for (int i = 0; i < PANIC_HANDLES; i++) {
            if (!panic_handles_used[i]) {
                panic_handles_used[i] = true;
                bzero(panic_handles[i], MAX_FS_HANDLE_SIZE);
                return panic_handles[i];
            }
        }

        return NULL;
    }

    return kzmalloc(MAX_FS_HANDLE_SIZE);
}

void vfs_free_handle(fs_handle h)
{
    struct fs_handle_base *hb = h;
    kmutex_destroy(&hb->lock);

    if (UNLIKELY(in_panic())) {

        for (int i = 0; i < PANIC_HANDLES; i++) {
            if (&panic_handles[i] == h) {
                panic_handles_used[i] = false;
                break;
            }
        }

        return;
    }

    kfree2(h, MAX_FS_HANDLE_SIZE);
}

fs_handle vfs_create_new_handle(struct mnt_fs *fs, const struct file_ops *fops)
{
    struct fs_handle_base *hb = vfs_alloc_handle();

    if (!hb)
        return NULL;

    atomic_store(&hb->ref_count, 1);
    kmutex_init(&hb->lock, 0, LRANK_OPEN_FILE);
    hb->fs = fs;
    hb->fops = fops;
    return hb;
}
