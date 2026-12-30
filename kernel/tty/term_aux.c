/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/string_util.h>

#include <tilck/kernel/sched.h>
#include <tilck/kernel/term.h>
#include <tilck/kernel/term_aux.h>

/* The first of the bytes from `i` on that is not between `first` and `last` */
static size_t
term_skip_bytes(const char *buf, size_t len, size_t i, char first, char last)
{
    while (i < len && IN_RANGE_INC(buf[i], first, last))
        i++;

    return i;
}

/* See the next function */
static size_t term_ctrl_string_len(const char *buf, size_t len)
{
    for (size_t i = 2; i < len; i++) {

        if (buf[i] == '\a')
            return i + 1;

        if (buf[i] == '\033') {

            if (i + 1 == len)
                break; /* it could be the one of ST */

            return buf[i + 1] == '\\' ? i + 2 : i;
        }
    }

    return 0;
}

/*
 * The length of the escape sequence at the beginning of `buf`, or 0 if it goes
 * on after the `len` bytes that are there. This is just the frame of a
 * sequence, the same for the ones that nobody knows. From ECMA-35 and ECMA-48:
 *
 *    - ESC, any number of intermediate bytes, and one final byte.
 *
 *    - ESC [, parameter bytes, intermediate bytes, and one final byte.
 *
 *    - A control string: ESC and one of ] P X ^ _, and then anything, up to ST,
 *      that is ESC \. Many programs end it with BEL.
 *
 * A control character is not a part of a sequence, but in a string: here, the
 * sequence is over before it. That is right for ESC, which begins another one.
 * No program has a reason to write the other ones there.
 */
static size_t term_esc_seq_len(const char *buf, size_t len)
{
    size_t i = 1;

    if (len > 1) {

        switch (buf[1]) {

            case '[':
                i = term_skip_bytes(buf, len, 2, 0x30, 0x3f);
                break;

            case ']':
            case 'P':
            case 'X':
            case '^':
            case '_':
                return term_ctrl_string_len(buf, len);
        }
    }

    i = term_skip_bytes(buf, len, i, 0x20, 0x2f);

    if (i == len)
        return 0;

    return IN_RANGE(buf[i], 0, ' ') ? i : i + 1;
}

/*
 * The length of the character at the beginning of `buf`, or 0 if it goes on
 * after the `len` bytes that are there. In UTF-8, the first byte says how many
 * there are, and the next ones are from 0x80 to 0xbf. Our console draws a cell
 * for each byte, but the other side of a serial line can know better. In any
 * other charset, a byte that looks like the first of some is just that byte.
 */
static ALWAYS_INLINE size_t term_char_len(const char *buf, size_t len)
{
    const u8 c = (u8)buf[0];
    size_t bytes, n;

    if (LIKELY(c < 0xc0 || c >= 0xf8))
        return 1;

    bytes = c < 0xe0 ? 2 : (c < 0xf0 ? 3 : 4);
    n = term_skip_bytes(buf, MIN(len, bytes), 1, '\x80', '\xbf');

    return n == len && n < bytes ? 0 : n;
}

/*
 * Who draws between two units of a write, as the echo of what is typed and
 * printk() do, must not land inside an escape sequence, nor inside a character:
 * it would break it. So, when the unit would end there, it ends before that,
 * which begins the next unit. No state is needed: this is one pass over the
 * bytes of the unit.
 *
 * It cannot do that for a sequence that is longer than a unit, which is cut. In
 * practice, that's a control string, and the terminal does not draw it. Nor for
 * what the program has split between two writes.
 */
size_t term_unit_len(const char *buf, size_t len, size_t unit_max)
{
    const size_t max = MIN(len, unit_max);
    size_t n = 0; /* a unit can always end here */

    while (n < max) {

        const size_t item_len =
            buf[n] == '\033'
                ? term_esc_seq_len(buf + n, max - n)
                : term_char_len(buf + n, max - n);

        if (!item_len)
            return n ? n : max;

        n += item_len;

        if (buf[n - 1] == '\n')
            break;
    }

    return n;
}

