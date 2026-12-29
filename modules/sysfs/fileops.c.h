/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <tilck/common/basic_defs.h>
#include <tilck/common/string_util.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/process_mm.h>
#include <tilck/kernel/io_cursor.h>
#include "sysfs_int.h"

/*
 * The size of a file, for fstat() and SEEK_END: the most data that it can have.
 * For a one-shot file, whose text is made at each read, that is usually more
 * than what it has, as for the text files of Linux's sysfs, all of 4096 bytes.
 */
static offt
sysfs_get_file_size(struct sysfs_inode *i)
{
    const struct sysobj_prop_type *pt = i->file.prop->type;

    if (!pt || pt->buf_type == SYSFS_BUF_STREAM)
        return 0;

    if (pt->buf_type == SYSFS_BUF_ONESHOT)
        return SYSFS_LOAD_STORE_MAX;

    ASSERT(pt->get_buf_sz != NULL);
    return pt->get_buf_sz(i->file.obj, i->file.prop_data);
}

static offt
sysfs_call_load(struct sysobj *obj,
                struct sysobj_prop *prop,
                void *prop_data,
                void *load_buf,
                offt buf_len,
                offt off)
{
    offt rc;

    if (obj->hooks && obj->hooks->pre_load) {

        rc = obj->hooks->pre_load(obj, prop, prop_data);

        if (rc < 0)
            return rc;
    }

    rc = prop->type->load(obj, prop_data, load_buf, buf_len, off);

    if (obj->hooks && obj->hooks->post_load)
        obj->hooks->post_load(obj, prop, prop_data);

    return rc;
}

static offt
sysfs_call_store(struct sysobj *obj,
                 struct sysobj_prop *prop,
                 void *prop_data,
                 void *buf,
                 offt buf_len)
{
    offt rc;

    if (obj->hooks && obj->hooks->pre_store) {

        rc = obj->hooks->pre_store(obj, prop, prop_data);

        if (rc < 0)
            return rc;
    }

    rc = prop->type->store(obj, prop_data, buf, buf_len);

    if (obj->hooks && obj->hooks->post_store)
        obj->hooks->post_store(obj, prop, prop_data);

    return rc;
}

/* The lock of the buffers: who loads, reads, changes or frees one holds it */
static struct kmutex *
sysfs_buf_lock(struct sysfs_handle *h)
{
    struct sysfs_data *d = h->fs->device_data;
    return &d->buf_lock;
}

static int
sysfs_load_data(struct sysfs_handle *h)
{
    struct sysfs_inode *i = h->inode;
    struct sysobj_prop *prop = i->file.prop;
    struct sysobj *obj = i->file.obj;
    void *prop_data = i->file.prop_data;
    void *data;
    offt rc;

    ASSERT(kmutex_is_curr_task_holding_lock(sysfs_buf_lock(h)));
    ASSERT(!h->file.data);
    ASSERT(!h->file.data_len);
    ASSERT(h->file.data_max_len > 0);
    ASSERT(prop->type);

    data = kmalloc((size_t)h->file.data_max_len);

    if (!data)
        return -ENOMEM;

    rc = sysfs_call_load(obj, prop, prop_data, data, h->file.data_max_len, 0);

    if (rc < 0) {
        kfree2(data, (size_t)h->file.data_max_len);
        return (int)rc;
    }

    h->file.data = data;
    h->file.data_len = rc;
    return 0;
}

static void
sysfs_flush_data(struct sysfs_handle *sh)
{
    ASSERT(sh->type == VFS_FILE);

    struct sysfs_inode *i = sh->inode;
    struct sysobj_prop *prop = i->file.prop;
    struct sysobj *obj = i->file.obj;
    void *prop_data = i->file.prop_data;
    offt data_len = sh->file.data_len;
    void *data = sh->file.data;

    ASSERT(kmutex_is_curr_task_holding_lock(sysfs_buf_lock(sh)));
    ASSERT(prop->type);
    ASSERT(sh->file.data_max_len > 0);
    ASSERT(sh->file.data != NULL);

    if (list_is_node_in_list(&sh->file.dirty_node)) {

        /*
         * We have to flush our buffer with a store() operation. We ignore
         * a failure in this case: the handle is not dirty anymore, as it
         * might be the last time that somebody looks at it.
         */
        list_remove(&sh->file.dirty_node);
        list_node_init(&sh->file.dirty_node);
        sysfs_call_store(obj, prop, prop_data, data, data_len);
    }
}

