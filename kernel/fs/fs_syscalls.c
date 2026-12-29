/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>

#include <tilck/kernel/process.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/fs/vfs.h>
#include <tilck/kernel/fs/kernelfs.h>
#include <tilck/kernel/io_cursor.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/user.h>
#include <tilck/kernel/fault_resumable.h>
#include <tilck/kernel/syscalls.h>
#include <tilck/kernel/pipe.h>
#include <tilck/kernel/elf_utils.h>
#include <tilck/kernel/debug_utils.h>

static inline bool is_fd_in_valid_range(int fd)
{
    return IN_RANGE(fd, 0, KRN_MAX_HANDLES);
}

static int get_free_handle_num_ge(struct process *pi, int ge)
{
    ASSERT(kmutex_is_curr_task_holding_lock(&pi->fslock));
    ASSERT(is_fd_in_valid_range(ge));

    for (int free_fd = ge; free_fd < KRN_MAX_HANDLES; free_fd++)
        if (!pi->handles[free_fd])
            return free_fd;

    return -1;
}

static int get_free_handle_num(struct process *pi)
{
    return get_free_handle_num_ge(pi, 0);
}

/*
 * The slots of the table of the descriptors are filled and emptied by these two
 * functions only, so a handle and the flags of its descriptor are always there
 * together. Two more functions write in the table, one field each, in slots
 * that stay in use: set_fd_flags() and fork_dup_all_handles().
 */
static void
fill_handle_slot(struct process *pi, int fd, fs_handle h, u8 fd_flags)
{
    ASSERT(kmutex_is_curr_task_holding_lock(&pi->fslock));
    ASSERT(is_fd_in_valid_range(fd));
    ASSERT(h != NULL);
    ASSERT(!pi->handles[fd] && !pi->fd_flags[fd]);

    pi->handles[fd] = h;
    pi->fd_flags[fd] = fd_flags;
}

/*
 * Returns the handle that was there, or NULL if the slot was empty already. The
 * caller has to close it, after it has given back `fslock`: that can sleep.
 */
static fs_handle empty_handle_slot(struct process *pi, int fd)
{
    fs_handle h;

    ASSERT(kmutex_is_curr_task_holding_lock(&pi->fslock));
    ASSERT(is_fd_in_valid_range(fd));

    h = pi->handles[fd];
    pi->handles[fd] = NULL;
    pi->fd_flags[fd] = 0;
    return h;
}

/* The flags of `fd`, or -EBADF if it's not open */
static int get_fd_flags(struct process *pi, int fd)
{
    int rc = -EBADF;

    ASSERT(is_fd_in_valid_range(fd));

    kmutex_lock(&pi->fslock);
    {
        if (pi->handles[fd])
            rc = pi->fd_flags[fd];
    }
    kmutex_unlock(&pi->fslock);
    return rc;
}

/* Changes the flags of `fd` and returns 0, or -EBADF if it's not open */
static int set_fd_flags(struct process *pi, int fd, u8 fd_flags)
{
    int rc = -EBADF;

    ASSERT(is_fd_in_valid_range(fd));

    kmutex_lock(&pi->fslock);
    {
        if (pi->handles[fd]) {
            pi->fd_flags[fd] = fd_flags;
            rc = 0;
        }
    }
    kmutex_unlock(&pi->fslock);
    return rc;
}

/* Closes `fd` and returns 0, or -EBADF if it's not open */
static int close_fd(struct process *pi, int fd)
{
    fs_handle h;

    kmutex_lock(&pi->fslock);
    {
        h = empty_handle_slot(pi, fd);
    }
    kmutex_unlock(&pi->fslock);

    if (!h)
        return -EBADF;

    vfs_close(h);
    return 0;
}

/*
 * Returns the handle of a descriptor, with a reference to it, or NULL if it's
 * not open. A system call works on the file that it finds here, also if another
 * thread closes the descriptor meanwhile. Before it returns, it has to give the
 * reference back, in any case: see put_fs_handle().
 */
fs_handle get_fs_handle(int fd)
{
    struct fs_handle_base *hb = NULL;
    struct task *curr = get_curr_task();

    if (!is_fd_in_valid_range(fd))
        return NULL;

    kmutex_lock(&curr->pi->fslock);
    {
        if ((hb = curr->pi->handles[fd]))
            retain_obj(hb);
    }
    kmutex_unlock(&curr->pi->fslock);

    if (DEBUG_CHECKS && hb)
        curr->held_handles++;

    return hb;
}

/*
 * Gives back what get_fs_handle() returned. If the descriptor has been closed
 * since then, this is what closes the file: so, not with `fslock` held.
 */
void put_fs_handle(fs_handle h)
{
    if (DEBUG_CHECKS) {
        ASSERT(get_curr_task()->held_handles > 0);
        get_curr_task()->held_handles--;
    }

    vfs_close(h);
}

