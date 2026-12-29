/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>

struct ringbuf {

    u32 read_pos;
    u32 write_pos;
    u32 elems;
    u32 max_elems;
    u32 elem_size;
    u8 *buf;
};

inline bool ringbuf_is_empty(struct ringbuf *rb)
{
    return rb->elems == 0;
}

inline bool ringbuf_is_full(struct ringbuf *rb)
{
    return rb->elems == rb->max_elems;
}

inline size_t ringbuf_get_elems(struct ringbuf *rb)
{
    return rb->elems;
}

inline void ringbuf_reset(struct ringbuf *rb)
{
    rb->read_pos = rb->write_pos = rb->elems = 0;
}

void ringbuf_init(struct ringbuf *rb, size_t elems, size_t elem_size, void *b);
void ringbuf_destory(struct ringbuf *rb);
bool ringbuf_write_elem(struct ringbuf *rb, void *elem_ptr);
bool ringbuf_read_elem(struct ringbuf *rb, void *elem_ptr /* out */);
bool ringbuf_unwrite_elem(struct ringbuf *rb, void *elem_ptr /* out */);
size_t ringbuf_write_bytes(struct ringbuf *rb, u8 *buf, size_t len);
size_t ringbuf_read_bytes(struct ringbuf *rb, u8 *buf, size_t len);

/*
 * The bytes of a ring of bytes, in place: the next contiguous run of bytes to
 * read, or of free room to write, and the count of them actually read or
 * written, which moves the ring forward. A ring holds up to two runs of each
 * kind, as its contents may wrap around the end of its buffer: once the first
 * run is committed whole, the span functions return the second one.
 *
 * The room can also be filled before any of it is committed, so that bytes
 * enter the ring all together or not at all: ringbuf_write_span_at() gives the
 * run of room that starts `off` bytes past the first free byte, and a write
 * commit takes any count up to the whole room, across the end of the buffer.
 */
size_t ringbuf_read_span(struct ringbuf *rb, u8 **span);
void ringbuf_read_commit(struct ringbuf *rb, size_t n);
size_t ringbuf_write_span(struct ringbuf *rb, u8 **span);
size_t ringbuf_write_span_at(struct ringbuf *rb, size_t off, u8 **span);
void ringbuf_write_commit(struct ringbuf *rb, size_t n);


inline bool ringbuf_write_elem1(struct ringbuf *rb, u8 val)
{
    if (ringbuf_is_full(rb))
        return false;

    rb->buf[rb->write_pos] = val;
    rb->write_pos = (rb->write_pos + 1) % rb->max_elems;
    rb->elems++;
    return true;
}

/*
 * The element that is `n` places after the next one to read, where it is in the
 * ring: the caller can look at it without reading it, or change it.
 */
inline void *ringbuf_elem_at(struct ringbuf *rb, u32 n)
{
    ASSERT(n < rb->elems);
    return rb->buf + ((rb->read_pos + n) % rb->max_elems) * rb->elem_size;
}

inline bool ringbuf_read_elem1(struct ringbuf *rb, u8 *elem_ptr)
{
    if (ringbuf_is_empty(rb))
        return false;

    *elem_ptr = rb->buf[rb->read_pos];
    rb->read_pos = (rb->read_pos + 1) % rb->max_elems;
    rb->elems--;
    return true;
}
