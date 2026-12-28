/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <tilck/common/basic_defs.h>
#include <tilck/kernel/term.h>
#include <tilck/kernel/term_aux.h>
#include "video_term_int.h"

/* The marks in the map of the tabs: see `tabs_buf` below */
#define TAB_MAX_WIDTH                                  0xfe
#define TAB_INSIDE                                     0xff

#define DEFAULT_TAB_SIZE                                  8

/* The position of a cursor: as it was, so also with a wrap pending */
struct saved_cursor {
    u16 r;
    u16 c;
};

struct vterm {

    bool initialized;
    bool cursor_enabled;
    bool using_alt_buffer;
    bool insert_mode;          /* a character moves the ones on its right */
    bool autowrap;             /* after a full row, go on in the next one */

    struct kmutex write_lock;  /* held by a write for all its units */

    u16 rows;                  /* term's rows count */
    u16 cols;                  /* term's columns count */

    u16 r;                     /* current row */
    u16 c;                     /* current col */

    /*
     * The color of the cells that become empty: the foreground and the
     * background that the program has set, without bold and reverse video. Only
     * the filter knows it, and it says here when it changes.
     */
    u8 blank_color;

    const struct video_interface *vi;
    const struct video_interface *saved_vi;

    u16 *buffer;               /* the whole screen buffer */
    u16 *other_screen;         /* the text of the screen that is not in use, the
                                  main or the alternate one. NULL until the
                                  first use of the alternate one */
    u32 scroll;                /* != max_scroll only while scrolling */
    u32 max_scroll;            /* buffer rows used - rows. Its value is 0 until
                                  the screen scrolls for the first time */
    u32 history_start;         /* the lowest value for scroll: the rows before
                                  that one have been erased (CSI 3 J) */
    u32 total_buffer_rows;     /* >= term rows */
    u32 extra_buffer_rows;     /* => total_buffer_rows - rows. Always >= 0 */

    /* The cursors saved by the programs: main screen, alternate screen */
    struct saved_cursor saved_cursors[2];

    u16 main_scroll_region_start;
    u16 main_scroll_region_end;

    u16 alt_scroll_region_start;
    u16 alt_scroll_region_end;

    u16 *start_scroll_region;
    u16 *end_scroll_region;

    /*
     * The map of the tabs, by rows, so that the erase of the echo of a tab can
     * jump the cursor straight back to where the tab began. For each cell:
     *
     *    - in the last cell of a tab, there is its width, up to TAB_MAX_WIDTH
     *    - in the other cells of a tab, TAB_INSIDE
     *    - in all of the other cells, 0
     *
     * What changes a cell changes its mark too. So, a tab is there as long as
     * all of its cells are. After its cells, each row has one byte more: the
     * number of the tabs on the last column. They have no cells.
     */
    u8 *tabs_buf;
    u8 *main_tabs_buf;
    u8 *alt_tabs_buf;

    /*
     * The tab stops, the same ones for both of the screens: for each column, if
     * there is one. They say where the next tab goes, and nothing about the
     * tabs that are already there. They are in the main map, in one more row
     * after the ones of the screen. NULL without that map: then, a tab is just
     * a space.
     */
    u8 *tab_stops;

    term_filter filter;
    void *filter_ctx;
};

