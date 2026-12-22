/* SPDX-License-Identifier: BSD-2-Clause */

#include <vector>
#include <gtest/gtest.h>
#include "kernel_init_funcs.h"

extern "C" {
    #include <tilck/common/basic_defs.h>
    #include <tilck/common/page_size.h>
    #include <tilck/kernel/io_cursor.h>
    #include <tilck/kernel/test/pipe.h>

    /* Fault-injection knob of the arch_user_copy() fake (asm_fake_funcs.c). */
    void set_user_copy_fault(ulong lo, ulong hi, int fault_after);

    extern void *base_va;
}

using namespace std;

/*
 * "User" memory for the cursors: static data of the test binary, below the
 * test heap that BASE_VA points to (see ramfs_io_test.cpp).
 */
alignas(PAGE_SIZE) static char pbuf[2 * PAGE_SIZE];

/*
 * The pipe's copy loops, pipe_copy_to() and pipe_copy_from(): they move bytes
 * between the ring's contiguous runs and a cursor, and the ring moves only by
 * what the cursor accepted. pipe_copy_whole_from(), the copy of an atomic
 * write, moves all the cursor's bytes or none.
 */
class pipe_io : public ::testing::Test {

protected:

    struct pipe *p;

    void SetUp() override {

        init_kmalloc_for_tests();

        if ((ulong)pbuf + sizeof(pbuf) > (ulong)base_va)
            GTEST_SKIP() << "static data above BASE_VA on this host";

        p = create_pipe();
        ASSERT_TRUE(p != nullptr);
        set_user_copy_fault(0, 0, -1);
    }

    void TearDown() override {

        set_user_copy_fault(0, 0, -1);

        if (p)
            destroy_pipe(p);
    }

    size_t put(const char *data, size_t len) {
        struct io_cursor c;
        io_cursor_kernel(&c, (void *)data, len);
        return pipe_copy_from(p, &c);
    }

    size_t put_whole(const char *data, size_t len) {
        struct io_cursor c;
        io_cursor_kernel(&c, (void *)data, len);
        return pipe_copy_whole_from(p, &c);
    }

    vector<char> take(size_t len) {
        struct io_cursor c;
        vector<char> v(len);
        io_cursor_kernel(&c, v.data(), len);
        v.resize(pipe_copy_to(p, &c));
        return v;
    }
};

static void fill_pattern(char *buf, size_t len)
{
    for (size_t i = 0; i < len; i++)
        buf[i] = (char)('a' + i % 26);
}

TEST_F(pipe_io, wrap_around)
{
    vector<char> data(6000);
    vector<char> v;

    fill_pattern(data.data(), data.size());

    /* 4000 bytes in, 3000 out: the next 2000 wrap around the ring's end */
    ASSERT_EQ(put(data.data(), 4000), 4000u);
    ASSERT_EQ(take(3000).size(), 3000u);
    ASSERT_EQ(put(data.data() + 4000, 2000), 2000u);

    /* The ring is not full, so more room is left: only that much goes in */
    ASSERT_EQ(put(data.data(), 6000), (size_t)PIPE_BUF_SIZE - 3000);

    v = take(3000);
    ASSERT_EQ(v.size(), 3000u);
    EXPECT_EQ(memcmp(v.data(), data.data() + 3000, 3000), 0);
}

TEST_F(pipe_io, short_copy_to_the_caller)
{
    vector<char> data(3000);
    struct io_cursor c;
    vector<char> v;

    fill_pattern(data.data(), data.size());

    /* Make the ring's contents wrap around its end */
    ASSERT_EQ(put(data.data(), 2000), 2000u);
    ASSERT_EQ(take(2000).size(), 2000u);
    ASSERT_EQ(put(data.data(), 3000), 3000u);

    /* The caller's memory takes 100 bytes: its next page is "unmapped" */
    set_user_copy_fault((ulong)pbuf + PAGE_SIZE, (ulong)pbuf + 2*PAGE_SIZE, 0);
    io_cursor_user(&c, pbuf + PAGE_SIZE - 100, 3000);
    EXPECT_EQ(pipe_copy_to(p, &c), 100u);
    EXPECT_EQ(c.err, -EFAULT);
    EXPECT_EQ(memcmp(pbuf + PAGE_SIZE - 100, data.data(), 100), 0);

    /* The other 2900 bytes are still in the pipe, in order */
    v = take(3000);
    ASSERT_EQ(v.size(), 2900u);
    EXPECT_EQ(memcmp(v.data(), data.data() + 100, 2900), 0);
}

TEST_F(pipe_io, short_copy_from_the_caller)
{
    struct io_cursor c;
    vector<char> v;

    fill_pattern(pbuf, sizeof(pbuf));

    /* Only the 50 bytes before the "unmapped" page enter the pipe */
    set_user_copy_fault((ulong)pbuf + PAGE_SIZE, (ulong)pbuf + 2*PAGE_SIZE, 0);
    io_cursor_user(&c, pbuf + PAGE_SIZE - 50, 200);
    EXPECT_EQ(pipe_copy_from(p, &c), 50u);
    EXPECT_EQ(c.err, -EFAULT);

    v = take(PIPE_BUF_SIZE);
    ASSERT_EQ(v.size(), 50u);
    EXPECT_EQ(memcmp(v.data(), pbuf + PAGE_SIZE - 50, 50), 0);
}

