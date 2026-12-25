/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * The I/O cursor: the caller's side of a read or a write. See io_cursor.h.
 *
 * A copy to or from user memory goes one page of the caller's memory at a
 * time. A fault stops the copy at the first access to a page, so when a piece
 * fails, the bytes moved are exactly those of the pieces before it, and the
 * cursor stays at the first byte of the failed piece.
 */

#include <tilck/common/basic_defs.h>
#include <tilck/common/string_util.h>

#include <tilck/kernel/io_cursor.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/process_mm.h>
#include <tilck/kernel/user.h>
#include <tilck/kernel/errno.h>

enum io_op {
    IO_OP_TO,                   /* from a kernel buffer to the caller */
    IO_OP_FROM,                 /* from the caller to a kernel buffer */
    IO_OP_ZERO,                 /* zeros to the caller */
};

static void
io_cursor_single(struct io_cursor *c, void *buf, size_t len, bool user)
{
    *c = (struct io_cursor) {
        .segs = &c->single,
        .seg_count = 1,
        .left = len,
        .user = user,
        .single = { .iov_base = buf, .iov_len = len },
    };
}

void io_cursor_user(struct io_cursor *c, void *buf, size_t len)
{
    io_cursor_single(c, buf, len, true);
}

void io_cursor_kernel(struct io_cursor *c, void *buf, size_t len)
{
    io_cursor_single(c, buf, len, false);
}

/*
 * A cursor over the segments of a vectored call. Fails with -EINVAL when their
 * total length does not fit in a ssize_t, the type of the call's result.
 */
int io_cursor_user_segs(struct io_cursor *c, const struct iovec *segs, u32 n)
{
    size_t total = 0;

    for (u32 i = 0; i < n; i++) {

        if (segs[i].iov_len > (size_t)SSIZE_MAX - total)
            return -EINVAL;

        total += segs[i].iov_len;
    }

    *c = (struct io_cursor) {
        .segs = segs,
        .seg_count = n,
        .left = total,
        .user = true,
    };

    return 0;
}

/* From now on, the cursor moves at most `max` bytes */
void io_cursor_limit(struct io_cursor *c, size_t max)
{
    c->left = MIN(c->left, max);
}

/*
 * The upfront walk of a user cursor's memory: makes ready every byte that the
 * cursor can still move (see user_prepare_range()). Called before the
 * transfer starts and before any lock is taken; `to_caller` is true when the
 * transfer writes the caller's memory, as a read does. Returns 0, -EFAULT or
 * -ENOMEM.
 */
int io_cursor_prepare(struct io_cursor *c, bool to_caller)
{
    u32 seg = c->seg;
    size_t done = c->seg_done;
    size_t left = c->left;
    int rc;

    ASSERT(c->user);

    for (; left > 0; seg++, done = 0) {

        const struct iovec *s;
        size_t len;

        ASSERT(seg < c->seg_count);
        s = &c->segs[seg];
        len = MIN(left, s->iov_len - done);

        if (!len)
            continue;

        rc = user_prepare_range(s->iov_base + done, len, to_caller);
        if (rc)
            return rc;

        left -= len;
    }

    return 0;
}

/*
 * The caller's memory at the cursor's position, as one piece of at most `max`
 * bytes: inside one segment and, for user memory, inside one page. Steps over
 * the segments already done and the empty ones. Requires c->left > 0.
 */
static size_t
io_cursor_piece(struct io_cursor *c, size_t max, char **mem)
{
    const struct iovec *s;
    size_t len;

    ASSERT(c->left > 0);

    while (c->seg_done == c->segs[c->seg].iov_len) {
        c->seg++;
        c->seg_done = 0;
        ASSERT(c->seg < c->seg_count);
    }

    s = &c->segs[c->seg];
    *mem = (char *)s->iov_base + c->seg_done;
    len = MIN3(max, c->left, s->iov_len - c->seg_done);

    if (c->user)
        len = MIN(len, PAGE_SIZE - ((ulong)*mem & OFFSET_IN_PAGE_MASK));

    return len;
}

/* Moves one piece: returns 0, or the errno of the failed user copy */
static int
io_move_piece(struct io_cursor *c,
              enum io_op op,
              char *mem,
              char *buf,
              size_t n)
{
    if (!c->user) {

        if (op == IO_OP_TO)
            memcpy(mem, buf, n);
        else if (op == IO_OP_FROM)
            memcpy(buf, mem, n);
        else
            bzero(mem, n);

        return 0;
    }

    if (op == IO_OP_TO)
        return copy_to_user(mem, buf, n);

    if (op == IO_OP_FROM)
        return copy_from_user(buf, mem, n);

    /* A piece of user memory never crosses a page: the zero page covers it */
    return copy_to_user(mem, zero_page, n);
}

static size_t
io_move(struct io_cursor *c, enum io_op op, char *buf, size_t n)
{
    size_t done = 0;
    char *mem;

    /* After a failed copy, the cursor moves nothing */
    if (c->err)
        return 0;

    n = MIN(n, c->left);

    while (done < n) {

        const size_t len = io_cursor_piece(c, n - done, &mem);
        const int rc = io_move_piece(c, op, mem, buf ? buf + done : NULL, len);

        if (rc) {
            c->err = rc;
            break;
        }

        c->seg_done += len;
        c->left -= len;
        done += len;
    }

    return done;
}

/* Inside a read: copies to the caller */
size_t io_copy_to(struct io_cursor *c, const void *src, size_t n)
{
    return io_move(c, IO_OP_TO, (void *)src, n);
}

/* Inside a write: copies from the caller */
size_t io_copy_from(struct io_cursor *c, void *dst, size_t n)
{
    return io_move(c, IO_OP_FROM, dst, n);
}

/* Inside a read of a region of a file with no data: zeros to the caller */
size_t io_write_zero(struct io_cursor *c, size_t n)
{
    return io_move(c, IO_OP_ZERO, NULL, n);
}
