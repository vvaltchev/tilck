/* SPDX-License-Identifier: BSD-2-Clause */
/* style_check: disable hex_literal_lowercase */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/color_defs.h>
#include <tilck/common/string_util.h>

#include <tilck/kernel/fs/vfs_base.h>
#include <tilck/kernel/fs/devfs.h>
#include <tilck/kernel/term.h>
#include <tilck/kernel/cmdline.h>
#include <tilck/kernel/tty_struct.h>
#include <tilck/kernel/tty.h>
#include <tilck/kernel/kmalloc.h>

#include "console_int.h"
#include "console_def_state.c.h"

void *alloc_console_data(void)
{
    return kzalloc_obj(struct console_data);
}

void free_console_data(void *data)
{
    kfree_obj(data, struct console_data);
}

void reset_console_data(struct tty *t)
{
    struct console_data *const cd = t->console_data;

    cd->style.attrs = 0;
    cd->style.user_color = t->curr_color;
    cd->style.c_set = 0;
    cd->style.c_sets_tables[0] = tty_default_trans_table;
    cd->style.c_sets_tables[1] = tty_gfx_trans_table;

    for (int i = 0; i < ARRAY_SIZE(cd->saved_styles); i++)
        cd->saved_styles[i] = cd->style;

    cd->filter_ctx.t = t;
    cd->filter_ctx.cd = cd;
}

void tty_reset_filter_ctx(struct tty *t)
{
    struct twfilter_ctx *ctx;
    struct console_data *cd = t->console_data;

    if (!cd)
        return; /* serial tty */

    ctx = &cd->filter_ctx;
    ctx->pbc = ctx->interm = 0;
    ctx->sub_params = 0;
    ctx->unknown = false;
    ctx->t = t;
    ctx->cd = cd;
    tty_set_state(ctx, &tty_state_default);
}

static void
tty_csi_ABCD_handler(u32 *params,
                     int pc,
                     u8 c,
                     u8 *color,
                     struct term_action *a,
                     struct twfilter_ctx *ctx)
{
    int d[4] = {0};
    d[c - 'A'] = (int) MAX(1u, params[0]);

    term_make_action_move_cursor_rel(
        a,
        -d[0] + d[1],
         d[2] - d[3]
    );
}

/*
 * The color of the next character is the one that the program set, with the
 * attributes. The cells that become empty get it without them: bold and reverse
 * video are for the characters that are written.
 */
static void tty_update_color(struct twfilter_ctx *ctx, u8 *color)
{
    const struct console_style *const style = &ctx->cd->style;
    struct tty *const t = ctx->t;

    u8 fg = get_color_fg(style->user_color);
    u8 bg = get_color_bg(style->user_color);

    if ((style->attrs & TTY_ATTR_BOLD) && fg <= 7)
        fg += 8;

    if (style->attrs & TTY_ATTR_REVERSE)
        t->curr_color = make_color(bg, fg);
    else
        t->curr_color = make_color(fg, bg);

    *color = t->curr_color;
    vterm_set_blank_color(t->tstate, style->user_color);
}

/*
 * ESC 7 and ESC 8 save and restore the cursor: its position, that is of the
 * terminal, and the style of the characters, that is here. CSI s and CSI u are
 * just about the position, and it's the same one. Each screen has its own.
 */
static void tty_save_style(struct twfilter_ctx *ctx)
{
    const bool alt_screen = vterm_is_on_alt_screen(ctx->t->tstate);
    ctx->cd->saved_styles[alt_screen] = ctx->cd->style;
}

static void
tty_restore_style(struct twfilter_ctx *ctx, u8 *color, bool alt_screen)
{
    ctx->cd->style = ctx->cd->saved_styles[alt_screen];
    tty_update_color(ctx, color);
}

