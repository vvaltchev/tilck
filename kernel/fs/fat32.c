/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/string_util.h>

#include <tilck/kernel/fs/fat32.h>
#include <tilck/kernel/fs/vfs.h>
#include <tilck/kernel/io_cursor.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/datetime.h>
#include <tilck/kernel/user.h>

#include <dirent.h> // system header

int fat_mmap(struct user_mapping *um, pdir_t *pdir, int flags);
int fat_munmap(struct user_mapping *um, void *vaddrp, size_t len);
int fat_ramdisk_prepare_for_mmap(struct fat_hdr *hdr, size_t *rd_size_ref);

/*
 * Moves `chain`, a position in the chain of the file `h`, to the cluster number
 * `idx` of the file, from 0. The chain can be followed only forward, so a move
 * back starts from the first cluster. The first move starts from there too: a
 * zeroed `chain` is at no cluster.
 *
 * Returns -EIO if the image is damaged and there is no way to that cluster. In
 * that case, `chain` stays at the last good one.
 */
int
fat_goto_cluster(struct fatfs_handle *h, struct fat_chain *chain, u32 idx)
{
    const struct fat_fs_device_data *const d = h->fs->device_data;

    if (!chain->clu || idx < chain->idx) {
        if (!fat_chain_begin(&d->vol, chain, fat_get_first_cluster(h->e)))
            return -EIO;
    }

    while (chain->idx < idx) {
        if (fat_chain_next(&d->vol, chain) <= 0)
            return -EIO;
    }

    return 0;
}

STATIC ssize_t
fat_read(fs_handle handle, struct io_cursor *c, offt *pos)
{
    struct fatfs_handle *h = (struct fatfs_handle *) handle;
    struct fat_fs_device_data *d = h->fs->device_data;
    offt fsize = (offt)h->e->DIR_FileSize;
    offt written_to_buf = 0;

    /*
     * pread() has a position of its own, and does not have the lock of the
     * handle: it cannot even look at the chain there, that another read() can
     * be moving. It starts from the first cluster.
     */
    struct fat_chain pread_chain = {0};
    struct fat_chain *const chain =
        pos == &h->h_fpos ? &h->chain : &pread_chain;

    if (h->e->directory)
        return -EISDIR;

    /* At the end of the file, or past it, there is nothing to read */
    while (c->left && *pos < fsize) {

        char *data;
        size_t n;
        const u32 file_off     = (u32)*pos;    /* the size of a file is a u32 */
        const u32 clu_off      = file_off % d->cluster_size;
        const size_t clu_rem   = d->cluster_size - clu_off;
        const size_t file_rem  = (size_t)(fsize - *pos);
        const size_t to_read   = MIN3(clu_rem, c->left, file_rem);

        if (fat_goto_cluster(h, chain, file_off / d->cluster_size)) {

            /* The next read fails, if there is something to return now */
            return written_to_buf ? (ssize_t)written_to_buf : -EIO;
        }

        data = fat_get_pointer_to_cluster_data(d->vol.hdr, chain->clu);
        n = io_copy_to(c, data + clu_off, to_read);
        written_to_buf += (offt)n;
        *pos += (offt)n;

        if (n < to_read)
            break; /* the caller's memory took fewer bytes: stop here */
    }

    return (ssize_t)written_to_buf;
}

static offt
fat_seek_dir(struct fatfs_handle *fh, offt off, int whence)
{
    const offt new_pos = vfs_get_new_dir_pos(fh, off, whence);

    if (new_pos < 0)
        return new_pos;

    fh->dir_pos = new_pos; /* the VFS skips the entries before it */
    return new_pos;
}

