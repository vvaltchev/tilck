/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <tilck/common/basic_defs.h>
#include <tilck/common/color_defs.h>
#include <tilck/common/utils.h>
#include <tilck/common/string_util.h>


#include <tilck/kernel/term.h>
#include "video_term_int.h"
#include "vterm_struct.h"

#define DEFINE_TERM_ACTION_0(name)                                       \
    static void                                                          \
    __term_action_##name(term *_t, ulong __u1, ulong __u2, ulong __u3) { \
        struct vterm *const t = _t;                                      \
        term_action_##name(t);                                           \
    }

#define DEFINE_TERM_ACTION_1(name, t1)                                   \
    static void                                                          \
    __term_action_##name(term *_t, ulong __a1, ulong __u1, ulong __u2) { \
        struct vterm *const t = _t;                                      \
        term_action_##name(t, (t1)__a1);                                 \
    }

#define DEFINE_TERM_ACTION_2(name, t1, t2)                               \
    static void                                                          \
    __term_action_##name(term *_t, ulong __a1, ulong __a2, ulong __u1) { \
        struct vterm *const t = _t;                                      \
        term_action_##name(t, (t1)__a1, (t2)__a2);                       \
    }

#define DEFINE_TERM_ACTION_3(name, t1, t2, t3)                           \
    static void                                                          \
    __term_action_##name(term *_t, ulong __a1, ulong __a2, ulong __a3) { \
        struct vterm *const t = _t;                                      \
        term_action_##name(t, (t1)__a1, (t2)__a2, (t3)__a3);             \
    }

#define CALL_ACTION_FUNC_0(func, t)                                \
    (func)((t), 0, 0, 0)

#define CALL_ACTION_FUNC_1(func, t, a1)                            \
    (func)((t), (ulong)(a1), 0, 0)

#define CALL_ACTION_FUNC_2(func, t, a1, a2)                        \
    (func)((t), (ulong)(a1), (ulong)(a2), 0)

#define CALL_ACTION_FUNC_3(func, t, a1, a2, a3)                    \
    (func)((t), (ulong)(a1), (ulong)(a2), (ulong)(a3))

static void
term_action_none(struct vterm *const t)
{
    /* do nothing */
}

DEFINE_TERM_ACTION_0(none)

static void
term_action_non_buf_scroll(struct vterm *const t,
                           u16 n,
                           enum term_scroll_type st)
{
    ASSERT(st == term_scroll_up || st == term_scroll_down);
    ts_end_pending_wrap(t);

    if (st == term_scroll_up)
        term_internal_non_buf_scroll_up(t, n);
    else
        term_internal_non_buf_scroll_down(t, n);
}

DEFINE_TERM_ACTION_2(non_buf_scroll, u16, enum term_scroll_type)

static void
term_action_move_cur(struct vterm *const t, int row, int col)
{
    term_int_move_cur(t, row, col);
}

DEFINE_TERM_ACTION_2(move_cur, int, int)

/*
 * Gives a byte to the filter, that can change it. Returns true if what is in
 * `c` after that has to be written. In any case, there can be an action.
 *
 * NOTE: `c` must be the caller's own copy, and not a part of the text.
 */
static ALWAYS_INLINE bool
term_filter_byte(struct vterm *const t,
                 char *c,
                 u8 *color,
                 struct term_action *a)
{
    if (UNLIKELY(t->filter == NULL))
        return true; /* No tty on this term yet: no filter, plain text */

    return t->filter((u8 *)c, color, a, t->filter_ctx) == TERM_FILTER_WRITE_C;
}

/* Does the unit have to end here, for something that cannot be done in it? */
static ALWAYS_INLINE bool ts_has_late_work(struct vterm *const t)
{
    return t->late_func || t->late_alt_modes;
}

