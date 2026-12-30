/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>
#include <tilck/kernel/term.h>

struct vterm;

enum term_scroll_type {
    term_scroll_up = 0,
    term_scroll_down = 1,
};

enum term_action_type {

    a_none,
    a_direct_write,               // [1]
    a_del_generic,
    a_move_cur,
    a_move_cur_rel,
    a_reverse_line_feed,
    a_save_cursor,
    a_restore_cursor,
    a_reset,
    a_set_modes,                  // [3]
    a_non_buf_scroll,             // [2]
    a_insert_blank_lines,
    a_delete_lines,
    a_set_scroll_region,
    a_insert_blank_chars,
    a_simple_del_chars,
    a_simple_erase_chars,
    a_set_tab_stops,
    a_after_unit,                 // [4]
};

/*
 * NOTES [enum term_action_type].
 *
 *    [1] direct write without filters/move_cursor/flush
 *
 *    [2] non_buf scroll: (arg1: rows, arg2: direction (term_scroll_type))
 *          WARNING: up and down are inverted if compared to the scrollback
 *          (the term interface's scroll_up() and scroll_down()).
 *              up => text moves up => new blank lines at the bottom
 *              down => text moves down => new blank lines at the top
 *
 *          REASON: because the `CSI n S` sequence is called SU (Scroll Up) and
 *             the `CSI n T` sequence is called SD (Scroll Down), despite what
 *             traditionally up and down mean when it's about scrolling.
 *
 *    [3] set modes: (arg1: any number of `enum term_mode`, arg2: on or off).
 *          A sequence can change more than one, but it makes just one action.
 *
 *    [4] after unit: (func: a function of the filter). The filter runs while
 *          drawing, where no lock can be acquired: see term_aux.h. What needs
 *          one is in `func`. The unit ends here, before the next byte goes to
 *          the filter, and then the terminal calls `func` with the context of
 *          the filter.
 */

enum term_mode {

    term_mode_cursor      = (1 << 0),

    /* The alternate screen: see term_set_alt_screen() */
    term_mode_alt_47      = (1 << 1),
    term_mode_alt_1047    = (1 << 2),
    term_mode_alt_1049    = (1 << 3),

    term_mode_insert      = (1 << 4),
    term_mode_autowrap    = (1 << 5),
};

#define TERM_MODES_ALT_SCREEN                                        \
    (term_mode_alt_47 | term_mode_alt_1047 | term_mode_alt_1049)

enum term_del_type {

    TERM_DEL_ERASE_IN_DISPLAY,
    TERM_DEL_ERASE_IN_LINE,
};

/* --- interface exposed to the term filter func --- */

/*
 * The greatest number that every action can carry, for a count, a row, a column
 * or a mode: more than any screen has. The numbers that a program sends have to
 * be limited to it before making an action, or they would lose their high bits.
 */
#define TERM_ACTION_ARG_BITS                             12
#define TERM_ACTION_ARG_MAX    U32_BITMASK(TERM_ACTION_ARG_BITS)

typedef void (*term_filter_late_func)(void *filter_ctx);

struct term_action {

    union {

        struct {
            u32 type1 :  8;
            u32 arg   : 24;
        };

        struct {
            u32 type2 :  8;
            u32 arg1  : TERM_ACTION_ARG_BITS;
            u32 arg2  : TERM_ACTION_ARG_BITS;
        };

        struct {
            u32 type3 :  8;
            u32 len   : 16;
            u32 col   :  8;
            void *ptr;
        };

        struct {
            u32 type4 :  8;
            u32 unused: 24;

            u16 arg16_1;
            u16 arg16_2;
        };

        struct {
            u32 type5  :  8;
            u32 unused5: 24;
            term_filter_late_func func;
        };
    };
};

STATIC_ASSERT(sizeof(struct term_action) == (2 * sizeof(ulong)));

u16 vterm_get_curr_row(struct vterm *t);
u16 vterm_get_curr_col(struct vterm *t);
bool vterm_is_on_alt_screen(struct vterm *t);

/* The color of the cells that become empty from now on: see struct vterm */
void vterm_set_blank_color(struct vterm *t, u8 color);

static ALWAYS_INLINE void
term_make_action_direct_write(struct term_action *a,
                              const char *buf,
                              size_t len,
                              u8 color)
{
    *a = (struct term_action) {
        .type3 = a_direct_write,
        .len = UNSAFE_MIN((u32)len, MAX_TERM_WRITE_LEN),
        .col = color,
        .ptr = (void *)buf,
    };
}

static ALWAYS_INLINE void
term_make_action_erase_in_display(struct term_action *a, u32 mode)
{
    *a = (struct term_action) {
        .type2 = a_del_generic,
        .arg1 = TERM_DEL_ERASE_IN_DISPLAY,
        .arg2 = mode,
    };
}

