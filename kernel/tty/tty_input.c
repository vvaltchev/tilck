/* SPDX-License-Identifier: BSD-2-Clause */
/* style_check: disable hex_literal_lowercase */

#include <tilck_gen_headers/mod_console.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/string_util.h>

#include <tilck/kernel/fs/vfs_base.h>
#include <tilck/kernel/fs/devfs.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/term.h>
#include <tilck/kernel/kb.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/cmdline.h>

#include <termios.h>      // system header
#include <fcntl.h>        // system header
#include <linux/kd.h>     // system header

#include "tty_int.h"

static void tty_inbuf_write_elem(struct tty *t, u8 c, bool block);
static void tty_keypress_echo(struct tty *t, u8 c);
static void tty_edit_line(struct tty *t, int ctrl_type);

/*
 * Is the typed byte `c` the special character `ctrl_type`: VINTR, VERASE, ...?
 * A program disables one of them by setting it to 0: then, no byte is that one.
 */
static inline bool tty_is_special_char(struct tty *t, u8 c, int ctrl_type)
{
    return c && c == t->c_term.c_cc[ctrl_type];
}

#include "tty_ctrl_handlers.c.h"

/* No byte is waiting for what undoes its echo: see tty_inbuf_push() */
#define TTY_NO_SLOT                              0xffffffff

/* How the echo of a typed byte is drawn */
enum tty_echo_type {
    tty_echo_none,
    tty_echo_as_is,
    tty_echo_caret,             /* in caret notation: ^X */
};

/* How to draw the echo of `c`, with the flags that the termios has now */
static enum tty_echo_type tty_get_echo_type(struct tty *t, u8 c)
{
    struct termios *const c_term = &t->c_term;

    if (t->kd_gfx_mode == KD_GRAPHICS)
        return tty_echo_none;

    if (c == '\n' && (c_term->c_lflag & ECHONL)) {
        /*
         * From termios' man page:
         *
         *    ECHONL: If ICANON is also set, echo the NL character even if ECHO
         *            is not set.
         */
        return tty_echo_as_is;
    }

    if (!(c_term->c_lflag & ECHO)) {
        /* If ECHO is not enabled, just don't echo. */
        return tty_echo_none;
    }

    /* echo is enabled */

    if (c_term->c_lflag & ICANON) {

        if (tty_is_special_char(t, c, VEOF)) {
            /* In canonical mode, EOF is never echoed */
            return tty_echo_none;
        }
    }

    /*
     * From termios' man page:
     *
     * ECHOCTL
     *          (not  in  POSIX)  If  ECHO is also set, terminal special
     *          characters other than TAB, NL, START, and STOP are echoed as ^X,
     *          where X is the character with ASCII code 0x40 greater than the
     *          special character. For example, character 0x08 (BS) is echoed
     *          as ^H.
     *
     */
    if (c_term->c_lflag & ECHOCTL) {

        if ((c < ' ' || c == 0x7f)               &&
            c != '\t' && c != '\n'               &&
            !tty_is_special_char(t, c, VSTART)   &&
            !tty_is_special_char(t, c, VSTOP))
        {
            return tty_echo_caret;
        }
    }

    /* Just ECHO a regular character */
    return tty_echo_as_is;
}

/*
 * Draws the echo of a typed byte, that is of one or two characters. Returns
 * what the terminal needs to undo it: only the terminal knows what that means.
 */
static u16 tty_draw_echo(struct tty *t, u8 c, enum tty_echo_type type)
{
    /* The character 0x40 after `c`, or before it for DEL (0x7f): it's ^? */
    const char caret[2] = { '^', (char)(c ^ 0x40) };
    const char as_is = (char)c;

    if (type == tty_echo_none)
        return 0;

    if (type == tty_echo_caret)
        return t->tintf->echo(t->tstate, caret, 2, &t->curr_color);

    return t->tintf->echo(t->tstate, &as_is, 1, &t->curr_color);
}

/* For what is just shown, and does not go in the input */
static void tty_keypress_echo(struct tty *t, u8 c)
{
    tty_draw_echo(t, c, tty_get_echo_type(t, c));
}