/*
 * A unit of a program's text, through the filter: the tty's escape parser.
 * `color` is the color of the text before the filter changes it, and the
 * filter's last change is left there for the next unit of the same write.
 * Only the last unit of a write updates the visible cursor: any drawing
 * between two units (printk(), the echo) updates it itself.
 *
 * Returns the bytes drawn: it stops where the unit has to end. That can be
 * before the first of them, as this text may not be the first one of its unit.
 */
static u32
term_draw_text(struct vterm *const t,
               const char *buf,
               u32 len,
               u8 *color,
               bool last)
{
    u32 n;

    ts_scroll_to_bottom(t);

    for (n = 0; n < len && !ts_has_late_work(t); n++) {

        char c = buf[n];
        struct term_action a = { .type1 = a_none };

        if (LIKELY(term_filter_byte(t, &c, color, &a)))
            term_internal_write_char2(t, c, *color);

        if (UNLIKELY(a.type1 != a_none))
            term_execute_action(t, &a);
    }

    if (last && n == len && t->cursor_enabled) {
        t->vi->enable_cursor();
        ts_draw_cursor(t);
    }

    return n;
}

/* Direct write without any filter nor move_cursor/flush */
static void
term_action_direct_write(struct vterm *const t, char *buf, u32 len, u8 color)
{
    for (u32 i = 0; i < len; i++)
        term_internal_write_char2(t, buf[i], color);
}

DEFINE_TERM_ACTION_3(direct_write, char *, u32, u8)

/*
 * printk()'s text: plain, no filter, '\n' starts a new line at column 0,
 * and the view stays where it is. When the user has scrolled back, the text
 * goes only into the buffer, at the live position, and shows when the view
 * returns to the bottom. The modes that a program has set for its own text are
 * not for this one.
 */
static void
term_action_raw_write(struct vterm *const t,
                      const char *buf,
                      u32 len,
                      u8 color)
{
    const struct video_interface *const vi = t->vi;
    const u32 view = t->scroll;
    const bool at_bottom = ts_is_at_bottom(t);
    const bool insert_mode = t->insert_mode;
    const bool autowrap = t->autowrap;
    const u8 blank_color = t->blank_color;

    if (!at_bottom) {
        t->scroll = t->max_scroll;      /* address the live screen */
        t->vi = &no_output_vi;
    }

    t->insert_mode = false;
    t->autowrap = true;
    t->blank_color = color;

    for (u32 i = 0; i < len; i++) {

        if (buf[i] == '\n')
            t->c = 0;

        term_internal_write_char2(t, buf[i], color);
    }

    t->insert_mode = insert_mode;
    t->autowrap = autowrap;
    t->blank_color = blank_color;

    if (!at_bottom) {
        t->vi = vi;
        ts_return_to_view(t, view);
        return;
    }

    if (t->cursor_enabled)
        ts_draw_cursor(t);
}

static void
term_action_move_cur_rel(struct vterm *const t, s16 dr, s16 dc)
{
    if (!t->buffer)
        return;

    t->r = (u16) CLAMP((int)t->r + dr, 0, t->rows - 1);
    t->c = (u16) CLAMP((int)ts_get_cursor_col(t) + dc, 0, t->cols - 1);

    if (t->cursor_enabled)
        ts_draw_cursor(t);
}

DEFINE_TERM_ACTION_2(move_cur_rel, s16, s16)

static void
term_action_reverse_line_feed(struct vterm *const t)
{
    if (!t->buffer)
        return;

    ts_end_pending_wrap(t);
    term_internal_decr_row(t);

    if (t->cursor_enabled)
        ts_draw_cursor(t);
}

DEFINE_TERM_ACTION_0(reverse_line_feed)

/*
 * Save the cursor for a program, and go back to it. A pending wrap is a part of
 * the cursor. Each screen has its own saved cursor: at the top left, if nobody
 * saved it.
 */
static void
term_action_save_cursor(struct vterm *const t)
{
    struct saved_cursor *const saved = &t->saved_cursors[t->using_alt_buffer];

    saved->r = t->r;
    saved->c = t->autowrap ? t->c : ts_get_cursor_col(t);
}

