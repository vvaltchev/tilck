/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/mod_console.h>

#include <tilck/common/color_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/utils.h>
#include <tilck/common/string_util.h>

#include <tilck/kernel/hal.h>
#include <tilck/kernel/term.h>
#include <tilck/kernel/term_aux.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/interrupts.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/cmdline.h>

#include "term_action_wrappers.c.h"
#include "video_term_int.h"
#include "vterm_struct.h"

static struct vterm first_instance;
static u16 failsafe_buffer[FAILSAFE_COLS * FAILSAFE_ROWS];


/* The marks of a row in the map of the tabs: see struct vterm */
static ALWAYS_INLINE u8 *ts_get_tabs_row(struct vterm *t, u32 row)
{
    return &t->tabs_buf[row * (t->cols + 1u)];
}

static ALWAYS_INLINE size_t ts_get_tabs_buf_size(struct vterm *t)
{
    return t->rows * (t->cols + 1u);
}

static void
buf_copy_row(struct vterm *t, u32 dest, u32 src)
{
    ASSERT(dest < t->rows);
    ASSERT(src < t->rows);

    if (UNLIKELY(dest == src))
        return;

    memcpy(get_buf_row(t, dest), get_buf_row(t, src), t->cols * 2);

    /* Move the tab map with the content, so tab-erase stays correct. */
    if (t->tabs_buf)
        memcpy(ts_get_tabs_row(t, dest), ts_get_tabs_row(t, src), t->cols + 1u);
}

static ALWAYS_INLINE bool ts_is_at_bottom(struct vterm *t)
{
    return t->scroll == t->max_scroll;
}

static ALWAYS_INLINE bool ts_is_cursor_in_scroll_region(struct vterm *t)
{
    return IN_RANGE_INC(t->r, *t->start_scroll_region, *t->end_scroll_region);
}

/*
 * The column of the cursor, for whoever looks at the terminal from outside.
 *
 * After a character in the last column, `t->c` is `t->cols`. It means that the
 * wrap is pending: the next character goes on the next row. But until then, the
 * cursor is still on the last column.
 */
static ALWAYS_INLINE u16 ts_get_cursor_col(struct vterm *t)
{
    return (u16)MIN(t->c, t->cols - 1);
}

/*
 * For all that moves the cursor or changes the text: only a character that is
 * written on the terminal goes on the next row, when the wrap is pending. What
 * does not do that, like the colors and the queries, must leave it pending.
 */
static ALWAYS_INLINE void ts_end_pending_wrap(struct vterm *t)
{
    t->c = ts_get_cursor_col(t);
}

/*
 * The mode where a full row goes on the next one. Without that mode, `t->c` can
 * be `t->cols` as well, but the next character takes the place of the last one.
 * So, no wrap must be pending when the mode comes back.
 */
static void ts_set_autowrap(struct vterm *t, bool enabled)
{
    if (t->autowrap == enabled)
        return;

    ts_end_pending_wrap(t);
    t->autowrap = enabled;
}

static ALWAYS_INLINE u16 get_curr_cell(struct vterm *t)
{
    return buf_get_entry(t, t->r, ts_get_cursor_col(t));
}

static ALWAYS_INLINE u8 get_curr_cell_color(struct vterm *t)
{
    if (!t->buffer)
        return 0;

    return vgaentry_get_color(get_curr_cell(t));
}

static ALWAYS_INLINE u8 get_curr_cell_fg_color(struct vterm *t)
{
    if (!t->buffer)
        return 0;

    return vgaentry_get_fg(get_curr_cell(t));
}

static void ts_draw_cursor(struct vterm *t)
{
    t->vi->move_cursor(t->r, ts_get_cursor_col(t), get_curr_cell_fg_color(t));
}

static void term_int_enable_cursor(struct vterm *t, bool val)
{
    if (val == 0) {

        t->vi->disable_cursor();
        t->cursor_enabled = false;

    } else {

        ASSERT(val == 1);
        t->vi->enable_cursor();
        ts_draw_cursor(t);
        t->cursor_enabled = true;
    }
}

