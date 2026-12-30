/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/string_util.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/fs/devfs.h>
#include <tilck/kernel/fs/vfs.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/list.h>
#include <tilck/kernel/datetime.h>
#include <tilck/kernel/user.h>
#include <tilck/kernel/sync.h>
#include <tilck/kernel/rwlock.h>
#include <tilck/kernel/paging.h>

#include <dirent.h> // system header

static struct mnt_fs *devfs;

/*
 * Guards the modification time of the files and of the directory: a copy of it
 * has 12 or 16 bytes, and nobody has to read one half of the old time and one
 * half of the new one. It's one for all of them, as a struct devfs_file with a
 * lock inside would take 128 bytes on i386, and not 64.
 */
static struct preempt_lock devfs_mtime_lock = STATIC_PREEMPT_LOCK(LRANK_LEAF);

/*
 * Registered drivers.
 */
static struct driver_info *drivers[32];
static u32 drivers_count;

/* The first entries of the directory: they are not in its list of files */
static const char *const devfs_dot_entries[] = { ".", ".." };

struct mnt_fs *
get_devfs(void)
{
    return devfs;
}

struct driver_info *
get_driver_info(u16 major)
{
    for (int i = 0; i < ARRAY_SIZE(drivers) && drivers[i]; i++) {
        if (drivers[i]->major == major)
            return drivers[i];
    }

    return NULL;
}

/*
 * Registers the driver described by 'info'.
 * Returns driver's major number.
 */
int
register_driver(struct driver_info *info, int arg_major)
{
    u16 major;

    /* Be sure there's always enough space. */
    VERIFY(drivers_count < ARRAY_SIZE(drivers) - 1);

    if (arg_major < 0) {

        major = 900; /* Dynamic major start */

        for (int i = 0; i < ARRAY_SIZE(drivers) && drivers[i]; i++) {
            if (drivers[i]->major == major)
                major++;
        }

    } else {

        major = (u16) arg_major;

        if (get_driver_info(major))
            panic("Duplicate major number: %d", major);
    }

    info->major = major;
    drivers[drivers_count++] = info;
    return major;
}

struct devfs_dir {

    /*
     * Yes, sub-directories are NOT supported by devfs. The whole filesystem is
     * just one flat directory.
     */
    enum vfs_entry_type type;     /* Must be FIRST, because of devfs_file */
    struct devfs_attrs attrs;
    struct list files_list;
    tilck_ino_t inode;
};

struct devfs_data {

    struct devfs_dir root_dir;
    struct rwlock_wp rwlock;
    time_t wrt_time;
    tilck_ino_t next_inode;
};

static inline tilck_ino_t
devfs_get_next_inode(struct devfs_data *d)
{
    return d->next_inode++;
}

/* The attributes of an inode: a file or the directory */
static struct devfs_attrs *
devfs_get_attrs(vfs_inode_ptr_t i)
{
    struct devfs_file *f = i;
    struct devfs_dir *dir = i;

    return f->type == VFS_DIR ? &dir->attrs : &f->attrs;
}

static void
devfs_init_attrs(struct devfs_data *d, struct devfs_attrs *attrs, mode_t perms)
{
    *attrs = (struct devfs_attrs) {
        .perms = perms,
        .mtime = { .tv_sec = d->wrt_time },
    };
}

int
create_dev_file(const char *filename, u16 major, u16 minor, void **devfile)
{
    struct driver_info *dinfo;
    struct devfs_data *d;
    struct devfs_file *f;
    int rc;
    struct mnt_fs *fs = devfs;

    ASSERT(devfs != NULL);

    if (!(dinfo = get_driver_info(major)))
        return -EINVAL;

    if (!(f = kzalloc_obj(struct devfs_file)))
        return -ENOMEM;

    d = fs->device_data;

    f->inode = devfs_get_next_inode(d);
    f->name = filename;
    f->dev_major = major;
    f->dev_minor = minor;
    list_node_init(&f->dir_node);
    devfs_init_attrs(d, &f->attrs, 0666);

    rc = dinfo->create_dev_file(minor, &f->type, &f->nfo);

    if (rc < 0) {
        kfree_obj(f, struct devfs_file);
        return rc;
    }

    if (f->type != VFS_CHAR_DEV && f->type != VFS_BLOCK_DEV) {

        printk("ERROR: driver %s tried to create %s with type: %d\n",
               dinfo->name, filename, f->type);

        kfree_obj(f, struct devfs_file);
        return -EINVAL;
    }

    list_add_tail(&d->root_dir.files_list, &f->dir_node);

    if (devfile)
        *devfile = f;

    return 0;
}