STATIC offt
fat_seek(fs_handle handle, offt off, int whence)
{
    struct fatfs_handle *fh = handle;
    offt new_pos;

    if (fh->e->directory)
        return fat_seek_dir(fh, off, whence);

    switch (whence) {

        case SEEK_SET:
            new_pos = off;
            break;

        case SEEK_END:
            new_pos = (offt) fh->e->DIR_FileSize + off;
            break;

        case SEEK_CUR:
            new_pos = fh->h_fpos + off;
            break;

        default:
            return -EINVAL;
    }

    /* Before the start, or past OFFT_MAX, where the sum wraps around */
    if (new_pos < 0)
        return -EINVAL;

    /* As on Linux, also past the end. The next read goes to its cluster */
    fh->h_fpos = new_pos;
    return new_pos;
}

/*
 * The fields of a date can have values that make no sense, and 0 as month and
 * day when there is no date at all: take the closest value in the range.
 *
 * `hundredths` goes up to 199: as the seconds are stored in units of two, the
 * odd second is there.
 */
struct datetime
fat_datetime_to_regular_datetime(u16 date, u16 time, u8 hundredths)
{
    const u32 day   = date & 0b11111;            // 5 bits: [0..4]
    const u32 month = (date >> 5) & 0b1111;      // 4 bits: [5..8]
    const u32 year  = (date >> 9) & 0b1111111;   // 7 bits: [9..15]

    const u32 sec   = (time & 0b11111) * 2u;     // 5 bits: [0..4]
    const u32 min   = (time >> 5) & 0b111111;    // 6 bits: [5..10]
    const u32 hour  = (time >> 11) & 0b11111;    // 5 bits: [11..15]

    return (struct datetime) {
        .sec   = (u8)MIN(sec + hundredths / 100u, 59u),
        .min   = (u8)MIN(min, 59u),
        .hour  = (u8)MIN(hour, 23u),
        .day   = (u8)MAX(day, 1u),
        .month = (u8)CLAMP(month, 1u, 12u),
        .year  = (u16)(1980 + year),
    };
}

/*
 * The number of an inode is the offset of its entry in the volume. A directory
 * has many entries: the one in its parent, its own ".", and the ".." of each of
 * its children. What they have in common is the first cluster, so the number is
 * the offset of that one, where the "." is: no file can have the same.
 *
 * The root has no entry, and is not always in a cluster: it gets a number that
 * is not the offset of any entry. An entry that should be of a directory, but
 * leads to none because it's damaged, has just its own offset.
 */
static tilck_ino_t
fat_entry_to_inode(struct fat_fs_device_data *d, struct fat_entry *e)
{
    struct fat_hdr *const hdr = d->vol.hdr;
    u32 clu;

    if (!e->directory || !fat_get_dir_cluster(&d->vol, e, &clu))
        return (tilck_ino_t)((ulong)e - (ulong)hdr);

    if (!clu)
        return 1;

    return (tilck_ino_t)fat_get_sector_for_cluster(hdr, clu) *
           fat_get_sector_size(hdr);
}

STATIC int
fat_stat(struct mnt_fs *fs,
         vfs_inode_ptr_t i,
         struct k_stat64 *statbuf)
{
    struct fat_fs_device_data *d = fs->device_data;
    struct datetime crt_time, wrt_time;
    struct fat_entry *e = i;
    u32 clusters;

    if (!e)
        return -ENOENT;

    bzero(statbuf, sizeof(struct k_stat64));

    /* A file takes whole clusters */
    clusters = e->DIR_FileSize / d->cluster_size;

    if (e->DIR_FileSize % d->cluster_size)
        clusters++;

    statbuf->st_dev = fs->device_id;
    statbuf->st_ino = fat_entry_to_inode(d, e);
    statbuf->st_mode = 0777;
    statbuf->st_nlink = 1;
    statbuf->st_uid = 0; /* root */
    statbuf->st_gid = 0; /* root */
    statbuf->st_rdev = 0; /* device ID, if a special file */
    statbuf->st_size = e->DIR_FileSize;
    statbuf->st_blksize = 4096;
    statbuf->st_blocks = (s64)clusters * (d->cluster_size / 512);

    if (e->directory) {

        /* The read-only attribute does not forbid to write in a directory */
        statbuf->st_mode |= S_IFDIR;

    } else {

        statbuf->st_mode |= S_IFREG;

        if (e->readonly)
            statbuf->st_mode &= ~0222u;
    }