/*
 * The same for a call that uses many of them, as poll(). `handles` has a place
 * for each descriptor, KRN_MAX_HANDLES in all: NULL, if there's none to give.
 */
void put_fs_handles(fs_handle *handles)
{
    for (int fd = 0; fd < KRN_MAX_HANDLES; fd++) {
        if (handles[fd])
            put_fs_handle(handles[fd]);
    }
}

/*
 * Debug builds call this after each system call, with its function. A reference
 * that was not given back is a file that nobody can close anymore.
 */
void check_no_held_handles(void *syscall_func)
{
    const int count = get_curr_task()->held_handles;
    const char *name;

    if (LIKELY(!count))
        return;

    name = find_sym_at_addr((ulong)syscall_func, NULL, NULL);
    panic("The system call %s [%p] did not give back %d handle(s)",
          name ? name : "<unknown>", syscall_func, count);
}


int sys_open(const char *u_path, int flags, mode_t mode)
{
    int ret, free_fd;
    size_t written = 0;
    fs_handle h = NULL;
    struct task *curr = get_curr_task();
    char *path = curr->args_copybuf;

    STATIC_ASSERT((ARGS_COPYBUF_SIZE / 2) >= MAX_PATH);

    /*
     * NOTE: O_DIRECT for regular files (not pipes!) is supported out-of-the-box
     * because Tilck has no I/O cache.
     */

    if (flags & O_ASYNC)
        return -EINVAL;

    if ((flags & O_TMPFILE) == O_TMPFILE)
        return -EOPNOTSUPP; /* TODO: Tilck does not support O_TMPFILE yet */

    /* Apply the umask upfront */
    mode &= ~curr->pi->umask;

    if ((ret = duplicate_user_path(path, u_path, MAX_PATH, &written)))
        return ret;

    kmutex_lock(&curr->pi->fslock);

    if ((free_fd = get_free_handle_num(curr->pi)) < 0)
        goto no_fds;

    if ((ret = vfs_open(path, &h, flags, mode)) < 0)
        goto end;

    ASSERT(h != NULL);

    fill_handle_slot(curr->pi, free_fd, h, flags & O_CLOEXEC ? FD_CLOEXEC : 0);
    ret = free_fd;

end:
    kmutex_unlock(&curr->pi->fslock);
    return ret;

no_fds:
    ret = -EMFILE;
    goto end;
}

long sys_openat(int dfd, const char *u_path, int flags, mode_t mode)
{
    // TODO: Add full support for openat()

    if (dfd == AT_FDCWD)
        return sys_open(u_path, flags, mode);

    return -ENOSYS;
}

int sys_creat(const char *u_path, mode_t mode)
{
    return sys_open(u_path, O_CREAT | O_WRONLY | O_TRUNC, mode);
}

int sys_unlink(const char *u_path)
{
    int ret;
    size_t written = 0;
    struct task *curr = get_curr_task();
    char *path = curr->args_copybuf;

    if ((ret = duplicate_user_path(path, u_path, MAX_PATH, &written)))
        return ret;

    return vfs_unlink(path);
}

long sys_unlinkat(int dfd, const char *pathname, int flag)
{
    //TODO: Add support for fully unlinkat() features

    if (dfd == AT_FDCWD && flag == 0)
        return sys_unlink(pathname);

    if (dfd == AT_FDCWD && flag == AT_REMOVEDIR)
        return sys_rmdir(pathname);

    return -ENOSYS;
}

int sys_rmdir(const char *u_path)
{
    int ret;
    size_t written = 0;
    struct task *curr = get_curr_task();
    char *path = curr->args_copybuf;

    if ((ret = duplicate_user_path(path, u_path, MAX_PATH, &written)))
        return ret;

    return vfs_rmdir(path);
}

int sys_close(int fd)
{
    if (!is_fd_in_valid_range(fd))
        return -EBADF;

    return close_fd(get_curr_proc(), fd);
}

int sys_mkdir(const char *u_path, mode_t mode)
{
    int ret;
    size_t written = 0;
    struct task *curr = get_curr_task();
    char *path = curr->args_copybuf;

    /* Apply the umask upfront */
    mode &= ~curr->pi->umask;

    if ((ret = duplicate_user_path(path, u_path, MAX_PATH, &written)))
        return ret;

    return vfs_mkdir(path, mode);
}

long sys_mkdirat(int dfd, const char *pathname, mode_t mode)
{
    //TODO: Add support for fully mkdirat() features

    if (dfd == AT_FDCWD)
        return sys_mkdir(pathname, mode);

    return -ENOSYS;
}

