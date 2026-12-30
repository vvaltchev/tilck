/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <tilck/common/basic_defs.h>
#include <tilck/kernel/term.h>
#include <tilck/kernel/term_aux.h>
#include "video_term_int.h"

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
     * The tab stops, the same ones for both of the screens: one bit for each
     * column. They say where the next tab goes, and nothing about the tabs that
     * are already there. There is space for the widest terminal: that's just
     * 512 bytes, and setting a stop cannot fail.
     */
    u8 tab_stops[(TERM_ACTION_ARG_MAX + 1) / 8];

    term_filter filter;
    void *filter_ctx;

    /*
     * What is left for after the unit that is being drawn, if any: something
     * that the filter has to do, see a_after_unit, or the first switch to the
     * alternate screen, with the modes for it, as it has no memory yet. As soon
     * as one of them is set, the unit ends: see vterm_after_unit().
     */
    term_filter_late_func late_func;
    u32 late_alt_modes;
};