    crt_time =
        fat_datetime_to_regular_datetime(e->DIR_CrtDate,
                                         e->DIR_CrtTime,
                                         e->DIR_CrtTimeTenth);

    wrt_time =
        fat_datetime_to_regular_datetime(e->DIR_WrtDate,
                                         e->DIR_WrtTime,
                                         0 /* No WrtTimeTenth */);

    /*
     * Narrowing to k_timespec32::tv_sec is part of the Y2038
     * limitation of struct k_stat64 -- see the comment on the
     * struct declaration in include/tilck/kernel/sys_types.h.
     * Make the cast explicit so -Wshorten-64-to-32 (clang_wconv)
     * doesn't trip on what's a deliberate truncation.
     */
    statbuf->st_ctim.tv_sec = (s32)datetime_to_timestamp(crt_time);
    statbuf->st_ctim.tv_nsec = (e->DIR_CrtTimeTenth % 100) * 10 * MILLION;
    statbuf->st_mtim.tv_sec = (s32)datetime_to_timestamp(wrt_time);
    statbuf->st_atim = statbuf->st_mtim;
    return 0;
}

struct fat_getdents_ctx {

    struct fatfs_handle *fh;
    get_dents_func_cb vfs_cb;
    void *vfs_ctx;
    int rc;
};

static int
fat_getdents_cb(struct fat_hdr *hdr,
                enum fat_type ft,
                struct fat_entry *entry,
                const char *long_name,
                void *arg)
{
    char short_name[FAT_SHORT_NAME_BUF_SIZE];
    struct vfs_dent64 dent;
    const char *entname = long_name;
    struct fat_getdents_ctx *ctx = arg;

    if (!long_name) {

        if (!fat_get_short_name(entry, short_name))
            return 0; /* damaged entry: skip it */

        entname = short_name;
    }

    dent = (struct vfs_dent64) {
        .ino  = fat_entry_to_inode(ctx->fh->fs->device_data, entry),
        .type = entry->directory ? VFS_DIR : VFS_FILE,
        .name_len = (u16)(strlen(entname) + 1),
        .name = entname,
    };

    /* Any value but 0 stops the walk: it's for the VFS, not for fat_walk() */
    ctx->rc = ctx->vfs_cb(&dent, ctx->vfs_ctx);
    return ctx->rc;
}

static int fat_getdents(fs_handle h, get_dents_func_cb cb, void *arg)
{
    struct fat_getdents_ctx ctx;
    struct fat_walk_long_name_ctx walk_ctx;
    struct fat_walk_static_params walk_params;
    u32 clu;
    int rc;
    struct fatfs_handle *fh = h;
    struct fat_fs_device_data *d = fh->fs->device_data;
    const offt old_pos = fh->dir_pos;

    if (!fh->e->directory)
        return -ENOTDIR;

    if (!fat_get_dir_cluster(&d->vol, fh->e, &clu))
        return -EIO;

    ctx = (struct fat_getdents_ctx) {
        .fh = fh,
        .vfs_cb = cb,
        .vfs_ctx = arg,
        .rc = 0,
    };

    walk_params = (struct fat_walk_static_params) {
        .ctx = &walk_ctx,
        .vol = &d->vol,
        .cb = &fat_getdents_cb,
        .arg = &ctx,
    };

    /* The root is the only directory with no "." and ".." on the disk */
    if (!clu) {
        if (fat_getdents_cb(d->vol.hdr, d->vol.type, fh->e, ".", &ctx)  ||
            fat_getdents_cb(d->vol.hdr, d->vol.type, fh->e, "..", &ctx))
        {
            return ctx.rc;
        }
    }

    rc = fat_walk(&walk_params, clu);

    /*
     * If the directory is damaged, give the entries found before the damage: it
     * is the next call, which finds none, that fails.
     */
    if (rc < 0)
        return fh->dir_pos > old_pos ? 0 : -EIO;

    return ctx.rc;
}

