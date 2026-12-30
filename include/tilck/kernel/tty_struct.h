/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <tilck_gen_headers/mod_console.h>

#include <tilck/common/basic_defs.h>
#include <tilck/kernel/ringbuf.h>
#include <tilck/kernel/term.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/sync.h>

#include <termios.h>      // system header
#include <linux/kd.h>     // system header

struct tty;

void tty_reset_filter_ctx(struct tty *t);
void tty_inbuf_reset(struct tty *t);

/*
 * A place of the input: a byte, and if something ends there. If the byte is 0,
 * that's an end of file, which is not data. Otherwise it's a line, and the byte
 * is a part of it.
 */
struct tty_input_elem {
    u8 c;
    bool mark;
};

struct tty {

    term *tstate;
    const struct term_interface *tintf;
    struct term_params tparams;
    void *console_data;
    void *devfile;
    char dev_filename[16];

    int minor;
    int fg_pgid;

    /*
     * It guards the input, the settings (the termios and the mode of the
     * keyboard) and the foreground group. The functions that change them call
     * each other, so it's often acquired by who holds it already.
     *
     * NOTE: tty_read_int(), TIOCGPGRP and tty_on_process_exit() do not acquire
     * it: they have just the preemption disabled.
     */
    struct preempt_lock tty_lock;

    struct ringbuf input_ringbuf;
    struct tty_input_elem *input_buf;    /* the buffer of input_ringbuf */
    struct kcond input_cond;     /* signal when we can read from input_rb */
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
