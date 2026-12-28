/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>
#include <tilck/kernel/io_cursor.h>

struct term_action;
struct term_interface;
typedef void term;

extern const struct term_interface *video_term_intf;
extern const struct term_interface *serial_term_intf;

#define MAX_TERM_WRITE_LEN                ((u32)(64 * KB - 1))

struct video_interface {

    /* Main functions */
    void (*set_char_at)(u16 row, u16 col, u16 entry);
    void (*set_row)(u16 row, u16 *data, bool fpu_allowed);
    void (*clear_row)(u16 row_num, u8 color);

    /* Cursor management */
    void (*move_cursor)(u16 row, u16 col, int color);
    void (*enable_cursor)(void);
    void (*disable_cursor)(void);

    /* Other (optional) */
    void (*scroll_one_line_up)(void);
    void (*redraw_static_elements)(void);
    void (*disable_static_elems_refresh)(void);
    void (*enable_static_elems_refresh)(void);

    /*
     * The size of the terminal, from the terminal itself, before it draws
     * anything. It can be smaller than the one that its creator asked for, when
     * there is no memory for that: then, a row has less cells than the screen.
     */
    void (*set_term_size)(u16 rows, u16 cols);
};

enum term_type {
    term_type_video,
    term_type_serial,
};

struct term_params {

    u16 rows;
    u16 cols;
    enum term_type type;
    const struct video_interface *vi;
};

enum term_fret {
    TERM_FILTER_WRITE_BLANK,
    TERM_FILTER_WRITE_C,
};

typedef enum term_fret (*term_filter)(u8 *c,                 /* in/out */
                                      u8 *color,             /* in/out */
                                      struct term_action *a, /*  out   */
                                      void *ctx);            /*   in   */

/*
 * What the ECHO of a typed character has drawn, for erase_echo(): a number of
 * cells, from 0 to TERM_ECHO_MAX_CELLS, or a tab. Only the terminal knows how
 * many cells that one takes, as it depends on where the cursor was.
 */
#define TERM_ECHO_MAX_CELLS               2  /* for a control character: ^X */
#define TERM_ECHO_TAB                  0xff

struct term_interface {

    enum term_type (*get_type)(void);
    bool (*is_initialized)(term *t);
    void (*get_params)(term *t, struct term_params *out);

    /*
     * Writes the text that the cursor describes, through the filter, in
     * `*color` until an escape sequence changes it. That's read when the write
     * begins to draw, after the ones that it had to wait for: one of them can
     * have changed the color of the tty. The caller's memory is
     * copied a unit at a time: it may be a user cursor, unless the caller has
     * the preemption disabled. Returns the bytes drawn: fewer than the cursor
     * had only when a copy from it stopped short.
     */
    size_t (*write)(term *t, struct io_cursor *c, const u8 *color);

    /*
     * Writes plain text in `color`, bypassing the filter: no escape sequence
     * is interpreted, and '\n' starts a new line at column 0. It never moves
     * the view: when the user has scrolled back, the text goes only into the
     * buffer, at the live position. Only the panic brings the view back.
     *
     * It is printk()'s entry and runs no draw unit of its own: the caller
     * holds printk()'s drawing bit with the preemption disabled, or the
     * kernel is in panic.
     */
    void (*write_raw)(term *t, const char *buf, size_t len, u8 color);

    /*
     * Draws the echo of a typed byte, as write() does with a program's text,
     * and returns what it takes to undo it. `buf` has one or two bytes, as a
     * control character can be echoed as ^X.
     *
     * The value is just for this terminal, and nobody else can look into it.
     * How many cells a tab takes, if a character went on the next row, where a
     * carriage return came from: only the terminal knows. 0 means that there is
     * nothing to undo.
     */
    u16 (*echo)(term *t, const char *buf, size_t len, const u8 *color);

