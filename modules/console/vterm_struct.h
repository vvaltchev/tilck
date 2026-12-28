/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <tilck/common/basic_defs.h>
#include <tilck/kernel/term.h>
#include <tilck/kernel/term_aux.h>
#include "video_term_int.h"

struct vterm {

    bool initialized;
    bool cursor_enabled;
    bool using_alt_buffer;

    struct kmutex write_lock;  /* held by a write for all its units */

    u16 tabsize;               /* term's current tab size */
    u16 rows;                  /* term's rows count */
    u16 cols;                  /* term's columns count */

    u16 r;                     /* current row */
    u16 c;                     /* current col */

    /*
     * The color of a space, if it was written now: the cells that become empty
     * take that one. It's set only where some can: before an action, and when
     * the text goes on the next row.
     */
    u8 blank_color;

    const struct video_interface *vi;
    const struct video_interface *saved_vi;

    u16 *buffer;               /* the whole screen buffer */
    u16 *screen_buf_copy;      /* when != NULL, contains one screenshot */
    u32 scroll;                /* != max_scroll only while scrolling */
    u32 max_scroll;            /* buffer rows used - rows. Its value is 0 until
                                  the screen scrolls for the first time */
    u32 history_start;         /* the lowest value for scroll: the rows before
                                  that one have been erased (CSI 3 J) */
    u32 total_buffer_rows;     /* >= term rows */
    u32 extra_buffer_rows;     /* => total_buffer_rows - rows. Always >= 0 */

    u16 saved_cur_row;         /* keeps primary buffer's cursor's row */
    u16 saved_cur_col;         /* keeps primary buffer's cursor's col */

    u16 prog_saved_r;          /* the cursor saved by a program: as it was, */
    u16 prog_saved_c;          /* so also with a wrap pending */

    u16 main_scroll_region_start;
    u16 main_scroll_region_end;

    u16 alt_scroll_region_start;
    u16 alt_scroll_region_end;

    u16 *start_scroll_region;
    u16 *end_scroll_region;

    /*
     * Per-cell tab map: 0 means "no tab ends here", a non-zero value N means a
     * tab ends at this cell and spans N cells, so backspace can jump the cursor
     * straight back to where the tab began. One byte per cell (not bool: it
     * must hold the width, not just a flag). No tab can end at the last cell of
     * a row: there, it's the number of tabs on the last column, with no cells.
     */
    u8 *tabs_buf;
    u8 *main_tabs_buf;
    u8 *alt_tabs_buf;

    term_filter filter;
    void *filter_ctx;
};