static void
tty_csi_m_handler_param(u32 p, u8 *color, struct twfilter_ctx *ctx)
{
    struct console_style *const style = &ctx->cd->style;

    u8 fg = get_color_fg(style->user_color);
    u8 bg = get_color_bg(style->user_color);

    switch(p) {

        case 0:
            /* Reset all attributes */
            fg = DEFAULT_FG_COLOR;
            bg = DEFAULT_BG_COLOR;
            style->attrs = 0;
            goto set_color;

        case 39:
            /* Reset fg color to the default value */
            fg = DEFAULT_FG_COLOR;
            goto set_color;

        case 49:
            /* Reset bg color to the default value */
            bg = DEFAULT_BG_COLOR;
            goto set_color;

        case 1:
            style->attrs |= TTY_ATTR_BOLD;
            goto set_color;

        case 7:
            style->attrs |= TTY_ATTR_REVERSE;
            goto set_color;

        case 22:
            /* Reset intensity: clear bold (and faint, when supported) */
            style->attrs &= (u8) ~TTY_ATTR_BOLD;
            goto set_color;

        case 27:
            /* Reset reverse video */
            style->attrs &= (u8) ~TTY_ATTR_REVERSE;
            goto set_color;

        default:
            /*
             * Not one of the numbers above: it's a color, or it's ignored.
             *
             * The entry of the terminal in terminfo has a few things that we
             * don't draw, and they are ignored on purpose, as the text without
             * them is just plain: 2 (`dim`), 4 (`smul`), 5 (`blink`) and what
             * turns them off, 24 (`rmul`) and 25. The same for `flash`, that is
             * not an SGR but the private mode 5.
             */
            break;
    }

    if ((30 <= p && p <= 37) || (90 <= p && p <= 97)) {

        /* Set foreground color */
        fg = fg_csi_to_vga[p];
        goto set_color;

    } else if ((40 <= p && p <= 47) || (100 <= p && p <= 107)) {

        /* Set background color */
        bg = fg_csi_to_vga[p - 10];
        goto set_color;
    }

    return;

set_color:
    style->user_color = make_color(fg, bg);
    tty_update_color(ctx, color);
}

/*
 * SGR 38 and 48: a foreground and a background color, that is in the parameters
 * after that one. The first of them says what the color is: with 5, it's one of
 * 256, and with 2, it's made of three numbers. Among all of these, we have only
 * the first 16 of the 256: the other ones change nothing.
 *
 * Returns the number of all these parameters, params[0] included. When we don't
 * know what the first one means, that's all the ones that there are.
 */
static int
tty_csi_m_handler_color(u32 *params,
                        int pc,
                        u8 *color,
                        struct twfilter_ctx *ctx)
{
    const u32 base = params[0] == 38 ? 30 : 40;
    const u32 kind = pc > 1 ? params[1] : 0;

    if (kind == 2)
        return 5;

    if (kind != 5)
        return pc;

    if (pc > 2 && params[2] < 8)
        tty_csi_m_handler_param(base + params[2], color, ctx);
    else if (pc > 2 && params[2] < 16)
        tty_csi_m_handler_param(base + 60 + params[2] - 8, color, ctx);

    return 3;
}

static void
tty_csi_m_handler(u32 *params,
                  int pc,
                  u8 c,
                  u8 *color,
                  struct term_action *a,
                  struct twfilter_ctx *ctx)
{
    int n;

    if (!pc) {
        /*
         * Omitting all params, for example: "ESC[m", is equivalent to
         * having just one parameter set to 0.
         */
        params[pc++] = 0;
    }

    for (int i = 0; i < pc; i += n) {

        const bool is_color = params[i] == 38 || params[i] == 48;

        /* The parameter, and the ones that are a part of it: after a `:` */
        for (n = 1; i + n < pc && (ctx->sub_params & (1 << (i + n))); n++) { }

        if (is_color && n > 1)
            tty_csi_m_handler_color(params + i, n, color, ctx);
        else if (is_color)
            n = tty_csi_m_handler_color(params + i, pc - i, color, ctx);
        else if (n == 1)
            tty_csi_m_handler_param(params[i], color, ctx);
    }
}

static inline void
tty_move_cursor_begin_nth_row(struct tty *t, struct term_action *a, int delta)
{
    const int curr = (int)vterm_get_curr_row(t->tstate);
    const int max_row = (int)t->tparams.rows - 1;
    const int target = CLAMP(curr + delta, 0, max_row);

    term_make_action_move_cursor(a, (u32)target, 0);
}

static void
tty_csi_EF_handler(u32 *params,
                   int pc,
                   u8 c,
                   u8 *color,
                   struct term_action *a,
                   struct twfilter_ctx *ctx)
{
    struct tty *const t = ctx->t;
    const int n = (int)MAX(1u, params[0]);

    ASSERT(c == 'E' || c == 'F');

    if (c == 'E') {

        /* Move the cursor 'n' lines down and set col = 0 */
        tty_move_cursor_begin_nth_row(t, a, n);

    } else {

        /* Move the cursor 'n' lines up and set col = 0 */
        tty_move_cursor_begin_nth_row(t, a, -n);
    }
}