DEFINE_TERM_ACTION_0(save_cursor)

static void
term_action_restore_cursor(struct vterm *const t)
{
    struct saved_cursor *const saved = &t->saved_cursors[t->using_alt_buffer];

    t->r = saved->r;
    t->c = saved->c;

    if (t->cursor_enabled)
        ts_draw_cursor(t);
}

DEFINE_TERM_ACTION_0(restore_cursor)

/* The stop of the cursor's column, or all of them */
static void
term_action_set_tab_stops(struct vterm *const t, bool all, bool enabled)
{
    if (all)
        memset(t->tab_stops, enabled ? 0xff : 0, sizeof(t->tab_stops));
    else
        ts_set_tab_stop(t, ts_get_cursor_col(t), enabled);
}

DEFINE_TERM_ACTION_2(set_tab_stops, bool, bool)

static void ts_use_main_screen(struct vterm *const t)
{
    t->using_alt_buffer = false;
    t->start_scroll_region = &t->main_scroll_region_start;
    t->end_scroll_region = &t->main_scroll_region_end;
}

static void ts_use_alt_screen(struct vterm *const t)
{
    t->using_alt_buffer = true;
    t->start_scroll_region = &t->alt_scroll_region_start;
    t->end_scroll_region = &t->alt_scroll_region_end;
}

/*
 * Back to the initial state, for all that the terminal has: after init_vterm(),
 * whatever a sequence can change has to be set here too. The state that is not
 * of the terminal but of the escape parser is in reset_console_data().
 */
static void term_action_reset(struct vterm *const t)
{
    ts_use_main_screen(t);
    ts_reset_alt_screen(t);
    ts_reset_tab_stops(t);

    t->main_scroll_region_start = t->alt_scroll_region_start = 0;
    t->main_scroll_region_end = t->alt_scroll_region_end = t->rows - 1;
    t->scroll = t->max_scroll = t->history_start = 0;
    t->r = t->c = 0;
    bzero(t->saved_cursors, sizeof(t->saved_cursors));

    for (u16 i = 0; i < t->rows; i++)
        ts_clear_row(t, i, DEFAULT_COLOR16);

    t->insert_mode = false;
    t->autowrap = true;
    t->blank_color = DEFAULT_COLOR16;
    term_int_enable_cursor(t, true);
}

DEFINE_TERM_ACTION_0(reset)

static void
term_action_erase_in_display(struct vterm *const t, int mode)
{
    const u16 cur_col = ts_get_cursor_col(t);

    switch (mode) {

        case 0:
            /* Clear the screen from the cursor position up to the end */
            {
                ts_clear_cells(t, cur_col, t->cols, t->blank_color);

                for (u16 i = t->r + 1; i < t->rows; i++)
                    ts_clear_row(t, i, t->blank_color);
            }
            break;

        case 1:
            /* Clear the screen from the beginning up to the cursor, included */
            {
                for (u16 i = 0; i < t->r; i++)
                    ts_clear_row(t, i, t->blank_color);

                ts_clear_cells(t, 0, cur_col + 1, t->blank_color);
            }
            break;

        case 2:
            /* Clear the whole screen */
            {
                for (u16 i = 0; i < t->rows; i++)
                    ts_clear_row(t, i, t->blank_color);
            }
            break;

        case 3:
            /* Clear the whole screen and erase the history too */
            {
                for (u16 i = 0; i < t->rows; i++)
                    ts_clear_row(t, i, t->blank_color);

                t->history_start = t->max_scroll;
            }
            break;

        default:
            return;
    }

    ts_end_pending_wrap(t);
}

DEFINE_TERM_ACTION_1(erase_in_display, int)

