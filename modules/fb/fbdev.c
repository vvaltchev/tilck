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

/*
 * The mappings of the framebuffer in the whole system. Like the list of the
 * mappings of a ramfs file, it is changed and walked only with preemption
 * disabled: here, in fork() and where a mapping is removed.
 */
static struct list mappings_list = STATIC_LIST_INIT(mappings_list);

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
    int rc;
    ASSERT(IS_PAGE_ALIGNED(um->len));

    if (flags & VFS_MM_DONT_MMAP)
        goto register_mapping; /* a part of a mapping, at any offset */

    if (um->off != 0)
        return -EINVAL; /* not supported, at least for the moment */

    if (um->len > pow2_round_up_at(fb_size, PAGE_SIZE))
        return -EINVAL; /* past its end, the memory is not the framebuffer's */

    if ((rc = fb_user_mmap(pdir, um->vaddrp, um->len)) < 0)
        return rc;

register_mapping:
    if (!(flags & VFS_MM_DONT_REGISTER)) {
        disable_preemption();
        {
            list_add_tail(&mappings_list, &um->inode_node);
        }
        enable_preemption();
    }

    return 0;
}

/* Is `um` the only mapping of the framebuffer in the whole system? */
static bool fbdev_is_last_mapping(struct user_mapping *um)
{
    struct user_mapping *pos;

    ASSERT(!is_preemption_enabled());

    list_for_each_ro(pos, &mappings_list, inode_node) {
        if (pos != um)
            return false;
    }

    return true;
}

static int fbdev_munmap(struct user_mapping *um, void *vaddr, size_t len)
{
    struct fs_handle_base *hb = um->h;
    struct tty *const tty = hb->pi->graphics_tty;

    ASSERT(IS_PAGE_ALIGNED(len));
    ASSERT(hb->pi->pdir == get_curr_proc()->pdir);

    unmap_pages_permissive(hb->pi->pdir, vaddr, len >> PAGE_SHIFT, false);

    /*
     * [BE_NICE] In case we're in a dying task() [we've been called indirectly
     * by terminate_process()] and no other process in the system has any pages
     * of the framebuffer mapped, then make sure that the TTY that the process
     * has put in KD_GRAPHICS mode, if any, is restored back in KD_TEXT mode, in
     * order to give back to the user the control.
     *
     * NOTE: that's a special Tilck-only behavior: on Linux, TTY won't be
     * restored in KD_TEXT mode and, therefore, the system won't be usable by
     * a user physically near the machine. Not even switching to a Xorg instance
     * with ALT+F1, ALT+F2, etc. works. It's required to use Magic SysRq
     * shortcuts to reboot the machine or connect to it remotely to do that.
     */
    if (tty && is_task_dying(get_curr_task()) && fbdev_is_last_mapping(um))
        tty_restore_kd_text_mode(tty);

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

