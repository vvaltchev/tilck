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
 *
 * printk() works under any lock, so the one of the drawing comes after all the
 * others, except the FPU's. Therefore, no other lock can be acquired in a unit,
 * and no memory allocated or freed. A terminal that needs that while it draws
 * leaves it for after the unit: see term_after_unit_func.
 */

static ALWAYS_INLINE void term_unit_begin(void)
{
    preempt_lock_acquire(&drawing_lock);

    if (LIKELY(!in_panic()))
        VERIFY(!printk_begin_drawing());
}

static ALWAYS_INLINE void term_unit_end(void)
{
    if (LIKELY(!in_panic()))
        printk_end_drawing();

    preempt_lock_release(&drawing_lock);
}

/*
 * The longest unit a terminal may draw: the size of the chunk of text that
 * term_write_in_units() keeps on its stack.
 */
#define TERM_UNIT_MAX_LEN                                80

/*
 * The length of the next unit of a write: up to and including a newline, and
 * no more than `unit_max` bytes. It does not end inside an escape sequence, nor
 * inside a character of more bytes.
 */
size_t term_unit_len(const char *buf, size_t len, size_t unit_max);

/*
 * Draws one unit of a write. `color` carries the color from one unit to the
 * next; `last` tells the last unit of the write, which updates the cursor. That
 * one can have no text, when the write has ended early.
 *
 * Returns the bytes drawn: fewer than `len` when the terminal has to do
 * something before the others, and cannot do it in a unit. Then the unit ends
 * there, and the others are for the next one.
 */
typedef size_t
(*term_draw_func)(term *t, const char *buf, size_t len, u8 *color, bool last);

/*
 * Does what the unit that has just ended could not do. It's called after each
 * unit, in the same section with the preemption disabled: for all the other
 * tasks, the two are one step. A terminal that never needs it has none: NULL.
 */
typedef void (*term_after_unit_func)(term *t);

size_t
term_write_in_units(term *t,
                    struct kmutex *write_lock,
                    size_t unit_max,
                    term_draw_func draw,
                    term_after_unit_func after_unit,
                    struct io_cursor *c,
                    const u8 *color_ref,
                    bool interruptible);