/* Does `c` end a line, with ICANON? EOL2 does it only with IEXTEN */
static inline bool tty_is_line_delim_char(struct tty *t, u8 c)
{
    const bool iexten = !!(t->c_term.c_lflag & IEXTEN);

    return c == '\n'                       ||
           tty_is_special_char(t, c, VEOF) ||
           tty_is_special_char(t, c, VEOL) ||
           (iexten && tty_is_special_char(t, c, VEOL2));
}

/*
 * The input of a terminal that nobody has read yet is all in `input_ringbuf`,
 * also the rest of a line that was read in part: the handles have nothing. So,
 * it is for the next read, of any process, and a flush discards all of it.
 *
 * With ICANON, `end_line_delim_count` is the number of line delimiters there:
 * the lines that can be read.
 *
 * Any number of tasks can read, while a worker thread writes what is typed. No
 * interrupt handler does that. So, the two fields always change together in a
 * section with the preemption disabled, which is short and never sleeps.
 */

void tty_inbuf_reset(struct tty *t)
{
    disable_preemption();
    {
        ringbuf_reset(&t->input_ringbuf);
        t->end_line_delim_count = 0;
    }
    enable_preemption();
}

/* To be called after a change of the termios: the delimiters depend on them */
void tty_inbuf_recount_delims(struct tty *t)
{
    struct ringbuf *const rb = &t->input_ringbuf;

    ASSERT(!is_preemption_enabled());
    t->end_line_delim_count = 0;

    if (!(t->c_term.c_lflag & ICANON))
        return;

    for (u32 i = 0; i < ringbuf_get_elems(rb); i++) {
        if (tty_is_line_delim_char(t, ringbuf_peek_elem1(rb, i)))
            t->end_line_delim_count++;
    }
}

/*
 * Each byte of the input is in the ring together with what it takes to undo
 * its echo, for who will erase it: `input_echo` has that value for each slot.
 * It's 0 when there is nothing to undo: for a reply of the terminal, that is
 * not echoed, and for what is typed with ECHO off.
 *
 * The value of a typed byte comes later than the byte, when its echo has been
 * drawn. Until then, the byte has 0, and `echo_slot` is the slot that waits for
 * the value. On a serial tty, others can run in the meantime, as the echo waits
 * for the end of a program's write. On a video tty they can't, as the keyboard
 * types with the preemption disabled: see term_echo_in_unit(). The rule is the
 * same for both.
 *
 * Before the value comes, a reader can take the byte, and a flush can empty the
 * ring: that's fine, as nobody looks at the value of a free slot. Then, another
 * byte can go in the same slot, as the reply to a query, that has no echo. For
 * that, a push sets the value of its slot, and nobody waits for one there
 * anymore.
 *
 * So, the value of a byte that is in the ring is the one of its own echo, or 0,
 * no matter when things happen. The worker thread that gets the typed bytes
 * does one at a time, and never takes a byte back before having drawn its echo.
 * If there were two of them, one of the values would be lost: its byte would
 * have 0.
 *
 * This function and the next one are the only ones that write a byte in the
 * ring and take the last one back. The readers take the bytes from the other
 * end, and don't look at the echo.
 */
static bool tty_inbuf_push(struct tty *t, u8 c)
{
    struct ringbuf *const rb = &t->input_ringbuf;
    const u32 slot = rb->write_pos;

    ASSERT(!is_preemption_enabled());

    if (!ringbuf_write_elem1(rb, c))
        return false;

    t->input_echo[slot] = 0;

    if (t->echo_slot == slot)
        t->echo_slot = TTY_NO_SLOT;

    return true;
}

static bool tty_inbuf_pop(struct tty *t, u8 *c, u16 *echo)
{
    struct ringbuf *const rb = &t->input_ringbuf;

    if (!ringbuf_unwrite_elem(rb, c))
        return false;

    *echo = t->input_echo[rb->write_pos];
    return true;
}