static void term_redraw2(struct vterm *t, u16 s, u16 e)
{
    const bool fpu_allowed = !in_irq() && !in_panic();

    if (!t->buffer)
        return;

    if (fpu_allowed)
        fpu_context_begin();

    for (u16 row = s; row < e; row++)
        t->vi->set_row(row, get_buf_row(t, row), fpu_allowed);

    if (fpu_allowed)
        fpu_context_end();
}

static inline void term_redraw(struct vterm *t)
{
    term_redraw2(t, 0, t->rows);
}

static inline void term_redraw_scroll_region(struct vterm *t)
{
    term_redraw2(t, *t->start_scroll_region, *t->end_scroll_region + 1);
}

static u32 ts_get_min_scroll(struct vterm *t)
{
    /*
     * 1. scroll cannot be > max_scroll
     * 2. scroll cannot be < max_scroll - extra_buffer_rows, where
     *    extra_buffer_rows = total_buffer_rows - VIDEO_ROWS.
     *    In other words, if for example total_buffer_rows is 26, and max_scroll
     *    is 1000, scroll cannot be less than 1000 + 25 - 26 = 999, which means
     *    exactly 1 scroll row (extra_buffer_rows == 1).
     * 3. scroll cannot be < history_start
     * 4. the alternate screen has no history: what there is, is of the main one
     */

    if (t->using_alt_buffer)
        return t->max_scroll;

    const u32 oldest_row =
        t->max_scroll > t->extra_buffer_rows
            ? t->max_scroll - t->extra_buffer_rows
            : 0;

    return MAX(oldest_row, t->history_start);
}

static void ts_set_scroll(struct vterm *t, u32 requested_scroll)
{
    const u32 min_scroll = ts_get_min_scroll(t);

    requested_scroll = CLAMP(requested_scroll, min_scroll, t->max_scroll);

    if (requested_scroll == t->scroll)
        return; /* nothing to do */

    t->scroll = requested_scroll;
    term_redraw(t);
}

/*
 * Puts the view back where it was before a write that addressed the live
 * screen. The rows it shows are still in the buffer, unless the write reused
 * them for its new lines: then the view moves forward by those lines, to the
 * oldest line left, and gets redrawn.
 */
static void ts_return_to_view(struct vterm *t, u32 scroll)
{
    const u32 min_scroll = ts_get_min_scroll(t);

    if (scroll >= min_scroll) {
        t->scroll = scroll;
        return;
    }

    t->scroll = min_scroll;
    term_redraw(t);
}

static ALWAYS_INLINE void ts_scroll_up(struct vterm *t, u32 lines)
{
    if (lines > t->scroll)
        ts_set_scroll(t, 0);
    else
        ts_set_scroll(t, t->scroll - lines);
}

static ALWAYS_INLINE void ts_scroll_down(struct vterm *t, u32 lines)
{
    ts_set_scroll(t, t->scroll + lines);
}

static ALWAYS_INLINE void ts_scroll_to_bottom(struct vterm *t)
{
    if (t->scroll != t->max_scroll) {
        ts_set_scroll(t, t->max_scroll);
    }
}

static void ts_buf_clear_row(struct vterm *t, u16 row, u8 color)
{
    if (!t->buffer)
        return;

    memset16(get_buf_row(t, row), make_vgaentry(' ', color), t->cols);

    /* A cleared row holds no tabs: drop any tab marks so they cannot be
     * mistaken for tabs when the row is later reused. */
    if (t->tabs_buf)
        memset(ts_get_tabs_row(t, row), 0, t->cols + 1u);
}

/* Makes the alternate screen empty, if there is one: it must not be in use */
static void ts_reset_alt_screen(struct vterm *t)
{
    const u16 entry = make_vgaentry(' ', DEFAULT_COLOR16);

    ASSERT(!t->using_alt_buffer);

    if (!t->other_screen)
        return;

    memset16(t->other_screen, entry, (size_t)t->rows * t->cols);
    memset(t->alt_tabs_buf, 0, ts_get_tabs_buf_size(t));
}

/* The tab stops at the beginning and after a reset: the bit 0 of each byte */
static void ts_reset_tab_stops(struct vterm *t)
{
    STATIC_ASSERT(DEFAULT_TAB_SIZE == 8);
    memset(t->tab_stops, 1, sizeof(t->tab_stops));
}