    /*
     * Undoes the echo of the last `count` bytes that the user has typed: the
     * cells are as they were, and the cursor is back where the first of them
     * began. `echoes` has what echo() has returned for each one, the last one
     * first.
     *
     * It's exact as long as nobody else has written on the terminal since then.
     * The cells don't get back a text that was under the echo. A value that
     * does not fit with where the cursor is now does nothing.
     *
     * As a write, it waits for its turn, and it's drawn in units.
     */
    void (*undo_echo)(term *t, const u16 *echoes, size_t count);

    /*
     * Erases the echo of the last `count` characters that the user has typed,
     * and moves the cursor back to where the first of them began. `echoed` says
     * what the echo of each one drew, see above, the last one first.
     *
     * It's for the line editing of the tty, which knows what it has echoed, and
     * for nobody else: the text of a program is not described like that. As a
     * write, it waits for its turn, and it's drawn in units.
     */
    void (*erase_echo)(term *t, const u8 *echoed, size_t count);

    void (*scroll_up)(term *t, u32 lines);
    void (*scroll_down)(term *t, u32 lines);
    void (*pause_output)(term *t);
    void (*restart_output)(term *t);
    void (*set_filter)(term *t, term_filter func, void *ctx);

    /*
     * If write() has to send a CR before each '\n': that's what OPOST and ONLCR
     * mean in the termios of the tty, which calls this when they change.
     *
     * The video terminal does nothing here, on purpose: the output processing
     * of its tty is done by the filter, which looks at the termios by itself.
     * The serial terminal has no filter. It does not change write_raw(): the
     * text of the kernel is not the one of a program.
     */
    void (*set_onlcr)(term *t, bool enabled);

    /*
     * The first term must be pre-allocated but _not_ pre-initialized.
     * It is expected to require init() to be called on it before use.
     */
    term *(*get_first_term)(void);

    int (*video_term_init)(term *t,
                           const struct video_interface *vi,
                           u16 rows,
                           u16 cols,
                           int rows_buf); /* note: < 0 means default value */

    int (*serial_term_init)(term *t,
                            u16 serial_port_fwd);

    term *(*alloc)(void);
    void (*free)(term *t);
    void (*dispose)(term *t);

    /* --- debug funcs --- */
    void (*debug_dump_font_table)(term *t);
};

void set_curr_video_term(term *t, bool draw);
void register_term_intf(const struct term_interface *intf);

void
init_first_video_term(const struct video_interface *vi,
                      u16 rows,
                      u16 cols,
                      int rows_buf);

void init_first_serial_term(u16 port);
void init_first_term_null(void);
void process_term_read_info(struct term_params *out);

static ALWAYS_INLINE term *get_curr_term(void) {

    extern term *__curr_term;
    return __curr_term;
}

static ALWAYS_INLINE const struct term_interface *get_curr_term_intf(void) {

    extern const struct term_interface *__curr_term_intf;
    return __curr_term_intf;
}

static ALWAYS_INLINE bool term_is_initialized(void)
{
    extern term *__curr_term;
    extern const struct term_interface *__curr_term_intf;

    if (!__curr_term_intf)
        return false;

    return __curr_term_intf->is_initialized(__curr_term);
}

static ALWAYS_INLINE void term_write(const char *buf, size_t len, u8 color)
{
    extern term *__curr_term;
    extern const struct term_interface *__curr_term_intf;
    struct io_cursor c;

    io_cursor_kernel(&c, (void *)buf, len);
    __curr_term_intf->write(__curr_term, &c, &color);
}

static ALWAYS_INLINE void term_write_raw(const char *buf, size_t len, u8 color)
{
    extern term *__curr_term;
    extern const struct term_interface *__curr_term_intf;

    __curr_term_intf->write_raw(__curr_term, buf, len, color);
}

static ALWAYS_INLINE void term_pause_output(void)
{
    extern term *__curr_term;
    extern const struct term_interface *__curr_term_intf;

    __curr_term_intf->pause_output(__curr_term);
}

static ALWAYS_INLINE void term_restart_output(void)
{
    extern term *__curr_term;
    extern const struct term_interface *__curr_term_intf;

    __curr_term_intf->restart_output(__curr_term);
}