/* The last byte in the ring has just been typed: its echo comes next */
static u32 tty_inbuf_wait_for_echo(struct tty *t)
{
    const struct ringbuf *const rb = &t->input_ringbuf;

    ASSERT(!is_preemption_enabled());
    ASSERT(rb->elems > 0);

    t->echo_slot = (rb->write_pos + rb->max_elems - 1) % rb->max_elems;
    return t->echo_slot;
}

/* Here is the echo of the byte that was in `slot`, if it still counts */
static void tty_inbuf_set_echo(struct tty *t, u32 slot, u16 echo)
{
    disable_preemption();
    {
        if (t->echo_slot == slot) {
            t->input_echo[slot] = echo;
            t->echo_slot = TTY_NO_SLOT;
        }
    }
    enable_preemption();
}

/*
 * Writes `c`, and returns false if there is no room for it.
 *
 * There is always room for the end of a line, in the place of the character
 * before it: as on Linux, a line that is too long is cut. Without its end, no
 * reader could ever take it, and make room. With `block`, the caller prefers to
 * wait for the readers, when there are other lines for them.
 */
static bool
tty_inbuf_try_write(struct tty *t, u8 c, bool block)
{
    const bool canon = !!(t->c_term.c_lflag & ICANON);
    const bool delim = canon && tty_is_line_delim_char(t, c);
    u16 last_echo;
    bool ok;
    u8 last;

    ASSERT(!is_preemption_enabled());
    ok = tty_inbuf_push(t, c);

    if (!ok && delim && !(block && t->end_line_delim_count)) {

        DEBUG_CHECKED_SUCCESS(tty_inbuf_pop(t, &last, &last_echo));

        if (tty_is_line_delim_char(t, last))
            t->end_line_delim_count--;

        ok = tty_inbuf_push(t, c);
    }

    if (ok && delim)
        t->end_line_delim_count++;

    return ok;
}

/*
 * Takes back the last characters of the line that is being typed, `max` of them
 * at most, and sets `echoes` to what it takes to undo the echo of each. Returns
 * how many they are, for ERASE, WERASE or KILL: 0 when there are no more.
 *
 * That line begins after the character that ends the one before it, if any, as
 * what has its end can't be edited. WERASE takes back the blanks at the end and
 * then a word, up to the blank before it: `in_word` keeps its state.
 */
static u32
tty_take_back(struct tty *t, int ctrl_type, bool *in_word, u16 *echoes, u32 max)
{
    struct ringbuf *const rb = &t->input_ringbuf;
    u32 n = 0;

    ASSERT(!is_preemption_enabled());

    while (n < max && !ringbuf_is_empty(rb)) {

        u8 c = ringbuf_peek_elem1(rb, (u32)ringbuf_get_elems(rb) - 1);
        const bool blank = c == ' ' || c == '\t';

        if (tty_is_line_delim_char(t, c))
            break;

        if (ctrl_type == VWERASE && *in_word && blank)
            break;

        DEBUG_CHECKED_SUCCESS(tty_inbuf_pop(t, &c, &echoes[n]));
        n++;
        *in_word = *in_word || !blank;
    }

    return n;
}

/*
 * What ERASE, WERASE and KILL do. The line changes in any case, while what the
 * user sees depends on the flags. From termios' man page:
 *
 *    ECHOE
 *        If ICANON is also set, the ERASE character erases the preceding input
 *        character, and WERASE erases the preceding word.
 *
 *    ECHOK
 *        If ICANON is also set, the KILL character erases the current line.
 *
 *    ECHOKE
 *        If ICANON is also set, KILL is echoed by erasing each character on the
 *        line, as specified by ECHOE and ECHOPRT.
 *
 * Without the flags for that, the echo is the one of the character itself, as a
 * terminal on paper cannot do more. After KILL there is a new line, with ECHOK.
 */
