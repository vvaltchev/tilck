/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/string_util.h>

#include <tilck/kernel/term.h>
#include <tilck/kernel/term_aux.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/sync.h>

#include <tilck/mods/serial.h>

/*
 * The longest unit of a write. A write is drawn with the preemption disabled
 * one unit at a time, and at 115200 baud a character takes about 87 us: 64
 * of them take about 5.6 ms.
 */
#define STERM_UNIT_MAX                                   64

STATIC_ASSERT(STERM_UNIT_MAX <= TERM_UNIT_MAX_LEN);

/*
 * The terminal on the other side of the line. We cannot know its size: this is
 * the one that the programs get from us as well.
 */
#define STERM_ROWS                                       25
#define STERM_COLS                                       80
#define STERM_TABSIZE                                     8

/* When we don't know where the cursor is: see sterm_send() */
#define STERM_NO_COL                                 0xffff

/*
 * The bytes to send for the erase of a character's echo, at most: three for a
 * cell, but eight for the last one of a row, and one for each column of a tab.
 */
#define STERM_ERASE_MAX  MAX(3 * (TERM_ECHO_MAX_CELLS - 1) + 8, STERM_TABSIZE)

/* The same, to undo the echo of a typed byte: at most, two cells as above */
#define STERM_UNDO_MAX                                   11

struct sterm {

    bool initialized;
    bool onlcr;                /* write() sends CR LF for each '\n' */
    u16 serial_port_fwd;
    struct kmutex write_lock;  /* held by a write for all its units */

    /*
     * The column of the cursor, and the width of the tab that ends at each tab
     * stop of its row, or 0. They are for the erase of a tab. A tab takes all
     * that is left before its stop, so there is just one for each of them. On
     * the last column there are no cells for a tab: those are just counted.
     */
    u16 col;
    u16 empty_tabs;
    u8 tabs[STERM_COLS / STERM_TABSIZE];
};

static struct sterm first_instance;

static enum term_type sterm_get_type(void)
{
    return term_type_serial;
}

static bool
sterm_is_initialized(term *_t)
{
    struct sterm *const t = _t;
    return t->initialized;
}

static void
sterm_get_params(term *_t, struct term_params *out)
{
    *out = (struct term_params) {
        .rows = STERM_ROWS,
        .cols = STERM_COLS,
        .type = term_type_serial,
        .vi = NULL,
    };
}

/* Where a tab goes, from the columns before the stop number `n`, from 0 */
static u16 sterm_get_tab_end(u32 n)
{
    return (u16)MIN((n + 1) * STERM_TABSIZE, STERM_COLS - 1u);
}

static void sterm_forget_tabs(struct sterm *t)
{
    t->empty_tabs = 0;
    bzero(t->tabs, sizeof(t->tabs));
}

static void sterm_track_tab(struct sterm *t)
{
    const u32 stop = t->col / STERM_TABSIZE;

    if (t->col >= STERM_COLS - 1) {
        t->empty_tabs++;
        return;
    }

    t->tabs[stop] = (u8)(sterm_get_tab_end(stop) - t->col);
    t->col = sterm_get_tab_end(stop);
    t->empty_tabs = 0; /* the ones that come after this one count */
}

/*
 * Sends a byte, and keeps track of what it does to the cursor. That's possible
 * for text. After an escape sequence, or a byte that might be just a part of a
 * character, the column is not known, until the beginning of a row.
 */
static void sterm_send(struct sterm *t, u8 c)
{
    serial_write(t->serial_port_fwd, (char)c);

    if (c == '\r') {
        t->col = 0;
        sterm_forget_tabs(t);
        return;
    }

    if (c == '\033' || c > 0x7f)
        t->col = STERM_NO_COL;

    if (t->col == STERM_NO_COL)
        return;

    switch (c) {

        case '\n':
            sterm_forget_tabs(t); /* the same column, but in another row */
            break;

        case '\b':
            /*
             * After the last column, where it goes depends on how wide the other
             * side is: see sterm_erase_cell().
             */
            if (t->col == STERM_COLS)
                t->col = STERM_NO_COL;
            else if (t->col > 0)
                t->col--;

            break;

        case '\t':
            sterm_track_tab(t);
            break;

        default:

            if (c < ' ' || c == 0x7f)
                break; /* it does not draw anything */

            if (t->col == STERM_COLS) {
                t->col = 0;
                sterm_forget_tabs(t);
            }

            t->col++;
            break;
    }
}

/* A sequence of the terminal itself, that knows where the cursor is after it */
static void sterm_send_own_seq(struct sterm *t, const char *seq, u16 col)
{
    for (const char *p = seq; *p; p++)
        serial_write(t->serial_port_fwd, *p);

    t->col = col;
}

static void
sterm_send_text(struct sterm *t, const char *buf, size_t len, bool onlcr)
{
    for (u32 i = 0; i < len; i++) {

        if (buf[i] == '\n' && onlcr)
            sterm_send(t, '\r');

        sterm_send(t, (u8)buf[i]);
    }
}

