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
 *      the next byte to read                     the next free place
 *         |                                           |
 *         v                                           v
 *         +--------------------------+----------------+
 *         |     for the readers      |    the line    |
 *         +--------------------------+----------------+
 *                                     <-- line_len -->
 *
 * With ICANON, the last `line_len` bytes are the line that is being typed. It
 * has no end yet, so no reader takes it. Only who types touches it: a byte goes
 * at its end, or ERASE, WERASE and KILL take back the last ones. For each of
 * its bytes, `line_undo` has what undoes the echo. It's 0 when there is nothing
 * to undo: for a reply of the terminal, that is not echoed, and for what is
 * typed with ECHO off. When the line gets its end, it's for the readers, and
 * the next one is empty. Without ICANON, there is no line.
 *
 * With ICANON, `end_line_delim_count` is the number of line delimiters before
 * the line: the lines that can be read.
 *
 * Any number of tasks can read, while a worker thread handles what is typed. No
 * interrupt handler does that. So, all of this changes in sections with the
 * preemption disabled, that never sleep. A key is one of them, from the look at
 * the termios to the store of its byte: see tty_send_keyevent().
 *
 * Whatever can give something to read, a byte that is written or a change of
 * the termios, wakes up all the tasks that wait for it, in the same section:
 * the readers and who is in poll() or select(). Each of them looks again. They
 * are a few, and so nobody has to pass a wake-up on. A reader looks and goes to
 * sleep in one section too: see tty_read_int().
 */

void tty_set_input_source(struct tty *t, void (*resume)(void *), void *ctx)
{
    ASSERT(!t->resume_source); /* one for each tty, and forever */

    t->resume_source = resume;
    t->source_ctx = ctx;
}

/*
 * Does the tty want one more byte, from a driver that can hold it back? That's
 * a serial port: the bytes that its driver has not read yet stay in the UART.
 *
 * It does when there is room for it, and when there is nothing to read. In the
 * second case, the buffer can be full of a line that has no end yet. No reader
 * can make room there, so there is nothing to wait for. The byte might be the
 * end of the line, or a character that erases, or one that sends a signal: all
 * of them go through. Any other one that does not fit is dropped.
 *
 * With `false`, the driver has to wait until the tty calls it. The answer can
 * change when a reader takes something, when the input is flushed, and when the
 * termios change, as there might be nothing to read with the new ones. All of
 * them call tty_resume_source() in the section of the change, and the question
 * is one section too. So, no call is missed: a change comes either before the
 * question, which sees it, or after it, and then it finds the driver held.
 */
bool tty_wants_input(struct tty *t)
{
    bool wanted;

    ASSERT(t->resume_source != NULL);

    disable_preemption();
    {
        wanted = !ringbuf_is_full(&t->input_ringbuf) || !tty_read_ready_int(t);
        ASSERT(!wanted || !t->source_held); /* otherwise, a call is missing */

        if (!wanted)
            t->source_held = true;
    }
    enable_preemption();
    return wanted;
}

static void tty_resume_source(struct tty *t)
{
    ASSERT(!is_preemption_enabled());

    if (t->source_held) {
        t->source_held = false;
        t->resume_source(t->source_ctx);
    }
}

void tty_inbuf_reset(struct tty *t)
{
    disable_preemption();
    {
        ringbuf_reset(&t->input_ringbuf);
        t->end_line_delim_count = 0;
        t->line_len = 0;
        tty_resume_source(t);
    }
    enable_preemption();
}

/*
 * After a change of the termios, other characters can be line delimiters. The
 * line that is being typed is what comes after the last of them, so it can be
 * shorter now, and its first bytes are for the readers. It's never longer: what
 * came before the line was already for them.
 */