static void tty_edit_line(struct tty *t, int ctrl_type)
{
    const tcflag_t lflag = t->c_term.c_lflag;
    tcflag_t flags = ECHO | ECHOE;
    bool in_word = false;
    bool found = false;
    bool undo_echo;
    u16 echoes[64];
    u32 n;

    if (ctrl_type == VKILL)
        flags |= ECHOK | ECHOKE;

    undo_echo = t->kd_gfx_mode == KD_TEXT && (lflag & flags) == flags;

    do {

        const u32 max = ctrl_type == VERASE ? 1 : ARRAY_SIZE(echoes);

        disable_preemption();
        {
            n = tty_take_back(t, ctrl_type, &in_word, echoes, max);
        }
        enable_preemption();

        if (n && undo_echo)
            t->tintf->undo_echo(t->tstate, echoes, n);

        found = found || n;

    } while (n == ARRAY_SIZE(echoes));

    if (!found || undo_echo || !(lflag & ECHO))
        return;

    tty_keypress_echo(t, t->c_term.c_cc[ctrl_type]);

    if (ctrl_type == VKILL && (lflag & ECHOK))
        tty_keypress_echo(t, '\n');
}

static void
tty_inbuf_write_elem(struct tty *t, u8 c, bool block)
{
    enum tty_echo_type echo;
    u32 slot = TTY_NO_SLOT;
    bool ok;

    ASSERT(in_panic() || !block || is_preemption_enabled());

    while (true) {

        disable_preemption();
        {
            echo = tty_get_echo_type(t, c);
            ok = tty_inbuf_try_write(t, c, block);

            if (ok)
                slot = tty_inbuf_wait_for_echo(t);
        }
        enable_preemption();

        if (LIKELY(ok)) {
            /* Everything is fine, we wrote the `c` in the ringbuf */
            tty_inbuf_set_echo(t, slot, tty_draw_echo(t, c, echo));
            break;
        }

        /* Oops, our buffer is full. And now what? */

        if (!block) {
            /* We cannot block, discard the data! */
            break;
        }

        /* OK, signal all consumers waiting for input (tty_read()) */
        kcond_signal_all(&t->input_cond);

        /*
         * Now, block on the `output_cond` waiting for a consumer to signal
         * us. The wait is finite so a missed wakeup (signal racing our
         * predicate check) only delays drainage by SCHED_LATENCY_TICKS,
         * not forever.
         */
        kcond_wait(&t->output_cond, NULL, SCHED_LATENCY_TICKS);
    }
}

static int
tty_handle_non_printable_key(struct kb_dev *kb,
                             struct tty *t,
                             u32 key,
                             bool block)
{
    char seq[16];
    const u8 modifiers = kb_get_current_modifiers(kb);
    const bool found = kb->scancode_to_ansi_seq(key, modifiers, seq);
    const char *p = seq;

    if (!found) {
        /* Unknown/unsupported sequence: just do nothing avoiding weird
         * effects */
        return kb_handler_nak;
    }

    while (*p) {
        tty_inbuf_write_elem(t, (u8) *p++, block);
    }

    if (!(t->c_term.c_lflag & ICANON))
        kcond_signal_one(&t->input_cond);

    return kb_handler_ok_and_continue;
}

/*
 * The terminal's reply to a query from a program (the cursor position, the
 * device attributes): it goes in the input ring as if typed, but without the
 * special controls and without echo. It comes from the escape parser, while
 * drawing, so it never blocks: when the ring has no room for the whole reply,
 * the reply is dropped.
 */
void tty_send_reply(struct tty *t, const char *buf, size_t len)
{
    struct ringbuf *const rb = &t->input_ringbuf;
    const bool canon = !!(t->c_term.c_lflag & ICANON);
    bool delim = false;

    disable_preemption();
    {
        if (ringbuf_get_elems(rb) + len > rb->max_elems)
            goto out;

        for (size_t i = 0; i < len; i++) {

            const u8 c = (u8)buf[i];
            DEBUG_CHECKED_SUCCESS(tty_inbuf_push(t, c));

            if (canon && tty_is_line_delim_char(t, c)) {
                t->end_line_delim_count++;
                delim = true;
            }
        }

        /* Wake up a reader as typing would: raw mode on any byte */
        if (delim || !canon)
            kcond_signal_one(&t->input_cond);
    }
out:
    enable_preemption();
}