STATIC void fat_exclusive_lock(struct mnt_fs *fs)
{
    if (!(fs->flags & VFS_FS_RW))
        return; /* read-only: no lock is needed */

    NOT_IMPLEMENTED();
}

STATIC void fat_exclusive_unlock(struct mnt_fs *fs)
{
    if (!(fs->flags & VFS_FS_RW))
        return; /* read-only: no lock is needed */

    NOT_IMPLEMENTED();
}

STATIC void fat_shared_lock(struct mnt_fs *fs)
{
    if (!(fs->flags & VFS_FS_RW))
        return; /* read-only: no lock is needed */

    NOT_IMPLEMENTED();
}

STATIC void fat_shared_unlock(struct mnt_fs *fs)
{
    if (!(fs->flags & VFS_FS_RW))
        return; /* read-only: no lock is needed */

    NOT_IMPLEMENTED();
}

STATIC ssize_t
fat_write(fs_handle handle, struct io_cursor *c, offt *pos)
{
    struct fatfs_handle *h = (struct fatfs_handle *) handle;
    struct mnt_fs *fs = h->fs;

    if (h->e->directory)
        return -EISDIR;

    if (!(fs->flags & VFS_FS_RW))
        return -EBADF; /* read-only file system: can't write */

    NOT_IMPLEMENTED();
}

STATIC int fat_ioctl(fs_handle h, ulong request, void *arg)
{
    return -EINVAL;
}

static const struct file_ops static_ops_fat =
{
    .read = fat_read,
    .seek = fat_seek,
    .write = fat_write,
    .ioctl = fat_ioctl,
    .mmap = fat_mmap,
    .munmap = fat_munmap,
};

STATIC int
fat_open(struct vfs_path *p, fs_handle *out, int fl, mode_t mode)
{
    struct fatfs_handle *h;
    struct mnt_fs *fs = p->fs;
    struct fat_fs_path *fp = (struct fat_fs_path *)&p->fs_path;
    struct fat_entry *e = fp->entry;
    struct fat_fs_device_data *d = fs->device_data;

    if (!e) {

        if (!(fs->flags & VFS_FS_RW))
            if (fl & O_CREAT)
                return -EROFS;

        return -ENOENT;
    }

    if ((fl & O_CREAT) && (fl & O_EXCL))
        return -EEXIST;

    if (!(fs->flags & VFS_FS_RW))
        if (fl & (O_WRONLY | O_RDWR))
            return -EROFS;

    if (!(h = vfs_create_new_handle(fs, &static_ops_fat)))
        return -ENOMEM;

    h->e = e;
    h->h_fpos = 0;

    if (d->mmap_support)
        h->spec_flags = VFS_SPFL_MMAP_SUPPORTED;

    *out = h;
    return 0;
}

static inline void
fat_get_root_entry(struct fat_fs_device_data *d, struct fat_fs_path *fp)
{
    *fp = (struct fat_fs_path) {
        .entry            = &d->root_entry,
        .parent_entry     = &d->root_entry,
        .unused           = NULL,
        .type             = VFS_DIR,
    };
}

static void
fat_get_entry(struct mnt_fs *fs,
              void *dir_inode,
              const char *name,
              ssize_t name_len,
              struct fs_path *fs_path)
{
    struct fat_walk_static_params walk_params;
    struct fat_entry *dir_entry;
    struct fat_entry *res;
    struct fat_search_ctx ctx;
    struct fat_fs_device_data *d = fs->device_data;
    struct fat_fs_path *fp = (struct fat_fs_path *)fs_path;
    enum vfs_entry_type type = VFS_NONE;
    u32 clu;

    if (!dir_inode && !name)               // both dir_inode and name are NULL:
        return fat_get_root_entry(d, fp);  // getting a path to the root dir

    dir_entry = dir_inode ? dir_inode : &d->root_entry;

    if (UNLIKELY(dir_entry == &d->root_entry))
        if (is_dot_or_dotdot(name, (int)name_len))
            return fat_get_root_entry(d, fp);