static void
sysfs_free_data(struct sysfs_handle *sh)
{
    /* Reset the data* fields the way sysfs_load_data() expects them */
    ASSERT(kmutex_is_curr_task_holding_lock(sysfs_buf_lock(sh)));
    ASSERT(!list_is_node_in_list(&sh->file.dirty_node));

    kfree2(sh->file.data, (size_t)sh->file.data_max_len);
    sh->file.data = NULL;
    sh->file.data_len = 0;
}

static int
sysfs_fsync(fs_handle h)
{
    struct sysfs_handle *sh = h;
    struct sysobj_prop *prop = sh->inode->file.prop;

    if (prop->type && prop->type->buf_type == SYSFS_BUF_BUFFERED) {

        kmutex_lock(sysfs_buf_lock(sh));
        {
            if (sh->file.data)
                sysfs_flush_data(sh);
        }
        kmutex_unlock(sysfs_buf_lock(sh));
    }

    return 0;
}

/*
 * An immutable file is read in pieces through `buf`, each one loaded at its
 * offset, until the cursor is full or the data ends. Returns the bytes that
 * reached the caller, or load()'s error if it failed before any did.
 */
static offt
sysfs_read_immutable(struct sysfs_handle *sh,
                     struct io_cursor *c,
                     char *buf,
                     size_t buf_sz,
                     offt *pos)
{
    struct sysfs_inode *i = sh->inode;
    offt tot = 0;
    offt rc;
    size_t n;

    while (c->left > 0) {

        const offt piece = (offt)MIN(c->left, buf_sz);

        rc = sysfs_call_load(i->file.obj,
                             i->file.prop,
                             i->file.prop_data,
                             buf,
                             piece,
                             *pos);

        if (rc <= 0)
            return tot ? tot : rc;

        n = io_copy_to(c, buf, (size_t)rc);
        *pos += (offt)n;
        tot += (offt)n;

        if (n < (size_t)rc || rc < piece)
            break;   /* the caller took fewer bytes, or the data ended */
    }

    return tot;
}

/*
 * A one-shot file has no buffer of its own: each read loads the whole text into
 * `buf` and gives the caller the part of it from the position on.
 *
 * The length of the text is kept in `text_len`, for the next read: if it goes
 * on from there, it is at the end of the file. The text is not loaded again, as
 * by now the property might have a longer one, whose tail makes no sense after
 * what the caller has read.
 *
 * A pread() sets it too, and has no lock: that's why it's an atomic. If a text
 * of another length comes, the next read() does not see that it was at the end:
 * it loads the text again, and might return the tail of a longer one.
 */
static offt
sysfs_read_oneshot(struct sysfs_handle *sh,
                   struct io_cursor *c,
                   char *buf,
                   size_t buf_sz,
                   offt *pos)
{
    struct sysfs_inode *i = sh->inode;
    offt rc;
    size_t n;

    if (*pos > 0 && *pos == atomic_load(&sh->file.text_len))
        return 0;

    rc = sysfs_call_load(i->file.obj,
                         i->file.prop,
                         i->file.prop_data,
                         buf,
                         (offt)buf_sz,
                         0);

    if (rc < 0)
        return rc;

    atomic_store(&sh->file.text_len, (int)rc);

    if (*pos >= rc)
        return 0;   /* past the end of the text, after a seek */

    n = io_copy_to(c, buf + *pos, MIN(c->left, (size_t)(rc - *pos)));
    *pos += (offt)n;
    return (offt)n;
}