static void
term_action_erase_in_line(struct vterm *const t, int mode)
{
    const u16 cur_col = ts_get_cursor_col(t);

    switch (mode) {

        case 0:
            ts_clear_cells(t, cur_col, t->cols, t->blank_color);
            break;

        case 1:
            ts_clear_cells(t, 0, cur_col + 1, t->blank_color);
            break;

        case 2:
            ts_clear_row(t, t->r, t->blank_color);
            break;

        default:
            return;
    }

    ts_end_pending_wrap(t);
}

DEFINE_TERM_ACTION_1(erase_in_line, int)

static void
term_action_del(struct vterm *const t,
                enum term_del_type del_type,
                int m)
{
    switch (del_type) {

        case TERM_DEL_ERASE_IN_DISPLAY:
            term_action_erase_in_display(t, m);
            break;

        case TERM_DEL_ERASE_IN_LINE:
            term_action_erase_in_line(t, m);
            break;

        default:
            NOT_REACHED();
    }
}

DEFINE_TERM_ACTION_2(del, enum term_del_type, int)

static void
term_action_ins_blank_chars(struct vterm *const t, u16 n)
{
    ts_end_pending_wrap(t);
    n = (u16)MIN(n, t->cols - t->c);
    ts_shift_cells(t, t->c + n, t->c);
}

DEFINE_TERM_ACTION_1(ins_blank_chars, u16)

static void
term_action_del_chars_in_line(struct vterm *const t, u16 n)
{
    ts_end_pending_wrap(t);
    n = (u16)MIN(n, t->cols - t->c);
    ts_shift_cells(t, t->c, t->c + n);
}

DEFINE_TERM_ACTION_1(del_chars_in_line, u16)

static void
term_action_erase_chars_in_line(struct vterm *const t, u16 n)
{
    ts_end_pending_wrap(t);
    n = (u16)MIN(n, t->cols - t->c);
    ts_clear_cells(t, t->c, t->c + n, t->blank_color);
}

DEFINE_TERM_ACTION_1(erase_chars_in_line, u16)

static void
term_action_pause_output(struct vterm *const t)
{
    /* Not paused already, or we would lose the interface saved by that pause */
    ASSERT(t->vi != &no_output_vi || t->saved_vi == &no_output_vi);

    if (t->vi->disable_static_elems_refresh)
        t->vi->disable_static_elems_refresh();

    t->vi->disable_cursor();
    t->saved_vi = t->vi;
    t->vi = &no_output_vi;
}

static void
term_action_restart_output(struct vterm *const t)
{
    t->vi = t->saved_vi;
    term_redraw(t);

    if (t->scroll == t->max_scroll)
        term_int_enable_cursor(t, t->cursor_enabled);

    if (!in_panic()) {
        if (t->vi->redraw_static_elements)
            t->vi->redraw_static_elements();

        if (t->vi->enable_static_elems_refresh)
            t->vi->enable_static_elems_refresh();
    }
}

/* The other functions draw what they change. Here, it is up to the caller */
static void ts_buf_clear_screen(struct vterm *const t)
{
    for (u16 row = 0; row < t->rows; row++)
        ts_buf_clear_row(t, row, t->blank_color);
}

/*
 * Puts in the buffer the screen that is not in use, and keeps the other one as
 * it is. The history of the main screen stays where it is: the alternate one
 * uses just the rows on the screen. The buffer is a ring, so these rows may not
 * be contiguous in memory.
 */
static void ts_buf_swap_screens(struct vterm *const t)
{
    for (u16 row = 0; row < t->rows; row++) {

        u16 *const cells = get_buf_row(t, row);
        u16 *const other_cells = &t->other_screen[row * t->cols];

        for (u16 col = 0; col < t->cols; col++) {
            const u16 entry = cells[col];
            cells[col] = other_cells[col];
            other_cells[col] = entry;
        }
    }

    if (t->using_alt_buffer)
        ts_use_main_screen(t);
    else
        ts_use_alt_screen(t);
}

