/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/mod_console.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/color_defs.h>
#include <tilck/common/string_util.h>

#include <tilck/kernel/modules.h>
#include <tilck/kernel/fs/vfs.h>
#include <tilck/kernel/fs/devfs.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/kb.h>
#include <tilck/kernel/cmdline.h>
#include <tilck/kernel/worker_thread.h>
#include <tilck/kernel/term.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/interrupts.h>
#include <tilck/kernel/test/tty_test.h>

#include <tilck/mods/console.h>

#include <linux/major.h> // system header

#include "tty_int.h"

#define TTYS0_MINOR 64

STATIC_ASSERT(TTY_COUNT <= MAX_TTYS);

struct tty *ttys[128];
struct tty *__curr_tty;

/* see tty_int.h */
struct preempt_lock curr_tty_lock = STATIC_PREEMPT_LOCK(LRANK_CURR_TTY);

STATIC struct term_params first_term_i;

static struct keypress_handler_elem tty_keypress_handler_elem =
{
    .handler = &tty_keypress_handler
};

STATIC_ASSERT(ARRAY_SIZE(ttys) > MAX_TTYS);

static ssize_t tty_read(fs_handle h, struct io_cursor *c, offt *pos)
{
    struct devfs_handle *dh = h;
    struct devfs_file *df = dh->file;
    struct tty *t = df->dev_minor ? ttys[df->dev_minor] : get_curr_tty();

    ASSERT(*pos == 0);
    return tty_read_int(t, dh, c);
}

static ssize_t tty_write(fs_handle h, struct io_cursor *c, offt *pos)
{
    struct devfs_handle *dh = h;
    struct devfs_file *df = dh->file;
    struct tty *t = df->dev_minor ? ttys[df->dev_minor] : get_curr_tty();

    ASSERT(*pos == 0);
    return tty_write_int(t, dh, c);
}

static int tty_ioctl(fs_handle h, ulong request, void *argp)
{
    struct devfs_handle *dh = h;
    struct devfs_file *df = dh->file;
    struct tty *t = df->dev_minor ? ttys[df->dev_minor] : get_curr_tty();

    return tty_ioctl_int(t, dh, request, argp);
}

static struct kcond *tty_get_rready_cond(fs_handle h)
{
    struct devfs_handle *dh = h;
    struct devfs_file *df = dh->file;
    struct tty *t = df->dev_minor ? ttys[df->dev_minor] : get_curr_tty();

    return &t->input_cond;
}

static int tty_read_ready(fs_handle h)
{
    struct devfs_handle *dh = h;
    struct devfs_file *df = dh->file;
    struct tty *t = df->dev_minor ? ttys[df->dev_minor] : get_curr_tty();

    return tty_read_ready_int(t);
}

/* Not for tty0: it's not a terminal, but another name for one of them */
static void tty_file_on_open(int minor, int fl)
{
    if (minor)
        tty_on_open(ttys[minor], fl);
}

static int
tty_create_device_file(int minor,
                       enum vfs_entry_type *type,
                       struct devfs_file_info *nfo)
{
    static const struct file_ops static_ops_tty = {

        .read = tty_read,
        .write = tty_write,
        .ioctl = tty_ioctl,
        .get_rready_cond = tty_get_rready_cond,
        .read_ready = tty_read_ready,

        /*
         * IMPORTANT: remember to add any NEW ops func also to ttyaux's
         * ttyaux_create_device_file() function, in ttyaux.c.
         */
    };

    *type = VFS_CHAR_DEV;
    nfo->fops = &static_ops_tty;
    nfo->on_open = &tty_file_on_open;
    return 0;
}

static void init_tty_struct(struct tty *t, u16 minor, u16 serial_port_fwd)
{
    t->minor = minor;
    t->serial_port_fwd = serial_port_fwd;
    t->kd_gfx_mode = KD_TEXT;
    t->curr_color = make_color(DEFAULT_FG_COLOR, DEFAULT_BG_COLOR);
    preempt_lock_init(&t->tty_lock, LRANK_TTY);
    tty_input_init(t);
    tty_reset_termios(t); /* it needs the input: see tty_set_termios() */

    if (MOD_console_actual && !serial_port_fwd)
        reset_console_data(t);
}

int tty_get_num(struct tty *t)
{
    return t->minor;
}

void
tty_create_devfile_or_panic(const char *filename,
                            u16 major,
                            u16 minor,
                            void **devfile)
{
    int rc;

    if ((rc = create_dev_file(filename, major, minor, devfile)) < 0)
        panic("TTY: unable to create devfile /dev/%s (error: %d)",
              filename, rc);
}

