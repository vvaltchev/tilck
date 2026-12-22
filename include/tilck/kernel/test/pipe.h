/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/kernel/pipe.h>

struct io_cursor;

STATIC size_t pipe_copy_to(struct pipe *p, struct io_cursor *c);
STATIC size_t pipe_copy_from(struct pipe *p, struct io_cursor *c);
STATIC size_t pipe_copy_whole_from(struct pipe *p, struct io_cursor *c);