    walk_params = (struct fat_walk_static_params) {
        .ctx = &ctx.walk_ctx,
        .vol = &d->vol,
        .cb = &fat_search_entry_cb,
        .arg = &ctx,
    };

    /*
     * If the directory is damaged, and the name is not in what can be read of
     * it, there is no entry: the VFS does not expect errors from here.
     */
    fat_init_search_ctx(&ctx, name, true);

    if (fat_get_dir_cluster(&d->vol, dir_entry, &clu))
        fat_walk(&walk_params, clu);

    res = !ctx.not_dir ? ctx.result : NULL;

    if (res) {

        type = res->directory ? VFS_DIR : VFS_FILE;

        if (res->directory && fat_get_dir_cluster(&d->vol, res, &clu) && !clu)
            res = &d->root_entry; /* the ".." of a directory in the root */
    }

    *fp = (struct fat_fs_path) {
        .entry         = res,
        .parent_entry  = dir_entry,
        .unused        = NULL,
        .type          = type,
    };
}

static vfs_inode_ptr_t fat_get_inode(fs_handle h)
{
    return ((struct fatfs_handle *)h)->e;
}

static int fat_retain_inode(struct mnt_fs *fs, vfs_inode_ptr_t inode)
{
    if (fs->flags & VFS_FS_RW)
        NOT_IMPLEMENTED();

    return 1;
}

static int fat_release_inode(struct mnt_fs *fs, vfs_inode_ptr_t inode)
{
    if (fs->flags & VFS_FS_RW)
        NOT_IMPLEMENTED();

    return 1;
}

static const struct fs_ops static_fsops_fat =
{
    .get_inode = fat_get_inode,
    .open = fat_open,
    .getdents = fat_getdents,
    .unlink = NULL,
    .mkdir = NULL,
    .rmdir = NULL,
    .truncate = NULL,
    .stat = fat_stat,
    .chmod = NULL,
    .get_entry = fat_get_entry,
    .rename = NULL,
    .link = NULL,
    .retain_inode = fat_retain_inode,
    .release_inode = fat_release_inode,

    .fs_exlock = fat_exclusive_lock,
    .fs_exunlock = fat_exclusive_unlock,
    .fs_shlock = fat_shared_lock,
    .fs_shunlock = fat_shared_unlock,
};

struct mnt_fs *fat_mount_ramdisk(void *vaddr, size_t rd_size, u32 flags)
{
    struct fat_fs_device_data *d;
    struct fat_volume vol;
    struct mnt_fs *fs;
    const char *err;
    bool mmap_support;

    if (flags & VFS_FS_RW)
        panic("fat_mount_ramdisk: r/w mode is NOT currently supported");

    if ((err = fat_check_header(vaddr, rd_size)))
        goto bad_image;

    /* This might move the clusters: open the volume only after it */
    mmap_support = !fat_ramdisk_prepare_for_mmap(vaddr, &rd_size);

    if ((err = fat_open_volume(&vol, vaddr, rd_size)))
        goto bad_image;

    d = kzalloc_obj(struct fat_fs_device_data);

    if (!d)
        return NULL;

    d->vol = vol;
    d->cluster_size = fat_get_cluster_size(vol.hdr);
    d->mmap_support = mmap_support;

    /* Its first cluster is 0, as for any ".." that leads to the root */
    d->root_entry.directory = 1;
    memcpy(d->root_entry.DIR_Name,
           FAT_DIR_DOT_DOT,
           sizeof(d->root_entry.DIR_Name));

    fs = create_fs_obj("fat",
                       &static_fsops_fat,
                       d,
                       flags | VFS_FS_RQ_DE_SKIP);

    if (!fs) {
        kfree_obj(d, struct fat_fs_device_data);
        return NULL;
    }

    return fs;

bad_image:
    printk("ERROR: cannot mount a FAT ramdisk: %s\n", err);
    return NULL;
}

void fat_umount_ramdisk(struct mnt_fs *fs)
{
    kfree_obj(fs->device_data, struct fat_fs_device_data);
    destory_fs_obj(fs);
}
