/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/term.h>
#include <tilck/kernel/term_aux.h>
#include <tilck/kernel/tty.h>
#include <tilck/kernel/tty_struct.h>

#include "video_term_int.h"
#include "term_actions.c.h"
#include "term_echo.c.h"
#include "vterm_struct.h"

typedef void (*action_func)(struct vterm *, ulong, ulong, ulong);

struct actions_table_item {

    action_func func;
    u32 action_kind;
};

#define ENTRY(func, n) { (void *)(__term_action_##func), n }

static const struct actions_table_item actions_table[] = {
    [a_none]                 = ENTRY(none, 0),
    [a_direct_write]         = ENTRY(direct_write, 3),
    [a_del_generic]          = ENTRY(del, 2),
    [a_move_cur]             = ENTRY(move_cur, 4),
    [a_move_cur_rel]         = ENTRY(move_cur_rel, 4),
    [a_reverse_line_feed]    = ENTRY(reverse_line_feed, 0),
    [a_save_cursor]          = ENTRY(save_cursor, 0),
    [a_restore_cursor]       = ENTRY(restore_cursor, 0),
    [a_reset]                = ENTRY(reset, 0),
    [a_set_modes]            = ENTRY(set_modes, 2),
    [a_non_buf_scroll]       = ENTRY(non_buf_scroll, 2),
    [a_insert_blank_lines]   = ENTRY(ins_blank_lines, 1),
    [a_delete_lines]         = ENTRY(del_lines, 1),
    [a_set_scroll_region]    = ENTRY(set_scroll_region, 2),
    [a_insert_blank_chars]   = ENTRY(ins_blank_chars, 1),
    [a_simple_del_chars]     = ENTRY(del_chars_in_line, 1),
    [a_simple_erase_chars]   = ENTRY(erase_chars_in_line, 1),
    [a_set_tab_stops]        = ENTRY(set_tab_stops, 2),
};

#undef ENTRY

static void term_execute_action(struct vterm *t, struct term_action *a)
{
    ASSERT(a->type3 < ARRAY_SIZE(actions_table));

    const struct actions_table_item *it = &actions_table[a->type3];

    switch (it->action_kind) {
        case 0:
            CALL_ACTION_FUNC_0(it->func, t);
            break;
        case 1:
            CALL_ACTION_FUNC_1(it->func, t, a->arg);
            break;
        case 2:
            CALL_ACTION_FUNC_2(it->func, t, a->arg1, a->arg2);
            break;
        case 3:
            CALL_ACTION_FUNC_3(it->func, t, a->ptr, a->len, a->col);
            break;
        case 4:
            CALL_ACTION_FUNC_2(it->func, t, a->arg16_1, a->arg16_2);
            break;
        default:
            NOT_REACHED();
    }
}

/* -------------------- term interface: draw units ----------------------- */

/*
 * The longest unit of a write. A write is drawn with the preemption disabled
 * one unit at a time: a line of the screen at most.
 */
#define VTERM_UNIT_MAX                                   80

STATIC_ASSERT(VTERM_UNIT_MAX <= TERM_UNIT_MAX_LEN);

static void
vterm_draw_text(term *t, const char *buf, size_t len, u8 *color, bool last)
{
    term_draw_text(t, buf, (u32)len, color, last);
}

static size_t
vterm_write(term *_t, struct io_cursor *c, const u8 *color)
{
    struct vterm *const t = _t;

    ASSERT(c->left < MB);

    return term_write_in_units(t,
                               &t->write_lock,
                               VTERM_UNIT_MAX,
                               &vterm_draw_text,
                               c,
                               color);
}

static u16
vterm_draw_echo(term *t, const char *buf, size_t len, u8 *color)
{
    return term_draw_echo(t, buf, (u32)len, color);
}

static u16
vterm_echo(term *_t, const char *buf, size_t len, const u8 *color)
{
    struct vterm *const t = _t;

    return term_echo_in_unit(t,
                             &t->write_lock,
                             &vterm_draw_echo,
                             buf,
                             len,
                             color);
}

