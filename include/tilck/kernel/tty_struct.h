/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <tilck_gen_headers/mod_console.h>

#include <tilck/common/basic_defs.h>
#include <tilck/kernel/ringbuf.h>
#include <tilck/kernel/term.h>
#include <tilck/kernel/sync.h>

#include <termios.h>      // system header
#include <linux/kd.h>     // system header

struct tty;

void tty_reset_filter_ctx(struct tty *t);
void tty_inbuf_reset(struct tty *t);

struct tty {

    term *tstate;
    const struct term_interface *tintf;
    struct term_params tparams;
    void *console_data;
    void *devfile;
    char dev_filename[16];

    int minor;
    int fg_pgid;

    struct ringbuf input_ringbuf;
    char *input_buf;             /* the buffer of input_ringbuf */
    struct kcond input_cond;     /* signal when we can read from input_rb */
    int end_line_delim_count;
    u32 line_len;                /* the last bytes there are the line that is
                                    being typed: how many they are */
    u16 *line_undo;              /* for each of them, what undoes its echo */

    /* The driver that can hold its bytes back, if any: see tty_wants_input() */
    void (*resume_source)(void *ctx);
    void *source_ctx;
    bool source_held;

    bool mediumraw_mode;
    u8 curr_color;
    u16 serial_port_fwd;
    u32 kd_gfx_mode;
    struct termios c_term;
};
