/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>
#include <tilck/kernel/tty.h>
#include <tilck/kernel/tty_struct.h>

struct devfs_handle;
struct io_cursor;

STATIC struct tty *
allocate_and_init_tty(u16 minor, u16 serial_port_fwd, int rows_buf);

ssize_t
tty_read_int(struct tty *t, struct devfs_handle *h, struct io_cursor *c);

ssize_t
tty_write_int(struct tty *t, struct devfs_handle *h, struct io_cursor *c);

bool tty_read_ready_int(struct tty *t);

STATIC void
tty_on_termios_change(struct tty *t);

extern term *__curr_term;
extern const struct term_interface *__curr_term_intf;
extern const struct term_interface *video_term_intf;
extern const struct term_interface *serial_term_intf;
