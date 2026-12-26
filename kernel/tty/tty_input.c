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
static void tty_keypress_echo(struct tty *t, char c);

#include "tty_ctrl_handlers.c.h"

/*
 * True when tty_keypress_echo() would render byte `c` in caret notation
 * ("^X", two cells) instead of one cell: a control char with ECHOCTL on,
 * excluding the ones echoed literally (TAB, NL, START, STOP).
 */
static bool tty_char_echoed_as_caret(struct tty *t, char c)
{
    const struct termios *const ct = &t->c_term;

    return (c < ' ' || c == 0x7F)   &&
           (ct->c_lflag & ECHOCTL)  &&
           c != '\t' && c != '\n'   &&
           c != ct->c_cc[VSTART]    &&
           c != ct->c_cc[VSTOP];
}

/*
 * Number of screen cells tty_keypress_echo() draws for byte `c`. Caret-echoed
 * control chars take two; everything else takes one. (TAB is special-cased to
 * one here: the video term still tracks tab widths itself for erase.)
 */
static int tty_echo_width(struct tty *t, char c)
{
    return tty_char_echoed_as_caret(t, c) ? 2 : 1;
}

/* The echo: a kernel write of one or two bytes, from the input's handler */
static void tty_echo(struct tty *t, const char *buf, size_t len)
{
    struct io_cursor c;

    io_cursor_kernel(&c, (void *)buf, len);
    t->tintf->write(t->tstate, &c, t->curr_color);
}