static ssize_t
devfs_dir_read(fs_handle h, struct io_cursor *c, offt *pos)
{
    return -EISDIR;
}

static ssize_t
devfs_dir_write(fs_handle h, struct io_cursor *c, offt *pos)
{
    return -EISDIR;
}

static offt
devfs_dir_seek(fs_handle h, offt off, int whence)
{
    const offt new_pos = vfs_get_new_dir_pos(h, off, whence);
    struct devfs_file *pos;
    struct devfs_handle *dh = h;
    struct devfs_data *d = dh->fs->device_data;
    offt n = ARRAY_SIZE(devfs_dot_entries);

    if (new_pos < 0)
        return new_pos;

    list_for_each_ro(pos, &d->root_dir.files_list, dir_node) {

        if (n >= new_pos)
            break;

        n++;
    }

    dh->dpos = pos; /* the end of the list, if there is no such entry */
    dh->dir_pos = new_pos;
    return new_pos;
}

static int
devfs_dir_ioctl(fs_handle h, ulong request, void *arg)
{
    return -EINVAL;
}

int
devfs_stat(struct mnt_fs *fs, vfs_inode_ptr_t i, struct k_stat64 *statbuf)
{
    struct devfs_file *df = i;
    struct devfs_data *ddata = fs->device_data;
    const struct devfs_attrs *attrs = devfs_get_attrs(i);
    struct k_timespec64 mtime;

    bzero(statbuf, sizeof(struct k_stat64));

    statbuf->st_dev = fs->device_id;

    switch (df->type) {

        case VFS_DIR:
            ASSERT(i == &ddata->root_dir);
            statbuf->st_mode = attrs->perms | S_IFDIR;
            statbuf->st_ino = ddata->root_dir.inode;
            break;

        case VFS_CHAR_DEV:
            statbuf->st_mode = attrs->perms | S_IFCHR;
            statbuf->st_ino = df->inode;
            break;

        default:
            panic("devfs: Invalid dentry type: %d", df->type);
    }

    statbuf->st_nlink = 1;
    statbuf->st_uid = 0; /* root */
    statbuf->st_gid = 0; /* root */

    if (df->type == VFS_CHAR_DEV)
        statbuf->st_rdev = ((u64)df->dev_major << 8) | df->dev_minor;

    statbuf->st_size = 0;
    statbuf->st_blksize = PAGE_SIZE;
    statbuf->st_blocks = 0;

    /*
     * Narrowing to k_timespec32::tv_sec is part of the Y2038
     * limitation of struct k_stat64 -- see the comment on the
     * struct declaration in include/tilck/kernel/sys_types.h.
     * Make the cast explicit so -Wshorten-64-to-32 (clang_wconv)
     * doesn't trip on what's a deliberate truncation.
     */
    statbuf->st_ctim.tv_sec = (s32)ddata->wrt_time;

    preempt_lock_acquire(&devfs_mtime_lock);
    {
        mtime = attrs->mtime; /* not one half of it: see devfs_futimens() */
    }
    preempt_lock_release(&devfs_mtime_lock);

    statbuf->st_mtim = to_stat_timespec(mtime);
    statbuf->st_atim = statbuf->st_mtim;
    return 0;
}

static int
devfs_chmod(struct mnt_fs *fs, vfs_inode_ptr_t i, mode_t mode)
{
    if (mode & 07000)
        return -EPERM; /* the special bits are not supported, as in ramfs */

    devfs_get_attrs(i)->perms = mode & 0777;
    return 0;
}

static int
devfs_futimens(struct mnt_fs *fs,
               vfs_inode_ptr_t i,
               const struct k_timespec64 times[2])
{
    struct devfs_attrs *attrs = devfs_get_attrs(i);

    if (times[1].tv_nsec == UTIME_OMIT)
        return 0;

    preempt_lock_acquire(&devfs_mtime_lock);
    {
        attrs->mtime = times[1];
    }
    preempt_lock_release(&devfs_mtime_lock);
    return 0;
}

static bool
devfs_can_search(struct mnt_fs *fs, vfs_inode_ptr_t dir_inode)
{
    return !!(devfs_get_attrs(dir_inode)->perms & 0100);
}

/* Do the permission bits allow open() with the flags `fl`? */
static bool
devfs_can_open(vfs_inode_ptr_t i, int fl)
{
    const int acc = fl & O_ACCMODE;
    const mode_t to_read = acc != O_WRONLY ? 0400 : 0;
    const mode_t to_write = acc != O_RDONLY ? 0200 : 0;
    const mode_t needed = to_read | to_write;

    return (devfs_get_attrs(i)->perms & needed) == needed;
}