static void
tty_keypress_handle_canon_mode(struct tty *t, u32 key, u8 c, bool block)
{
    tty_inbuf_write_elem(t, c, block);

    if (tty_is_line_delim_char(t, c))
        kcond_signal_one(&t->input_cond);
}

void tty_send_keyevent(struct tty *t, struct key_event ke, bool block)
{
    u8 c = (u8)ke.print_char;

    if (c == '\r') {

        if (t->c_term.c_iflag & IGNCR)
            return; /* ignore the carriage return */

        if (t->c_term.c_iflag & ICRNL)
            c = '\n';

    } else if (c == '\n') {

        if (t->c_term.c_iflag & INLCR)
            c = '\r';
    }

    /* Ctrl+C, Ctrl+D, Ctrl+Z etc.*/
    if (tty_handle_special_controls(t, c))
        return;

    if (t->c_term.c_lflag & ICANON) {
        tty_keypress_handle_canon_mode(t, ke.key, c, block);
        return;
    }

    /* raw mode input handling */
    tty_inbuf_write_elem(t, c, block);
    kcond_signal_one(&t->input_cond);
    return;
}

static int
tty_keypress_handler_int(struct tty *t,
                         struct kb_dev *kb,
                         struct key_event ke)
{
    u8 c = (u8)ke.print_char;
    ASSERT(kb != NULL);

    if (!c)
        return tty_handle_non_printable_key(kb, t, ke.key, false);

    if (kb_is_alt_pressed(kb))
        tty_inbuf_write_elem(t, '\e', false);

    if (kb_is_ctrl_pressed(kb)) {
        if (isalpha(c) || c == '\\' || c == '[') {
            /* ctrl ignores the case of the letter */
            c = (u8)(toupper(c) - 'A' + 1);
        }
    }

    ke.print_char = (char)c;
    tty_send_keyevent(t, ke, false);
    return kb_handler_ok_and_continue;
}

int set_curr_tty(struct tty *t)
{
    int res = -EPERM;
    disable_preemption();
    {
        if (__curr_tty->kd_gfx_mode == KD_TEXT) {

            __curr_tty = t;

            if (t->tintf->get_type() == term_type_video)
                set_curr_video_term(t->tstate, t->kd_gfx_mode == KD_TEXT);

            res = 0;
        }
    }
    enable_preemption();
    return res;
}

enum kb_handler_action
tty_keypress_handler(struct kb_dev *kb, struct key_event ke)
{
    struct tty *const t = get_curr_tty();
    const u32 key = ke.key;

    if (t->mediumraw_mode) {

        const u8 mr = kb->translate_to_mediumraw(ke);

        if (!mr) {

            /*
             * For any reason, we don't have a MEDIUMRAW translation for that
             * key. Just ignore the key press/release, that's it.
             */
            return kb_handler_ok_and_stop;
        }

        tty_inbuf_write_elem(t, mr, false);
        kcond_signal_one(&t->input_cond);
        return kb_handler_ok_and_stop;
    }

    if (!ke.pressed)
        return kb_handler_nak;

    if (key == KEY_PAGE_UP && kb_is_shift_pressed(kb)) {
        t->tintf->scroll_up(t->tstate, KRN_TERM_SCROLL_LINES);
        return kb_handler_ok_and_stop;
    }

    if (key == KEY_PAGE_DOWN && kb_is_shift_pressed(kb)) {
        t->tintf->scroll_down(t->tstate, KRN_TERM_SCROLL_LINES);
        return kb_handler_ok_and_stop;
    }

    if (kb_is_alt_pressed(kb)) {

        struct tty *other_tty;
        int fn = kb_get_fn_key_pressed(key);

        if (fn > 0 && t->kd_gfx_mode == KD_TEXT) {

            if (fn > kopt_ttys)
                return kb_handler_ok_and_stop; /* just ignore the key stroke */

            other_tty = ttys[fn];

            if (other_tty == t)
                return kb_handler_ok_and_stop; /* just ignore the key stroke */

            ASSERT(other_tty != NULL);

            set_curr_tty(other_tty);
            return kb_handler_ok_and_stop;
        }
    }

    return tty_keypress_handler_int(t, kb, ke);
}