static void
tty_csi_G_handler(u32 *params,
                  int pc,
                  u8 c,
                  u8 *color,
                  struct term_action *a,
                  struct twfilter_ctx *ctx)
{
    struct tty *const t = ctx->t;

    /* Move the cursor to the column 'n' (absolute, 1-based) */
    params[0] = MAX(1u, params[0]) - 1;

    term_make_action_move_cursor(
        a,
        vterm_get_curr_row(t->tstate),
        MIN((u32)params[0], t->tparams.cols - 1u)
    );
}

static void
tty_csi_fH_handler(u32 *params,
                   int pc,
                   u8 c,
                   u8 *color,
                   struct term_action *a,
                   struct twfilter_ctx *ctx)
{
    struct tty *const t = ctx->t;

    /* Move the cursor to (n, m) (absolute, 1-based) */
    params[0] = MAX(1u, params[0]) - 1;
    params[1] = MAX(1u, params[1]) - 1;

    term_make_action_move_cursor(
        a,
        UNSAFE_MIN((u32)params[0], t->tparams.rows - 1u),
        UNSAFE_MIN((u32)params[1], t->tparams.cols - 1u)
    );
}

static void
tty_csi_J_handler(u32 *params,
                  int pc,
                  u8 c,
                  u8 *color,
                  struct term_action *a,
                  struct twfilter_ctx *ctx)
{
    term_make_action_erase_in_display(a, params[0]);
}

static void
tty_csi_K_handler(u32 *params,
                  int pc,
                  u8 c,
                  u8 *color,
                  struct term_action *a,
                  struct twfilter_ctx *ctx)
{
    term_make_action_erase_in_line(a, params[0]);
}

static void
tty_csi_S_handler(u32 *params,
                  int pc,
                  u8 c,
                  u8 *color,
                  struct term_action *a,
                  struct twfilter_ctx *ctx)
{
    term_make_action_non_buf_scroll(
        a,
        term_scroll_up,
        UNSAFE_MAX(1, params[0])
    );
}

static void
tty_csi_T_handler(u32 *params,
                  int pc,
                  u8 c,
                  u8 *color,
                  struct term_action *a,
                  struct twfilter_ctx *ctx)
{
    term_make_action_non_buf_scroll(
        a,
        term_scroll_down,
        UNSAFE_MAX(1, params[0])
    );
}

/*
 * The terminal's reply to a query goes in the input of the tty. That needs the
 * lock of the tty, which cannot be acquired while drawing. So, the parser keeps
 * the reply in `ctx->reply`, and this function sends it after the unit: see
 * a_after_unit. As the unit ends before the next byte is parsed, there is never
 * more than one reply to keep.
 */
static void tty_send_kept_reply(void *ctx_arg)
{
    struct twfilter_ctx *const ctx = ctx_arg;
    tty_send_reply(ctx->t, ctx->reply, strlen(ctx->reply));
}

static void
tty_csi_n_handler(u32 *params,
                  int pc,
                  u8 c,
                  u8 *color,
                  struct term_action *a,
                  struct twfilter_ctx *ctx)
{
    struct tty *const t = ctx->t;

    if (params[0] == 6) {

        /* CPR (Cursor Position Report) */

        snprintk(ctx->reply, sizeof(ctx->reply), "\033[%u;%uR",
                 vterm_get_curr_row(t->tstate) + 1,
                 vterm_get_curr_col(t->tstate) + 1);

        term_make_action_after_unit(a, &tty_send_kept_reply);

    } else if (params[0] == 5) {

        /* DSR (Device Status Report) */
        snprintk(ctx->reply, sizeof(ctx->reply), "\033[0n");
        term_make_action_after_unit(a, &tty_send_kept_reply);
    }
}

static void
tty_csi_s_handler(u32 *params,
                  int pc,
                  u8 c,
                  u8 *color,
                  struct term_action *a,
                  struct twfilter_ctx *ctx)
{
    /* SCP (Save Cursor Position) */
    term_make_action_save_cursor(a);
}

static void
tty_csi_u_handler(u32 *params,
                  int pc,
                  u8 c,
                  u8 *color,
                  struct term_action *a,
                  struct twfilter_ctx *ctx)
{
    /* RCP (Restore Cursor Position) */
    term_make_action_restore_cursor(a);
}

static void
tty_csi_d_handler(u32 *params,
                  int pc,
                  u8 c,
                  u8 *color,
                  struct term_action *a,
                  struct twfilter_ctx *ctx)
{
    struct tty *const t = ctx->t;