static offt
sysfs_read_buffered(struct sysfs_handle *sh, struct io_cursor *c, offt *pos)
{
    offt rc, rem;

    if (!sh->file.data) {
        if (sysfs_load_data(sh))
            return 0;   /* no memory for the per-handle buffer */
    }

    rem = sh->file.data_len - *pos;

    if (rem <= 0)
        return 0;   /* at or past the end of the data, after a seek */

    rc = MIN(rem, (offt)c->left);
    rc = (offt)io_copy_to(c, sh->file.data + *pos, (size_t)rc);
    *pos += rc;
    return rc;
}

static ssize_t
sysfs_file_read(fs_handle h, struct io_cursor *c, offt *pos)
{
    struct sysfs_handle *sh = h;
    struct sysfs_inode *i = sh->inode;
    struct sysobj_prop *prop = i->file.prop;
    struct sysobj *obj = i->file.obj;
    void *pd = i->file.prop_data;
    char buf[SYSFS_LOAD_STORE_MAX];
    const offt sz = (offt)MIN(c->left, sizeof(buf));
    offt rc = 0;
    size_t n;

    if (!prop->type || !prop->type->load)
        return 0;

    switch (prop->type->buf_type) {

        case SYSFS_BUF_ONESHOT:

            rc = sysfs_read_oneshot(sh, c, buf, sizeof(buf), pos);
            break;

        case SYSFS_BUF_IMMUTABLE:

            rc = sysfs_read_immutable(sh, c, buf, sizeof(buf), pos);
            break;

        case SYSFS_BUF_BUFFERED:

            kmutex_lock(sysfs_buf_lock(sh));
            {
                rc = sysfs_read_buffered(sh, c, pos);
            }
            kmutex_unlock(sysfs_buf_lock(sh));
            break;

        case SYSFS_BUF_STREAM:

            /*
             * Stream mode: call load() afresh on every read(), don't
             * advance *pos, never report EOF. The load() implementation
             * may block. What it loads is consumed: if the copy to the
             * caller fails, it is lost, and the property hears of it.
             */
            rc = sysfs_call_load(obj, prop, pd, buf, sz, 0);

            if (rc <= 0)
                break;

            n = io_copy_to(c, buf, (size_t)rc);

            if (n < (size_t)rc && prop->type->on_undelivered)
                prop->type->on_undelivered(obj, pd, buf, rc, (offt)n);

            rc = (offt)n;
            break;
    }

    return (ssize_t)rc;
}

static offt
sysfs_write_buffered(struct sysfs_handle *sh, struct io_cursor *c, offt *pos)
{
    struct sysfs_data *d = sh->fs->device_data;
    offt rc, rem, gap;

    if (!sh->file.data) {
        if (sysfs_load_data(sh))
            return -ENOSPC;   /* no memory for the per-handle buffer */
    }

    rem = sh->file.data_max_len - *pos;

    if (rem <= 0)
        return -EFBIG;   /* at the end of the buffer, or past it */

    rc = MIN(rem, (offt)c->left);
    rc = (offt)io_copy_from(c, sh->file.data + *pos, (size_t)rc);

    if (!rc)
        return 0;   /* nothing arrived: nothing changed */

    /* After a seek, the write can leave a gap past the data: zeroes */
    gap = *pos - sh->file.data_len;

    if (gap > 0)
        bzero(sh->file.data + sh->file.data_len, (size_t)gap);

    *pos += rc;

    if (*pos > sh->file.data_len)
        sh->file.data_len = *pos;

    /* It's there already, if this is not the first write */
    if (!list_is_node_in_list(&sh->file.dirty_node))
        list_add_tail(&d->dirty_handles, &sh->file.dirty_node);

    return rc;
}