static void ts_set_tab_stop(struct vterm *t, u32 col, bool enabled)
{
    const u8 bit = (u8)(1u << (col % 8));

    if (enabled)
        t->tab_stops[col / 8] |= bit;
    else
        t->tab_stops[col / 8] &= (u8)~bit;
}

/* Where a tab goes, from the column `col`: to the last one, at most */
static u16 ts_get_next_tab_stop(struct vterm *t, u32 col)
{
    const u32 last_col = t->cols - 1u;

    for (col++; col < last_col; col++) {
        if (t->tab_stops[col / 8] & (1u << (col % 8)))
            break;
    }

    return (u16)col;
}

static void ts_clear_row(struct vterm *t, u16 row, u8 color)
{
    ts_buf_clear_row(t, row, color);
    t->vi->clear_row(row, color);
}

/* As above, for the columns of the cursor's row from `begin` to `end`-1 */
static void ts_clear_cells(struct vterm *t, u16 begin, u16 end, u8 color)
{
    const u16 entry = make_vgaentry(' ', color);

    for (u16 col = begin; col < end; col++) {
        buf_set_entry(t, t->r, col, entry);
        t->vi->set_char_at(t->r, col, entry);
    }

    if (t->tabs_buf)
        memset(ts_get_tabs_row(t, t->r) + begin, 0, end - begin);
}

/*
 * Moves the cells of the cursor's row, from the column `src` on, to `dest`. The
 * ones that have no place in the row anymore are lost, and the ones that nobody
 * takes the place of become empty.
 */
static void ts_shift_cells(struct vterm *t, u16 dest, u16 src)
{
    const bool right = dest > src;
    const u16 n = right ? dest - src : src - dest;
    const u16 count = (u16)(t->cols - MAX(dest, src));
    const u16 empty = right ? src : t->cols - n;
    u16 *const cells = get_buf_row(t, t->r);

    memmove(&cells[dest], &cells[src], count * sizeof(cells[0]));
    memset16(&cells[empty], make_vgaentry(' ', t->blank_color), n);

    if (t->tabs_buf) {
        u8 *const marks = ts_get_tabs_row(t, t->r);
        memmove(&marks[dest], &marks[src], count);
        memset(&marks[empty], 0, n);
    }

    for (u16 col = (u16)MIN(dest, src); col < t->cols; col++)
        t->vi->set_char_at(t->r, col, cells[col]);
}

static void term_int_scroll_up(struct vterm *t, u32 lines)
{
    ts_scroll_up(t, lines);

    if (t->cursor_enabled) {

        if (!ts_is_at_bottom(t)) {

            t->vi->disable_cursor();

        } else {

            t->vi->enable_cursor();
            ts_draw_cursor(t);
        }
    }
}

static void term_int_scroll_down(struct vterm *t, u32 lines)
{
    ts_scroll_down(t, lines);

    if (t->cursor_enabled) {
        if (ts_is_at_bottom(t)) {
            t->vi->enable_cursor();
            ts_draw_cursor(t);
        }
    }
}

/*
 * Moves the rows in [begin, end) up by `n`: the first `n` of them go away and
 * the last `n` become empty. When there are no more than `n` rows, all of them
 * become empty. The rows out of that range don't change.
 */
static void
ts_buf_shift_rows_up(struct vterm *t, u16 begin, u16 end, u32 n)
{
    n = MIN(n, (u32)(end - begin));

    for (u32 row = begin; row < end - n; row++)
        buf_copy_row(t, row, row + n);

    for (u32 row = end - n; row < end; row++)
        ts_buf_clear_row(t, (u16)row, t->blank_color);
}

/* The opposite: the last `n` rows go away and the first `n` become empty */
static void
ts_buf_shift_rows_down(struct vterm *t, u16 begin, u16 end, u32 n)
{
    n = MIN(n, (u32)(end - begin));

    for (u32 row = end; row > begin + n; row--)
        buf_copy_row(t, row - 1, row - 1 - n);

    for (u32 row = begin; row < begin + n; row++)
        ts_buf_clear_row(t, (u16)row, t->blank_color);
}