/*
 * The modes 47, 1047 and 1049, as in the documentation of xterm:
 *
 *      47: just switches between the two screens
 *    1047: as 47, but it clears the alternate screen before leaving it
 *    1049: saves the cursor, as ESC 7, and clears the alternate screen after
 *          entering it. Leaving it, restores the cursor as ESC 8
 *
 * Without the memory for the alternate screen, the main one stays in use, and
 * keeps its text. On the main screen, there is nothing to leave.
 *
 * The first time, the memory is allocated between two draw units, and this is
 * called in the second one: see term_action_set_modes().
 */
static void
term_set_alt_screen(struct vterm *const t, u32 modes, bool enabled)
{
    if (enabled) {

        if (modes & term_mode_alt_1049)
            term_action_save_cursor(t);

        if (!t->other_screen)
            return;

        if (!t->using_alt_buffer)
            ts_buf_swap_screens(t);

        if (modes & term_mode_alt_1049)
            ts_buf_clear_screen(t);

    } else {

        if (!t->using_alt_buffer)
            return;

        if (modes & term_mode_alt_1047)
            ts_buf_clear_screen(t);

        ts_buf_swap_screens(t);

        if (modes & term_mode_alt_1049)
            term_action_restore_cursor(t);
    }

    t->vi->disable_cursor();
    term_redraw(t);
    term_int_enable_cursor(t, t->cursor_enabled);
}

static void
term_action_set_modes(struct vterm *const t, u32 modes, bool enabled)
{
    if (modes & TERM_MODES_ALT_SCREEN) {

        /*
         * The first time, there is no memory for the alternate screen, and in a
         * draw unit nobody can allocate it. So, that switch comes right after
         * the unit. The other modes are the same on both of the screens.
         */
        if (enabled && !t->other_screen)
            t->late_alt_modes = modes & TERM_MODES_ALT_SCREEN;
        else
            term_set_alt_screen(t, modes, enabled);
    }

    if (modes & term_mode_insert)
        t->insert_mode = enabled;

    if (modes & term_mode_autowrap)
        ts_set_autowrap(t, enabled);

    if (modes & term_mode_cursor)
        term_int_enable_cursor(t, enabled);
}

DEFINE_TERM_ACTION_2(set_modes, u32, bool)

static void
term_action_ins_blank_lines(struct vterm *const t, u32 n)
{
    const u16 eR = *t->end_scroll_region + 1;

    if (!t->buffer || !n)
        return;

    if (!ts_is_cursor_in_scroll_region(t))
        return; /* we're outside the scrolling region: do nothing */

    ts_end_pending_wrap(t);
    ts_buf_shift_rows_down(t, t->r, eR, n);
    term_redraw_scroll_region(t);
}

DEFINE_TERM_ACTION_1(ins_blank_lines, u32)

static void
term_action_del_lines(struct vterm *const t, u32 n)
{
    const u16 eR = *t->end_scroll_region + 1;

    if (!t->buffer || !n)
        return;

    if (!ts_is_cursor_in_scroll_region(t))
        return; /* we're outside the scrolling region: do nothing */

    ts_end_pending_wrap(t);
    ts_buf_shift_rows_up(t, t->r, eR, n);
    term_redraw_scroll_region(t);
}

DEFINE_TERM_ACTION_1(del_lines, u32)

static void
term_action_set_scroll_region(struct vterm *const t, u16 start, u16 end)
{
    start = (u16) CLAMP(start, 0u, t->rows - 1u);
    end = (u16) CLAMP(end, 0u, t->rows - 1u);

    if (start >= end)
        return;

    *t->start_scroll_region = start;
    *t->end_scroll_region = end;
    term_int_move_cur(t, 0, 0);
}

DEFINE_TERM_ACTION_2(set_scroll_region, u16, u16)

/* Nothing to do in the unit: see vterm_after_unit() */
static void
term_action_after_unit(struct vterm *const t, term_filter_late_func func)
{
    ASSERT(!t->late_func);
    t->late_func = func;
}

DEFINE_TERM_ACTION_1(after_unit, term_filter_late_func)