static ssize_t
sysfs_file_write(fs_handle h, struct io_cursor *c, offt *pos)
{
    struct sysfs_handle *sh = h;
    struct sysfs_inode *i = sh->inode;
    struct sysobj_prop *prop = i->file.prop;
    struct sysobj *obj = i->file.obj;
    void *pd = i->file.prop_data;
    char buf[SYSFS_LOAD_STORE_MAX];
    offt rc;
    size_t n;

    if (!prop->type || !prop->type->store)
        return -EINVAL;

    switch (prop->type->buf_type) {

        case SYSFS_BUF_ONESHOT:
        case SYSFS_BUF_STREAM:

            /*
             * One-shot: store() called on every write(), with no buffer.
             * Stream: store() called once per write(), no buffering.
             */
            n = io_copy_from(c, buf, MIN(c->left, sizeof(buf)));

            if (c->err)
                return 0;   /* nothing arrived: the copy's error */

            rc = sysfs_call_store(obj, prop, pd, buf, (offt)n);
            break;

        case SYSFS_BUF_IMMUTABLE:

            /*
             * Immutable types should not define a store callback at all,
             * but if one slips through (e.g. a shared prop_type), we
             * explicitly reject the write here for the symmetry with the
             * read path.
             */
            rc = -EINVAL;
            break;

        case SYSFS_BUF_BUFFERED:

            kmutex_lock(sysfs_buf_lock(sh));
            {
                rc = sysfs_write_buffered(sh, c, pos);
            }
            kmutex_unlock(sysfs_buf_lock(sh));
            break;

        default:
            rc = -EINVAL;
            break;
    }

    return (ssize_t)rc;
}

static int
sysfs_file_ioctl(fs_handle h, ulong request, void *arg)
{
    return -EINVAL;
}

static offt
sysfs_file_seek(fs_handle h, offt target_off, int whence)
{
    struct sysfs_handle *sh = h;
    const offt len = sh->file.data_max_len;
    offt new_pos = sh->h_fpos;

    switch (whence) {

        case SEEK_SET:
            new_pos = target_off;
            break;

        case SEEK_CUR:
            new_pos += target_off;
            break;

        case SEEK_END:
            new_pos = len + target_off;
            break;

        default:
            return -EINVAL;
    }

    if (new_pos < 0)
        return -EINVAL;

    sh->h_fpos = new_pos;
    return new_pos;
}

static void
sysfs_on_close(fs_handle h)
{
    struct sysfs_handle *sh = h;
    struct sysobj_prop *prop;

    if (sh->type != VFS_FILE)
        return;

    prop = sh->inode->file.prop;

    if (prop->type && prop->type->buf_type == SYSFS_BUF_BUFFERED) {

        kmutex_lock(sysfs_buf_lock(sh));
        {
            if (sh->file.data) {
                sysfs_flush_data(sh);
                sysfs_free_data(sh);
            }
        }
        kmutex_unlock(sysfs_buf_lock(sh));
    }
}

static int
sysfs_on_dup(fs_handle new_h)
{
    struct sysfs_handle *h2 = new_h;

    if (h2->type != VFS_FILE)
        return 0;

    if (!h2->inode->file.prop->type)
        return 0;

    if (h2->inode->file.prop->type->buf_type == SYSFS_BUF_BUFFERED) {

        /*
         * The buffer and the place in the list are of the old handle, which
         * stores what it has when it's closed. The new one loads its own on
         * demand. We cannot store() anything here: that needs the lock of the
         * buffers, and fork() calls us with the preemption disabled.
         */
        h2->file.data = NULL;
        h2->file.data_len = 0;
        list_node_init(&h2->file.dirty_node);
    }

    return 0;
}