/* Does the current task have a signal to take, or a stop? */
static bool term_write_is_interrupted(void)
{
    return pending_signals() || get_curr_task()->stop_pending;
}

static void term_leave_unit(term *t, term_after_unit_func after_unit)
{
    term_unit_end();

    if (after_unit)
        after_unit(t);
}

/*
 * Draws `len` bytes in the unit of the caller. That's one unit, unless the
 * terminal has something to do in the middle of them: see term_draw_func.
 */
static void
term_draw_in_unit(term *t,
                  term_draw_func draw,
                  term_after_unit_func after_unit,
                  const char *buf,
                  size_t len,
                  u8 *color,
                  bool last)
{
    size_t n;

    while ((n = draw(t, buf, len, color, last)) < len) {
        term_leave_unit(t, after_unit);
        term_unit_begin();
        buf += n;
        len -= n;
    }
}

/*
 * A write on a terminal. A caller that can sleep holds the terminal's write
 * mutex for the whole write, and draws it unit by unit: two such writes never
 * interleave, while printk(), the scrolling and the echo of what is typed,
 * which do not take the mutex, land between two units. So, who types never
 * waits for a program. A caller that cannot sleep draws its write as one unit,
 * unless the terminal ends it earlier: see term_draw_func.
 *
 * The color is read when the write has got its turn: the one before it can have
 * left another color on the terminal.
 *
 * The text comes from the cursor, a unit at a time, into a chunk on the stack,
 * copied with the preemption enabled: the cursor may describe user memory.
 * The unit is drawn from the chunk, up to and including its first newline, see
 * term_unit_len(), and what is left of the chunk moves to its front before it
 * is topped up again.
 *
 * Returns the bytes drawn. The write ends before the end of the text when a
 * copy stops short and, if `interruptible`, when the task has a signal to take
 * or has to stop. Nobody asks that before the first unit: so, a signal never
 * makes this return 0. See tty_write_int().
 */
size_t
term_write_in_units(term *t,
                    struct kmutex *write_lock,
                    size_t unit_max,
                    term_draw_func draw,
                    term_after_unit_func after_unit,
                    struct io_cursor *c,
                    const u8 *color_ref,
                    bool interruptible)
{
    char chunk[TERM_UNIT_MAX_LEN];
    size_t have = 0, tot = 0;
    bool last = false;
    size_t n;
    u8 color;

    ASSERT(unit_max <= sizeof(chunk));

    if (in_panic() || !is_preemption_enabled()) {

        /* Such a caller always writes kernel memory, which never faults */
        ASSERT(!c->user);
        color = *color_ref;

        term_unit_begin();
        {
            while ((n = io_copy_from(c, chunk, sizeof(chunk))) > 0) {
                term_draw_in_unit(t, draw, after_unit,
                                  chunk, n, &color, !c->left);
                tot += n;
            }
        }
        term_leave_unit(t, after_unit);
        return tot;
    }

    kmutex_lock(write_lock);
    {
        color = *color_ref;

        while (true) {

            have += io_copy_from(c, chunk + have, unit_max - have);

            if (!have)
                break;

            n = term_unit_len(chunk, have, unit_max);
            last = n == have && (!c->left || c->err);

            /* The unit and what comes after it: nobody else runs in between */
            disable_preemption();
            {
                term_unit_begin();
                {
                    term_draw_in_unit(t, draw, after_unit,
                                      chunk, n, &color, last);
                }
                term_leave_unit(t, after_unit);
            }
            enable_preemption();

            tot += n;
            have -= n;
            memmove(chunk, chunk + n, have);

            /*
             * A timer tick that asked for a reschedule during the unit found
             * the preemption disabled: honor it now, between two units, or a
             * long write would keep the CPU, and delay the echo and the other
             * tasks, until a tick happened to land between two units.
             */
            if (need_reschedule())
                schedule();

            if (interruptible && term_write_is_interrupted())
                break;
        }

        if (tot && !last) {

            /* It has ended early: what is left is to update the cursor */
            term_unit_begin();
            {
                draw(t, chunk, 0, &color, true);
            }
            term_unit_end();
        }
    }
    kmutex_unlock(write_lock);
    return tot;
}
