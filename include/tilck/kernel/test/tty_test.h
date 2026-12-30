/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>
#include <tilck/kernel/tty.h>
#include <tilck/kernel/tty_struct.h>

struct devfs_handle;
struct io_cursor;

STATIC struct tty *
allocate_and_init_tty(u16 minor, u16 serial_port_fwd, int rows_buf);

STATIC int
internal_init_tty(u16 major, u16 minor, u16 serial_port_fwd);

STATIC void
tty_full_destroy(struct tty *t);

ssize_t
tty_read_int(struct tty *t, struct devfs_handle *h, struct io_cursor *c);

ssize_t
tty_write_int(struct tty *t, struct devfs_handle *h, struct io_cursor *c);

int
tty_ioctl_int(struct tty *t, struct devfs_handle *h, ulong request, void *argp);

int
tty_wait_for_foreground(struct tty *t, int sig);

bool tty_read_ready_int(struct tty *t);

STATIC void
tty_set_termios(struct tty *t, const struct termios *new_term);

#ifdef UNIT_TEST_ENVIRONMENT
    /* A static of tty.c, set by init_tty(), that the unit tests don't call */
    extern struct term_params first_term_i;
#endif

extern struct tty *ttys[128];
extern term *__curr_term;
extern const struct term_interface *__curr_term_intf;
extern const struct term_interface *video_term_intf;
extern const struct term_interface *serial_term_intf;