/*
 * The data system calls describe the caller's buffer with a user cursor and
 * give it to the VFS, which walks its pages before the file is called. The
 * cursor is limited to IO_MAX_PER_CALL bytes, over all its segments, so no
 * call moves more than that; a file of raw memory (VFS_SPFL_RAW_MEMORY) is
 * not bound by it, and its cursor is limited to INT32_MAX bytes instead.
 * Either way, the `int` the calls return cannot overflow, on a 32-bit or a
 * 64-bit target.
 */

/* The most bytes that one data system call moves on `h` */
static inline size_t
io_max_per_call(fs_handle h)
{
    const struct fs_handle_base *hb = h;

    if (hb->spec_flags & VFS_SPFL_RAW_MEMORY)
        return INT32_MAX;

    return IO_MAX_PER_CALL;
}

/* A user cursor over one buffer, limited to what a call moves on `h` */
static void
user_buf_cursor(struct io_cursor *c, fs_handle h, void *u_buf, size_t count)
{
    io_cursor_user(c, u_buf, count);
    io_cursor_limit(c, io_max_per_call(h));
}

int sys_read(int fd, void *u_buf, size_t count)
{
    struct io_cursor c;
    fs_handle h;
    int rc;

    if (!(h = get_fs_handle(fd)))
        return -EBADF;

    user_buf_cursor(&c, h, u_buf, count);
    rc = (int)vfs_read_io(h, &c);
    put_fs_handle(h);
    return rc;
}

int sys_write(int fd, const void *u_buf, size_t count)
{
    struct io_cursor c;
    fs_handle h;
    int rc;

    if (!(h = get_fs_handle(fd)))
        return -EBADF;

    user_buf_cursor(&c, h, (void *)u_buf, count);
    rc = (int)vfs_write_io(h, &c);
    put_fs_handle(h);
    return rc;
}

int sys_pread64(int fd, void *u_buf, size_t count, s64 off)
{
    struct io_cursor c;
    fs_handle h;
    int rc;

    if (off < 0 || off > OFFT_MAX)
        return -EINVAL;

    if (!(h = get_fs_handle(fd)))
        return -EBADF;

    user_buf_cursor(&c, h, u_buf, count);
    rc = (int)vfs_pread_io(h, &c, (offt)off);
    put_fs_handle(h);
    return rc;
}

int sys_pwrite64(int fd, const void *u_buf, size_t count, s64 off)
{
    struct io_cursor c;
    fs_handle h;
    int rc;

    if (off < 0 || off > OFFT_MAX)
        return -EINVAL;

    if (!(h = get_fs_handle(fd)))
        return -EBADF;

    user_buf_cursor(&c, h, (void *)u_buf, count);
    rc = (int)vfs_pwrite_io(h, &c, (offt)off);
    put_fs_handle(h);
    return rc;
}

int sys_ioctl(int fd, ulong request, void *argp)
{
    fs_handle handle = get_fs_handle(fd);
    int rc;

    if (!handle)
        return -EBADF;

    rc = vfs_ioctl(handle, request, argp);
    put_fs_handle(handle);
    return rc;
}

/*
 * Copies the segments of a readv() or writev() into the task's args_copybuf
 * and builds a user cursor over the copy, limited to what a call moves on `h`
 * over all the segments.
 */
static int
user_segs_cursor(struct io_cursor *c,
                 fs_handle h,
                 const struct iovec *u_iov,
                 int u_iovcnt)
{
    const u32 iovcnt = (u32) u_iovcnt;
    struct task *curr = get_curr_task();
    struct iovec *iov = (void *)curr->args_copybuf;
    int rc;

    if (u_iovcnt <= 0)
        return -EINVAL;

    if (iovcnt > ARGS_COPYBUF_SIZE / sizeof(struct iovec))
        return -EINVAL; /* too many: from now on, their size cannot wrap */

    if (copy_from_user(iov, u_iov, sizeof(struct iovec) * iovcnt))
        return -EFAULT;

    if ((rc = io_cursor_user_segs(c, iov, iovcnt)))
        return rc;

    io_cursor_limit(c, io_max_per_call(h));
    return 0;
}

int sys_writev(int fd, const struct iovec *u_iov, int u_iovcnt)
{
    struct io_cursor c;
    fs_handle h;
    int rc;

    if (!(h = get_fs_handle(fd)))
        return -EBADF;

    if (!(rc = user_segs_cursor(&c, h, u_iov, u_iovcnt)))
        rc = (int)vfs_write_io(h, &c);

    put_fs_handle(h);
    return rc;
}

int sys_readv(int fd, const struct iovec *u_iov, int u_iovcnt)
{
    struct io_cursor c;
    fs_handle h;
    int rc;

    if (!(h = get_fs_handle(fd)))
        return -EBADF;

    if (!(rc = user_segs_cursor(&c, h, u_iov, u_iovcnt)))
        rc = (int)vfs_read_io(h, &c);

    put_fs_handle(h);
    return rc;
}