static void tty_inbuf_recount_delims(struct tty *t)
{
    struct ringbuf *const rb = &t->input_ringbuf;
    u32 after_last = 0;

    ASSERT(!is_preemption_enabled());
    t->end_line_delim_count = 0;

    if (!(t->c_term.c_lflag & ICANON)) {
        t->line_len = 0;
        return;
    }

    for (u32 i = 0; i < ringbuf_get_elems(rb); i++) {

        after_last++;

        if (tty_is_line_delim_char(t, ringbuf_peek_elem1(rb, i))) {
            t->end_line_delim_count++;
            after_last = 0;
        }
    }

    if (after_last < t->line_len) {

        memmove(t->line_undo,
                t->line_undo + t->line_len - after_last,
                after_last * sizeof(t->line_undo[0]));

        t->line_len = after_last;
    }
}

/*
 * To be called after a change of the termios. The delimiters depend on them,
 * and a reader might have something to read now: without ICANON, for example,
 * also a line that has no end yet. Or nothing anymore: with ICANON, if no line
 * has an end. Then, who types has to go on, to end it.
 */
void tty_inbuf_on_termios_change(struct tty *t)
{
    tty_inbuf_recount_delims(t);
    kcond_signal_all(&t->input_cond);
    tty_resume_source(t);
}

/*
 * Is there room for one more byte? There is always, if it ends a line: it can
 * go in the place of the character before it. As on Linux, a line that is too
 * long is cut: without its end, no reader could ever take it, and make room.
 */
static bool tty_inbuf_has_room(struct tty *t, bool line_end)
{
    return line_end || !ringbuf_is_full(&t->input_ringbuf);
}

/*
 * Adds a byte to the input, together with what undoes its echo. This is the
 * only function that does it. Returns false if there is no room.
 */
static bool tty_inbuf_add(struct tty *t, u8 c, u16 undo)
{
    struct ringbuf *const rb = &t->input_ringbuf;
    const bool canon = !!(t->c_term.c_lflag & ICANON);
    const bool line_end = canon && tty_is_line_delim_char(t, c);
    u8 last;

    ASSERT(!is_preemption_enabled());

    if (!tty_inbuf_has_room(t, line_end))
        return false;

    if (ringbuf_is_full(rb)) {

        DEBUG_CHECKED_SUCCESS(ringbuf_unwrite_elem(rb, &last));

        if (t->line_len)
            t->line_len--;
        else if (tty_is_line_delim_char(t, last))
            t->end_line_delim_count--;
    }

    DEBUG_CHECKED_SUCCESS(ringbuf_write_elem1(rb, c));

    if (line_end) {
        t->end_line_delim_count++;
        t->line_len = 0;
    } else if (canon) {
        t->line_undo[t->line_len++] = undo;
    }

    if (line_end || !canon)
        kcond_signal_all(&t->input_cond);

    return true;
}

/* Which characters an erase takes back */
enum tty_char_type {
    tty_any_char,
    tty_blank,
    tty_not_blank,
};

static bool tty_is_char_of_type(u8 c, enum tty_char_type type)
{
    const bool blank = c == ' ' || c == '\t';
    return type == tty_any_char || blank == (type == tty_blank);
}

/* How many characters tty_take_back() can take back, at most */
#define TTY_TAKE_BACK_MAX                                64

/*
 * Takes back the last characters of the line that is being typed, as long as
 * they are of that type, and undoes their echo, if `undo` is true. Returns how
 * many they are: 0 when there are no more.
 *
 * The line and what the screen shows of it change together. So, that's for
 * `max` characters at most, and for no more than the ones that the terminal
 * undoes in one draw unit.
 */
static size_t
tty_take_back(struct tty *t, enum tty_char_type type, size_t max, bool undo)
{
    struct ringbuf *const rb = &t->input_ringbuf;
    const u32 elems = (u32)ringbuf_get_elems(rb);
    u16 echoes[TTY_TAKE_BACK_MAX];
    u32 n = 0;
    u8 c;

    ASSERT(!is_preemption_enabled());
    ASSERT(max <= TTY_TAKE_BACK_MAX);

    while (n < max && n < t->line_len) {

        if (!tty_is_char_of_type(ringbuf_peek_elem1(rb, elems - 1 - n), type))
            break;

        echoes[n] = t->line_undo[t->line_len - 1 - n];
        n++;
    }

    if (n && undo)
        n = (u32)t->tintf->undo_echo(t->tstate, echoes, n);

    for (u32 i = 0; i < n; i++)
        DEBUG_CHECKED_SUCCESS(ringbuf_unwrite_elem(rb, &c));

    t->line_len -= n;
    return n;
}

