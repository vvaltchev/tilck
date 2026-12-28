/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/kernel/term.h>
#include <tilck/kernel/sync.h>
#include <tilck/kernel/sched.h>

/*
 * Draw units, shared by the terminals.
 *
 * A terminal changes only inside a unit: a short stretch with the preemption
 * disabled, so nobody waits to start one and nobody else draws until it ends.
 * Interrupts stay enabled: only printk() may arrive inside a unit (from an
 * interrupt handler, or from code called while drawing), and it finds the
 * drawing bit set and appends its text to its ring, which the unit draws
 * before it ends. Any other terminal operation nested in a unit is a bug.
 * Under panic, everything draws directly.
 */

static ALWAYS_INLINE void term_unit_begin(void)
{
    disable_preemption();

    if (LIKELY(!in_panic()))
        VERIFY(!printk_begin_drawing());
}

static ALWAYS_INLINE void term_unit_end(void)
{
    if (LIKELY(!in_panic()))
        printk_end_drawing();

    enable_preemption();
}

/*
 * The longest unit a terminal may draw: the size of the chunk of text that
 * term_write_in_units() keeps on its stack.
 */
#define TERM_UNIT_MAX_LEN                                80

/*
 * The length of the next unit of a write: up to and including a newline, and
 * no more than `unit_max` bytes.
 */
static inline size_t
term_unit_len(const char *buf, size_t len, size_t unit_max)
{
    const size_t n = MIN(len, unit_max);

    for (size_t i = 0; i < n; i++) {
        if (buf[i] == '\n')
            return i + 1;
    }

    return n;
}

/*
 * Draws one unit of a write. `color` carries the color from one unit to the
 * next; `last` tells the last unit of the write, which updates the cursor.
 */
typedef void
(*term_draw_func)(term *t, const char *buf, size_t len, u8 *color, bool last);

size_t
term_write_in_units(term *t,
                    struct kmutex *write_lock,
                    size_t unit_max,
                    term_draw_func draw,
                    struct io_cursor *c,
                    const u8 *color_ref);

/* Erases, in one unit, the echo of `count` characters: see erase_echo() */
typedef void
(*term_erase_func)(term *t, const u8 *echoed, size_t count, bool last);

void
term_erase_echo_in_units(term *t,
                         struct kmutex *write_lock,
                         size_t unit_max,
                         term_erase_func erase,
                         const u8 *echoed,
                         size_t count);

/* Draws, in one unit, the echo of a typed byte: see echo() */
typedef u16
(*term_echo_func)(term *t, const char *buf, size_t len, u8 *color);

u16
term_echo_in_unit(term *t,
                  struct kmutex *write_lock,
                  term_echo_func echo,
                  const char *buf,
                  size_t len,
                  const u8 *color_ref);

/* Undoes, in one unit, the echo of `count` typed bytes: see undo_echo() */
typedef void
(*term_undo_func)(term *t, const u16 *echoes, size_t count, bool last);

void
term_undo_echo_in_units(term *t,
                        struct kmutex *write_lock,
                        size_t unit_max,
                        term_undo_func undo,
                        const u16 *echoes,
                        size_t count);