static int
call_vfs_stat64(const char *u_path,
                struct k_stat64 *u_statbuf,
                bool res_last_sl)
{
    struct k_stat64 statbuf;
    int rc = 0;
    struct task *curr = get_curr_task();
    char *path = curr->args_copybuf;

    rc = copy_str_from_user(path, u_path, MAX_PATH, NULL);

    if (rc < 0)
        return -EFAULT;

    if (rc > 0)
        return -ENAMETOOLONG;

    if ((rc = vfs_stat64(path, &statbuf, res_last_sl)))
        return rc;

    if ((rc = copy_to_user(u_statbuf, &statbuf, sizeof(struct k_stat64))))
        return rc;

    return rc;
}

int sys_stat64(const char *u_path, struct k_stat64 *u_statbuf)
{
    return call_vfs_stat64(u_path, u_statbuf, true);
}

int sys_lstat64(const char *u_path, struct k_stat64 *u_statbuf)
{
    return call_vfs_stat64(u_path, u_statbuf, false);
}

int sys_fstat64(int fd, struct k_stat64 *u_statbuf)
{
    struct k_stat64 statbuf;
    fs_handle h;
    int rc = 0;

    if (!(h = get_fs_handle(fd)))
        return -EBADF;

    rc = vfs_fstat64(h, &statbuf);
    put_fs_handle(h);

    if (rc)
        return rc;

    if ((rc = copy_to_user(u_statbuf, &statbuf, sizeof(struct k_stat64))))
        return rc;

    return rc;
}

long sys_fstatat64(int dfd, const char *filename,
                        struct k_stat64 *statbuf, int flag)
{
    // TODO: Add support for fully fstatat() features

    if (dfd == AT_FDCWD && flag == AT_SYMLINK_NOFOLLOW)
        return sys_lstat64(filename, statbuf);

    if (dfd == AT_FDCWD && flag == 0)
        return sys_stat64(filename, statbuf);

    if (flag == AT_EMPTY_PATH) {

        char first = 0; /* as on Linux, NULL is the same as an empty path */

        if (filename && copy_from_user(&first, filename, sizeof(first)))
            return -EFAULT;

        if (!first)
            return sys_fstat64(dfd, statbuf);
    }

    return -ENOSYS;
}

int sys_symlink(const char *u_target, const char *u_linkpath)
{
    int rc = 0;
    struct task *curr     = get_curr_task();
    char *target        = curr->args_copybuf + (ARGS_COPYBUF_SIZE / 4) * 0;
    char *linkpath      = curr->args_copybuf + (ARGS_COPYBUF_SIZE / 4) * 1;

    STATIC_ASSERT(ARGS_COPYBUF_SIZE / 4 >= MAX_PATH);

    rc = copy_str_from_user(target, u_target, MAX_PATH, NULL);

    if (rc < 0)
        return -EFAULT;

    if (rc > 0)
        return -ENAMETOOLONG;

    rc = copy_str_from_user(linkpath, u_linkpath, MAX_PATH, NULL);

    if (rc < 0)
        return -EFAULT;

    if (rc > 0)
        return -ENAMETOOLONG;

    if (!*target || !*linkpath)
        return -ENOENT; /* target or linkpath is an empty string */

    return vfs_symlink(target, linkpath);
}

long sys_symlinkat(const char *u_oldname,
                   int newdfd, const char *u_newname)
{
    //TODO: Add support for fully symlinkat() features

    if (newdfd == AT_FDCWD)
        return sys_symlink(u_oldname, u_newname);

    return -ENOSYS;
}

int sys_readlink(const char *u_pathname, char *u_buf, size_t u_bufsize)
{
    size_t ret_bs;
    int rc;
    struct task *curr = get_curr_task();
    char *path = curr->args_copybuf + (ARGS_COPYBUF_SIZE / 4) * 0;
    char *buf       = curr->args_copybuf + (ARGS_COPYBUF_SIZE / 4) * 1;

    STATIC_ASSERT(ARGS_COPYBUF_SIZE / 4 >= MAX_PATH);

    if (!u_bufsize)
        return -EINVAL;

    rc = copy_str_from_user(path, u_pathname, MAX_PATH, NULL);

    if (rc < 0)
        return -EFAULT;

    if (rc > 0)
        return -ENAMETOOLONG;

    rc = vfs_readlink(path, buf);

    if (rc < 0)
        return rc;

    ret_bs = (size_t) rc;
    rc = copy_to_user(u_buf, buf, MIN(ret_bs, u_bufsize));

    if (rc < 0)
        return rc;

    return (int) ret_bs;
}

long sys_readlinkat(int dfd, const char *u_pathname,
                    char *u_buf, size_t u_bufsize)
{
    //TODO: Add support for fully readlinkat() features

    if (dfd == AT_FDCWD)
        return sys_readlink(u_pathname, u_buf, u_bufsize);

    return -ENOSYS;
}