    /* VPA: Move cursor to the indicated row, current column */
    params[0] = MAX(1u, params[0]) - 1;

    term_make_action_move_cursor(
        a,
        UNSAFE_MIN((u32)params[0], t->tparams.rows - 1u),
        vterm_get_curr_col(t->tstate)
    );
}

static void
tty_csi_hpa_handler(u32 *params,
                    int pc,
                    u8 c,
                    u8 *color,
                    struct term_action *a,
                    struct twfilter_ctx *ctx)
{
    struct tty *const t = ctx->t;

    /* HPA: Move cursor to the indicated column, current row */
    params[0] = MAX(1u, params[0]) - 1;

    term_make_action_move_cursor(
        a,
        vterm_get_curr_row(t->tstate),
        UNSAFE_MIN((u32)params[0], t->tparams.cols - 1u)
    );
}

/* SM and RM, the modes that are not private. We know just the insert mode */
static void
tty_csi_hl_handler(u32 *params,
                   int pc,
                   u8 c,
                   u8 *color,
                   struct term_action *a,
                   struct twfilter_ctx *ctx)
{
    for (int i = 0; i < pc; i++) {
        if (params[i] == 4)
            term_make_action_set_modes(a, term_mode_insert, c == 'h');
    }
}

static void
tty_csi_pvt_ext_handler(u32 *params,
                        int pc,
                        u8 c,
                        u8 *color,
                        struct term_action *a,
                        struct twfilter_ctx *ctx)
{
    const bool on = c == 'h';
    u32 modes = 0;

    if (c != 'h' && c != 'l') {

        /*
         * With c == 'c', it's the Linux-specific cursor appearance
         * manipulation.
         * See: www.kernel.org/doc/html/latest/admin-guide/vga-softcursor.html
         *
         * TODO: [console] consider supporting ESC [ ? <n> c
         */

        return;
    }

    for (int i = 0; i < pc; i++) {

        switch (params[i]) {

            case 7:
                modes |= term_mode_autowrap;
                break;

            case 25:
                modes |= term_mode_cursor;
                break;

            case 47:
                modes |= term_mode_alt_47;
                break;

            case 1047:
                modes |= term_mode_alt_1047;
                break;

            case 1049:
                modes |= term_mode_alt_1049;
                break;

            default:
                /* unknown private CSI extension: do nothing */
                break;
        }
    }

    /* The part of the cursor that is here: see term_set_alt_screen() */
    if (modes & term_mode_alt_1049) {
        if (on)
            tty_save_style(ctx);
        else if (vterm_is_on_alt_screen(ctx->t->tstate))
            tty_restore_style(ctx, color, false);
    }

    if (modes)
        term_make_action_set_modes(a, modes, on);
}

static void
tty_csi_L_handler(u32 *params,
                  int pc,
                  u8 c,
                  u8 *color,
                  struct term_action *a,
                  struct twfilter_ctx *ctx)
{
    term_make_action_ins_blank_lines(a, MAX(1u, params[0]));
}

static void
tty_csi_M_handler(u32 *params,
                  int pc,
                  u8 c,
                  u8 *color,
                  struct term_action *a,
                  struct twfilter_ctx *ctx)
{
    term_make_action_del_lines(a, MAX(1u, params[0]));
}

static void
tty_csi_r_handler(u32 *params,
                  int pc,
                  u8 c,
                  u8 *color,
                  struct term_action *a,
                  struct twfilter_ctx *ctx)
{
    const u32 s = params[0] ? params[0] - 1u : 0u;
    const u32 e = params[1] ? params[1] - 1u : ctx->t->tparams.rows - 1u;

    if (s >= e)
        return; /* ignore */

    term_make_action_set_scroll_region(a, s, e);
}

static void
tty_csi_c_handler(u32 *params,
                  int pc,
                  u8 c,
                  u8 *color,
                  struct term_action *a,
                  struct twfilter_ctx *ctx)
{
    if (params[0] == 0) {

        /* meaning: I'm a VT102 */
        snprintk(ctx->reply, sizeof(ctx->reply), "\033[?6c");
        term_make_action_after_unit(a, &tty_send_kept_reply);
    }
}

static void
tty_csi_ICH_handler(u32 *params,
                    int pc,
                    u8 c,
                    u8 *color,
                    struct term_action *a,
                    struct twfilter_ctx *ctx)
{
    const u16 n = (u16)MAX(1u, params[0]);
    term_make_action_ins_blank_chars(a, n);
}

