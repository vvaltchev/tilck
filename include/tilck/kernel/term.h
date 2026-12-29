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
     * the preemption disabled.
     *
     * If `interruptible`, a signal or a stop of the current task ends it early,
     * after a unit: at least one is drawn in any case. That's for a program's
     * write: see tty_write_int(). Any other text is all drawn, no matter which
     * task happens to write it.
     *
     * Returns the bytes drawn: fewer than the cursor had only in that case, and
     * when a copy from it stopped short.
     */
    size_t (*write)(term *t,
                    struct io_cursor *c,
                    const u8 *color,
                    bool interruptible);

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
     * control character can be echoed as ^X. It's one draw unit, and it never
     * waits: during a program's write, it's between two units of that.
     *
     * The value is just for this terminal, and nobody else can look into it.
     * How many cells a tab takes, if a character went on the next row, where a
     * carriage return came from: only the terminal knows. 0 means that there is
     * nothing to undo.
     */
    u16 (*echo)(term *t, const char *buf, size_t len, const u8 *color);

    /*
     * Undoes the echo of the last bytes that the user has typed: the cells are
     * as they were, and the cursor is back where the first of them began.
     * `echoes` has what echo() has returned for each one, the last one first,
     * and `count` is how many they are: at least one.
     *
     * As echo(), it's one draw unit, and it never waits. How many echoes can be
     * undone in one unit is up to the terminal. It returns how many it has
     * undone, from the first one on: the others are for the next calls.
     *
     * It's exact as long as nobody else has written on the terminal since then.
     * The cells don't get back a text that was under the echo. A value that
     * does not fit with where the cursor is now does nothing.
     */
    size_t (*undo_echo)(term *t, const u16 *echoes, size_t count);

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
    __curr_term_intf->write(__curr_term, &c, &color, false);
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