static const struct file_ops static_ops_devfs =
{
    .read = devfs_dir_read,
    .write = devfs_dir_write,
    .seek = devfs_dir_seek,
    .ioctl = devfs_dir_ioctl,
    .mmap = NULL,
    .munmap = NULL,
};

static int
devfs_open_root_dir(struct mnt_fs *fs, fs_handle *out)
{
    struct devfs_handle *h;

    if (!(h = vfs_create_new_handle(fs, &static_ops_devfs)))
        return -ENOMEM;

    h->type = VFS_DIR;
    *out = h;
    return 0;
}

static int
devfs_open_file(struct mnt_fs *fs, struct devfs_file *pos, fs_handle *out)
{
    struct devfs_handle *h;
    int rc;

    if (!(h = vfs_create_new_handle(fs, pos->nfo.fops)))
        return -ENOMEM;

    if (pos->nfo.create_extra) {
        if ((rc = pos->nfo.create_extra(pos->dev_minor, h->extra))) {
            vfs_free_handle(h);
            return rc;
        }
    }

    h->file       = pos;
    h->type       = pos->type;
    h->spec_flags = pos->nfo.spec_flags;

    *out = h;
    return 0;
}

CREATE_FS_PATH_STRUCT(devfs_path, struct devfs_file *, struct devfs_file *);

static int
devfs_open(struct vfs_path *p, fs_handle *out, int fl, mode_t mod)
{
    struct devfs_path *dp = (struct devfs_path *) &p->fs_path;
    int rc;

    if (dp->inode) {

        if ((fl & O_CREAT) && (fl & O_EXCL))
            return -EEXIST;

        if (!devfs_can_open(dp->inode, fl))
            return -EACCES;

        if (dp->type == VFS_DIR)
            return devfs_open_root_dir(p->fs, out);

        rc = devfs_open_file(p->fs, dp->inode, out);

        if (!rc && dp->inode->nfo.on_open)
            dp->inode->nfo.on_open(dp->inode->dev_minor, fl);

        return rc;
    }

    if (fl & O_CREAT)
        return -EROFS;

    return -ENOENT;
}

static void
devfs_on_release(fs_handle h)
{
    struct devfs_handle *devh = h;

    if (devh->type != VFS_DIR) {
        if (devh->file->nfo.destroy_extra)
            devh->file->nfo.destroy_extra(devh->file->dev_minor, devh->extra);
    }
}

static void
devfs_exclusive_lock(struct mnt_fs *fs)
{
    struct devfs_data *d = fs->device_data;
    rwlock_wp_exlock(&d->rwlock);
}

static void
devfs_exclusive_unlock(struct mnt_fs *fs)
{
    struct devfs_data *d = fs->device_data;
    rwlock_wp_exunlock(&d->rwlock);
}

static void
devfs_shared_lock(struct mnt_fs *fs)
{
    struct devfs_data *d = fs->device_data;
    rwlock_wp_shlock(&d->rwlock);
}

static void
devfs_shared_unlock(struct mnt_fs *fs)
{
    struct devfs_data *d = fs->device_data;
    rwlock_wp_shunlock(&d->rwlock);
}

static int
devfs_getdents(fs_handle h, get_dents_func_cb vfs_cb, void *arg)
{
    struct devfs_handle *dh = h;
    struct devfs_data *d = dh->fs->device_data;
    int rc = 0;

    if (dh->type != VFS_DIR)
        return -ENOTDIR;

    /* As in the root of any mounted file system, both are the root itself */
    for (offt i = dh->dir_pos; i < ARRAY_SIZE(devfs_dot_entries); i++) {

        struct vfs_dent64 dent = {
            .ino  = d->root_dir.inode,
            .type = VFS_DIR,
            .name_len = (u16)(strlen(devfs_dot_entries[i]) + 1),
            .name = devfs_dot_entries[i],
        };

        if ((rc = vfs_cb(&dent, arg)))
            return rc;
    }

    if (!dh->dpos) {
        dh->dpos = list_first_obj(
            &d->root_dir.files_list, struct devfs_file, dir_node
        );
    }

    list_for_each_ro_kp(dh->dpos, &d->root_dir.files_list, dir_node) {

        struct vfs_dent64 dent = {
            .ino  = dh->dpos->inode,
            .type = dh->dpos->type,
            .name_len = (u16)(strlen(dh->dpos->name) + 1),
            .name = dh->dpos->name,
        };

        if ((rc = vfs_cb(&dent, arg)))
            break;
    }

    return rc;
}