static void term_internal_non_buf_scroll_up(struct vterm *t, u16 n)
{
    const u16 sR = *t->start_scroll_region;
    const u16 eR = *t->end_scroll_region + 1;

    if (!t->buffer || !n)
        return;

    ts_buf_shift_rows_up(t, sR, eR, n);
    term_redraw_scroll_region(t);
}

static void term_internal_non_buf_scroll_down(struct vterm *t, u16 n)
{
    const u16 sR = *t->start_scroll_region;
    const u16 eR = *t->end_scroll_region + 1;

    if (!t->buffer || !n)
        return;

    ts_buf_shift_rows_down(t, sR, eR, n);
    term_redraw_scroll_region(t);
}

static void term_int_move_cur(struct vterm *t, int row, int col)
{
    if (!t->buffer)
        return;

    t->r = (u16) CLAMP(row, 0, t->rows - 1);
    t->c = (u16) CLAMP(col, 0, t->cols - 1);

    if (t->cursor_enabled)
        ts_draw_cursor(t);
}

static void term_internal_incr_row(struct vterm *t)
{
    const u16 sR = *t->start_scroll_region;
    const u16 eR = *t->end_scroll_region + 1;

    if (t->r < eR - 1) {
        ++t->r;
        return;
    }

    /* The rows that go out of the alternate screen are not history */
    if (sR || eR < t->rows || t->using_alt_buffer) {

        if (t->r == eR - 1)
            term_internal_non_buf_scroll_up(t, 1);
        else if (t->r < t->rows - 1)
            ++t->r;

        return;
    }

    t->max_scroll++;

    /*
     * The visible content just scrolled up by one row. tabs_buf is indexed by
     * screen row (not through the ring), so shift it up to match; the new
     * bottom row is cleared just below by ts_*_clear_row().
     */
    if (t->tabs_buf)
        memmove(ts_get_tabs_row(t, 0),
                ts_get_tabs_row(t, 1),
                (t->rows - 1u) * (t->cols + 1u));

    if (t->vi->scroll_one_line_up) {
        t->scroll++;
        t->vi->scroll_one_line_up();
        ts_clear_row(t, t->rows - 1, t->blank_color);
    } else {

        /*
         * Software scroll: advance the ring view and blank the new bottom row
         * in the buffer BEFORE redrawing it. The ring slot now mapped to the
         * last visible row still holds the line that scrolled off the top (or
         * uninitialized data early on); redrawing before the clear would
         * briefly flash that stale content on the bottom row.
         */
        t->scroll = t->max_scroll;
        ts_buf_clear_row(t, t->rows - 1, t->blank_color);
        term_redraw(t);
    }
}

/*
 * The opposite: the text moves, and not the cursor, when that is on the first
 * row of the scroll region. There is no history to bring back from there.
 */
static void term_internal_decr_row(struct vterm *t)
{
    if (t->r == *t->start_scroll_region)
        term_internal_non_buf_scroll_down(t, 1);
    else if (t->r > 0)
        --t->r;
}

static void term_internal_write_printable_char(struct vterm *t, u8 c, u8 color)
{
    const u16 entry = make_vgaentry(c, color);

    if (UNLIKELY(t->insert_mode))
        ts_shift_cells(t, t->c + 1, t->c);

    buf_set_entry(t, t->r, t->c, entry);
    t->vi->set_char_at(t->r, t->c, entry);

    if (LIKELY(t->tabs_buf != NULL))
        ts_get_tabs_row(t, t->r)[t->c] = 0;

    t->c++;
}

static void term_internal_write_tab(struct vterm *t, u8 color)
{
    const u32 last_col = t->cols - 1u;
    u32 end, width;
    u8 *marks;

    if (!t->tabs_buf) {

        if (t->c < last_col)
            term_internal_write_printable_char(t, ' ', color);

        return;
    }

    marks = ts_get_tabs_row(t, t->r);

    /*
     * A tab goes to the last column at most. From there on, also after a full
     * row, there are no cells for it: we just count it, for its erase.
     */
    if (t->c >= last_col) {

        if (marks[t->cols] < 0xff)
            marks[t->cols]++;

        return;
    }

    end = ts_get_next_tab_stop(t, t->c);
    width = end - t->c;

    memset(&marks[t->c], TAB_INSIDE, width - 1);
    marks[end - 1] = (u8)MIN(width, (u32)TAB_MAX_WIDTH);
    t->c = (u16)end;

    if (end == last_col)
        marks[t->cols] = 0; /* the ones that come after this one count */
}