static term *
tty_allocate_and_init_new_video_term(int rows_buf)
{
    const struct term_interface *intf = video_term_intf;
    term *new_term = intf->alloc();

    if (!new_term)
        return NULL;

    if (intf->video_term_init(new_term,
                              first_term_i.vi,
                              first_term_i.rows,
                              first_term_i.cols,
                              rows_buf) < 0)
    {
        intf->free(new_term);
        return NULL;
    }

    return new_term;
}

static term *
tty_allocate_and_init_new_serial_term(u16 serial_port_fwd)
{
    const struct term_interface *intf = serial_term_intf;
    term *new_term = serial_term_intf->alloc();

    if (!new_term)
        return NULL;

    if (intf->serial_term_init(new_term, serial_port_fwd) < 0)
    {
        intf->free(new_term);
        return NULL;
    }

    return new_term;
}

/*
 * The first terminal is there since the boot, before any tty, and shows the
 * messages of the kernel: it stays there. Just, it has to forget the filter,
 * which is a part of the tty.
 */
static void
tty_release_term(struct tty *t)
{
    if (t->tstate == t->tintf->get_first_term()) {
        t->tintf->set_filter(t->tstate, NULL, NULL);
        return;
    }

    t->tintf->dispose(t->tstate);
    t->tintf->free(t->tstate);
}

STATIC void
tty_full_destroy(struct tty *t)
{
    if (t->tstate)
        tty_release_term(t);

    if (MOD_console_actual) {
        free_console_data(t->console_data);
    }

    kfree_array_obj(t->line_undo, u16, TTY_INPUT_BS);
    kfree_array_obj(t->input_buf, struct tty_input_elem, TTY_INPUT_BS);
    kfree_obj(t, struct tty);
}


STATIC struct tty *
allocate_and_init_tty(u16 minor, u16 serial_port_fwd, int rows_buf)
{
    struct tty *t;
    const struct term_interface *new_term_intf;
    term *new_term = get_curr_term();

    if (!(t = kzalloc_obj(struct tty)))
        return NULL;

    /* A line can be as long as the whole buffer: see tty_input.c */
    t->input_buf = kzalloc_array_obj(struct tty_input_elem, TTY_INPUT_BS);
    t->line_undo = kzalloc_array_obj(u16, TTY_INPUT_BS);

    if (!t->input_buf || !t->line_undo) {
        tty_full_destroy(t);
        return NULL;
    }

    if (MOD_console_actual && !serial_port_fwd) {
        if (!(t->console_data = alloc_console_data())) {
            tty_full_destroy(t);
            return NULL;
        }
    }

    new_term_intf = serial_port_fwd ? serial_term_intf : video_term_intf;

    /*
     * The first TTY (tty1 in video mode, ttyS0 under -sercon) reuses the
     * boot-time global term that was set up for early printk. Every other
     * TTY gets its own per-port term, otherwise multiple ttyS devices would
     * end up sharing the singleton serial term that's hard-wired to COM1.
     */
    if (minor != 1 && !(kopt_sercon && minor == TTYS0_MINOR)) {

        new_term =
            serial_port_fwd
                ? tty_allocate_and_init_new_serial_term(serial_port_fwd)
                : tty_allocate_and_init_new_video_term(rows_buf);
    }

    if (!new_term) {
        tty_full_destroy(t);
        return NULL;
    }

    t->tstate = new_term;
    t->tintf = new_term_intf;
    t->tintf->get_params(t->tstate, &t->tparams);
    init_tty_struct(t, minor, serial_port_fwd);
    tty_reset_filter_ctx(t);
    return t;
}

struct tty *create_tty_nodev(void)
{
    return allocate_and_init_tty(0, 0, 0);
}

STATIC int internal_init_tty(u16 major, u16 minor, u16 serial_port_fwd)
{
    ASSERT(minor < ARRAY_SIZE(ttys));
    ASSERT(!ttys[minor]);

    struct tty *const t = allocate_and_init_tty(minor, serial_port_fwd, -1);

    if (!t)
        return -ENOMEM;

    snprintk(t->dev_filename,
             sizeof(t->dev_filename),
             serial_port_fwd ? "ttyS%d" : "tty%d",
             serial_port_fwd ? minor - TTYS0_MINOR : minor);

    if (create_dev_file(t->dev_filename, major, minor, &t->devfile) < 0) {
        tty_full_destroy(t);
        return -ENOMEM;
    }

    ttys[minor] = t;
    return 0;
}

static void init_video_ttys(void)
{
    for (u16 i = 1; i <= kopt_ttys; i++) {
        if (internal_init_tty(TTY_MAJOR, i, 0) < 0) {

            if (i <= 1)
                panic("No enough memory for any TTY device");

            printk("WARNING: no enough memory for creating /dev/tty%d\n", i);
            kopt_ttys = i - 1;
            break;
        }
    }
}