static void
tty_csi_P_handler(u32 *params,
                  int pc,
                  u8 c,
                  u8 *color,
                  struct term_action *a,
                  struct twfilter_ctx *ctx)
{
    const u16 n = (u16)MAX(1u, params[0]);
    term_make_action_simple_del_chars(a, n);
}

static void
tty_csi_a_handler(u32 *params,
                  int pc,
                  u8 c,
                  u8 *color,
                  struct term_action *a,
                  struct twfilter_ctx *ctx)
{
    const int n = MAX(1, (int)params[0]);
    term_make_action_move_cursor_rel(a, 0, n);
}

static void
tty_csi_e_handler(u32 *params,
                  int pc,
                  u8 c,
                  u8 *color,
                  struct term_action *a,
                  struct twfilter_ctx *ctx)
{
    const int n = MAX(1, (int)params[0]);
    term_make_action_move_cursor_rel(a, n, 0);
}

static void
tty_csi_X_handler(u32 *params,
                  int pc,
                  u8 c,
                  u8 *color,
                  struct term_action *a,
                  struct twfilter_ctx *ctx)
{
    const u16 n = (u16)MAX(1u, params[0]);
    term_make_action_simple_erase_chars(a, n);
}

static void
tty_csi_g_handler(u32 *params,
                  int pc,
                  u8 c,
                  u8 *color,
                  struct term_action *a,
                  struct twfilter_ctx *ctx)
{
    /* 0: the tab stop at the cursor's column, 3: all of them */
    if (params[0] == 0 || params[0] == 3)
        term_make_action_set_tab_stops(a, params[0] == 3, false);
}


typedef void (*csi_seq_handler)(u32 *params,
                                int pc,
                                u8 c,
                                u8 *color,
                                struct term_action *a,
                                struct twfilter_ctx *ctx);

static csi_seq_handler csi_handlers[256] =
{
    ['@'] = tty_csi_ICH_handler,       /* ICH: Insert # blank chars */
    ['A'] = tty_csi_ABCD_handler,      /* CUU: Move the cursor up */
    ['B'] = tty_csi_ABCD_handler,      /* CUD: Move the cursor down */
    ['C'] = tty_csi_ABCD_handler,      /* CUF: Move the cursor right */
    ['D'] = tty_csi_ABCD_handler,      /* CUB: Move the cursor left */
    ['E'] = tty_csi_EF_handler,        /* CNL: Move N lines down; set col=0 */
    ['F'] = tty_csi_EF_handler,        /* CPL: Move N lines up; set col=0 */
    ['G'] = tty_csi_G_handler,         /* CHA: Move to col N [abs, 1-based] */
    ['H'] = tty_csi_fH_handler,        /* CUP: Move to (N, M) [abs, 1-based] */
    ['J'] = tty_csi_J_handler,         /* ED: Erase in display */
    ['K'] = tty_csi_K_handler,         /* EL: Erase in line */
    ['L'] = tty_csi_L_handler,         /* IL: Insert # blank lines */
    ['M'] = tty_csi_M_handler,         /* DL: Delete # lines */
    ['P'] = tty_csi_P_handler,         /* DCH: Del # chars in the curr line */
    ['S'] = tty_csi_S_handler,         /* SU: Non-buf scroll-up */
    ['T'] = tty_csi_T_handler,         /* SD: Non-buf scroll-down */
    ['X'] = tty_csi_X_handler,         /* ECH: Erase # chars in the curr line */
    ['a'] = tty_csi_a_handler,         /* HPR: move right # columns */
    ['c'] = tty_csi_c_handler,         /* DA: query term type */
    ['d'] = tty_csi_d_handler,         /* VPA: Move to row N (abs), same col */
    ['e'] = tty_csi_e_handler,         /* VPR: move down # rows */
    ['f'] = tty_csi_fH_handler,        /* HVP: Move to (N, M) [abs, 1-based] */
    ['g'] = tty_csi_g_handler,         /* TBC: Clear the tab stops */
    ['h'] = tty_csi_hl_handler,        /* SM: Set modes */
    ['l'] = tty_csi_hl_handler,        /* RM: Reset modes */
    ['m'] = tty_csi_m_handler,         /* SGR: Select Graphic Rendition */
    ['n'] = tty_csi_n_handler,         /* DSR: Device Status Report */
    ['q'] = NULL,                      /* DECLL: not implemented */
    ['r'] = tty_csi_r_handler,         /* DECSTBM: not implemented */
    ['s'] = tty_csi_s_handler,         /* SCP: Save Cursor Position */
    ['u'] = tty_csi_u_handler,         /* RCP: Restore Cursor Position */
    ['`'] = tty_csi_hpa_handler,       /* HPA: Move to col N (abs), same row */
};