/*
 * The width of the tab that ends before the column `end`, or 0 if there isn't
 * one: all of its cells must have their marks.
 */
static u32 ts_get_tab_width(const u8 *marks, u32 end)
{
    const u32 width = end ? marks[end - 1] : 0;
    u32 n = 1;

    if (!width || width == TAB_INSIDE)
        return 0;

    while (n < end && marks[end - 1 - n] == TAB_INSIDE) {

        if (n == width && width < TAB_MAX_WIDTH)
            break;

        n++;
    }

    return n >= width ? n : 0;
}

static void term_internal_erase_cell(struct vterm *t, u8 color)
{
    if (!t->c) {

        /*
         * At the left margin, step back onto the previous row's last column: a
         * line that wrapped is erased seamlessly across the wrap. The line
         * discipline erases only as many cells as it echoed, so this never goes
         * past where the input began, into an earlier and unrelated line.
         *
         * Without the autowrap, nothing of the line is in the row above, and
         * the erase ends here. It's not exact for a line longer than the row:
         * the characters after the last column have no cells of their own, and
         * so their erase takes away what is before the line, as the prompt.
         */
        if (!t->r || !t->autowrap)
            return;

        t->r--;
        t->c = t->cols;
    }

    t->c--;
    ts_clear_cells(t, t->c, t->c + 1, color);
}

/*
 * Goes back over the tab that ends at the cursor, if any: its cells are already
 * blank. For a tab with no cells, there is just one less to count. That one can
 * be at the end of the row above, when the cursor has come back from the row
 * after a full one. Without the map, a tab is just a space.
 */
static void term_internal_erase_tab(struct vterm *t, u8 color)
{
    const bool row_above = !t->c && t->r > 0 && t->autowrap;
    const u32 row = row_above ? t->r - 1u : t->r;
    u32 width;
    u8 *marks;

    if (!t->tabs_buf) {
        term_internal_erase_cell(t, color);
        return;
    }

    marks = ts_get_tabs_row(t, row);

    if ((row_above || t->c >= t->cols - 1) && marks[t->cols] > 0) {
        marks[t->cols]--;
        return;
    }

    width = ts_get_tab_width(marks, t->c);
    t->c = (u16)(t->c - width);
    memset(&marks[t->c], 0, width);
}

/*
 * To be called before writing a character when the row is full: it goes on the
 * next one or, without the autowrap, in the last cell again.
 */
static void term_internal_leave_full_row(struct vterm *t)
{
    if (t->autowrap) {
        t->c = 0;
        term_internal_incr_row(t);
    } else {
        t->c--;
    }
}

static void term_internal_write_char2(struct vterm *t, char c, u8 color)
{
    switch (c) {

        case '\n':
            ts_end_pending_wrap(t);
            term_internal_incr_row(t);
            break;

        case '\r':
            t->c = 0;
            break;

        case '\t':
            term_internal_write_tab(t, color);
            break;

        default:

            if (t->c == t->cols)
                term_internal_leave_full_row(t);

            term_internal_write_printable_char(t, (u8)c, color);
            break;
    }
}

/* The alternate screen, empty: it takes no memory until the first use */
static int
term_allocate_alt_buffers(struct vterm *t)
{
    t->other_screen = kalloc_array_obj(u16, t->rows * t->cols);

    if (!t->other_screen)
        return -ENOMEM;

    t->alt_tabs_buf = kmalloc(ts_get_tabs_buf_size(t));

    if (!t->alt_tabs_buf) {
        kfree_array_obj(t->other_screen, u16, t->rows * t->cols);
        t->other_screen = NULL;
        return -ENOMEM;
    }

    ts_reset_alt_screen(t);
    return 0;
}


#if DEBUG_CHECKS