static void
vterm_draw_undone_echo(term *_t, const u16 *echoes, size_t count, bool last)
{
    struct vterm *const t = _t;

    ts_scroll_to_bottom(t);

    for (size_t i = 0; i < count; i++)
        term_undo_echo(t, echoes[i]);

    if (last && t->cursor_enabled)
        term_int_enable_cursor(t, true);
}

static void
vterm_undo_echo(term *_t, const u16 *echoes, size_t count)
{
    struct vterm *const t = _t;

    term_undo_echo_in_units(t,
                            &t->write_lock,
                            VTERM_UNIT_MAX / 2, /* two cells each, at most */
                            &vterm_draw_undone_echo,
                            echoes,
                            count);
}

/*
 * The cells that become empty take the color of the cell at the cursor, where
 * nothing has been typed yet. So, the row looks as it did before the typing, no
 * matter which color the program has set for its text since it drew that row.
 */
static void
vterm_draw_erased_echo(term *_t, const u8 *echoed, size_t count, bool last)
{
    struct vterm *const t = _t;
    u8 color;

    ts_scroll_to_bottom(t);
    color = get_curr_cell_color(t);

    for (size_t i = 0; i < count; i++) {

        if (echoed[i] == TERM_ECHO_TAB) {
            term_internal_erase_tab(t, color);
            continue;
        }

        for (u32 j = 0; j < echoed[i]; j++)
            term_internal_erase_cell(t, color);
    }

    if (last && t->cursor_enabled)
        term_int_enable_cursor(t, true);
}

static void
vterm_erase_echo(term *_t, const u8 *echoed, size_t count)
{
    struct vterm *const t = _t;

    term_erase_echo_in_units(t,
                             &t->write_lock,
                             VTERM_UNIT_MAX / TERM_ECHO_MAX_CELLS,
                             &vterm_draw_erased_echo,
                             echoed,
                             count);
}

/*
 * printk()'s entry: no unit of its own, as printk() holds the drawing bit
 * with the preemption disabled. Under panic, the caller holds nothing.
 */
static void
vterm_write_raw(term *_t, const char *buf, size_t len, u8 color)
{
    struct vterm *const t = _t;

    ASSERT(len < MB);
    ASSERT(in_panic() || !is_preemption_enabled());

    if (in_panic()) {

        /* The panic is the only writer that brings the view to the bottom */
        if (!ts_is_at_bottom(t))
            term_int_scroll_down(t, t->max_scroll - t->scroll);
    }

    term_action_raw_write(t, buf, (u32)len, color);
}

static void
vterm_scroll_up(term *t, u32 rows)
{
    term_unit_begin();
    {
        term_int_scroll_up(t, rows);
    }
    term_unit_end();
}

static void
vterm_scroll_down(term *t, u32 rows)
{
    term_unit_begin();
    {
        term_int_scroll_down(t, rows);
    }
    term_unit_end();
}

static void
vterm_pause_output(term *t)
{
    term_unit_begin();
    {
        term_action_pause_output(t);
    }
    term_unit_end();
}

static void
vterm_restart_output(term *t)
{
    term_unit_begin();
    {
        term_action_restart_output(t);
    }
    term_unit_end();
}

/* ---------------- term non-action interface funcs --------------------- */

u16 vterm_get_curr_row(struct vterm *t)
{
    return t->r;
}

u16 vterm_get_curr_col(struct vterm *t)
{
    return ts_get_cursor_col(t);
}

bool vterm_is_on_alt_screen(struct vterm *t)
{
    return t->using_alt_buffer;
}

/*
 * Not an action, as it can come together with one, while a byte makes just one,
 * and as a new line, that needs this color too, has no action at all. It's
 * called by the filter, so always in a draw unit.
 */
void vterm_set_blank_color(struct vterm *t, u8 color)
{
    t->blank_color = color;
}

static void
vterm_set_filter(term *_t, term_filter func, void *ctx)
{
    struct vterm *const t = _t;
    t->filter = func;
    t->filter_ctx = ctx;
}

static void
vterm_set_onlcr(term *t, bool enabled)
{
    /* Nothing to do: the filter does it, see struct term_interface */
}

static bool
vterm_is_initialized(term *_t)
{
    struct vterm *const t = _t;
    return t->initialized;
}