/* Is there something for a read()? If not, a blocking one waits for it */
bool tty_read_ready_int(struct tty *t)
{
    if (t->c_term.c_lflag & ICANON)
        return t->end_line_delim_count > 0;

    /* Raw mode handling */
    return ringbuf_get_elems(&t->input_ringbuf) >= t->c_term.c_cc[VMIN];
}

/*
 * Takes the first line, or what is left of it, up to `len` bytes. There must be
 * one. An EOF ends the line, but it's not among the bytes, so with nothing else
 * in the line the result is 0. If it comes right after the last byte that has a
 * place in `buf`, it's taken too: it is not an empty line for the next read.
 */
static size_t tty_inbuf_take_line(struct tty *t, char *buf, size_t len)
{
    struct ringbuf *const rb = &t->input_ringbuf;
    bool end_of_line = false;
    size_t n = 0;

    ASSERT(t->end_line_delim_count > 0);

    while (!end_of_line) {

        u8 c = ringbuf_peek_elem1(rb, 0);
        const bool eof = tty_is_special_char(t, c, VEOF);

        if (n == len && !eof)
            break;

        DEBUG_CHECKED_SUCCESS(ringbuf_read_elem1(rb, &c));
        end_of_line = tty_is_line_delim_char(t, c);

        if (!eof)
            buf[n++] = (char)c;
    }

    if (end_of_line)
        t->end_line_delim_count--;

    return n;
}

/*
 * Takes, from the input of the terminal, what a read() of `len` bytes has to
 * return, and sets `count` to its length. Returns false if there is nothing to
 * read yet. It's all in one section: no other reader takes a part of the same
 * bytes, and no flush comes in the middle.
 */
static bool
tty_inbuf_take(struct tty *t, char *buf, size_t len, size_t *count)
{
    bool ready;

    disable_preemption();
    {
        ready = tty_read_ready_int(t);

        if (ready && (t->c_term.c_lflag & ICANON)) {

            *count = tty_inbuf_take_line(t, buf, len);

        } else if (ready) {

            /* In raw mode, just the minimum that the program has asked for */
            const size_t min_len = MAX(t->c_term.c_cc[VMIN], 1u);

            *count = ringbuf_read_bytes(&t->input_ringbuf,
                                        (u8 *)buf,
                                        MIN(len, min_len));
        }
    }
    enable_preemption();
    return ready;
}

/*
 * The job control of the terminal: return 0 if the current process can go on
 * with what it wants to do with `t`, or the error that it has to fail with.
 * `sig` says what that is: SIGTTIN for a read, SIGTTOU for a change of the
 * terminal, and for a write if TOSTOP is set.
 *
 * Only the foreground process group can do that, among the processes that
 * belong to the terminal: the ones that have it as controlling terminal. Any
 * other process, with a different controlling terminal, or none, always can.
 *
 * A process in the background gets the signal, with its whole group, and stops.
 * After SIGCONT, it has to check again: it might be in the foreground now. It
 * cannot stop if it ignores or blocks the signal: a read fails, but the rest is
 * allowed, as that is how a shell gives the terminal to a job and takes it
 * back. If its group is orphaned, everything fails: nobody is expected to send
 * SIGCONT.
 */
int tty_wait_for_foreground(struct tty *t, int sig)
{
    struct process *const pi = get_curr_proc();
    bool interrupted;

    while (pi->proc_tty == t && pi->pgid != t->fg_pgid && !in_panic()) {

        if (!curr_task_takes_signal(sig))
            return sig == SIGTTIN ? -EIO : 0; /* it cannot be stopped */

        if (is_proc_group_orphaned(pi->pgid))
            return -EIO; /* nobody would continue it */

        disable_preemption();
        {
            /* Not with a signal pending: a stop would come before a SIGKILL */
            interrupted = pending_signals();

            if (!interrupted)
                send_signal_to_group(pi->pgid, sig);
        }
        enable_preemption();

        if (interrupted)
            return -EINTR;

        stop_curr_task_in_wait(); /* nothing to do, if `sig` is handled */

        /*
         * A signal that came while the task was stopped has to be taken before
         * what the task was about to do, even if it's in the foreground now: a
         * job that is stopped, then killed, must not write a byte nor change
         * the terminal after `fg`. On Linux its system call starts over, and
         * the signal comes first; here it fails, which is the same if the
         * signal kills, and what a handler without SA_RESTART gets there.
         */
        if (pending_signals())
            return -EINTR;
    }

    return 0;
}