static void tty_keypress_echo(struct tty *t, char c)
{
    struct termios *const c_term = &t->c_term;

    if (t->kd_gfx_mode == KD_GRAPHICS)
        return;

    if (c == '\n' && (c_term->c_lflag & ECHONL)) {
        /*
         * From termios' man page:
         *
         *    ECHONL: If ICANON is also set, echo the NL character even if ECHO
         *            is not set.
         */
        tty_echo(t, &c, 1);
        return;
    }

    if (!(c_term->c_lflag & ECHO)) {
        /* If ECHO is not enabled, just don't echo. */
        return;
    }

    /* echo is enabled */

    if (c_term->c_lflag & ICANON) {

        if (c == c_term->c_cc[VEOF]) {
            /* In canonical mode, EOF is never echoed */
            return;
        }

        if (c_term->c_lflag & ECHOK) {
            if (c == c_term->c_cc[VKILL]) {
                tty_echo(t, &c, 1);
                return;
            }
        }

        if (c_term->c_lflag & ECHOE) {

            /*
             * From termios' man page:
             *
             *    ECHOE
             *        If ICANON is also set, the ERASE character erases the
             *        preceding input character, and WERASE erases the preceding
             *        word.
             */


            if (c == c_term->c_cc[VWERASE] || c == c_term->c_cc[VERASE]) {
                tty_echo(t, &c, 1);
                return;
            }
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
    if (tty_char_echoed_as_caret(t, c)) {
        char mini_buf[2] = { '^', c + 0x40 };
        tty_echo(t, mini_buf, 2);
        return;
    }

    /* Just ECHO a regular character */
    tty_echo(t, &c, 1);
}

static inline bool tty_inbuf_is_empty(struct tty *t)
{
    bool ret;
    disable_preemption();
    {
        ret = ringbuf_is_empty(&t->input_ringbuf);
    }
    enable_preemption();
    return ret;
}

void tty_inbuf_reset(struct tty *t)
{
    disable_preemption();
    {
        ringbuf_reset(&t->input_ringbuf);
        t->end_line_delim_count = 0;
    }
    enable_preemption();
}

static inline u8 tty_inbuf_read_elem(struct tty *t)
{
    u8 ret = 0;
    disable_preemption();
    {
        ASSERT(!tty_inbuf_is_empty(t));
        DEBUG_CHECKED_SUCCESS(ringbuf_read_elem1(&t->input_ringbuf, &ret));
        kcond_signal_all(&t->output_cond);
    }
    enable_preemption();
    return ret;
}

static inline bool tty_inbuf_drop_last_written_elem(struct tty *t)
{
    u8 c;
    bool ret;

    disable_preemption();
    {
        ret = ringbuf_unwrite_elem(&t->input_ringbuf, &c);
    }
    enable_preemption();

    /*
     * Erase exactly as many cells as we echoed for this byte. A caret-echoed
     * control char like ESC drew "^[" (two cells); a single VERASE would leave
     * a stray '^'. Only erase when a byte was actually dropped, so backspacing
     * at the start of the line never touches what was printed before it.
     */
    if (ret) {

        const int width = tty_echo_width(t, (char)c);

        for (int i = 0; i < width; i++)
            tty_keypress_echo(t, (char)t->c_term.c_cc[VERASE]);
    }

    return ret;
}

static void
tty_inbuf_write_elem(struct tty *t, u8 c, bool block)
{
    bool ok;
    ASSERT(in_panic() || !block || is_preemption_enabled());

    while (true) {

        disable_preemption();
        {
            ok = ringbuf_write_elem1(&t->input_ringbuf, c);
        }
        enable_preemption();

        if (LIKELY(ok)) {
            /* Everything is fine, we wrote the `c` in the ringbuf */
            tty_keypress_echo(t, (char)c);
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

static inline bool tty_is_line_delim_char(struct tty *t, u8 c)
{
    return c == '\n'                 ||
           c == t->c_term.c_cc[VEOF] ||
           c == t->c_term.c_cc[VEOL] ||
           c == t->c_term.c_cc[VEOL2];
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
            DEBUG_CHECKED_SUCCESS(ringbuf_write_elem1(rb, c));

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
    if (c == t->c_term.c_cc[VERASE]) {

        tty_inbuf_drop_last_written_elem(t);

    } else {

        tty_inbuf_write_elem(t, c, block);

        if (tty_is_line_delim_char(t, c)) {
            t->end_line_delim_count++;
            kcond_signal_one(&t->input_cond);
        }
    }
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
    if (tty_handle_special_controls(t, c, block))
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

/*
 * Copies the handle's read buffer to the caller, as much as the cursor takes:
 * only that leaves the buffer.
 */
static size_t
tty_flush_read_buf(struct devfs_handle *h, struct io_cursor *c)
{
    struct tty_handle_extra *eh = (void *)&h->extra;
    offt rem = eh->read_buf_used - eh->read_pos;
    size_t m;

    ASSERT(rem >= 0);

    m = io_copy_to(c, eh->read_buf + eh->read_pos, (size_t)rem);
    eh->read_pos += (offt)m;

    if (eh->read_pos == eh->read_buf_used) {
        eh->read_buf_used = 0;
        eh->read_pos = 0;
    }

    return m;
}

/*
 * Returns:
 *    - TRUE when caller's read loop should continue
 *    - FALSE when caller's read loop should STOP
 */
static bool
tty_internal_read_single_char_from_kb(struct tty *t,
                                      struct devfs_handle *h,
                                      bool *delim_break)
{
    struct tty_handle_extra *eh = (void *)&h->extra;
    u8 c = tty_inbuf_read_elem(t);

    eh->read_buf[eh->read_buf_used++] = (char)c;

    if (t->c_term.c_lflag & ICANON) {

        if (tty_is_line_delim_char(t, c)) {
            ASSERT(t->end_line_delim_count > 0);
            t->end_line_delim_count--;
            *delim_break = true;

            /* All line delimiters except EOF are kept */
            if (c == t->c_term.c_cc[VEOF])
                eh->read_buf_used--;
        }

        return !*delim_break;
    }

    /*
     * In raw mode it makes no sense to read until a line delim is
     * found: we should read the minimum necessary.
     */
    return !(eh->read_buf_used >= t->c_term.c_cc[VMIN]);
}

static inline bool
tty_internal_should_read_return(struct tty *t,
                                struct devfs_handle *h,
                                size_t read_cnt,
                                bool delim_break)
{
    struct tty_handle_extra *eh = (void *)&h->extra;

    if (t->c_term.c_lflag & ICANON) {
        return
            delim_break ||
                (t->end_line_delim_count > 0 &&
                   (eh->read_buf_used==TTY_READ_BS || read_cnt==TTY_INPUT_BS));
    }

    /* Raw mode handling */
    return read_cnt >= t->c_term.c_cc[VMIN];
}

bool tty_read_ready_int(struct tty *t, struct devfs_handle *h)
{
    struct tty_handle_extra *eh = (void *)&h->extra;

    if (t->c_term.c_lflag & ICANON) {
        return eh->read_allowed_to_return || t->end_line_delim_count > 0;
    }

    /* Raw mode handling */
    return ringbuf_get_elems(&t->input_ringbuf) >= t->c_term.c_cc[VMIN];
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
    struct tty_handle_extra *eh = (void *)&h->extra;
    struct task *const curr = get_curr_task();
    bool delim_break;
    size_t read_count = 0;
    int rc;

    ASSERT(is_preemption_enabled());
    curr->was_stopped = false; /* the stops that count are from here on */

    if ((rc = tty_wait_for_foreground(t, SIGTTIN)))
        return rc;

    if (!c->left)
        return 0;

    if (eh->read_buf_used) {

        if (!(h->fl_flags & O_NONBLOCK))
            return (ssize_t) tty_flush_read_buf(h, c);

        /*
         * The file description is in NON-BLOCKING mode: this means we cannot
         * just return the buffer to the user even if there is something left in
         * it because the tty might be in canonical mode (and we're not sure the
         * user pressed ENTER). Therefore, we have to check an additional flag
         * called read_allowed_to_return that is set if the user actually
         * pressed ENTER (precisely: a line delimiter has been written to the
         * tty). In the BLOCKING mode case (default), we can, instead, actually
         * flush the buffer and return because read_buf_used > 0 means just that
         * user's buffer was just not big enough.
         */

        if (eh->read_allowed_to_return) {

            ssize_t ret = (ssize_t) tty_flush_read_buf(h, c);

            if (!eh->read_buf_used)
                eh->read_allowed_to_return = false;

            return ret;
        }
    }

    eh->read_allowed_to_return = false;

    do {

        if ((h->fl_flags & O_NONBLOCK) && !tty_read_ready_int(t, h))
            return -EAGAIN;

        /*
         * Wait until there is actually data to return: a completed line in
         * canonical mode, VMIN bytes in raw mode. That is exactly when
         * input_cond is signalled (canonical signals only on a line delimiter;
         * raw on every byte), so tty_read_ready_int() is the correct predicate.
         * A looser "ring is non-empty" check would let the periodic timeout
         * below drain a half-typed canonical line into read_buf before ENTER,
         * breaking VERASE/backspace line editing.
         */
        while (true) {

            if (UNLIKELY(curr->stop_pending || curr->was_stopped)) {

                /*
                 * A stopped task takes no input. If it was woken up for some,
                 * that wake-up goes to the next reader. No lock is held here:
                 * see stop_curr_task_in_wait(). The task does not stop here if
                 * SIGCONT has come already, but the rest is the same.
                 */
                if (tty_read_ready_int(t, h))
                    kcond_signal_one(&t->input_cond);

                stop_curr_task_in_wait();
                curr->was_stopped = false;

                /* The task might have been moved to the background */
                if ((rc = tty_wait_for_foreground(t, SIGTTIN)))
                    return rc;

                continue;
            }

            if (tty_read_ready_int(t, h))
                break;

            /*
             * Use a finite timeout instead of KCOND_WAIT_FOREVER: this loop
             * re-checks the predicate with no lock held, so a writer
             * (the kb_worker_thread bottom half) that signals input_cond
             * between our predicate check and our entry into kcond_wait()
             * will hit an empty wait_list and the wakeup is lost. The
             * outer while() re-checks the predicate, so a wakeup arriving
             * via timeout instead of signal is handled correctly; worst-
             * case latency on a missed signal becomes the timeout.
             *
             * The timeout is intentionally not SCHED_LATENCY_TICKS: under
             * the stress config (KRN_MINIMAL_TIME_SLICE) the slice
             * collapses to 1 tick, which would make every blocked tty
             * reader add itself to the wakeup-timer list every tick and
             * force tick_all_timers() to walk it on each interrupt. That's
             * enough scheduler pressure to perturb boot timing on slow
             * emulators (riscv64 without KVM hangs at the first shell
             * prompt at slice=1). 250ms is still imperceptible for
             * interactive input but keeps the timer-list churn bounded.
             */
            kcond_wait_sig(&t->input_cond, NULL, KRN_TIMER_HZ / 4);

            if (pending_signals())
                return -EINTR;
        }

        delim_break = false;

        if (!(h->fl_flags & O_NONBLOCK)) {
            ASSERT(eh->read_buf_used == 0);
            ASSERT(eh->read_pos == 0);
        }

        while (!tty_inbuf_is_empty(t)                                    &&
               eh->read_buf_used < TTY_READ_BS                           &&
               tty_internal_read_single_char_from_kb(t, h, &delim_break)) { }

        if (!(h->fl_flags & O_NONBLOCK) || !(t->c_term.c_lflag & ICANON))
            read_count += tty_flush_read_buf(h, c);

        ASSERT(t->end_line_delim_count >= 0);

        /* A copy to the caller stopped short: return what reached it */
        if (c->err)
            return (ssize_t) read_count;

    } while (!tty_internal_should_read_return(t, h, read_count, delim_break));

    if (h->fl_flags & O_NONBLOCK) {

        /*
         * If we got here in NONBLOCK mode, that means we exited the loop
         * properly with tty_internal_should_read_return() returning true. Now
         * we have to flush the read buffer.
         */

        read_count += tty_flush_read_buf(h, c);

        if (eh->read_buf_used)
            eh->read_allowed_to_return = true;
    }

    return (ssize_t) read_count;
}

void tty_update_ctrl_handlers(struct tty *t)
{
    bzero(t->ctrl_handlers, 256 * sizeof(tty_ctrl_sig_func));
    tty_set_ctrl_handler(t, VSTOP, tty_ctrl_stop);
    tty_set_ctrl_handler(t, VSTART, tty_ctrl_start);
    tty_set_ctrl_handler(t, VINTR, tty_ctrl_intr);
    tty_set_ctrl_handler(t, VSUSP, tty_ctrl_susp);
    tty_set_ctrl_handler(t, VQUIT, tty_ctrl_quit);
    tty_set_ctrl_handler(t, VEOF, tty_ctrl_eof);
    tty_set_ctrl_handler(t, VEOL, tty_ctrl_eol);
    tty_set_ctrl_handler(t, VEOL2, tty_ctrl_eol2);
    tty_set_ctrl_handler(t, VREPRINT, tty_ctrl_reprint);
    tty_set_ctrl_handler(t, VDISCARD, tty_ctrl_discard);
    tty_set_ctrl_handler(t, VLNEXT, tty_ctrl_lnext);
}

void tty_input_init(struct tty *t)
{
    kcond_init(&t->output_cond);
    kcond_init(&t->input_cond);
    ringbuf_init(&t->input_ringbuf, TTY_INPUT_BS, 1, t->input_buf);
    tty_update_ctrl_handlers(t);
}