static void
sterm_draw(term *_t, const char *buf, size_t len, u8 *color, bool last)
{
    struct sterm *const t = _t;
    sterm_send_text(t, buf, len, t->onlcr);
}

static size_t
sterm_write(term *_t, struct io_cursor *c, const u8 *color)
{
    struct sterm *const t = _t;

    return term_write_in_units(t,
                               &t->write_lock,
                               STERM_UNIT_MAX,
                               &sterm_draw,
                               c,
                               color);
}

/*
 * Goes back over the tab that ends at the cursor: its cells are blank. When the
 * column is not known, it goes back by one, as almost any tab has one cell. If
 * no tab ends there, something else was written since then: it does nothing.
 */
static void sterm_erase_tab(struct sterm *t)
{
    const u32 stop = t->col ? (t->col - 1u) / STERM_TABSIZE : 0;
    u32 cells = 0;

    if (t->col == STERM_NO_COL) {

        cells = 1;

    } else if (t->col >= STERM_COLS - 1 && t->empty_tabs) {

        t->empty_tabs--;

    } else if (t->col == sterm_get_tab_end(stop)) {

        cells = t->tabs[stop];
        t->tabs[stop] = 0;
    }

    for (u32 i = 0; i < cells; i++)
        sterm_send(t, '\b');
}

/*
 * Erases the cell before the cursor. There is nothing like that on a serial
 * line: go back, write a space over what is there, and go back again.
 *
 * It's not like that after the last column. There, the cursor of a terminal
 * with 80 columns is still on the cell to erase, until the next character: a
 * backspace goes one cell too far, and a space goes on the next row. But the
 * terminal can also be wider than what we say to the programs, and then there
 * is nothing special after 80 columns. So, go to that cell by its number, and
 * erase up to the end of the row. It's right on both, and it leaves the cursor
 * where the next character has to go. They are `hpa` and `el` of `linux`, the
 * terminal type that the programs get from us.
 */
static void sterm_erase_cell(struct sterm *t)
{
    STATIC_ASSERT(STERM_COLS == 80);

    if (t->col == STERM_COLS)
        sterm_send_own_seq(t, "\033[80G\033[K", STERM_COLS - 1);
    else
        sterm_send_text(t, "\b \b", 3, false);
}

static void
sterm_draw_erased_echo(term *_t, const u8 *echoed, size_t count, bool last)
{
    struct sterm *const t = _t;

    for (size_t i = 0; i < count; i++) {

        if (echoed[i] == TERM_ECHO_TAB) {
            sterm_erase_tab(t);
            continue;
        }

        for (u32 j = 0; j < echoed[i]; j++)
            sterm_erase_cell(t);
    }
}

static void
sterm_erase_echo(term *_t, const u8 *echoed, size_t count)
{
    struct sterm *const t = _t;

    term_erase_echo_in_units(t,
                             &t->write_lock,
                             STERM_UNIT_MAX / STERM_ERASE_MAX,
                             &sterm_draw_erased_echo,
                             echoed,
                             count);
}

/*
 * What the echo of a typed byte has done to the cursor of the other side, as
 * echo() gives it to the tty, and gets it back in undo_echo(): it has written
 * some cells, or it has moved without writing. 0 is for nothing to undo.
 *
 * It comes from the column that we keep track of. When we don't know it, a tab
 * and a backspace count as one column, as almost any of them has moved by one
 * at least, and a carriage return cannot be undone.
 */
union sterm_echo {

