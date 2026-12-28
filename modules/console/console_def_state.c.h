/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/term.h>
#include <tilck/kernel/tty.h>
#include <tilck/kernel/tty_struct.h>

#include "video_term_int.h"
#include "console_int.h"

static enum term_fret
tty_def_state_esc(u8 *c, u8 *color, struct term_action *a, void *ctx_arg)
{
    struct twfilter_ctx *const ctx = ctx_arg;
    tty_set_state(ctx, &tty_state_esc1);
    return TERM_FILTER_WRITE_BLANK;
}

static enum term_fret
tty_def_state_lf(u8 *c, u8 *color, struct term_action *a, void *ctx_arg)
{
    struct twfilter_ctx *const ctx = ctx_arg;

    if ((ctx->t->c_term.c_oflag & (OPOST | ONLCR)) == (OPOST | ONLCR)) {

        term_make_action_direct_write(a, "\n\r", 2, *color);
        return TERM_FILTER_WRITE_BLANK;
    }

    return TERM_FILTER_WRITE_C;
}

static enum term_fret
tty_def_state_ri(u8 *c, u8 *color, struct term_action *a, void *ctx_arg)
{
    term_make_action_reverse_line_feed(a);
    return TERM_FILTER_WRITE_BLANK;
}

static enum term_fret
tty_def_state_keep(u8 *c, u8 *color, struct term_action *a, void *ctx_arg)
{
    return TERM_FILTER_WRITE_C;
}

static enum term_fret
tty_def_state_shift_out(u8 *c, u8 *color, struct term_action *a, void *ctx_arg)
{
    struct twfilter_ctx *const ctx = ctx_arg;

    /* shift out: use alternate charset G1 */
    ctx->cd->style.c_set = 1;

    return TERM_FILTER_WRITE_BLANK;
}

static enum term_fret
tty_def_state_shift_in(u8 *c, u8 *color, struct term_action *a, void *ctx_arg)
{
    struct twfilter_ctx *const ctx = ctx_arg;

    /* shift in: return to the default charset G0 */
    ctx->cd->style.c_set = 0;

    return TERM_FILTER_WRITE_BLANK;
}

static enum term_fret
tty_def_state_backspace(u8 *c, u8 *color, struct term_action *a, void *ctx_arg)
{
    term_make_action_move_cursor_rel(a, 0, -1);
    return TERM_FILTER_WRITE_BLANK;
}

static enum term_fret
tty_def_state_raw_lf(u8 *c, u8 *color, struct term_action *a, void *ctx_arg)
{
    /*
     * Typically, terminal emulators just treat \f and \v like a raw linefeed.
     * Raw linefeed means that the behavior is always just move the cursor to
     * the next line, without any carriage return.
     */

    *c = '\n';
    return TERM_FILTER_WRITE_C;
}

/*
 * What the control characters do when they are written on the terminal. The
 * other ones have no function, as DEL, and they are ignored. This does not
 * depend on the special characters of the termios: those are for the input.
 */
static const term_filter ctrl_chars_funcs[32] =
{
    ['\b']   = tty_def_state_backspace,
    ['\t']   = tty_def_state_keep,
    ['\n']   = tty_def_state_lf,
    ['\v']   = tty_def_state_raw_lf,       /* vertical tab */
    ['\f']   = tty_def_state_raw_lf,       /* form-feed */
    ['\r']   = tty_def_state_keep,
    ['\016'] = tty_def_state_shift_out,
    ['\017'] = tty_def_state_shift_in,
    ['\033'] = tty_def_state_esc,
};

static enum term_fret
tty_handle_ctrl_char(u8 *c, u8 *color, struct term_action *a, void *ctx_arg)
{
    if (*c == 0x7f || !ctrl_chars_funcs[*c])
        return TERM_FILTER_WRITE_BLANK;

    return ctrl_chars_funcs[*c](c, color, a, ctx_arg);
}

static enum term_fret
tty_def_print_untrasl_char(u8 *c,
                           u8 *color,
                           struct term_action *a,
                           void *ctx_arg)
{
    struct twfilter_ctx *const ctx = ctx_arg;
    int len = snprintk(ctx->tmpbuf, sizeof(ctx->tmpbuf), "{%#x}", *c);

    term_make_action_direct_write(a, ctx->tmpbuf, (u32)len, *color);
    return TERM_FILTER_WRITE_BLANK;
}

static enum term_fret
tty_state_default(u8 *c, u8 *color, struct term_action *a, void *ctx_arg)
{
    struct twfilter_ctx *const ctx = ctx_arg;
    struct console_data *cd = ctx->cd;

    s16 tv = cd->style.c_sets_tables[cd->style.c_set][*c];

    if (tv >= 0) {
        *c = (u8) tv;
        return TERM_FILTER_WRITE_C;
    }

    if (*c < ' ' || *c == 0x7f)
        return tty_handle_ctrl_char(c, color, a, ctx_arg);

    /* A charset replaces only some characters. The others are themselves */
    if (*c > 0x7f)
        *c = '?'; /* unknown character */

    return TERM_FILTER_WRITE_C;

    // DEBUG: uncomment for debugging untranslated characters
    // return tty_def_print_untrasl_char(c, color, a, ctx_arg);
}