/*
 * Takes back all of them. Returns false if there was none.
 *
 * On a serial line, undoing the echo of a long line takes up to a quarter of a
 * second. That's too much for one section: so, the one of the key ends after
 * each draw unit, and another one begins. In between, everything is right: what
 * is left of the line is what is left of it on the screen. Who has to run does
 * that there, as between two units of a write: see term_write_in_units(). The
 * keyboard's bottom half has the preemption disabled by itself, for the whole
 * key: for it, nothing ends here.
 */
static bool
tty_take_back_all(struct tty *t, enum tty_char_type type, bool undo)
{
    bool found = false;

    while (tty_take_back(t, type, TTY_TAKE_BACK_MAX, undo)) {

        found = true;

        if (undo) {

            enable_preemption();

            if (is_preemption_enabled() && need_reschedule())
                schedule();

            disable_preemption();
        }
    }

    return found;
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
    bool undo_echo;
    bool found;

    if (ctrl_type == VKILL)
        flags |= ECHOK | ECHOKE;

    undo_echo = t->kd_gfx_mode == KD_TEXT && (lflag & flags) == flags;

    if (ctrl_type == VERASE) {

        found = tty_take_back(t, tty_any_char, 1, undo_echo);

    } else if (ctrl_type == VWERASE) {

        /* The blanks at the end, and then a word, up to the blank before it */
        found = tty_take_back_all(t, tty_blank, undo_echo);
        found = tty_take_back_all(t, tty_not_blank, undo_echo) || found;

    } else {

        found = tty_take_back_all(t, tty_any_char, undo_echo);
    }

    if (!found || undo_echo || !(lflag & ECHO))
        return;

    tty_keypress_echo(t, t->c_term.c_cc[ctrl_type]);

    if (ctrl_type == VKILL && (lflag & ECHOK))
        tty_keypress_echo(t, '\n');
}

/*
 * A typed byte becomes input. Its echo is drawn first, and then the byte is
 * stored with what undoes that. A byte that does not fit is dropped, and has no
 * echo.
 *
 * On a video terminal, the echo goes through the parser of the escape sequences
 * as any other text. So, with ECHOCTL off, it can be the last byte of a query
 * that the user has typed by hand. Then the reply comes from inside the echo,
 * and it's in the input before that byte. If it takes the last free place, the
 * byte is dropped, and there is no echo to undo: it has drawn nothing.
 */
static void tty_type(struct tty *t, u8 c)
{
    const bool canon = !!(t->c_term.c_lflag & ICANON);
    u16 undo;

    ASSERT(!is_preemption_enabled());

    if (!tty_inbuf_has_room(t, canon && tty_is_line_delim_char(t, c)))
        return;

    undo = tty_draw_echo(t, c, tty_get_echo_type(t, c));
    tty_inbuf_add(t, c, undo);
}

static int
tty_handle_non_printable_key(struct kb_dev *kb, struct tty *t, u32 key)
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
        tty_type(t, (u8) *p++);
    }

    return kb_handler_ok_and_continue;
}

/*
 * The terminal's reply to a query from a program (the cursor position, the
 * device attributes): it goes in the input as if typed, but without the special
 * controls and without echo. It comes from the escape parser, while drawing, so
 * it never waits: when there is no room for the whole reply, it's dropped.
 */
void tty_send_reply(struct tty *t, const char *buf, size_t len)
{
    disable_preemption();
    {
        if (ringbuf_get_elems(&t->input_ringbuf) + len <= TTY_INPUT_BS) {
            for (size_t i = 0; i < len; i++)
                DEBUG_CHECKED_SUCCESS(tty_inbuf_add(t, (u8)buf[i], 0));
        }
    }
    enable_preemption();
}

static void tty_handle_typed_byte(struct tty *t, u8 c)
{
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

    tty_type(t, c);
}