int sys_ia32_truncate64(const char *u_path, s64 len)
{
    int rc;
    struct task *curr = get_curr_task();
    char *path = curr->args_copybuf;

    if (len < 0)
        return -EINVAL;

    rc = copy_str_from_user(path, u_path, MAX_PATH, NULL);

    if (rc < 0)
        return -EFAULT;

    if (rc > 0)
        return -ENAMETOOLONG;

    // NOTE: truncating the 64-bit length to a pointer-size integer
    return vfs_truncate(path, (offt)len);
}

int sys_ia32_ftruncate64(int fd, s64 len)
{
    fs_handle h;
    int rc;

    if (!(h = get_fs_handle(fd)))
        return -EBADF;

    // NOTE: truncating the 64-bit length to a pointer-size integer
    rc = vfs_ftruncate(h, (offt)len);
    put_fs_handle(h);
    return rc;
}

int sys_llseek(int fd, size_t off_hi, size_t off_low, u64 *u_result, u32 whence)
{
    fs_handle handle;
    offt new_off;
    u64 res;
    int rc;
    const s64 off64 = (s64)(((u64)off_hi << 32) | off_low);

    STATIC_ASSERT(sizeof(new_off) >= sizeof(offt));

    if (!(handle = get_fs_handle(fd)))
        return -EBADF;

    /*
     * Check if we can handle such an offset. See the definition of `offt`
     * for comments about that.
     */
    if ((offt)off64 == off64)
        new_off = vfs_seek(handle, (offt)off64, (int)whence);
    else
        new_off = -EINVAL;

    put_fs_handle(handle);

    if (new_off < 0)
        return (int) new_off; /* return back vfs_seek's error */

    res = (u64)new_off;

    if ((rc = copy_to_user(u_result, &res, sizeof(res))))
        return rc;

    return 0;
}

/*
 * The offsets here are pointer-sized integers, not offt: on 32-bit systems,
 * this is the old system call, with offsets of 32 bits. A position that does
 * not fit in the returned value is an error, but the file is there anyway.
 */
long sys_lseek(int fd, long offset, u32 whence)
{
    fs_handle handle;
    offt new_off;
    long res;

    if (!(handle = get_fs_handle(fd)))
        return -EBADF;

    new_off = vfs_seek(handle, offset, (int)whence);
    put_fs_handle(handle);
    res = (long)new_off;
    return res == new_off ? res : -EOVERFLOW;
}

int sys_getdents64(int fd, struct linux_dirent64 *u_dirp, u32 buf_size)
{
    fs_handle handle;
    int rc;

    if (!(handle = get_fs_handle(fd)))
        return -EBADF;

    rc = vfs_getdents64(handle, u_dirp, buf_size);
    put_fs_handle(handle);
    return rc;
}

int sys_access(const char *u_path, mode_t mode)
{
    int rc;
    struct task *curr = get_curr_task();
    char *path = curr->args_copybuf;

    if (mode & ~(mode_t)(R_OK | W_OK | X_OK))
        return -EINVAL;

    rc = copy_str_from_user(path, u_path, MAX_PATH, NULL);

    if (rc < 0)
        return -EFAULT;

    if (rc > 0)
        return -ENAMETOOLONG;

    return vfs_access(path, mode);
}

long sys_faccessat(int dfd, const char *u_path, int mode)
{
    //TODO: Add support for fully faccessat() features

    if (dfd == AT_FDCWD)
        return sys_access(u_path, (mode_t)mode);

    return -ENOSYS;
}

/*
 * NOTE: on Tilck, this syscall _can_ return -ENOMEM, while Linux would return
 * -EBADF or -EMFILE in the same case. See the comment below.
 */
int sys_dup2(int oldfd, int newfd)
{
    int rc;
    fs_handle old_h, new_h;
    fs_handle replaced_h = NULL;
    struct task *curr = get_curr_task();

    if (!is_fd_in_valid_range(oldfd))
        return -EBADF;

    if (!is_fd_in_valid_range(newfd))
        return -EBADF;

    kmutex_lock(&curr->pi->fslock);

    /* No need for a reference: nobody empties the slot, until we unlock */
    if (!(old_h = curr->pi->handles[oldfd])) {
        rc = -EBADF;
        goto out;
    }

    if (newfd == oldfd) {
        rc = newfd; /* nothing to do */
        goto out;
    }

    if ((rc = vfs_dup(old_h, &new_h))) {

        /*
         * if (rc == -ENOMEM)
         *    rc = -EBADF;
         *
         * [BE_NICE] Creating a new file handle means allocating memory, no
         * matter if that happens every time like in Tilck or it's deferred
         * using a sort of dynamic array like the Linux kernel does. A memory
         * allocation can always fail, even when that's highly unlikely. In such
         * cases, the kernel _must_ return -ENOMEM.
         *
         * Unfortunately, according to the POSIX standard dup() and dup2()
         * cannot fail with -ENOMEM. Just, it's not part of the POSIX interface
         * and it's not clear to me why. In the Linux kernel, in the
         * out-of-memory case, dup() returns -EMFILE while dup2()
         * returns -EBADF.
         *
         * Tilck tries to be more honest and returns -ENOMEM.
         */
        goto out;
    }

    /*
     * CORNER CASE: In general, the new handle should be available, but the
     * linux kernel allows the user code to pass also an IN-USE handle: in
     * that case the behavior is to just silently close that handle.
     */
    replaced_h = empty_handle_slot(curr->pi, newfd);
    fill_handle_slot(curr->pi, newfd, new_h, 0); /* the flags are not dup-ed */
    rc = newfd;

out:
    kmutex_unlock(&curr->pi->fslock);

    if (replaced_h)
        vfs_close(replaced_h);

    return rc;
}

