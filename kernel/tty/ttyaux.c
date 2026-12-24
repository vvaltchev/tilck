/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>

#include <tilck/kernel/fs/vfs.h>
#include <tilck/kernel/fs/devfs.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/process.h>

#include <linux/major.h> // system header

#include "tty_int.h"

int get_curr_proc_tty_term_type(void)
{
    struct tty *t = get_curr_proc()->proc_tty;
    return (int)t->tparams.type;
}

struct tty *get_curr_process_tty(void)
{
    return get_curr_proc()->proc_tty;
}

/*
 * The tty that a handle of /dev/tty or /dev/console goes to: the controlling
 * terminal that the process had when it opened the file. It's never NULL: see
 * ttyaux_create_extra(). As on Linux, it does not change when the process loses
 * its controlling terminal, because of setsid() for example.
 */
static struct tty *ttyaux_get_tty(fs_handle h)
{
    struct devfs_handle *dh = h;
    struct tty_handle_extra *eh = (void *)&dh->extra;

    ASSERT(eh->tty != NULL);
    return eh->tty;
}

static ssize_t ttyaux_read(fs_handle h, struct io_cursor *c, offt *pos)
{
    ASSERT(*pos == 0);
    return tty_read_int(ttyaux_get_tty(h), h, c);
}

static ssize_t ttyaux_write(fs_handle h, struct io_cursor *c, offt *pos)
{
    ASSERT(*pos == 0);
    return tty_write_int(ttyaux_get_tty(h), h, c);
}

static int ttyaux_ioctl(fs_handle h, ulong request, void *argp)
{
    return tty_ioctl_int(ttyaux_get_tty(h), h, request, argp);
}

static struct kcond *ttyaux_get_rready_cond(fs_handle h)
{
    return &ttyaux_get_tty(h)->input_cond;
}

static int ttyaux_read_ready(fs_handle h)
{
    return tty_read_ready_int(ttyaux_get_tty(h), h);
}

static int ttyaux_create_extra(int minor, void *extra)
{
    struct tty_handle_extra *eh = extra;
    struct tty *const t = get_curr_process_tty();

    if (!t)
        return -ENXIO; /* the process has no controlling terminal */

    eh->tty = t;
    return tty_create_extra(minor, extra);
}

static int
ttyaux_create_device_file(int minor,
                          enum vfs_entry_type *type,
                          struct devfs_file_info *nfo)
{
    static const struct file_ops static_ops_ttyaux = {

        .read = ttyaux_read,
        .write = ttyaux_write,
        .ioctl = ttyaux_ioctl,
        .get_rready_cond = ttyaux_get_rready_cond,
        .read_ready = ttyaux_read_ready,
    };

    *type = VFS_CHAR_DEV;
    nfo->fops = &static_ops_ttyaux;
    nfo->create_extra = &ttyaux_create_extra;
    nfo->destroy_extra = &tty_destroy_extra;
    nfo->on_dup_extra = &tty_on_dup_extra;
    return 0;
}

/*
 * Creates the special /dev/tty file which redirects the tty_* funcs to the
 * controlling terminal of the process that opens it, and /dev/console, which is
 * another name for it: for init, that's the first tty. See ttyaux_get_tty().
 */
void init_ttyaux(void)
{
    struct driver_info *di = kzalloc_obj(struct driver_info);

    if (!di)
        panic("TTY: no enough memory for struct driver_info");

    di->name = "ttyaux";
    di->create_dev_file = ttyaux_create_device_file;
    register_driver(di, TTYAUX_MAJOR);

    tty_create_devfile_or_panic("tty", TTYAUX_MAJOR, 0, NULL);
    tty_create_devfile_or_panic("console", TTYAUX_MAJOR, 1, NULL);
}
