/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/kernel/signal.h>
#include <tilck/kernel/process.h>
#include "tty_int.h"

/*
 * What the special characters do when they are typed. A handler returns false
 * if, with the current flags of the termios, its character is an ordinary one.
 */

static bool tty_ctrl_stop(struct tty *t)
{
    if (t->c_term.c_iflag & IXON) {
        // TODO: eventually support pause transmission, one day.
        return true;
    }

    return false;
}

static bool tty_ctrl_start(struct tty *t)
{
    if (t->c_term.c_iflag & IXON) {
        // TODO: eventually support pause transmission, one day.
        return true;
    }

    return false;
}

/*
 * What the three characters that send a signal to the foreground process group
 * do. The input that nobody has read yet is lost, unless NOFLSH is set. Without
 * ISIG, they are characters as any other.
 */
static bool tty_ctrl_send_signal(struct tty *t, u8 ctrl_type, int sig)
{
    if (!(t->c_term.c_lflag & ISIG))
        return false;

    tty_keypress_echo(t, t->c_term.c_cc[ctrl_type]);

    if (!(t->c_term.c_lflag & NOFLSH))
        tty_inbuf_reset(t);

    send_signal_to_group(t->fg_pgid, sig);
    return true;
}

static bool tty_ctrl_intr(struct tty *t)
{
    return tty_ctrl_send_signal(t, VINTR, SIGINT);
}

static bool tty_ctrl_susp(struct tty *t)
{
    return tty_ctrl_send_signal(t, VSUSP, SIGTSTP);
}

static bool tty_ctrl_quit(struct tty *t)
{
    return tty_ctrl_send_signal(t, VQUIT, SIGQUIT);
}

/* Do the flags enable the characters that are not in POSIX: see IEXTEN */
static bool tty_has_extended_chars(struct tty *t)
{
    const tcflag_t flags = ICANON | IEXTEN;
    return (t->c_term.c_lflag & flags) == flags;
}

static bool tty_ctrl_erase(struct tty *t)
{
    if (!(t->c_term.c_lflag & ICANON))
        return false;

    tty_edit_line(t, VERASE);
    return true;
}

static bool tty_ctrl_werase(struct tty *t)
{
    if (!tty_has_extended_chars(t))
        return false;

    tty_edit_line(t, VWERASE);
    return true;
}

static bool tty_ctrl_kill(struct tty *t)
{
    if (!(t->c_term.c_lflag & ICANON))
        return false;

    tty_edit_line(t, VKILL);
    return true;
}

/*
 * What REPRINT and LNEXT do: nothing. They are not passed as input, as with a
 * terminal that supports them, when the flags enable them.
 */
static bool tty_ctrl_ignored(struct tty *t)
{
    return tty_has_extended_chars(t);
}

static bool tty_ctrl_discard(struct tty *t)
{
    /*
     * From termios' man page:
     * VDISCARD
     *     (not  in  POSIX;  not supported under Linux; 017, SI, Ctrl-O)
     *     Toggle: start/stop discarding pending output.  Recognized when
     *     IEXTEN is set, and then not passed as input.
     *
     * Since it is not supported under Linux, it won't be supported under
     * Tilck either.
     */

    return false;
}

/*
 * The handlers, by the index of their character in the array c_cc[] of the
 * termios. The ones that are not here, as VEOF and VEOL, do nothing when they
 * are typed: they end a line, see tty_is_line_delim_char().
 */
static const struct {

    u8 ctrl_type;
    bool (*handler)(struct tty *);

} tty_ctrl_handlers[] =
{
    { VINTR,    tty_ctrl_intr    },
    { VQUIT,    tty_ctrl_quit    },
    { VSUSP,    tty_ctrl_susp    },
    { VSTART,   tty_ctrl_start   },
    { VSTOP,    tty_ctrl_stop    },
    { VERASE,   tty_ctrl_erase   },
    { VWERASE,  tty_ctrl_werase  },
    { VKILL,    tty_ctrl_kill    },
    { VREPRINT, tty_ctrl_ignored },
    { VLNEXT,   tty_ctrl_ignored },
    { VDISCARD, tty_ctrl_discard },
};

static bool tty_handle_special_controls(struct tty *t, u8 c)
{
    for (u32 i = 0; i < ARRAY_SIZE(tty_ctrl_handlers); i++) {

        if (!tty_is_special_char(t, c, tty_ctrl_handlers[i].ctrl_type))
            continue;

        if (tty_ctrl_handlers[i].handler(t))
            return true;
    }

    return false;
}