long sys_dup3(int oldfd, int newfd, int flags)
{
    //TODO: Add support for fully dup3() features

    if (oldfd == newfd)
        return -EINVAL; /* unlike dup2(), and whether it is open or not */

    if (!flags)
        return sys_dup2(oldfd, newfd);

    return -ENOSYS;
}

int sys_dup(int oldfd)
{
    int rc = -EMFILE, free_fd;
    struct process *pi = get_curr_proc();

    kmutex_lock(&pi->fslock);
    {
        free_fd = get_free_handle_num(pi);

        if (is_fd_in_valid_range(free_fd))
            rc = sys_dup2(oldfd, free_fd);
    }
    kmutex_unlock(&pi->fslock);
    return rc;
}

static void debug_print_fcntl_command(int cmd)
{
    switch (cmd) {

        case F_DUPFD:
            printk("fcntl: F_DUPFD\n");
            break;
        case F_DUPFD_CLOEXEC:
            printk("fcntl: F_DUPFD_CLOEXEC\n");
            break;
        case F_GETFD:
            printk("fcntl: F_GETFD\n");
            break;
        case F_SETFD:
            printk("fcntl: F_SETFD\n");
            break;
        case F_GETFL:
            printk("fcntl: F_GETFL\n");
            break;
        case F_SETFL:
            printk("fcntl: F_SETFL\n");
            break;
        case F_SETLK:
            printk("fcntl: F_SETLK\n");
            break;
        case F_SETLKW:
            printk("fcntl: F_SETLKW\n");
            break;
        case F_GETLK:
            printk("fcntl: F_GETLK\n");
            break;

        /* Skipping several other commands */

        default:
            printk("fcntl: unknown command\n");
    }
}

void close_all_handles(struct process *pi)
{
    for (int fd = 0; fd < KRN_MAX_HANDLES; fd++)
        close_fd(pi, fd); /* does nothing, if it's not open */
}

void close_cloexec_handles(struct process *pi)
{
    for (int fd = 0; fd < KRN_MAX_HANDLES; fd++) {
        if (get_fd_flags(pi, fd) == FD_CLOEXEC)
            close_fd(pi, fd);
    }
}

static int do_fcntl(struct fs_handle_base *hb, int fd, int cmd, int arg)
{
    int rc = 0;
    struct task *curr = get_curr_task();

    switch (cmd) {

        case F_DUPFD:

            if (!is_fd_in_valid_range(arg))
                return -EINVAL;

            {
                kmutex_lock(&curr->pi->fslock);
                const int new_fd = get_free_handle_num_ge(curr->pi, arg);
                rc = new_fd < 0 ? -EMFILE : sys_dup2(fd, new_fd);
                kmutex_unlock(&curr->pi->fslock);
                return rc;
            }

        case F_DUPFD_CLOEXEC:

            if (!is_fd_in_valid_range(arg))
                return -EINVAL;

            {
                kmutex_lock(&curr->pi->fslock);
                const int new_fd = get_free_handle_num_ge(curr->pi, arg);
                rc = new_fd < 0 ? -EMFILE : sys_dup2(fd, new_fd);
                if (rc >= 0) {
                    /* dup2 succeeded: it returned the new descriptor */
                    set_fd_flags(curr->pi, new_fd, FD_CLOEXEC);
                }
                kmutex_unlock(&curr->pi->fslock);
                return rc;
            }

        case F_SETFD:
            /* The only flag there is */
            return set_fd_flags(curr->pi, fd, arg & FD_CLOEXEC);

        case F_GETFD:
            return get_fd_flags(curr->pi, fd);

        case F_SETFL:

            /*
             * As open() and pipe2() do: O_ASYNC is refused, as Tilck has no
             * SIGIO. O_DIRECT is implicitly supported, as Tilck has no I/O
             * cache, but not for pipes: there, it means the "packet" mode,
             * which Tilck does not support.
             */

            if (arg & O_ASYNC)
                return -EINVAL;

            if ((arg & O_DIRECT) && is_pipe_handle(hb))
                return -EINVAL;

            /*
             * No need for the lock of the handle: the bits that are kept never
             * change, and the store is a single one. A read() that is waiting
             * must not delay this, and it looks at the flags just once.
             */
            const int unchangeable = hb->fl_flags & ~FCNTL_CHANGEABLE_FL;
            hb->fl_flags = (arg & FCNTL_CHANGEABLE_FL) | unchangeable;
            break;

        case F_GETFL:
            return hb->fl_flags;

        case F_GETLK:
        case F_SETLK:
        case F_SETLKW:
        case F_OFD_GETLK:
        case F_OFD_SETLK:
        case F_OFD_SETLKW:

#if defined(__i386__)
        case FCNTL_GETLK_OFF32:
        case FCNTL_SETLK_OFF32:
        case FCNTL_SETLKW_OFF32:
#endif

            /* Record locks are not supported */
            return -ENOLCK;

        default:
            printk("WARNING: unknown fcntl() command: %d\n", cmd);
            return -EINVAL;
    }

    return rc;
}

