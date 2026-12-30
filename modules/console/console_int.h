/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>
#include <tilck/kernel/term.h>
#include "video_term_int.h"

#include <termios.h>              // system header

#define NPAR 16                   /* CSI parameters: the others are ignored */
#define TTY_ATTR_BOLD             (1 << 0)
#define TTY_ATTR_REVERSE          (1 << 1)

struct console_data;

struct twfilter_ctx {

    struct tty *t;
    struct console_data *cd;

    char param_bytes[64];    /* zero-terminated */
    char tmpbuf[16];
    char reply[16];          /* zero-terminated: see tty_send_kept_reply() */

    u16 sub_params;          /* bit N: the param N is a part of the previous */
    u8 pbc;                  /* param bytes count */
    u8 interm;               /* the intermediate byte, if any */
    bool unknown;            /* the console does not know this sequence */
    u8 palette_bytes_left;   /* of ESC ] P nrrggbb */
};

STATIC_ASSERT(NPAR <= 8 * sizeof(((struct twfilter_ctx *)0)->sub_params));

/* How the next characters look like. ESC 7 and ESC 8 save and restore it */
struct console_style {

    u32 attrs;

    u8 user_color;       /* color before attrs */
    u8 c_set;            /* 0 = G0, 1 = G1     */
    const s16 *c_sets_tables[2];
};

struct console_data {

    struct console_style style;
    struct console_style saved_styles[2];  /* main screen, alternate screen */
    struct twfilter_ctx filter_ctx;
};

static int tty_pre_filter(struct twfilter_ctx *ctx, u8 *c);
static void tty_set_state(struct twfilter_ctx *ctx, term_filter new_state);
static enum term_fret tty_state_default(u8*, u8*, struct term_action*, void*);
static enum term_fret tty_state_esc1(u8*, u8*, struct term_action*, void*);
static enum term_fret tty_state_esc2_csi(u8*, u8*, struct term_action*, void*);
static enum term_fret tty_state_osc1(u8*, u8*, struct term_action*, void*);
static enum term_fret tty_state_string(u8*, u8*, struct term_action*, void*);


extern const u8 fg_csi_to_vga[256];
extern const s16 tty_default_trans_table[256];
extern const s16 tty_gfx_trans_table[256];
