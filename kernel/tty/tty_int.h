/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <tilck/common/basic_defs.h>
#include <tilck/kernel/sync.h>
#include <tilck/kernel/term.h>
#include <tilck/kernel/kb.h>
#include <tilck/kernel/tty_struct.h>
#include <tilck/kernel/tty.h>
#include <tilck/kernel/fs/vfs_base.h>
#include <tilck/kernel/fs/devfs.h>

/* Only for the handles of the files of ttyaux.c */
struct tty_handle_extra {
    struct tty *tty;
};

STATIC_ASSERT(sizeof(struct tty_handle_extra) <= DEVFS_EXTRA_SIZE);

void tty_input_init(struct tty *t);

enum kb_handler_action
tty_keypress_handler(struct kb_dev *, struct key_event ke);

void tty_update_ctrl_handlers(struct tty *t);
void tty_update_default_state_tables(struct tty *t);
void tty_inbuf_recount_delims(struct tty *t);

ssize_t
tty_read_int(struct tty *t, struct devfs_handle *h, struct io_cursor *c);

ssize_t
tty_write_int(struct tty *t, struct devfs_handle *h, struct io_cursor *c);

int
tty_ioctl_int(struct tty *t, struct devfs_handle *h, ulong request, void *argp);

int
tty_wait_for_foreground(struct tty *t, int sig);

/* tty_session.c */
int tty_take(struct tty *t, bool steal);
void tty_on_open(struct tty *t, int fl);
void tty_give_up(void);

bool
tty_read_ready_int(struct tty *t);

void init_ttyaux(void);
void tty_create_devfile_or_panic(const char *filename,
                                 u16 major,
                                 u16 minor,
                                 void **devfile);

extern const struct termios default_termios;
extern struct tty *ttys[128]; /* tty0 is not a real tty */
extern int tty_worker_thread;
extern struct tty *__curr_tty;


/* Internal functions */
static void tty_keypress_echo(struct tty *t, char c);
static void tty_inbuf_write_elem(struct tty *t, u8 c, bool block);

