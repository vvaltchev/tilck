/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/string_util.h>

#include <tilck/kernel/term.h>
#include <tilck/kernel/term_aux.h>

/*
 * A write on a terminal. A caller that can sleep holds the terminal's write
 * mutex for the whole write, and draws it unit by unit: two such writes never
 * interleave, while printk() and the scrolling, which do not take the mutex,
 * land between two units. A caller that cannot sleep draws its write as one
 * unit.
 *
 * The color is read when the write has got its turn: the one before it can have
 * left another color on the terminal.
 *
 * The text comes from the cursor, a unit at a time, into a chunk on the stack,
 * copied with the preemption enabled: the cursor may describe user memory.
 * The unit is drawn from the chunk, up to and including its first newline,
 * and what is left of the chunk moves to its front before it is topped up
 * again. Returns the bytes drawn: when a copy stops short, the write ends
 * with the bytes that came before.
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
 * The erase of the echo of `count` characters, in units of `unit_max` of them,
 * at most. It follows the rules of a write: see above.
 */
void
term_erase_echo_in_units(term *t,
                         struct kmutex *write_lock,
                         size_t unit_max,
                         term_erase_func erase,
                         const u8 *echoed,
                         size_t count)
{
    size_t n;

    if (in_panic() || !is_preemption_enabled()) {

        term_unit_begin();
        {
            erase(t, echoed, count, true);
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
                erase(t, echoed + i, n, i + n == count);
            }
            term_unit_end();

            if (need_reschedule())
                schedule();
        }
    }
    kmutex_unlock(write_lock);
}

/*
 * The echo of a typed byte follows the rules of a write too, but it's so short
 * that it's always one unit, and its text is in the kernel's memory.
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

/* The opposite, for `count` typed bytes, in units of `unit_max` at most */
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