static void
debug_term_dump_font_table(term *_t)
{
    struct vterm *const t = _t;
    static const u8 hex_digits[] = "0123456789abcdef";
    const u8 color = DEFAULT_COLOR16;

    term_internal_incr_row(t);
    t->c = 0;

    for (u32 i = 0; i < 6; i++)
        term_internal_write_printable_char(t, ' ', color);

    for (u32 i = 0; i < 16; i++) {
        term_internal_write_printable_char(t, hex_digits[i], color);
        term_internal_write_printable_char(t, ' ', color);
    }

    term_internal_incr_row(t);
    term_internal_incr_row(t);
    t->c = 0;

    for (u8 i = 0; i < 16; i++) {

        term_internal_write_printable_char(t, '0', color);
        term_internal_write_printable_char(t, 'x', color);
        term_internal_write_printable_char(t, hex_digits[i], color);

        for (u8 j = 0; j < 3; j++)
            term_internal_write_printable_char(t, ' ', color);

        for (u8 j = 0; j < 16; j++) {

            u8 c = i * 16 + j;
            term_internal_write_printable_char(t, c, color);
            term_internal_write_printable_char(t, ' ', color);
        }

        term_internal_incr_row(t);
        t->c = 0;
    }

    term_internal_incr_row(t);
    t->c = 0;
}

#endif

static term *
alloc_term_struct(void)
{
    return kalloc_obj(struct vterm);
}

static void
free_term_struct(term *_t)
{
    struct vterm *const t = _t;
    ASSERT(t != &first_instance);
    kfree_obj(t, struct vterm);
}

static void
dispose_term(term *_t)
{
    struct vterm *const t = _t;
    ASSERT(t != &first_instance);

    kmutex_destroy(&t->write_lock);

    if (t->buffer) {
        kfree_array_obj(t->buffer, u16, t->total_buffer_rows * t->cols);
        t->buffer = NULL;
    }

    if (t->main_tabs_buf) {
        kfree2(t->main_tabs_buf, ts_get_tabs_buf_size(t));
        t->main_tabs_buf = NULL;
    }

    if (t->alt_tabs_buf) {
        kfree2(t->alt_tabs_buf, ts_get_tabs_buf_size(t));
        t->alt_tabs_buf = NULL;
    }

    if (t->other_screen) {
        kfree_array_obj(t->other_screen, u16, t->rows * t->cols);
        t->other_screen = NULL;
    }
}

static void
vterm_get_params(term *_t, struct term_params *out)
{
    struct vterm *const t = _t;

    *out = (struct term_params) {
        .rows = t->rows,
        .cols = t->cols,
        .type = term_type_video,
        .vi = t->vi,
    };
}

/*
 * Calculate an optimal number of extra buffer rows to use for a term of size
 * `rows` x `cols`, in order to minimize the memory waste (happening when the
 * buffer size is not a power of 2). A screen that is too big for the usual size
 * gets the first one that can contain it.
 */
static u32 term_calc_extra_buf_rows(u16 rows, u16 cols)
{
    u32 buf_size = 0;

    if (cols <= 80)
        buf_size = 32 * KB;
    else if (cols <= 100)
        buf_size = 64 * KB;
    else if (cols <= 128)
        buf_size = 128 * KB;
    else
        buf_size = 256 * KB;

    if (kopt_big_scroll_buf)
        buf_size *= 4;

    while ((buf_size / 2) / cols < rows)
        buf_size *= 2;

    return (buf_size / 2) / cols - rows;
}

/*
 * Any size will do, with at least one row and one column, as long as the
 * actions can carry the number of each row and column.
 */
static bool term_is_size_supported(u16 rows, u16 cols)
{
    return IN_RANGE_INC(rows, 1, TERM_ACTION_ARG_MAX) &&
           IN_RANGE_INC(cols, 1, TERM_ACTION_ARG_MAX);
}