/*
 * A key is one step, for any driver: from here to the end, no other task
 * changes the termios, takes the input or writes on the terminal. Only the
 * erase of a long line takes more than one: see tty_take_back_all().
 */
void tty_send_keyevent(struct tty *t, struct key_event ke)
{
    disable_preemption();
    {
        tty_handle_typed_byte(t, (u8)ke.print_char);
    }
    enable_preemption();
}

static int
tty_keypress_handler_int(struct tty *t,
                         struct kb_dev *kb,
                         struct key_event ke)
{
    u8 c = (u8)ke.print_char;
    ASSERT(kb != NULL);

    if (!c)
        return tty_handle_non_printable_key(kb, t, ke.key);

    if (kb_is_alt_pressed(kb))
        tty_type(t, '\e');

    if (kb_is_ctrl_pressed(kb)) {
        if (isalpha(c) || c == '\\' || c == '[') {
            /* ctrl ignores the case of the letter */
            c = (u8)(toupper(c) - 'A' + 1);
        }
    }

    ke.print_char = (char)c;
    tty_send_keyevent(t, ke);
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

    ASSERT(!is_preemption_enabled()); /* a key is one step */

    if (t->mediumraw_mode) {

        const u8 mr = kb->translate_to_mediumraw(ke);

        if (!mr) {

            /*
             * For any reason, we don't have a MEDIUMRAW translation for that
             * key. Just ignore the key press/release, that's it.
             */
            return kb_handler_ok_and_stop;
        }

        tty_type(t, mr);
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
 * read yet. It's all in the caller's section: no other reader takes a part of
 * the same bytes, and no flush comes in the middle.
 */
static bool
tty_inbuf_take(struct tty *t, char *buf, size_t len, size_t *count)
{
    /* In raw mode, just the minimum that the program has asked for */
    const size_t min_len = MAX(t->c_term.c_cc[VMIN], 1u);

    ASSERT(!is_preemption_enabled());

    if (!tty_read_ready_int(t))
        return false;

    *count = t->c_term.c_lflag & ICANON
        ? tty_inbuf_take_line(t, buf, len)
        : ringbuf_read_bytes(&t->input_ringbuf, (u8 *)buf, MIN(len, min_len));

    tty_resume_source(t);
    return true;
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
     * Wait until there is something to return: a line in canonical mode, VMIN
     * bytes in raw mode. Until then, a line is still in the ring, where VERASE
     * can edit it.
     *
     * The task looks at all that can end its wait, and then goes to sleep, in
     * one section with the preemption disabled. So, nothing can come between
     * the two, and whatever comes later wakes it up: some input, a change of
     * the termios, a signal, or SIGCONT after a stop. No timeout is needed.
     */
    while (true) {

        disable_preemption();

        if (UNLIKELY(curr->stop_pending || curr->was_stopped)) {

            /*
             * A stopped task takes no input. No lock is held here: see
             * stop_curr_task_in_wait(). The task does not stop here if SIGCONT
             * has come already, but the rest is the same.
             */
            enable_preemption();
            stop_curr_task_in_wait();
            curr->was_stopped = false;

            /* The task might have been moved to the background */
            if ((rc = tty_wait_for_foreground(t, SIGTTIN)))
                return rc;

            continue;
        }

        if (tty_inbuf_take(t, buf, MIN(c->left, sizeof(buf)), &count)) {
            enable_preemption();
            break;
        }

        if (h->fl_flags & O_NONBLOCK) {
            enable_preemption();
            return -EAGAIN;
        }

        /* It returns with the preemption enabled */
        kcond_wait_sig_atomic(&t->input_cond, KCOND_WAIT_FOREVER);

        if (pending_signals())
            return -EINTR;
    }

    /*
     * The caller's memory was checked before the wait: see io_cursor_prepare().
     * If it does not take all the bytes, because something has changed since
     * then, the others are lost, as on Linux.
     */
    return (ssize_t)io_copy_to(c, buf, count);
}

void tty_input_init(struct tty *t)
{
    kcond_init(&t->input_cond);
    ringbuf_init(&t->input_ringbuf, TTY_INPUT_BS, 1, t->input_buf);
}