TEST_F(pipe_io, segments_in_one_pass)
{
    char *const s0 = pbuf + 5000;
    char *const s1 = pbuf;
    char *const s2 = pbuf + 4000;
    const struct iovec segs[] = {
        { s0, 10 },
        { s1, 3000 },
        { nullptr, 0 },
        { s2, 200 },
    };
    struct io_cursor c;
    vector<char> v;

    memset(s0, 'x', 10);
    memset(s1, 'y', 3000);
    memset(s2, 'z', 200);

    /* One pass moves all the segments, back to back */
    ASSERT_EQ(io_cursor_user_segs(&c, segs, ARRAY_SIZE(segs)), 0);
    EXPECT_EQ(pipe_copy_from(p, &c), 3210u);

    v = take(PIPE_BUF_SIZE);
    ASSERT_EQ(v.size(), 3210u);
    EXPECT_EQ(v[9], 'x');
    EXPECT_EQ(v[10], 'y');
    EXPECT_EQ(v[3009], 'y');
    EXPECT_EQ(v[3010], 'z');
    EXPECT_EQ(v[3209], 'z');
}

TEST_F(pipe_io, whole_copy_across_the_end)
{
    vector<char> data(6000);
    vector<char> v;

    fill_pattern(data.data(), data.size());

    /* 1000 bytes in the ring, before its end: the room wraps around it */
    ASSERT_EQ(put(data.data(), 4000), 4000u);
    ASSERT_EQ(take(3000).size(), 3000u);

    /* 2000 bytes: the 96 up to the end of the ring, then 1904 at its start */
    ASSERT_EQ(put_whole(data.data() + 4000, 2000), 2000u);

    v = take(PIPE_BUF_SIZE);
    ASSERT_EQ(v.size(), 3000u);
    EXPECT_EQ(memcmp(v.data(), data.data() + 3000, 3000), 0);

    /* All the room at once: a whole ring's worth */
    ASSERT_EQ(put_whole(data.data(), PIPE_BUF_SIZE), (size_t)PIPE_BUF_SIZE);
    v = take(PIPE_BUF_SIZE);
    ASSERT_EQ(v.size(), (size_t)PIPE_BUF_SIZE);
    EXPECT_EQ(memcmp(v.data(), data.data(), PIPE_BUF_SIZE), 0);
}

TEST_F(pipe_io, whole_copy_stops_short_in_the_first_run)
{
    vector<char> data(100, 'k');
    struct io_cursor c;
    vector<char> v;

    fill_pattern(pbuf, sizeof(pbuf));
    ASSERT_EQ(put(data.data(), 100), 100u);

    /* 50 bytes of the caller's memory, then an "unmapped" page */
    set_user_copy_fault((ulong)pbuf + PAGE_SIZE, (ulong)pbuf + 2*PAGE_SIZE, 0);
    io_cursor_user(&c, pbuf + PAGE_SIZE - 50, 200);
    EXPECT_EQ(pipe_copy_whole_from(p, &c), 0u);
    EXPECT_EQ(c.err, -EFAULT);

    /* Nothing entered the pipe: only the 100 bytes before the write */
    v = take(PIPE_BUF_SIZE);
    ASSERT_EQ(v.size(), 100u);
    EXPECT_EQ(memcmp(v.data(), data.data(), 100), 0);
}

TEST_F(pipe_io, whole_copy_stops_short_in_the_second_run)
{
    vector<char> data(4000, 'k');
    vector<char> next1(10, 'y');
    vector<char> next2(10, 'z');
    struct io_cursor c;
    vector<char> v;

    fill_pattern(pbuf, sizeof(pbuf));

    /* 1000 bytes in the ring, before its end: the room is 96, then 3000 */
    ASSERT_EQ(put(data.data(), 4000), 4000u);
    ASSERT_EQ(take(3000).size(), 3000u);

    /*
     * 500 bytes of the caller: the first 96 fill the first run, the next 104
     * go at the start of the ring, and then the caller's memory fails.
     */
    set_user_copy_fault((ulong)pbuf + PAGE_SIZE, (ulong)pbuf + 2*PAGE_SIZE, 0);
    io_cursor_user(&c, pbuf + PAGE_SIZE - 200, 500);
    EXPECT_EQ(pipe_copy_whole_from(p, &c), 0u);
    EXPECT_EQ(c.err, -EFAULT);

    /*
     * None of the 200 bytes copied entered the pipe, not even those of the
     * first run: the next writes land right after the 1000 bytes.
     */
    set_user_copy_fault(0, 0, -1);
    ASSERT_EQ(put(next1.data(), 10), 10u);
    ASSERT_EQ(put_whole(next2.data(), 10), 10u);

    v = take(PIPE_BUF_SIZE);
    ASSERT_EQ(v.size(), 1020u);
    EXPECT_EQ(memcmp(v.data(), data.data(), 1000), 0);
    EXPECT_EQ(memcmp(v.data() + 1000, next1.data(), 10), 0);
    EXPECT_EQ(memcmp(v.data() + 1010, next2.data(), 10), 0);
}
