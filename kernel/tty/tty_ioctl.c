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

void tty_set_raw_mode(struct tty *t)
{
    disable_preemption();
    {
        tty_reset_termios(t);
        t->c_term.c_iflag = 0;
        t->c_term.c_oflag = 0;
        t->c_term.c_cflag = CREAD | B38400 | CS8;
        t->c_term.c_lflag = 0;
    }
    enable_preemption();
}

/*
 * Set the keyboard mode. The input that nobody has read yet is lost: it comes
 * from another mode, and scancodes read as characters are just garbage.
 */
static void tty_set_kb_mode(struct tty *t, bool mediumraw)
{
    disable_preemption(); /* no key comes in between */
    {
        t->mediumraw_mode = mediumraw;
        tty_inbuf_reset(t);
    }
    enable_preemption();
}

void tty_set_medium_raw_mode(struct tty *t, bool enabled)
{
    disable_preemption();
    {
        if (enabled)
            tty_set_raw_mode(t);
        else
            tty_reset_termios(t);

        tty_set_kb_mode(t, enabled);
    }
    enable_preemption();
}

void tty_reset_termios(struct tty *t)
{
    disable_preemption();
    {
        t->c_term = default_termios;
        t->mediumraw_mode = false;

        /* As in tty_ioctl_tcsets(): both depend on the control characters */
        tty_update_ctrl_handlers(t);
        tty_update_default_state_tables(t);
    }
    enable_preemption();
}

static int tty_ioctl_tcgets(struct tty *t, void *argp)
{
    int rc = copy_to_user(argp, &t->c_term, sizeof(struct termios));

    if (rc < 0)
        return rc;

    return 0;
}

static int tty_ioctl_tcsets(struct tty *t, void *argp)
{
    struct termios new_term;

    if (copy_from_user(&new_term, argp, sizeof(struct termios)))
        return -EFAULT;

    /*
     * The termios and the two tables that depend on its control characters
     * change together: who uses them, a worker thread that handles a key or a
     * task that writes, never sees some of them old and some of them new. No
     * interrupt handler does that: they leave the keys to the worker threads.
     */
    disable_preemption();
    {
        if ((t->c_term.c_lflag & ICANON) != (new_term.c_lflag & ICANON))
            t->end_line_delim_count = 0;

        t->c_term = new_term;
        tty_update_ctrl_handlers(t);
        tty_update_default_state_tables(t);
    }
    enable_preemption();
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
}

/*
 * The console draws a terminal only if it's the one on the screen and it's in
 * text mode. For any other terminal, its output is paused already: when it goes
 * on the screen, set_curr_tty() looks at its mode.
 */
static void tty_set_kd_gfx_mode(struct tty *t, u32 mode)
{
    disable_preemption(); /* ALT + Fn changes the terminal on the screen */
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
    enable_preemption();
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

static int tty_ioctl_TIOCNOTTY(struct tty *t, void *argp)
{
    struct process *pi = get_curr_proc();

    if (pi->proc_tty != t)
        return -EPERM; /* that's not our controlling terminal */

    if (pi->sid == pi->pid) {

        /*
         * The session leader gives up his controlling terminal.
         *
         * TODO: send SIGHUP to all the processes in the foreground process
         * group and make all the processes in the current session to lose their
         * controlling terminal.
         */
    }

    pi->proc_tty = NULL;
    return 0;
}

static int tty_ioctl_TIOCSCTTY(struct tty *t, void *argp)
{
    struct process *pi = get_curr_proc();

    if (pi->proc_tty) {

        /*
         * The current process has already a controlling terminal.
         *
         * On Linux, if the caller process has the CAP_SYS_ADMIN capability and
         * arg equals 1, the terminal is stolen, and all processes that had it
         * as controlling terminal lose it.
         *
         * On Tilck, at least for the moment, that won't be supported.
         */

        return -EPERM;
    }

    if (pi->sid != pi->pid)
        return -EPERM; /* not a session leader */

    disable_preemption();
    {
        /* The caller can use the terminal right away: it's in the foreground */
        pi->proc_tty = t;
        t->fg_pgid = pi->pgid;
    }
    enable_preemption();
    return 0;
}

/*
 * A process can get and set the foreground process group only of its own
 * controlling terminal.
 */
static bool tty_is_curr_proc_ctty(struct tty *t)
{
    return get_curr_proc()->proc_tty == t;
}

/* get foreground process group */
static int tty_ioctl_TIOCGPGRP(struct tty *t, int *user_pgrp)
{
    int pgid;

    if (!tty_is_curr_proc_ctty(t))
        return -ENOTTY;

    disable_preemption();
    {
        pgid = t->fg_pgid;
    }
    enable_preemption();
    return copy_to_user(user_pgrp, &pgid, sizeof(int));
}

/* set foregroup process group */
static int tty_ioctl_TIOCSPGRP(struct tty *t, const int *user_pgrp)
{
    int pgid, sid;
    int rc = 0;
    struct process *pi = get_curr_proc();

    if (!tty_is_curr_proc_ctty(t))
        return -ENOTTY;

    if (copy_from_user(&pgid, user_pgrp, sizeof(int)))
        return -EFAULT;

    if (pgid < 0)
        return -EINVAL;

    if (!pgid)
        return -ESRCH; /* the group of the kernel: not one of the user's */

    disable_preemption();
    {
        sid = sched_get_session_of_group(pgid);

        if (sid == pi->sid) {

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
    enable_preemption();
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
            return tty_ioctl_TIOCSCTTY(t, argp);

        case TIOCNOTTY:
            return tty_ioctl_TIOCNOTTY(t, argp);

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
