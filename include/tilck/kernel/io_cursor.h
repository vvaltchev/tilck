/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>

#include <sys/uio.h>      // system header

/*
 * The caller's side of a read or a write: the memory the bytes go to or come
 * from, user or kernel, in one buffer or in several segments.
 *
 * Whoever moves the data (a file system, a device, a pipe) never receives a
 * pointer to that memory: it calls io_copy_to() inside a read and
 * io_copy_from() inside a write, and these do the copy that suits the kind of
 * memory and step through the segments. Each of them can move fewer bytes than
 * asked: then the data mover stops and returns what was moved so far, and
 * whoever started the transfer finds in `err` why the copy stopped.
 *
 * A cursor lives on the stack of whoever starts the transfer and nothing keeps
 * a pointer to it once the transfer returns: all I/O is synchronous. It must
 * not be copied, as `segs` may point to its own `single` member.
 */
struct io_cursor {

    const struct iovec *segs;   /* the caller's segments: never modified */
    u32 seg_count;
    u32 seg;                    /* index of the segment in use */
    size_t seg_done;            /* bytes already moved in that segment */
    size_t left;                /* bytes not moved yet, all segments */
    bool user;                  /* user memory, or kernel memory */
    int err;                    /* 0, or why the last copy stopped short */
    struct iovec single;        /* storage for the one-buffer calls */
};

/* Whoever starts the transfer */
void io_cursor_user(struct io_cursor *c, void *buf, size_t len);
int io_cursor_user_segs(struct io_cursor *c, const struct iovec *segs, u32 n);
void io_cursor_kernel(struct io_cursor *c, void *buf, size_t len);
void io_cursor_limit(struct io_cursor *c, size_t max);
int io_cursor_prepare(struct io_cursor *c, bool to_caller);

/* Whoever moves the data: each returns the bytes moved, maybe fewer than n */
size_t io_copy_to(struct io_cursor *c, const void *src, size_t n);
size_t io_copy_from(struct io_cursor *c, void *dst, size_t n);
size_t io_write_zero(struct io_cursor *c, size_t n);
