/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/debug/termios_debug.c.h>

#include <tilck/kernel/fs/vfs_base.h>
#include <tilck/kernel/fs/devfs.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/user.h>
#include <tilck/kernel/term.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/process.h>
#include <tilck/kernel/sys_types.h>
#include <tilck/kernel/test/tty_test.h>

#include "tty_int.h"

const struct termios default_termios =
{
    .c_iflag = ICRNL | IXON,
    .c_oflag = OPOST | ONLCR,
    .c_cflag = CREAD | B38400 | CS8,
    .c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN,
#ifdef __linux__
    .c_line = 0,
#endif

    .c_cc =
    {
        [VINTR]     = 0x03,      /* typical value for TERM=linux, Ctrl+C */
        [VQUIT]     = 0x1c,      /* typical value for TERM=linux, Ctrl+\ */
        [VERASE]    = 0x7f,      /* typical value for TERM=linux */
        [VKILL]     = 0x15,      /* typical value for TERM=linux, Ctrl+7 */
        [VEOF]      = 0x04,      /* typical value for TERM=linux, Ctrl+D */
        [VTIME]     = 0,         /* typical value for TERM=linux (unset) */
        [VMIN]      = 0x01,      /* typical value for TERM=linux */
        [VSWTC]     = 0,         /* typical value for TERM=linux (unsupported)*/
        [VSTART]    = 0x11,      /* typical value for TERM=linux, Ctrl+Q */
        [VSTOP]     = 0x13,      /* typical value for TERM=linux, Ctrl+S */
        [VSUSP]     = 0x1a,      /* typical value for TERM=linux, Ctrl+Z */
        [VEOL]      = 0,         /* typical value for TERM=linux (unset) */
        [VREPRINT]  = 0x12,      /* typical value for TERM=linux, Ctrl+R */
        [VDISCARD]  = 0x0f,      /* typical value for TERM=linux, Ctrl+O */
        [VWERASE]   = 0x17,      /* typical value for TERM=linux, Ctrl+W */
        [VLNEXT]    = 0x16,      /* typical value for TERM=linux, Ctrl+V */
        [VEOL2]     = 0,         /* typical value for TERM=linux (unset) */
    },
};

/*
 * This is the only function that changes the termios. What depends on them
 * changes with them, in one section with the preemption disabled: what the
 * readers can take, and what the terminal does for a newline.
 *
 * So, who uses them, a worker thread that handles a key or a task that reads or
 * writes, never sees some of them old and some of them new. No interrupt
 * handler does that: they leave the keys to the worker threads.
 */
STATIC void
tty_set_termios(struct tty *t, const struct termios *new_term)
{
    const tcflag_t flags = OPOST | ONLCR;

    preempt_lock_acquire(&t->tty_lock);
    {
        const bool was_canon = !!(t->c_term.c_lflag & ICANON);

        t->c_term = *new_term;
        tty_inbuf_on_termios_change(t, was_canon);
        t->tintf->set_onlcr(t->tstate, (new_term->c_oflag & flags) == flags);
    }
    preempt_lock_release(&t->tty_lock);
}

void tty_set_raw_mode(struct tty *t)
{
    struct termios raw = default_termios;

    raw.c_iflag = 0;
    raw.c_oflag = 0;
    raw.c_cflag = CREAD | B38400 | CS8;
    raw.c_lflag = 0;

    preempt_lock_acquire(&t->tty_lock);
    {
        t->mediumraw_mode = false;
        tty_set_termios(t, &raw);
    }
    preempt_lock_release(&t->tty_lock);
}

/*
 * Set the keyboard mode. The input that nobody has read yet is lost: it comes
 * from another mode, and scancodes read as characters are just garbage.
 */
static void tty_set_kb_mode(struct tty *t, bool mediumraw)
{
    preempt_lock_acquire(&t->tty_lock); /* no key comes in between */
    {
        t->mediumraw_mode = mediumraw;
        tty_inbuf_reset(t);
    }
    preempt_lock_release(&t->tty_lock);
}

void tty_set_medium_raw_mode(struct tty *t, bool enabled)
{
    preempt_lock_acquire(&t->tty_lock);
    {
        if (enabled)
            tty_set_raw_mode(t);
        else
            tty_reset_termios(t);

        tty_set_kb_mode(t, enabled);
    }
    preempt_lock_release(&t->tty_lock);
}

void tty_reset_termios(struct tty *t)
{
    preempt_lock_acquire(&t->tty_lock);
    {
        t->mediumraw_mode = false;
        tty_set_termios(t, &default_termios);
    }
    preempt_lock_release(&t->tty_lock);
}

static int tty_ioctl_tcgets(struct tty *t, void *argp)
{
    struct termios tio;

    /* All of it at once: another process can call tcsetattr() in the middle */
    preempt_lock_acquire(&t->tty_lock);
    {
        tio = t->c_term;
    }
    preempt_lock_release(&t->tty_lock);
    return copy_to_user(argp, &tio, sizeof(struct termios));
}