ssize_t
tty_read_int(struct tty *t, struct devfs_handle *h, struct io_cursor *c)
{
    struct task *const curr = get_curr_task();
    char buf[TTY_INPUT_BS];
    size_t count;
    int rc;

    ASSERT(is_preemption_enabled());
    curr->was_stopped = false; /* the stops that count are from here on */

    if ((rc = tty_wait_for_foreground(t, SIGTTIN)))
        return rc;

    if (!c->left)
        return 0;

    /*
     * Wait until there is actually data to return: a completed line in
     * canonical mode, VMIN bytes in raw mode. That is exactly when input_cond
     * is signalled: in canonical mode only on a line delimiter, in raw mode on
     * every byte. Until then, a line is still in the ring, where VERASE can
     * edit it.
     */
    while (true) {

        if (UNLIKELY(curr->stop_pending || curr->was_stopped)) {

            /*
             * A stopped task takes no input. If it was woken up for some, that
             * wake-up goes to the next reader. No lock is held here: see
             * stop_curr_task_in_wait(). The task does not stop here if SIGCONT
             * has come already, but the rest is the same.
             */
            if (tty_read_ready_int(t))
                kcond_signal_one(&t->input_cond);

            stop_curr_task_in_wait();
            curr->was_stopped = false;

            /* The task might have been moved to the background */
            if ((rc = tty_wait_for_foreground(t, SIGTTIN)))
                return rc;

            continue;
        }

        if (tty_inbuf_take(t, buf, MIN(c->left, sizeof(buf)), &count))
            break;

        if (h->fl_flags & O_NONBLOCK)
            return -EAGAIN;

        /*
         * Use a finite timeout instead of KCOND_WAIT_FOREVER: this loop
         * re-checks the predicate with no lock held, so a writer (the
         * kb_worker_thread bottom half) that signals input_cond between our
         * predicate check and our entry into kcond_wait() will hit an empty
         * wait_list and the wakeup is lost. The loop re-checks the predicate,
         * so a wakeup arriving via timeout instead of signal is handled
         * correctly; worst-case latency on a missed signal becomes the timeout.
         *
         * The timeout is intentionally not SCHED_LATENCY_TICKS: under the
         * stress config (KRN_MINIMAL_TIME_SLICE) the slice collapses to 1 tick,
         * which would make every blocked tty reader add itself to the
         * wakeup-timer list every tick and force tick_all_timers() to walk it
         * on each interrupt. That's enough scheduler pressure to perturb boot
         * timing on slow emulators (riscv64 without KVM hangs at the first
         * shell prompt at slice=1). 250ms is still imperceptible for
         * interactive input but keeps the timer-list churn bounded.
         */
        kcond_wait_sig(&t->input_cond, NULL, KRN_TIMER_HZ / 4);

        if (pending_signals())
            return -EINTR;
    }

    kcond_signal_all(&t->output_cond); /* there might be more room now */

    /*
     * The caller's memory was checked before the wait: see io_cursor_prepare().
     * If it does not take all the bytes, because something has changed since
     * then, the others are lost, as on Linux.
     */
    return (ssize_t)io_copy_to(c, buf, count);
}

void tty_input_init(struct tty *t)
{
    kcond_init(&t->output_cond);
    kcond_init(&t->input_cond);
    ringbuf_init(&t->input_ringbuf, TTY_INPUT_BS, 1, t->input_buf);
    t->echo_slot = TTY_NO_SLOT;
}