static ALWAYS_INLINE void
term_make_action_erase_in_line(struct term_action *a, u32 mode)
{
    *a = (struct term_action) {
        .type2 = a_del_generic,
        .arg1 = TERM_DEL_ERASE_IN_LINE,
        .arg2 = mode,
    };
}

static ALWAYS_INLINE void
term_make_action_move_cursor(struct term_action *a, u32 row, u32 col)
{
    *a = (struct term_action) {
        .type4 = a_move_cur,
        .arg16_1 = LO_BITS(row, 16, u16),
        .arg16_2 = LO_BITS(col, 16, u16),
    };
}

static ALWAYS_INLINE void
term_make_action_move_cursor_rel(struct term_action *a, int dr, int dc)
{
    *a = (struct term_action) {
        .type4 = a_move_cur_rel,
        .arg16_1 = LO_BITS((u32)dr, 16, u16),
        .arg16_2 = LO_BITS((u32)dc, 16, u16),
    };
}

static ALWAYS_INLINE void
term_make_action_reverse_line_feed(struct term_action *a)
{
    *a = (struct term_action) {
        .type1 = a_reverse_line_feed,
    };
}

static ALWAYS_INLINE void
term_make_action_save_cursor(struct term_action *a)
{
    *a = (struct term_action) {
        .type1 = a_save_cursor,
    };
}

static ALWAYS_INLINE void
term_make_action_restore_cursor(struct term_action *a)
{
    *a = (struct term_action) {
        .type1 = a_restore_cursor,
    };
}

static ALWAYS_INLINE void
term_make_action_reset(struct term_action *a)
{
    *a = (struct term_action) {
        .type1 = a_reset,
    };
}

static ALWAYS_INLINE void
term_make_action_set_modes(struct term_action *a, u32 modes, bool enabled)
{
    *a = (struct term_action) {
        .type2 = a_set_modes,
        .arg1 = modes,
        .arg2 = enabled,
    };
}

static ALWAYS_INLINE void
term_make_action_non_buf_scroll(struct term_action *a,
                                enum term_scroll_type st,
                                u32 rows)
{
    *a = (struct term_action) {
        .type2 = a_non_buf_scroll,
        .arg1 = rows,
        .arg2 = st,
    };
}

static ALWAYS_INLINE void
term_make_action_ins_blank_lines(struct term_action *a, u32 n)
{
    *a = (struct term_action) {
        .type1 = a_insert_blank_lines,
        .arg = n,
    };
}

static ALWAYS_INLINE void
term_make_action_del_lines(struct term_action *a, u32 n)
{
    *a = (struct term_action) {
        .type1 = a_delete_lines,
        .arg = n,
    };
}

static ALWAYS_INLINE void
term_make_action_set_scroll_region(struct term_action *a,
                                   u32 start,
                                   u32 end)
{
    *a = (struct term_action) {
        .type2 = a_set_scroll_region,
        .arg1 = start,
        .arg2 = end,
    };
}

static ALWAYS_INLINE void
term_make_action_set_tab_stops(struct term_action *a, bool all, bool enabled)
{
    *a = (struct term_action) {
        .type2 = a_set_tab_stops,
        .arg1 = all,
        .arg2 = enabled,
    };
}

static ALWAYS_INLINE void
term_make_action_ins_blank_chars(struct term_action *a, u16 num)
{
    *a = (struct term_action) {
        .type1 = a_insert_blank_chars,
        .arg = num,
    };
}

static ALWAYS_INLINE void
term_make_action_simple_del_chars(struct term_action *a, u16 num)
{
    *a = (struct term_action) {
        .type1 = a_simple_del_chars,
        .arg = num,
    };
}

static ALWAYS_INLINE void
term_make_action_simple_erase_chars(struct term_action *a, u16 num)
{
    *a = (struct term_action) {
        .type1 = a_simple_erase_chars,
        .arg = num,
    };
}

static ALWAYS_INLINE void
term_make_action_after_unit(struct term_action *a, term_filter_late_func func)
{
    *a = (struct term_action) {
        .type5 = a_after_unit,
        .func = func,
    };
}