static void
devfs_get_entry(struct mnt_fs *fs,
                void *dir_inode,
                const char *name,
                ssize_t nl,
                struct fs_path *fs_path)
{
    struct devfs_dir *dir;
    struct devfs_file *pos;
    struct devfs_data *d = fs->device_data;

    if ((!dir_inode && !name) || is_dot_or_dotdot(name, (int)nl)) {

        *fs_path = (struct fs_path) {
            .inode      = &d->root_dir,
            .dir_inode  = &d->root_dir,
            .dir_entry  = NULL,
            .type       = VFS_DIR,
        };

        return;
    }

    dir = dir_inode;
    bzero(fs_path, sizeof(*fs_path));

    list_for_each_ro(pos, &dir->files_list, dir_node) {
        if (!strncmp(pos->name, name, (size_t)nl))
            if (!pos->name[nl])
                break;
    }

    if (&pos->dir_node != (struct list_node *) &dir->files_list) {
        *fs_path = (struct fs_path) {
            .inode         = pos,
            .dir_inode     = dir,
            .dir_entry     = pos,
            .type          = pos->type,
        };
    }
}

static vfs_inode_ptr_t
devfs_get_inode(fs_handle h)
{
    struct devfs_handle *dh = h;
    struct devfs_data *ddata = dh->fs->device_data;

    switch (dh->type) {

        case VFS_DIR:
            return &ddata->root_dir;

        case VFS_CHAR_DEV:
            return dh->file;

        default:
            panic("devfs: Invalid dentry type: %d", dh->type);
    }

    NOT_REACHED();
}

static int
devfs_retain_inode(struct mnt_fs *fs, vfs_inode_ptr_t inode)
{
    /* devfs does not support removal of inodes after boot */
    return 1;
}

static int
devfs_release_inode(struct mnt_fs *fs, vfs_inode_ptr_t inode)
{
    /* devfs does not support removal of inodes after boot */
    return 1;
}

static const struct fs_ops static_fsops_devfs =
{
    .get_inode = devfs_get_inode,
    .can_search = devfs_can_search,
    .open = devfs_open,
    .on_release = devfs_on_release,
    .getdents = devfs_getdents,
    .unlink = NULL,
    .mkdir = NULL,
    .rmdir = NULL,
    .truncate = NULL,
    .stat = devfs_stat,
    .chmod = devfs_chmod,
    .get_entry = devfs_get_entry,
    .rename = NULL,
    .link = NULL,
    .futimens = devfs_futimens,
    .retain_inode = devfs_retain_inode,
    .release_inode = devfs_release_inode,

    .fs_exlock = devfs_exclusive_lock,
    .fs_exunlock = devfs_exclusive_unlock,
    .fs_shlock = devfs_shared_lock,
    .fs_shunlock = devfs_shared_unlock,
};

struct mnt_fs *
create_devfs(void)
{
    struct mnt_fs *fs;
    struct devfs_data *d;

    /* Disallow multiple instances of devfs */
    ASSERT(devfs == NULL);

    if (!(d = kzalloc_obj(struct devfs_data)))
        return NULL;

    fs = create_fs_obj("devfs", &static_fsops_devfs, d, VFS_FS_RW);

    if (!fs) {
        kfree_obj(d, struct devfs_data);
        return NULL;
    }

    d->next_inode = 1;
    d->root_dir.type = VFS_DIR;
    d->root_dir.inode = devfs_get_next_inode(d);
    list_init(&d->root_dir.files_list);
    rwlock_wp_init(&d->rwlock, false, LRANK_FS);
    d->wrt_time = (time_t)get_timestamp();
    devfs_init_attrs(d, &d->root_dir.attrs, 0555);

    return fs;
}

int
devfs_kernel_create_handle_for(void *devfile, fs_handle *out)
{
    return devfs_open_file(devfs, devfile, out);
}

void
devfs_kernel_destory_handle(fs_handle h)
{
    devfs_on_release(h);
    vfs_free_handle(h);
}

void
init_devfs(void)
{
    int rc;

    if ((rc = vfs_mkdir("/dev", 0777)))
        panic("vfs_mkdir(\"/dev\") failed with error: %d", rc);

    devfs = create_devfs();

    if (!devfs)
        panic("Unable to create devfs");

    if ((rc = mp_add(devfs, "/dev/")))
        panic("mp_add() failed with error: %d", rc);
}