int sysfs_mmap(struct user_mapping *um, pdir_t *pdir, int flags)
{
    struct sysfs_handle *sh = um->h;
    struct sysfs_inode *inode = sh->inode;
    struct sysobj_prop *prop = inode->file.prop;
    const struct sysobj_prop_type *pt = prop->type;
    const size_t pg_count = um->len >> PAGE_SHIFT;
    ulong vaddr = um->vaddr;
    size_t mapped_cnt, buf_sz;
    void *data = NULL;

    if (sh->type != VFS_FILE)
        return -EACCES;

    if (flags & VFS_MM_DONT_MMAP)
        return 0;

    if (!pt || pt->buf_type != SYSFS_BUF_IMMUTABLE)
        return -EACCES; /* mmap only supported on immutable backing data */

    buf_sz = (size_t)sh->file.data_max_len;

    if (!pt->get_data_ptr)
        return -EACCES;

    data = pt->get_data_ptr(inode->file.obj, inode->file.prop_data);

    if (!data)
        return -EACCES;

    if (um->off + um->len > buf_sz)
        return -EACCES;

    mapped_cnt = map_pages(pdir,
                           (void *)vaddr,
                           LIN_VA_TO_PA(data) + um->off,
                           pg_count,
                           PAGING_FL_US | PAGING_FL_SHARED);

    if (mapped_cnt != pg_count) {
        unmap_pages_permissive(pdir, (void *)vaddr, mapped_cnt, false);
        return -ENOMEM;
    }

    return 0;
}

int sysfs_munmap(struct user_mapping *um, void *vaddrp, size_t len)
{
    struct sysfs_handle *sh = um->h;
    struct sysobj_prop *prop = sh->inode->file.prop;

    if (sh->type != VFS_FILE)
        return -EACCES;

    if (!prop->type || prop->type->buf_type != SYSFS_BUF_IMMUTABLE)
        return -EACCES;

    return generic_fs_munmap(um, vaddrp, len);
}

static const struct file_ops static_ops_file_sysfs =
{
    .read = sysfs_file_read,
    .write = sysfs_file_write,
    .seek = sysfs_file_seek,
    .ioctl = sysfs_file_ioctl,
    .mmap = sysfs_mmap,
    .munmap = sysfs_munmap,
    .sync = sysfs_fsync,
    .datasync = sysfs_fsync,
};

/*
 * A SYSFS_BUF_STREAM file. It has no position, so no seek function: its load()
 * can wait forever, and the VFS must not hold the lock of the handle there.
 */
static const struct file_ops static_ops_stream_sysfs =
{
    .read = sysfs_file_read,
    .write = sysfs_file_write,
    .ioctl = sysfs_file_ioctl,
    .mmap = sysfs_mmap,
    .munmap = sysfs_munmap,
    .sync = sysfs_fsync,
    .datasync = sysfs_fsync,
};

static int
sysfs_open_file(struct mnt_fs *fs, struct sysfs_inode *pos, fs_handle *out)
{
    struct sysfs_handle *h;
    struct sysobj_prop *prop = pos->file.prop;
    const offt size = sysfs_get_file_size(pos);
    const struct file_ops *fops = &static_ops_file_sysfs;
    enum sysfs_buf_type bt = SYSFS_BUF_ONESHOT;
    int rc;

    if (prop->type)
        bt = prop->type->buf_type;

    /* An immutable file can be empty; a buffer cannot */
    ASSERT(size > 0 || (!size && bt != SYSFS_BUF_BUFFERED));

    if (bt == SYSFS_BUF_STREAM)
        fops = &static_ops_stream_sysfs;

    if (!(h = vfs_create_new_handle(fs, fops)))
        return -ENOMEM;

    h->type = VFS_FILE;
    h->file.data = NULL;
    h->file.data_len = 0;
    h->file.data_max_len = size;
    h->spec_flags = VFS_SPFL_NO_LF;
    h->inode = pos;
    list_node_init(&h->file.dirty_node);

    if (bt == SYSFS_BUF_BUFFERED) {

        kmutex_lock(sysfs_buf_lock(h));
        {
            rc = sysfs_load_data(h);
        }
        kmutex_unlock(sysfs_buf_lock(h));

        if (rc) {
            vfs_free_handle(h); /* not vfs_close(): it's not open yet */
            return rc;
        }
    }

    retain_obj(pos);
    *out = h;
    return 0;
}
