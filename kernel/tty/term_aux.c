/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/string_util.h>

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
 * Who draws between two units of a write, as the echo of the keyboard and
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

/*
 * A write on a terminal. A caller that can sleep holds the terminal's write
 * mutex for the whole write, and draws it unit by unit: two such writes never
 * interleave, while printk(), the scrolling and the echo of the keyboard, which
 * do not take the mutex, land between two units. A caller that cannot sleep
 * draws its write as one unit.
 *
 * The color is read when the write has got its turn: the one before it can have
 * left another color on the terminal.
 *
 * The text comes from the cursor, a unit at a time, into a chunk on the stack,
 * copied with the preemption enabled: the cursor may describe user memory.
 * The unit is drawn from the chunk, up to and including its first newline, see
 * term_unit_len(), and what is left of the chunk moves to its front before it
 * is topped up again. Returns the bytes drawn: when a copy stops short, the
 * write ends with the bytes that came before.
 */
size_t
term_write_in_units(term *t,
                    struct kmutex *write_lock,
                    size_t unit_max,
                    term_draw_func draw,
                    struct io_cursor *c,
                    const u8 *color_ref)
{
    char chunk[TERM_UNIT_MAX_LEN];
    size_t have = 0, tot = 0;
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
                draw(t, chunk, n, &color, !c->left);
                tot += n;
            }
        }
        term_unit_end();
        return tot;
    }

    kmutex_lock(write_lock);
    {
        color = *color_ref;

        while (true) {

            bool last;

            have += io_copy_from(c, chunk + have, unit_max - have);

            if (!have)
                break;

            n = term_unit_len(chunk, have, unit_max);
            last = n == have && (!c->left || c->err);

            term_unit_begin();
            {
                draw(t, chunk, n, &color, last);
            }
            term_unit_end();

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
        }
    }
    kmutex_unlock(write_lock);
    return tot;
}

/*
 * The echo of a typed byte: it's so short that it's always one unit, and its
 * text is in the kernel's memory. When it's drawn depends on who types:
 *
 *    - The bottom half of a serial port can sleep. So, the echo of a serial tty
 *      waits for the write mutex, and it's never inside a program's write.
 *
 *    - The one of the keyboard, kb_irq_bottom_half(), calls the handlers of the
 *      keys with the preemption disabled. So, on a video tty, the echo takes no
 *      mutex and never waits: during a program's write, it's drawn between two
 *      of its units. When the first of them has ended with no newline, the
 *      echo goes in the middle of a line, but not inside an escape sequence:
 *      see term_unit_len().
 */
u16
term_echo_in_unit(term *t,
                  struct kmutex *write_lock,
                  term_echo_func echo,
                  const char *buf,
                  size_t len,
                  const u8 *color_ref)
{
    const bool can_sleep = !in_panic() && is_preemption_enabled();
    u16 res;
    u8 color;

    if (can_sleep)
        kmutex_lock(write_lock);

    color = *color_ref;

    term_unit_begin();
    {
        res = echo(t, buf, len, &color);
    }
    term_unit_end();

    if (can_sleep)
        kmutex_unlock(write_lock);

    return res;
}

/*
 * The opposite, for `count` typed bytes, with the same rules. A caller that can
 * sleep draws it in units of `unit_max` of them at most, and the keyboard, that
 * cannot, as one unit.
 */
void
term_undo_echo_in_units(term *t,
                        struct kmutex *write_lock,
                        size_t unit_max,
                        term_undo_func undo,
                        const u16 *echoes,
                        size_t count)
{
    size_t n;

    if (in_panic() || !is_preemption_enabled()) {

        term_unit_begin();
        {
            undo(t, echoes, count, true);
        }
        term_unit_end();
        return;
    }

    kmutex_lock(write_lock);
    {
        for (size_t i = 0; i < count; i += n) {

            n = MIN(count - i, unit_max);

            term_unit_begin();
            {
                undo(t, echoes + i, n, i + n == count);
            }
            term_unit_end();

            if (need_reschedule())
                schedule();
        }
    }
    kmutex_unlock(write_lock);
}