/*
 * Reads the number at `*ref`, if any, and moves `*ref` to what comes after: a
 * separator or the end of the parameters.
 *
 * All the numbers in the sequences pass from here, and a program can write any
 * number. So, here is where a too big one becomes TERM_ACTION_ARG_MAX. After
 * this, each action has to care only about how many rows, or cells, there are.
 */
static u32 tty_read_csi_param(const char **ref)
{
    const char *p = *ref;
    u32 val = 0;

    for (; IN_RANGE_INC(*p, '0', '9'); p++)
        val = MIN(val * 10 + (u32)(*p - '0'), TERM_ACTION_ARG_MAX);

    *ref = p;
    return val;
}

static enum term_fret
tty_filter_end_csi_seq(u8 c,
                       u8 *color,
                       struct term_action *a,
                       struct twfilter_ctx *ctx)
{
    const char *p = ctx->param_bytes;
    u32 params[NPAR] = {0};
    bool csi_pvt_ext = false;
    int pc = 0;

    if (ctx->unknown || ctx->interm) {
        /* There are no sequences with intermediate bytes among ours */
        tty_reset_filter_ctx(ctx->t);
        return TERM_FILTER_WRITE_BLANK;
    }

    ctx->param_bytes[ctx->pbc] = 0;

    if (ctx->pbc) {

        if (*p == '?') {
            csi_pvt_ext = true;
            p++;
        }

        while (true) {

            const u32 val = tty_read_csi_param(&p);

            if (pc < NPAR)
                params[pc++] = val;

            if (!*p)
                break;

            if (*p == ':' && pc < NPAR)
                ctx->sub_params |= (u16)(1 << pc);

            p++; /* skip the separator */
        }
    }

    if (ctx->sub_params && (csi_pvt_ext || c != 'm')) {
        /* Only SGR has parameters that are made of more than one number */
        tty_reset_filter_ctx(ctx->t);
        return TERM_FILTER_WRITE_BLANK;
    }

    if (LIKELY(!csi_pvt_ext)) {

        if (LIKELY(csi_handlers[c] != NULL))
            csi_handlers[c](params, pc, c, color, a, ctx);

    } else {

        /* CSI ? <n> <c> */
        tty_csi_pvt_ext_handler(params, pc, c, color, a, ctx);
    }

    tty_reset_filter_ctx(ctx->t);
    return TERM_FILTER_WRITE_BLANK;
}

/*
 * A byte that is not a part of the sequence where it is. A control character
 * does what it does anywhere, and the sequence goes on: ECMA-48 does not say
 * that, but it's what the terminals do since the VT100. With any other byte,
 * the sequence is over, and that comes after it.
 */
static enum term_fret
tty_filter_other_byte(u8 *c,
                      u8 *color,
                      struct term_action *a,
                      struct twfilter_ctx *ctx)
{
    if (*c < ' ' || *c == 0x7f)
        return tty_handle_ctrl_char(c, color, a, ctx);

    tty_reset_filter_ctx(ctx->t);
    return tty_state_default(c, color, a, ctx);
}

static void tty_add_interm_byte(struct twfilter_ctx *ctx, u8 c)
{
    /* There can be any number of them, but we know no sequence with two */
    if (ctx->interm)
        ctx->unknown = true;

    ctx->interm = c;
}

/*
 * The last four of the parameter bytes, < = > ?, are not for numbers. One of
 * them as the first byte makes a private sequence, different from the one with
 * the same final byte: we know just some of the ones with ?. In any other
 * place, or with too many bytes, or after an intermediate one, there is no
 * sequence like that: it's the same as one that we don't know.
 */
static void tty_add_param_byte(struct twfilter_ctx *ctx, u8 c)
{
    const bool first = !ctx->pbc;
    const bool too_long = ctx->pbc == ARRAY_SIZE(ctx->param_bytes) - 1;

    if (too_long || ctx->interm || (c >= '<' && !(first && c == '?')))
        ctx->unknown = true;
    else
        ctx->param_bytes[ctx->pbc++] = (char)c;
}

/*
 * A CSI sequence, as in ECMA-48 (5.4): any number of parameter bytes, then any
 * number of intermediate bytes, and one final byte.
 */