static int
init_vterm(term *_t,
           const struct video_interface *intf,
           u16 rows,
           u16 cols,
           int rows_buf)
{
    struct vterm *const t = _t;

#ifndef KERNEL_TEST
    ASSERT(t != &first_instance || !are_interrupts_enabled());
#endif

    if (intf && !term_is_size_supported(rows, cols))
        return -EINVAL;

    /*
     * Start from a fully-zeroed term so init_vterm() is self-contained: every
     * field left untouched below (scroll, max_scroll,
     * using_alt_buffer, other_screen, ...) is reset rather than inherited.
     * The term struct is therefore allocated with a non-zeroing kalloc_obj().
     */
    bzero(t, sizeof(struct vterm));

    if (intf) {

        t->cols = cols;
        t->rows = rows;
        t->saved_vi = intf;
        t->vi = (t == &first_instance) ? intf : &no_output_vi;

    } else {

        t->cols = 80;
        t->rows = 25;
        t->saved_vi = &no_output_vi;
        t->vi = &no_output_vi;
    }

    kmutex_init(&t->write_lock, 0);

    if (!in_panic() && intf) {

        t->extra_buffer_rows =
            rows_buf >= 0
                ? (u32)rows_buf
                : term_calc_extra_buf_rows(rows, cols);

        t->total_buffer_rows = t->rows + t->extra_buffer_rows;

        if (is_kmalloc_initialized())
            t->buffer = kmalloc(2 * t->total_buffer_rows * t->cols);
    }

    if (t->buffer) {

        t->main_tabs_buf = kzmalloc(ts_get_tabs_buf_size(t));

        if (t->main_tabs_buf) {

            t->tabs_buf = t->main_tabs_buf;

        } else {

            if (t != &first_instance) {
                kfree2(t->buffer, 2 * t->total_buffer_rows * t->cols);
                return -ENOMEM;
            }

            printk("WARNING: unable to allocate main_tabs_buf\n");
        }

    } else {

        /* We're in panic or we were unable to allocate the buffer */

        if (t != &first_instance)
            return -ENOMEM;

        t->cols = (u16) MIN((u16)FAILSAFE_COLS, t->cols);
        t->rows = (u16) MIN((u16)FAILSAFE_ROWS, t->rows);

        t->extra_buffer_rows = 0;
        t->total_buffer_rows = t->rows;
        t->buffer = failsafe_buffer;

        if (!in_panic() && intf)
            printk("ERROR: unable to allocate the term buffer.\n");
    }

    /*
     * The terminal's size depends on its buffer, so it's final only here. All
     * that depends on the size has to come after this point.
     */
    if (t->vi->set_term_size)
        t->vi->set_term_size(t->rows, t->cols);

    /* Scroll region spans the whole screen (the *_start fields are 0 above). */
    t->main_scroll_region_end = t->alt_scroll_region_end = t->rows - 1;

    t->start_scroll_region = &t->main_scroll_region_start;
    t->end_scroll_region = &t->main_scroll_region_end;

    for (u16 i = 0; i < t->rows; i++)
        ts_clear_row(t, i, DEFAULT_COLOR16);

    ts_reset_tab_stops(t);
    t->autowrap = true;
    t->blank_color = DEFAULT_COLOR16;
    t->cursor_enabled = true;
    t->vi->enable_cursor();
    term_int_move_cur(t, 0, 0);
    t->initialized = true;
    printk("video_term: buffer rows: %u (%u screens)\n",
           t->total_buffer_rows, t->total_buffer_rows / t->rows);
    return 0;
}

static term *vterm_get_first_inst(void)
{
    return &first_instance;
}

static enum term_type vterm_get_type(void)
{
    return term_type_video;
}

static const struct term_interface intf = {

    .get_type = vterm_get_type,
    .is_initialized = vterm_is_initialized,
    .get_params = vterm_get_params,

    .write = vterm_write,
    .write_raw = vterm_write_raw,
    .erase_echo = vterm_erase_echo,
    .echo = vterm_echo,
    .undo_echo = vterm_undo_echo,
    .scroll_up = vterm_scroll_up,
    .scroll_down = vterm_scroll_down,
    .pause_output = vterm_pause_output,
    .restart_output = vterm_restart_output,
    .set_filter = vterm_set_filter,
    .set_onlcr = vterm_set_onlcr,

    .get_first_term = vterm_get_first_inst,
    .video_term_init = init_vterm,
    .serial_term_init = NULL,
    .alloc = alloc_term_struct,
    .free = free_term_struct,
    .dispose = dispose_term,

#if DEBUG_CHECKS
    .debug_dump_font_table = debug_term_dump_font_table,
#endif
};

__attribute__((constructor))
static void register_term(void)
{
    register_term_intf(&intf);
}