static void term_execute_action(struct vterm *t, struct term_action *a);
static void term_internal_non_buf_scroll_up(struct vterm *t, u16 n);
static void term_internal_non_buf_scroll_down(struct vterm *t, u16 n);
static void term_int_enable_cursor(struct vterm *t, bool val);
static void term_int_scroll_up(struct vterm *t, u32 lines);
static void term_int_scroll_down(struct vterm *t, u32 lines);
static void term_int_move_cur(struct vterm *t, int row, int col);
static void term_internal_decr_row(struct vterm *t);
static void ts_buf_clear_row(struct vterm *t, u16 row, u8 color);
static void ts_clear_row(struct vterm *t, u16 row, u8 color);
static void ts_clear_cells(struct vterm *t, u16 begin, u16 end, u8 color);
static void ts_shift_cells(struct vterm *t, u16 dest, u16 src);
static void ts_reset_alt_screen(struct vterm *t);
static void ts_reset_tab_stops(struct vterm *t);
static void ts_set_tab_stop(struct vterm *t, u32 col, bool enabled);
static void ts_set_autowrap(struct vterm *t, bool enabled);
static void term_int_scroll_up(struct vterm *t, u32 lines);
static void term_internal_write_char2(struct vterm *t, char c, u8 color);
static void term_internal_leave_full_row(struct vterm *t);
static inline void term_redraw(struct vterm *t);
static void term_redraw2(struct vterm *t, u16 s, u16 e);
static inline void term_redraw_scroll_region(struct vterm *t);
static void term_allocate_alt_buffers(struct vterm *t);
static void buf_copy_row(struct vterm *t, u32 dest, u32 src);
static void ts_buf_shift_rows_up(struct vterm *t, u16 begin, u16 end, u32 n);
static void ts_buf_shift_rows_down(struct vterm *t, u16 begin, u16 end, u32 n);
static ALWAYS_INLINE bool ts_is_cursor_in_scroll_region(struct vterm *t);
static ALWAYS_INLINE u16 ts_get_cursor_col(struct vterm *t);
static ALWAYS_INLINE void ts_end_pending_wrap(struct vterm *t);
static void ts_draw_cursor(struct vterm *t);
static ALWAYS_INLINE void ts_scroll_up(struct vterm *t, u32 lines);
static ALWAYS_INLINE void ts_scroll_down(struct vterm *t, u32 lines);
static ALWAYS_INLINE void ts_scroll_to_bottom(struct vterm *t);
static ALWAYS_INLINE bool ts_is_at_bottom(struct vterm *t);
static void ts_return_to_view(struct vterm *t, u32 scroll);
static ALWAYS_INLINE u8 get_curr_cell_color(struct vterm *t);
static ALWAYS_INLINE u8 get_curr_cell_fg_color(struct vterm *t);

/* ------------ No-output video-interface ------------------ */

static void no_vi_set_char_at(u16 row, u16 col, u16 entry) { }
static void no_vi_set_row(u16 row, u16 *data, bool fpu_allowed) { }
static void no_vi_clear_row(u16 row_num, u8 color) { }
static void no_vi_move_cursor(u16 row, u16 col, int color) { }
static void no_vi_enable_cursor(void) { }
static void no_vi_disable_cursor(void) { }
static void no_vi_scroll_one_line_up(void) { }
static void no_vi_redraw_static_elements(void) { }
static void no_vi_disable_static_elems_refresh(void) { }
static void no_vi_enable_static_elems_refresh(void) { }
static void no_vi_set_term_size(u16 rows, u16 cols) { }

static const struct video_interface no_output_vi =
{
    no_vi_set_char_at,
    no_vi_set_row,
    no_vi_clear_row,
    no_vi_move_cursor,
    no_vi_enable_cursor,
    no_vi_disable_cursor,
    no_vi_scroll_one_line_up,
    no_vi_redraw_static_elements,
    no_vi_disable_static_elems_refresh,
    no_vi_enable_static_elems_refresh,
    no_vi_set_term_size,
};

/* --------------------------------------------------------- */


/*
 * Performance note: using macros instead of ALWAYS_INLINE funcs because,
 * despite the forced inlining, even with -O3, the compiler optimizes better
 * this code when macros are used instead of inline funcs. Better means
 * a smaller binary.
 *
 * Measurements
 * --------------
 *
 * full debug build, -O0 -fno-inline-funcs EXCEPT the ALWAYS_INLINE ones
 * -----------------------------------------------------------------------
 *
 * Before (inline funcs):
 *    text     data      bss      dec    hex   filename
 *  466397    34104   316082   816583  c75c7   ./build/tilck
 *
 * After (with macros):
 *    text     data     bss      dec     hex   filename
 *  465421    34104  316082   815607   c71f7   ./build/tilck
 *
 * full optimization, -O3, no debug checks:
 * -------------------------------------------
 *
 * Before (inline funcs):
 *
 *    text     data     bss      dec     hex   filename
 *  301608    29388  250610   581606   8dfe6   tilck
 *
 * After (with macros):
 *    text     data     bss      dec     hex   filename
 *  301288    29388  250610   581286   8dea6   tilck
 */

#define calc_buf_row(t, r) (((r) + (t)->scroll) % (t)->total_buffer_rows)
#define get_buf_row(t, r) (&(t)->buffer[calc_buf_row((t), (r)) * (t)->cols])
#define buf_set_entry(t, r, c, e) (get_buf_row((t), (r))[(c)] = (e))
#define buf_get_entry(t, r, c) (get_buf_row((t), (r))[(c)])