int sys_fcntl64(int fd, int cmd, int arg)
{
    fs_handle h;
    int rc;

    if (!(h = get_fs_handle(fd)))
        return -EBADF;

    rc = do_fcntl(h, fd, cmd, arg);
    put_fs_handle(h);
    return rc;
}

static int
do_chown(const char *u_path, int owner, int group, bool reslink)
{
    int rc;
    struct task *curr = get_curr_task();
    char *path = curr->args_copybuf;

    rc = copy_str_from_user(path, u_path, MAX_PATH, NULL);

    if (rc < 0)
        return -EFAULT;

    if (rc > 0)
        return -ENAMETOOLONG;

    return vfs_chown(path, owner, group, reslink);
}

int sys_chown(const char *u_path, int owner, int group)
{
    return do_chown(u_path, owner, group, true);
}

int sys_lchown(const char *u_path, int owner, int group)
{
    return do_chown(u_path, owner, group, false);
}

int sys_fchown(int fd, uid_t owner, gid_t group)
{
    struct fs_handle_base *hb = get_fs_handle(fd);
    int rc;

    if (!hb)
        return -EBADF;

    if (!(hb->fs->flags & VFS_FS_RW))
        rc = -EROFS;
    else
        rc = (owner == 0 && group == 0) ? 0 : -EPERM;

    put_fs_handle(hb);
    return rc;
}

long sys_fchownat(int dfd, const char *u_path,
                  int user, int group, int flag)
{
    //TODO: Add support for fully fchownat() features
    if (dfd != AT_FDCWD)
        return -ENOSYS;

    if (flag == 0)
        return sys_chown(u_path, user, group);

    if (flag == AT_SYMLINK_NOFOLLOW)
        return sys_lchown(u_path, user, group);

    return -ENOSYS;
}

int sys_fsync(int fd)
{
    struct fs_handle_base *hb = get_fs_handle(fd);
    int rc;

    if (!hb)
        return -EBADF;

    rc = vfs_fsync(hb);
    put_fs_handle(hb);
    return rc;
}

int sys_fdatasync(int fd)
{
    struct fs_handle_base *hb = get_fs_handle(fd);
    int rc;

    if (!hb)
        return -EBADF;

    rc = vfs_fdatasync(hb);
    put_fs_handle(hb);
    return rc;
}

int sys_syncfs(int fd)
{
    struct fs_handle_base *hb = get_fs_handle(fd);

    if (!hb)
        return -EBADF;

    vfs_syncfs(hb->fs);
    put_fs_handle(hb);
    return 0;
}

int sys_sync(void)
{
    vfs_sync();
    return 0;
}

int sys_chmod(const char *u_path, mode_t mode)
{
    int rc;
    struct task *curr = get_curr_task();
    char *path = curr->args_copybuf;

    rc = copy_str_from_user(path, u_path, MAX_PATH, NULL);

    if (rc < 0)
        return -EFAULT;

    if (rc > 0)
        return -ENAMETOOLONG;

    return vfs_chmod(path, mode);
}

int sys_fchmod(int fd, mode_t mode)
{
    struct fs_handle_base *hb = get_fs_handle(fd);
    int rc;

    if (!hb)
        return -EBADF;

    if (!(hb->fs->flags & VFS_FS_RW))
        rc = -EROFS;
    else
        rc = vfs_fchmod(hb, mode);

    put_fs_handle(hb);
    return rc;
}

long sys_fchmodat(int dfd, const char *u_path, mode_t mode)
{
    //TODO: Add support for fully fchmodat() features

    if (dfd == AT_FDCWD)
        return sys_chmod(u_path, mode);

    return -ENOSYS;
}

