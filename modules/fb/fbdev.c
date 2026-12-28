/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/utils.h>

#include <tilck/kernel/modules.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/user.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/paging_hw.h>
#include <tilck/kernel/tty.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/process.h>
#include <tilck/kernel/process_mm.h>
#include <tilck/kernel/fs/devfs.h>
#include <tilck/kernel/fs/vfs.h>
#include <tilck/kernel/io_cursor.h>

#include <tilck/mods/fb_console.h>

#include <linux/fb.h>     // system header
#include <linux/major.h>  // system header
#include <sys/mman.h>     // system header

#include "fb_int.h"

extern ulong fb_vaddr;
extern u32 fb_size;

/* The bytes of the framebuffer from `pos` that a transfer can move */
static size_t fb_avail(offt pos, struct io_cursor *c)
{
    if (pos >= (offt)fb_size)
        return 0;

    return MIN((size_t)((offt)fb_size - pos), c->left);
}

static ssize_t fb_read(fs_handle h, struct io_cursor *c, offt *pos)
{
    void *src = (char *)fb_vaddr + *pos;
    size_t n = io_copy_to(c, src, fb_avail(*pos, c));

    *pos += (offt)n;
    return (ssize_t)n;
}

static ssize_t fb_write(fs_handle h, struct io_cursor *c, offt *pos)
{
    void *dest = (char *)fb_vaddr + *pos;
    const size_t avail = fb_avail(*pos, c);
    size_t n;

    if (*pos > (offt)fb_size)
        return -EFBIG;

    if (!avail && c->left)
        return -ENOSPC; /* at the end */

    n = io_copy_from(c, dest, avail);
    *pos += (offt)n;
    return (ssize_t)n;
}

static offt fb_seek(fs_handle h, offt off, int whence)
{
    struct devfs_handle *dh = h;
    offt new_pos = -1;

    switch (whence) {

        case SEEK_SET:
            new_pos = off;
            break;

        case SEEK_CUR:
            new_pos = dh->h_fpos + off;
            break;

        case SEEK_END:
            new_pos = off; /* the size of a device file is 0: devfs_stat() */
            break;
    }

    if (new_pos < 0)
        return -EINVAL;

    dh->h_fpos = new_pos;
    return dh->h_fpos;
}

static int fb_ioctl(fs_handle h, ulong request, void *argp)
{
    if (request == FBIOGET_FSCREENINFO) {

        struct fb_fix_screeninfo fix_info;
        int rc;

        fb_fill_fix_info(&fix_info);
        rc = copy_to_user(argp, &fix_info, sizeof(fix_info));

        if (rc != 0)
            return rc;

        return 0;
    }

    if (request == FBIOGET_VSCREENINFO) {

        struct fb_var_screeninfo var_info;
        int rc;

        fb_fill_var_info(&var_info);
        rc = copy_to_user(argp, &var_info, sizeof(var_info));

        if (rc != 0)
            return rc;

        return 0;
    }

    return -EINVAL;
}

static int
fbdev_mmap(struct user_mapping *um, pdir_t *pdir, int flags)
{
    ASSERT(IS_PAGE_ALIGNED(um->len));

    if (flags & VFS_MM_DONT_MMAP)
        return 0; /* a part of a mapping, at any offset: it's mapped already */

    if (um->off != 0)
        return -EINVAL; /* not supported, at least for the moment */

    if (um->len > pow2_round_up_at(fb_size, PAGE_SIZE))
        return -EINVAL; /* past its end, the memory is not the framebuffer's */

    return fb_user_mmap(pdir, um->vaddrp, um->len);
}

static int fbdev_munmap(struct user_mapping *um, void *vaddr, size_t len)
{
    struct fs_handle_base *hb = um->h;

    ASSERT(IS_PAGE_ALIGNED(len));
    ASSERT(hb->pi->pdir == get_curr_proc()->pdir);

    unmap_pages_permissive(hb->pi->pdir, vaddr, len >> PAGE_SHIFT, false);
    return 0;
}

static int
create_fb_device(int minor,
                 enum vfs_entry_type *type,
                 struct devfs_file_info *nfo)
{
    static const struct file_ops static_ops_fb = {
        .read = fb_read,
        .write = fb_write,
        .seek = fb_seek,
        .ioctl = fb_ioctl,
        .mmap = fbdev_mmap,
        .munmap = fbdev_munmap,
    };

    *type = VFS_CHAR_DEV;
    nfo->fops = &static_ops_fb;
    nfo->spec_flags = VFS_SPFL_MMAP_SUPPORTED | VFS_SPFL_RAW_MEMORY;
    return 0;
}

static void init_fbdev(void)
{
    struct driver_info *di;
    int rc;

    if (!use_framebuffer())
        return;

    /*
     * fb_read() and fb_write() need the framebuffer in the kernel space. The
     * console has mapped it there already, unless it's not on the framebuffer.
     */
    if (!fb_vaddr)
        fb_map_in_kernel_space();

    di = kalloc_obj(struct driver_info);

    if (!di)
        panic("TTY: no enough memory for init_tty()");

    di->name = "fb";
    di->create_dev_file = create_fb_device;
    register_driver(di, FB_MAJOR);
    rc = create_dev_file("fb0", FB_MAJOR, 0 /* minor */, NULL);

    if (rc != 0)
        panic("TTY: unable to create /dev/fb0 (error: %d)", rc);
}

static struct module fb_module = {

    .name = "fb",
    .priority = MOD_fbdev_prio,
    .init = &init_fbdev,
};

REGISTER_MODULE(&fb_module);