static int tty_ioctl_tcsets(struct tty *t, void *argp)
{
    struct termios new_term;

    if (copy_from_user(&new_term, argp, sizeof(struct termios)))
        return -EFAULT;

    tty_set_termios(t, &new_term);
    return 0;
}

static int tty_ioctl_tiocgwinsz(struct tty *t, void *argp)
{
    struct winsize sz = {
        .ws_row = t->tparams.rows,
        .ws_col = t->tparams.cols,
        .ws_xpixel = 0,
        .ws_ypixel = 0,
    };

    int rc = copy_to_user(argp, &sz, sizeof(struct winsize));

    if (rc < 0)
        return rc;

    return 0;
}

void tty_setup_for_panic(struct tty *t)
{
    if (t->kd_gfx_mode != KD_TEXT) {

        /*
         * NOTE: don't try to always fully restart the video output
         * because it might trigger a nested panic. When kd_gfx_mode != KD_TEXT,
         * we have no other choice, if we wanna see something on the screen.
         *
         * TODO: investigate whether it is possible to make
         * term_restart_output() safer in panic scenarios.
         */
        t->tintf->restart_output(t->tstate);
        t->kd_gfx_mode = KD_TEXT;
    }

    tty_reset_termios(t);

    /*
     * The threads don't run in panic. If the one of the driver was in the
     * middle of something, nobody will end it: the driver has to begin again.
     */
    if (t->resume_source)
        t->resume_source(t->source_ctx);
}

/*
 * The console draws a terminal only if it's the one on the screen and it's in
 * text mode. For any other terminal, its output is paused already: when it goes
 * on the screen, set_curr_tty() looks at its mode.
 */
static void tty_set_kd_gfx_mode(struct tty *t, u32 mode)
{
    /* ALT + Fn changes the terminal on the screen */
    preempt_lock_acquire(&curr_tty_lock);
    {
        if (t->kd_gfx_mode != mode) {

            t->kd_gfx_mode = mode;

            if (t == get_curr_tty()) {
                if (mode == KD_TEXT)
                    t->tintf->restart_output(t->tstate);
                else
                    t->tintf->pause_output(t->tstate);
            }
        }
    }
    preempt_lock_release(&curr_tty_lock);
}

void tty_restore_kd_text_mode(struct tty *t)
{
    tty_set_kd_gfx_mode(t, KD_TEXT);
}

static int tty_ioctl_kdsetmode(struct tty *t, void *argp)
{
    ulong opt = (ulong) argp;
    struct process *pi = get_curr_proc();

    if (opt == KD_TEXT) {

        tty_restore_kd_text_mode(t);

        if (pi->graphics_tty == t)
            pi->graphics_tty = NULL;

        return 0;
    }

    if (opt == KD_GRAPHICS) {
        tty_set_kd_gfx_mode(t, KD_GRAPHICS);
        pi->graphics_tty = t;
        return 0;
    }

    return -EINVAL;
}

static int tty_ioctl_KDGKBMODE(struct tty *t, void *argp)
{
    int rc;
    int mode = t->mediumraw_mode ? K_MEDIUMRAW : K_XLATE;

    rc = copy_to_user(argp, &mode, sizeof(int));
    if (!rc)
        return 0;

    return rc;
}

static int tty_ioctl_KDSKBMODE(struct tty *t, void *argp)
{
    ulong mode = (ulong) argp;
    struct process *pi = get_curr_proc();

    switch (mode) {

        case K_XLATE:
            tty_set_kb_mode(t, false);

            if (pi->mediumraw_tty == t)
                pi->mediumraw_tty = NULL;

            break;

        case K_MEDIUMRAW:
            tty_set_kb_mode(t, true);
            pi->mediumraw_tty = t;
            break;

        default:
            return -EINVAL;
    }

    return 0;
}

static int tty_ioctl_KDGKBTYPE(struct tty *t, void *argp)
{
    int rc;
    const char kb_type = KB_101; /* a char, not an int as for KDGKBMODE */

    rc = copy_to_user(argp, &kb_type, sizeof(kb_type));
    if (rc)
        return rc;

    return 0;
}

/*
 * A process can get and set the foreground process group only of its own
 * controlling terminal. The same is true for the requests about its session.
 *
 * With the preemption enabled, the answer can be old already: another session
 * can steal the terminal, or our leader can exit. Who acts on the foreground
 * group asks this in the same section, with tasks_lock.
 */
static bool tty_is_curr_proc_ctty(struct tty *t)
{
    return get_curr_proc()->proc_tty == t;
}

