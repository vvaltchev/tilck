/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/kernel/term.h>
#include <tilck/kernel/term_aux.h>

/*
 * A write on a terminal. A caller that can sleep holds the terminal's write
 * mutex for the whole write, and draws it unit by unit: two such writes never
 * interleave, while printk(), the echo and the scrolling, which do not take
 * the mutex, land between two units. A caller that cannot sleep draws its
 * write as one unit.
 */
void
term_write_in_units(term *t,
                    struct kmutex *write_lock,
                    size_t unit_max,
                    term_draw_func draw,
                    const char *buf,
                    size_t len,
                    u8 color)
{
    size_t n;

    if (in_panic() || !is_preemption_enabled()) {

        term_unit_begin();
        {
            draw(t, buf, len, &color, true);
        }
        term_unit_end();
        return;
    }

    kmutex_lock(write_lock);
    {
        for (; len > 0; buf += n, len -= n) {

            n = term_unit_len(buf, len, unit_max);

            term_unit_begin();
            {
                draw(t, buf, n, &color, n == len);
            }
            term_unit_end();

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
}