static enum term_fret
tty_state_esc2_csi(u8 *c, u8 *color, struct term_action *a, void *ctx_arg)
{
    struct twfilter_ctx *ctx = ctx_arg;
    int rc;

    if ((rc = tty_pre_filter(ctx, c)) >= 0)
        return (enum term_fret)rc;

    if (0x30 <= *c && *c <= 0x3F) {
        /* This is a parameter byte */
        tty_add_param_byte(ctx, *c);
        return TERM_FILTER_WRITE_BLANK;
    }

    if (0x20 <= *c && *c <= 0x2F) {

        /* This is an "intermediate" byte */
        tty_add_interm_byte(ctx, *c);
        return TERM_FILTER_WRITE_BLANK;
    }

    if (0x40 <= *c && *c <= 0x7E) {
        /* Final CSI byte */
        return tty_filter_end_csi_seq(*c, color, a, ctx);
    }

    return tty_filter_other_byte(c, color, a, ctx);
}

/* ESC ( F and ESC ) F: use for G0, or for G1, the charset with the name F */
static void
tty_select_charset(struct console_data *cd, int c_set, u8 name)
{
    switch (name) {

        case 'B':
            cd->style.c_sets_tables[c_set] = tty_default_trans_table;
            break;

        case '0':
            cd->style.c_sets_tables[c_set] = tty_gfx_trans_table;
            break;

        case 'U':
        case 'K':
        default:
            /* do nothing */
            break;
    }
}

/*
 * The end of an escape sequence: `c` is its final byte. If the console does not
 * know it, or if it's about something that the console does not have, there is
 * nothing to do. For example: ESC = and ESC > are the modes of the keypad.
 */
static enum term_fret
tty_filter_end_esc_seq(u8 *c,
                       u8 *color,
                       struct term_action *a,
                       struct twfilter_ctx *ctx)
{
    struct tty *const t = ctx->t;
    const u8 interm = ctx->interm;
    const bool unknown = ctx->unknown;

    tty_reset_filter_ctx(t);

    if (unknown)
        return TERM_FILTER_WRITE_BLANK;

    if (interm) {

        if (interm == '(')
            tty_select_charset(ctx->cd, 0, *c);
        else if (interm == ')')
            tty_select_charset(ctx->cd, 1, *c);

        return TERM_FILTER_WRITE_BLANK;
    }

    switch (*c) {

        case '[':
            tty_set_state(ctx, &tty_state_esc2_csi);
            break;

        case ']': /* OSC: operating system command */
            tty_set_state(ctx, &tty_state_osc1);
            break;

        case 'P': /* DCS: device control string */
        case 'X': /* SOS: start of string */
        case '^': /* PM: privacy message */
        case '_': /* APC: application program command */
            tty_set_state(ctx, &tty_state_string);
            break;

        case '7': /* DECSC: save the cursor */
            tty_save_style(ctx);
            term_make_action_save_cursor(a);
            break;

        case '8': /* DECRC: restore the cursor */
            tty_restore_style(ctx, color, vterm_is_on_alt_screen(t->tstate));
            term_make_action_restore_cursor(a);
            break;

        case 'H': /* HTS: a tab stop at the cursor's column */
            term_make_action_set_tab_stops(a, false, true);
            break;

        case 'c':
            /*
             * RIS: the terminal is again as it was at the beginning. That's for
             * what the terminal has, and nothing else. The termios, the mode of
             * the keyboard and the input are of the tty: what a program writes
             * does not change what the others read, nor how.
             */
            term_make_action_reset(a);
            t->curr_color = DEFAULT_COLOR16;
            *color = t->curr_color; /* for the rest of this write */
            reset_console_data(t);
            break;

        case 'D': /* IND: index (cursor down, no CR) */
            /*
             * IND must bypass termios OPOST|ONLCR processing -- it is a
             * pure cursor-down with the column preserved. Going through
             * tty_def_state_lf would either inject an extra CR (with
             * OPOST|ONLCR) or write the literal byte 'D' (without).
             */
            *c = '\n';
            return TERM_FILTER_WRITE_C;

        case 'E': /* NEL: next line (as IND, and then CR) */
            term_make_action_direct_write(a, "\n\r", 2, *color);
            break;

        case 'M': /* reverse linefeed */
            return tty_def_state_ri(c, color, a, ctx);

        default:
            /* do nothing */
            break;
    }

    return TERM_FILTER_WRITE_BLANK;
}