static void init_serial_ttys(void)
{
    /* NOTE: hw-specific stuff in generic code. TODO: fix that. */
    static const u16 com_ports[4] = {COM1, COM2, COM3, COM4};

    for (u16 i = 0; i < 4; i++) {
        if (internal_init_tty(TTY_MAJOR, i + TTYS0_MINOR, com_ports[i]) < 0) {

            if (kopt_sercon && !i)
                panic("No enough memory for any TTY device");

            printk("WARNING: no enough memory for creating /dev/ttyS%d\n", i);
            break;
        }
    }
}

struct tty *get_serial_tty(int n)
{
    ASSERT(IN_RANGE(n, 0, 4));
    return ttys[TTYS0_MINOR + n];
}

/*
 * A program's write. On a slow line, a long one takes seconds. So, it does not
 * go on up to its end when the program has a signal to take, or has to stop: it
 * ends after a draw unit, and returns how many bytes it has drawn. As on Linux,
 * it's up to the program to write the others.
 *
 * It never ends before the first unit. Tilck does not start a system call over:
 * so, for a signal, the program would get an error or a 0, that a program
 * written for Linux does not expect, while it has to handle a short count in
 * any case. What it costs is one unit of text, when the signal comes just
 * before the write, or while it waits for the one of another program.
 */
ssize_t
tty_write_int(struct tty *t, struct devfs_handle *h, struct io_cursor *c)
{
    int rc;

    if (UNLIKELY(t->c_term.c_lflag & TOSTOP)) {
        if ((rc = tty_wait_for_foreground(t, SIGTTOU)))
            return rc;
    }

    io_cursor_limit(c, MAX_TERM_WRITE_LEN);
    return (ssize_t) t->tintf->write(t->tstate, c, &t->curr_color, true);
}

/*
 * A message of the kernel. All of it is written, also if the current task has a
 * signal to take: it's not a write of that task.
 */
void tty_write_kmsg(struct tty *t, const char *buf, size_t size, u8 color)
{
    struct io_cursor c;

    /* Like a program's write: from a task that can sleep, on a real tty */
    ASSERT(!in_irq() || in_panic());
    ASSERT(is_preemption_enabled());
    ASSERT(t != NULL);
    ASSERT(size <= MAX_TERM_WRITE_LEN);

    io_cursor_kernel(&c, (void *)buf, size);
    t->tintf->write(t->tstate, &c, &color, false);
}

/* printk()'s text: drawn on the tty's terminal, without the tty's parser */
void tty_write_raw(struct tty *t, const char *buf, size_t size, u8 color)
{
    t->tintf->write_raw(t->tstate, buf, size, color);
}

void tty_write_raw_on_all_ttys(const char *buf, size_t size, u8 color)
{
    for (u32 i = 0; i < ARRAY_SIZE(ttys); i++) {

        if (ttys[i])
            tty_write_raw(ttys[i], buf, size, color);
    }
}

STATIC void init_tty(void)
{
    struct driver_info *di;

    process_term_read_info(&first_term_i);
    di = kzalloc_obj(struct driver_info);

    if (!di)
        panic("TTY: no enough memory for struct driver_info");

    di->name = "tty";
    di->create_dev_file = tty_create_device_file;
    register_driver(di, TTY_MAJOR);

    /*
     * tty0 is special: not a real tty but a special file always pointing
     * to the current tty. Therefore, just create the dev file.
     */
    tty_create_devfile_or_panic("tty0", di->major, 0, NULL);

    if (!kopt_sercon)
        if (video_term_intf)
            init_video_ttys();

    if (serial_term_intf)
        init_serial_ttys();

    __curr_tty = ttys[kopt_sercon ? TTYS0_MINOR : 1];

    /* Make init's process group to be the fg process group for the first tty */
    get_curr_tty()->fg_pgid = 1;

    /*
     * The keyboard works already: from here on its keys can come, and they are
     * for the current tty. So, that one has to be there before.
     */
    if (!kopt_sercon)
        register_keypress_handler(&tty_keypress_handler_elem);

    init_ttyaux();
    process_set_tty(kernel_process_pi, get_curr_tty());
}

static struct module tty_module = {

    .name = "tty",
    .priority = MOD_tty_prio,
    .init = &init_tty,
};

REGISTER_MODULE(&tty_module);

/* No console funcs */

#if !MOD_console && !defined(KERNEL_TEST)

void tty_reset_filter_ctx(struct tty *t)
{
    /* do nothing */
}

#endif