static int
call_rename_or_link(const char *u_oldpath,
                    const char *u_newpath,
                    int (*vfs_func)(const char *, const char *))
{
    int rc1, rc2;
    struct task *curr = get_curr_task();
    char *oldpath = curr->args_copybuf;
    char *newpath = curr->args_copybuf + MAX_PATH;

    STATIC_ASSERT(ARGS_COPYBUF_SIZE >= 2 * MAX_PATH);

    rc1 = copy_str_from_user(oldpath, u_oldpath, MAX_PATH, NULL);
    rc2 = copy_str_from_user(newpath, u_newpath, MAX_PATH, NULL);

    if (rc1 < 0 || rc2 < 0)
        return -EFAULT;

    if (rc1 > 0 || rc2 > 0)
        return -ENAMETOOLONG;

    return vfs_func(oldpath, newpath);
}

int sys_rename(const char *u_oldpath, const char *u_newpath)
{
    return call_rename_or_link(u_oldpath, u_newpath, &vfs_rename);
}

long sys_renameat2(int olddfd, const char *oldname,
                   int newdfd, const char *newname, u32 flags)
{
    //TODO: Add support for fully renameat2() features

    if (olddfd == AT_FDCWD && newdfd == AT_FDCWD && !flags)
        return sys_rename(oldname, newname);

    return -ENOSYS;
}

int sys_link(const char *u_oldpath, const char *u_newpath)
{
    return call_rename_or_link(u_oldpath, u_newpath, &vfs_link);
}

long sys_linkat(int olddfd, const char *oldname,
                int newdfd, const char *newname, int flags)
{
    //TODO: Add support for fully linkat() features

    if (olddfd == AT_FDCWD && newdfd == AT_FDCWD && !flags)
        return sys_link(oldname, newname);

    return -ENOSYS;
}

int sys_pipe(int u_pipefd[2])
{
    return sys_pipe2(u_pipefd, 0);
}

int sys_pipe2(int u_pipefd[2], int flags)
{
    int fds[2];
    const u8 fd_flags = flags & O_CLOEXEC ? FD_CLOEXEC : 0;
    struct fs_handle_base *read_h = NULL;
    struct fs_handle_base *write_h = NULL;
    struct pipe *p = NULL;
    int ret = 0;
    struct task *curr = get_curr_task();

    if (flags & O_DIRECT)
        return -EINVAL;

    if (flags & O_NONBLOCK)
        return -EINVAL;

    kmutex_lock(&curr->pi->fslock);

    if (!(p = create_pipe())) {

        /*
         * [BE_NICE] According to the POSIX standard, pipe() cannot fail with
         * -ENOMEM. However, it can fail with -ENFILE or -EMFILE, both of which
         * are about numeric limits, system-wide or per-process, it doesn't
         * matter. Also -ENFILE might mean, according to POSIX, that:
         *
         * << The user hard limit on memory that can be allocated for pipes has
         *    been reached and the caller is not privileged. >>
         *
         * That implies that there _must be_ such a hard limit and, because we
         * cannot fail with -ENOMEM, such memory for pipes must be also
         * allocated in advance, which is very bad practically.
         *
         * The situation is similar to the case of dup() and dup2() [see the
         * comment in sys_dup2()] and what the Linux kernel does in case of real
         * out-of-memory it's simply lying by failing with -ENFILE here.
         *
         * Tilck tries to be more honest even at the price of breaking a little
         * the POSIX standard, by returning -ENOMEM here.
         */
        goto no_mem;
    }

    if ((fds[0] = get_free_handle_num(curr->pi)) < 0)
        goto no_fds;

    if (!(read_h = pipe_create_read_handle(p)))
        goto fault;

    fill_handle_slot(curr->pi, fds[0], read_h, fd_flags);

    if ((fds[1] = get_free_handle_num(curr->pi)) < 0)
        goto no_fds;

    if (!(write_h = pipe_create_write_handle(p)))
        goto fault;

    fill_handle_slot(curr->pi, fds[1], write_h, fd_flags);

    if ((ret = copy_to_user(u_pipefd, fds, sizeof(fds))))
        goto err_end;

end:
    kmutex_unlock(&curr->pi->fslock);
    return ret;

err_end:

    if (read_h) {
        empty_handle_slot(curr->pi, fds[0]);
        kfs_destroy_handle((void *)read_h);
    }

    if (write_h) {
        empty_handle_slot(curr->pi, fds[1]);
        kfs_destroy_handle((void *)write_h);
    }

    if (p) {
        destroy_pipe(p);
    }

    goto end;

fault:
    ret = -EFAULT;
    goto err_end;

no_mem:
    ret = -ENOMEM;
    goto err_end;

no_fds:
    ret = -EMFILE;
    goto err_end;
}