    struct {
        u16 cells    : 2;       /* 1 or 2 */
        u16 unused   : 13;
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

STATIC_ASSERT(sizeof(union sterm_echo) == sizeof(u16));
STATIC_ASSERT(STERM_COLS <= U32_BITMASK(13));

static u16
sterm_get_echo_move(struct sterm *t, u8 c, u16 old_col)
{
    const bool down = c == '\v' || c == '\f';
    const bool right = c == '\t';
    u16 cols = 0;

    if (old_col == STERM_COLS && c == '\b')
        cols = STERM_COLS; /* see sterm_undo_left() */
    else if (old_col == STERM_NO_COL)
        cols = c == '\t' || c == '\b';
    else if (t->col != STERM_NO_COL)
        cols = (u16)(right ? t->col - old_col : old_col - t->col);

    if (!cols && !down)
        return 0;

    return (union sterm_echo) {
        .cols = cols & U32_BITMASK(13),
        .right = right,
        .down = down,
        .moved_ = 1,
    }.val;
}

static u16
sterm_draw_echo(term *_t, const char *buf, size_t len, u8 *color)
{
    struct sterm *const t = _t;
    const u16 old_col = t->col;
    union sterm_echo e = { .val = 0 };

    ASSERT(IN_RANGE_INC(len, 1, 2));
    sterm_send_text(t, buf, len, t->onlcr);

    for (size_t i = 0; i < len; i++) {
        if ((u8)buf[i] >= ' ' && buf[i] != 0x7f)
            e.cells++;
    }

    return e.val ? e.val : sterm_get_echo_move(t, (u8)buf[0], old_col);
}

static u16
sterm_echo(term *_t, const char *buf, size_t len, const u8 *color)
{
    struct sterm *const t = _t;

    return term_echo_in_unit(t,
                             &t->write_lock,
                             &sterm_draw_echo,
                             buf,
                             len,
                             color);
}

/* Moves to the left, over cells that are blank: what a tab has moved */
static void sterm_undo_right(struct sterm *t, u32 cols)
{
    if (cols > STERM_TABSIZE || cols > t->col)
        return;

    for (u32 i = 0; i < cols; i++)
        sterm_send(t, '\b');
}

/*
 * Moves to the right, back to where a backspace or a carriage return came from.
 * After the last column, that could be in two places: on the last one, or after
 * it when the other side is wider than what we say. The number of the column is
 * right on both, and we need it also because there a backspace has moved to one
 * of two places. That's what STERM_COLS means here, for both of them.
 */
static void sterm_undo_left(struct sterm *t, u32 cols)
{
    char seq[16];

    STATIC_ASSERT(STERM_COLS == 80);

    if (cols == STERM_COLS) {

        sterm_send_own_seq(t, "\033[81G", STERM_COLS);

    } else if (t->col == STERM_NO_COL) {

        if (cols == 1)
            sterm_send_own_seq(t, "\033[C", STERM_NO_COL);

    } else if (cols && t->col + cols < STERM_COLS) {

        snprintk(seq, sizeof(seq), "\033[%uC", cols);
        sterm_send_own_seq(t, seq, (u16)(t->col + cols));
    }
}

/* What does not fit with where the cursor is now is ignored */
static void
sterm_draw_undone_echo(term *_t, const u16 *echoes, size_t count, bool last)
{
    struct sterm *const t = _t;

    for (size_t i = 0; i < count; i++) {

        const union sterm_echo e = { .val = echoes[i] };

        if (!e.moved) {

            for (u32 j = 0; j < e.cells; j++)
                sterm_erase_cell(t);

            continue;
        }

        if (e.down)
            sterm_send_own_seq(t, "\033[A", t->col);

        if (e.right)
            sterm_undo_right(t, e.cols);
        else
            sterm_undo_left(t, e.cols);
    }
}

static void
sterm_undo_echo(term *_t, const u16 *echoes, size_t count)
{
    struct sterm *const t = _t;

    term_undo_echo_in_units(t,
                            &t->write_lock,
                            STERM_UNIT_MAX / STERM_UNDO_MAX,
                            &sterm_draw_undone_echo,
                            echoes,
                            count);
}

/*
 * printk()'s entry: no unit of its own, as printk() holds the drawing bit
 * with the preemption disabled. Under panic, the caller holds nothing.
 * The serial term has no filter: the text is sent as it is in any case. Here,
 * each line ends with CR LF, no matter what the termios of the tty say.
 */
static void
sterm_write_raw(term *_t, const char *buf, size_t len, u8 color)
{
    struct sterm *const t = _t;

    ASSERT(in_panic() || !is_preemption_enabled());
    sterm_send_text(t, buf, len, true);
}

static void
sterm_set_onlcr(term *_t, bool enabled)
{
    struct sterm *const t = _t;
    t->onlcr = enabled;
}

static term *sterm_get_first_inst(void)
{
    return &first_instance;
}

static term *
alloc_sterm_struct(void)
{
    return kzalloc_obj(struct sterm);
}

static void
free_sterm_struct(term *_t)
{
    struct sterm *const t = _t;
    ASSERT(t != &first_instance);
    kfree_obj(t, struct sterm);
}

static void
dispose_sterm(term *_t)
{
    struct sterm *const t = _t;
    kmutex_destroy(&t->write_lock);
}

static int
sterm_init(term *_t, u16 serial_port_fwd)
{
    struct sterm *const t = _t;

    t->serial_port_fwd = serial_port_fwd;
    t->onlcr = true; /* until there is a tty with its termios */

    kmutex_init(&t->write_lock, 0);

    t->initialized = true;
    return 0;
}

static void sterm_ignored(void)
{
    /* do nothing */
}

static const struct term_interface intf = {

    .get_type = sterm_get_type,
    .is_initialized = sterm_is_initialized,
    .get_params = sterm_get_params,

    .write = sterm_write,
    .write_raw = sterm_write_raw,
    .erase_echo = sterm_erase_echo,
    .echo = sterm_echo,
    .undo_echo = sterm_undo_echo,
    .scroll_up = (void*)sterm_ignored,
    .scroll_down = (void*)sterm_ignored,
    .pause_output = (void*)sterm_ignored,
    .restart_output = (void*)sterm_ignored,
    .set_filter = (void*)sterm_ignored,
    .set_onlcr = sterm_set_onlcr,

    .get_first_term = sterm_get_first_inst,
    .video_term_init = NULL,
    .serial_term_init = sterm_init,
    .alloc = alloc_sterm_struct,
    .free = free_sterm_struct,
    .dispose = dispose_sterm,
};

__attribute__((constructor))
static void register_term(void)
{
    register_term_intf(&intf);
}