/*
 * An escape sequence, as in ECMA-35 (13.2): after ESC, any number of
 * intermediate bytes from 0x20 to 0x2f and one final byte from 0x30 to 0x7e.
 */
static enum term_fret
tty_state_esc1(u8 *c, u8 *color, struct term_action *a, void *ctx_arg)
{
    struct twfilter_ctx *ctx = ctx_arg;
    int rc;

    if ((rc = tty_pre_filter(ctx, c)) >= 0)
        return (enum term_fret)rc;

    if (IN_RANGE_INC(*c, 0x20, 0x2f)) {
        tty_add_interm_byte(ctx, *c);
        return TERM_FILTER_WRITE_BLANK;
    }

    if (IN_RANGE_INC(*c, 0x30, 0x7e))
        return tty_filter_end_esc_seq(c, color, a, ctx);

    return tty_filter_other_byte(c, color, a, ctx);
}

/*
 * A control string (ECMA-48, 5.6). There is nothing in it for us, and nothing
 * of it is shown. It ends with ST, which is ESC \: as any other ESC, that one
 * begins a new sequence, and the one with \ does nothing. So, a program that
 * does not end its string cannot make the terminal silent for ever.
 */
static enum term_fret
tty_state_string(u8 *c, u8 *color, struct term_action *a, void *ctx_arg)
{
    struct twfilter_ctx *const ctx = ctx_arg;
    int rc;

    if ((rc = tty_pre_filter(ctx, c)) >= 0)
        return (enum term_fret)rc;

    return TERM_FILTER_WRITE_BLANK;
}

/* The string of an OSC. Programs end it with a BEL too */
static enum term_fret
tty_state_osc2(u8 *c, u8 *color, struct term_action *a, void *ctx_arg)
{
    struct twfilter_ctx *const ctx = ctx_arg;

    if (*c == '\a') {
        tty_reset_filter_ctx(ctx->t);
        return TERM_FILTER_WRITE_BLANK;
    }

    return tty_state_string(c, color, a, ctx);
}

/*
 * ESC ] P nrrggbb: the color number n gets another value. We don't do that.
 * They are seven hex digits: at any other byte, the sequence is over.
 */
static enum term_fret
tty_state_osc2_palette(u8 *c, u8 *color, struct term_action *a, void *ctx_arg)
{
    struct twfilter_ctx *const ctx = ctx_arg;
    int rc;

    if ((rc = tty_pre_filter(ctx, c)) >= 0)
        return (enum term_fret)rc;

    if (!isxdigit(*c))
        return tty_filter_other_byte(c, color, a, ctx);

    if (!--ctx->palette_bytes_left)
        tty_reset_filter_ctx(ctx->t);

    return TERM_FILTER_WRITE_BLANK;
}

/*
 * The first byte after ESC ]. The terminal type "linux" has two sequences that
 * are not control strings at all, as nothing ends them: they have a fixed
 * length. They are ESC ] P nrrggbb and ESC ] R, which resets the palette.
 */
static enum term_fret
tty_state_osc1(u8 *c, u8 *color, struct term_action *a, void *ctx_arg)
{
    struct twfilter_ctx *const ctx = ctx_arg;

    switch (*c) {

        case 'P':
            ctx->palette_bytes_left = 7;
            tty_set_state(ctx, &tty_state_osc2_palette);
            return TERM_FILTER_WRITE_BLANK;

        case 'R':
            tty_reset_filter_ctx(ctx->t);
            return TERM_FILTER_WRITE_BLANK;

        default:
            tty_set_state(ctx, &tty_state_osc2);
            return tty_state_osc2(c, color, a, ctx);
    }
}

static void tty_set_state(struct twfilter_ctx *ctx, term_filter new_state)
{
    struct tty *const t = ctx->t;
    t->tintf->set_filter(t->tstate, new_state, ctx);
}

/*
 * To be called first in each state but the default one. It handles the control
 * characters that end any sequence, and returns -1 for all the other ones.
 */
static int tty_pre_filter(struct twfilter_ctx *ctx, u8 *c)
{
    switch (*c) {

        case '\033':
            /* ESC in the middle of any sequence, just starts a new one */
            tty_reset_filter_ctx(ctx->t);
            tty_set_state(ctx, &tty_state_esc1);
            return TERM_FILTER_WRITE_BLANK;

        case '\030':
        case '\032':
            /* CAN and SUB cancel the sequence */
            tty_reset_filter_ctx(ctx->t);
            return TERM_FILTER_WRITE_BLANK;

        default:
            return -1;
    }
}