/* get the session of the terminal */
static int tty_ioctl_TIOCGSID(struct tty *t, int *user_sid)
{
    if (!tty_is_curr_proc_ctty(t))
        return -ENOTTY;

    /* It's our terminal, so its session is ours: see tty_session.c */
    return copy_to_user(user_sid, &get_curr_proc()->sid, sizeof(int));
}

/* get foreground process group */
static int tty_ioctl_TIOCGPGRP(struct tty *t, int *user_pgrp)
{
    bool is_ours;
    int pgid;

    preempt_lock_acquire(&t->tty_lock);
    preempt_lock_acquire(&tasks_lock);
    {
        is_ours = tty_is_curr_proc_ctty(t);
        pgid = t->fg_pgid;
    }
    preempt_lock_release(&tasks_lock);
    preempt_lock_release(&t->tty_lock);

    if (!is_ours)
        return -ENOTTY;

    return copy_to_user(user_pgrp, &pgid, sizeof(int));
}

/* set foregroup process group */
static int tty_ioctl_TIOCSPGRP(struct tty *t, const int *user_pgrp)
{
    int pgid, sid;
    int rc = 0;
    struct process *pi = get_curr_proc();

    if (copy_from_user(&pgid, user_pgrp, sizeof(int)))
        return -EFAULT;

    if (pgid < 0)
        return -EINVAL;

    preempt_lock_acquire(&t->tty_lock);
    preempt_lock_acquire(&tasks_lock);
    {
        if (!tty_is_curr_proc_ctty(t)) {

            rc = -ENOTTY;

        } else if (!pgid) {

            rc = -ESRCH; /* the group of the kernel: not one of the user's */

        } else if ((sid = sched_get_session_of_group(pgid)) == pi->sid) {

            t->fg_pgid = pgid;

        } else {

            /*
             * Either the group is in another session or there is no such group.
             * In the second case, `pgid` can still be the pid of a process that
             * leads no group: that is EPERM as well, as POSIX says. Linux takes
             * it, but a foreground group that does not exist is of no use.
             */
            rc = sid >= 0 || get_process(pgid) ? -EPERM : -ESRCH;
        }
    }
    preempt_lock_release(&tasks_lock);
    preempt_lock_release(&t->tty_lock);
    return rc;
}

/*
 * The job control of the requests that change the terminal, for all the
 * processes that share it: see tty_wait_for_foreground(). As on Linux, the ones
 * that are about the console and not about the terminal don't count: KDSETMODE
 * and KDSKBMODE.
 */
static int tty_ioctl_check_foreground(struct tty *t, ulong request)
{
    int rc;

    switch (request) {

        case TCSETS:
        case TCSETSW:
        case TCSETSF:
            return tty_wait_for_foreground(t, SIGTTOU);

        case TIOCSPGRP:
            /* As on Linux, the error is another one here */
            rc = tty_wait_for_foreground(t, SIGTTOU);
            return rc == -EIO ? -ENOTTY : rc;

        default:
            return 0;
    }
}

int
tty_ioctl_int(struct tty *t, struct devfs_handle *h, ulong request, void *argp)
{
    /* Before anything else: a bad argument is found only in the foreground */
    const int rc = tty_ioctl_check_foreground(t, request);

    if (rc)
        return rc;

    switch (request) {

        case TCGETS:
            return tty_ioctl_tcgets(t, argp);

        case TCSETS: // equivalent to: tcsetattr(fd, TCSANOW, argp)
            return tty_ioctl_tcsets(t, argp);

        case TCSETSW: // equivalent to: tcsetattr(fd, TCSADRAIN, argp)
            return tty_ioctl_tcsets(t, argp);

        case TCSETSF: // equivalent to: tcsetattr(fd, TCSAFLUSH, argp)
            tty_inbuf_reset(t);
            return tty_ioctl_tcsets(t, argp);

        case TIOCGWINSZ:
            return tty_ioctl_tiocgwinsz(t, argp);

        case KDSETMODE:
            return tty_ioctl_kdsetmode(t, argp);

        case KDGKBMODE:
            return tty_ioctl_KDGKBMODE(t, argp);

        case KDSKBMODE:
            return tty_ioctl_KDSKBMODE(t, argp);

        case KDGKBTYPE:
            return tty_ioctl_KDGKBTYPE(t, argp);

        case TIOCSCTTY:
            /* As on Linux, only the value 1 means: also if it's not free */
            return tty_take(t, (ulong)argp == 1);

        case TIOCNOTTY:
            return tty_give_up(t);

        case TIOCGSID:
            return tty_ioctl_TIOCGSID(t, argp);

        case TIOCGPGRP:
            return tty_ioctl_TIOCGPGRP(t, argp);

        case TIOCSPGRP:
            return tty_ioctl_TIOCSPGRP(t, argp);

        default:
            printk("WARNING: unknown tty_ioctl() request: %p\n",
                   TO_PTR(request));
            return -EINVAL;
    }
}
