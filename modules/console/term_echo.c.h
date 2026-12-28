/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <tilck/common/basic_defs.h>
#include <tilck/kernel/term.h>

#include "video_term_int.h"
#include "term_actions.c.h"
#include "vterm_struct.h"

/*
 * What the echo of a typed byte has done, as echo() gives it to the tty, and
 * the tty gives it back to undo_echo(). There are two cases:
 *
 *    - it has written some cells. An echo has two characters at most (^X), but
 *      the cells can be less than them: without the autowrap, what comes after
 *      a full row goes over its last cell, and has no cell of its own.
 *
 *    - it has moved the cursor, as a tab, a backspace or a carriage return. A
 *      line feed that comes alone, as '\v' does, also moves it down by one row.
 *      When the text scrolls instead, it's the same: the row where the cursor
 *      was is the one above.
 *
 * 0 means that there is nothing to undo.
 *
 * All of the other things that an echo can do are not undone. They need an
 * escape sequence, typed by the user with ECHOCTL off, or a change of charset.
 */
union vterm_echo {

    struct {
        u16 cells    : 2;       /* 1 or 2 */
        u16 wrapped  : 1;       /* the first one was after a full row, and so it
                                   went on the next one */
        u16 color    : 8;       /* of the first one, before the echo */
        u16 bg2      : 4;       /* background of the second one, before it: on
                                   an empty cell, nothing else can be seen */
        u16 moved    : 1;       /* 0 */
    };

    struct {
        u16 cols     : 13;      /* by how many columns, */
        u16 right    : 1;       /* to the right, or to the left, */
        u16 down     : 1;       /* and if it was down by a row too */
        u16 moved_   : 1;       /* 1 */
    };

    u16 val;
};

STATIC_ASSERT(sizeof(union vterm_echo) == sizeof(u16));
STATIC_ASSERT(TERM_ACTION_ARG_MAX <= U32_BITMASK(13));

static u16
term_get_echo_move(struct vterm *t, u16 old_r, u16 old_c, bool scrolled)
{
    const bool down = t->r == old_r + 1 || scrolled;
    const bool right = t->c > old_c;
    const u16 cols = (u16)(right ? t->c - old_c : old_c - t->c);

    if (t->r != old_r && !down)
        return 0;

    if (!cols && !down)
        return 0;

    return (union vterm_echo) {
        .cols = cols & U32_BITMASK(13),
        .right = right,
        .down = down,
        .moved_ = 1,
    }.val;
}

/* The echo of a typed byte: a unit of text, as in term_draw_text() */
static u16
term_draw_echo(struct vterm *const t, const char *buf, u32 len, u8 *color)
{
    const u16 old_r = t->r;
    const u16 old_c = t->c;
    const bool at_end = t->r == *t->end_scroll_region;
    union vterm_echo e = { .val = 0 };
    bool line_feed = false;

    ASSERT(IN_RANGE_INC(len, 1, 2));
    ts_scroll_to_bottom(t);

    for (u32 i = 0; i < len; i++) {

        char c = buf[i];
        struct term_action a = { .type1 = a_none };

        if (term_filter_byte(t, &c, color, &a)) {

            if (c != '\n' && c != '\r' && c != '\t') {

                const bool full = t->c == t->cols;

                if (full)
                    term_internal_leave_full_row(t);

                if (!full || t->autowrap) {

                    if (e.cells) {
                        e.bg2 = get_color_bg(get_curr_cell_color(t));
                    } else {
                        e.wrapped = full;
                        e.color = get_curr_cell_color(t);
                    }

                    e.cells++;
                }
            }

            line_feed = c == '\n';
            term_internal_write_char2(t, c, *color);
        }

        if (a.type1 != a_none)
            term_execute_action(t, &a);
    }

    if (!e.cells && len == 1) {
        const bool scrolled = line_feed && at_end && t->r == old_r;
        e.val = term_get_echo_move(t, old_r, old_c, scrolled);
    }

    if (t->cursor_enabled)
        term_int_enable_cursor(t, true);

    return e.val;
}

/*
 * The tty just keeps what it gets, but here it comes from outside, and other
 * writes can have moved the cursor since then. So, what does not fit with where
 * the cursor is now is ignored: nothing goes out of the screen.
 */
static void term_undo_echo(struct vterm *const t, u16 val)
{
    const union vterm_echo e = { .val = val };

    if (e.moved) {

        const int c = e.right ? t->c - e.cols : t->c + e.cols;

        if (IN_RANGE_INC(c, 0, t->cols) && t->r >= e.down) {
            t->r = (u16)(t->r - e.down);
            t->c = (u16)c;
        }

        return;
    }

    for (u32 i = e.cells; i > 0; i--) {

        const u8 color =
            i == 1 ? e.color : make_color(get_color_fg(e.color), e.bg2);

        if (!t->c) {

            /* The last cell is in this row. The one before it can be above */
            if (i == e.cells || !t->r)
                return;

            t->r--;
            t->c = t->cols;
        }

        t->c--;
        ts_clear_cells(t, t->c, t->c + 1, color);
    }

    if (e.cells && e.wrapped && !t->c && t->r > 0) {
        t->r--;
        t->c = t->cols;
    }
}
