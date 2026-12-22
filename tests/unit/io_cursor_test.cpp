/* SPDX-License-Identifier: BSD-2-Clause */

#include <gtest/gtest.h>
#include <gmock/gmock.h>
#include <cstring>
#include <cstdlib>
#include <vector>

#include "mocking.h"

extern "C" {
    #include <tilck/common/basic_defs.h>
    #include <tilck/common/page_size.h>
    #include <tilck/kernel/io_cursor.h>
    #include <tilck/kernel/errno.h>
    #include <tilck/kernel/sched.h>

    /* Fault-injection knob of the arch_user_copy() fake (asm_fake_funcs.c). */
    void set_user_copy_fault(ulong lo, ulong hi, int fault_after);

    extern void *base_va;
    extern struct task *__current;
}

using namespace std;
using namespace testing;

/*
 * As in user_copy_str.cpp: base_va is set above every real host address, so
 * that ordinary heap buffers act as user memory, and the arch_user_copy() fake
 * simulates the fault of an unmapped user page.
 */
class io_cursor_test : public ::testing::Test {
protected:

    void *saved_base_va;
    struct task *saved_current;
    struct task tsk;

    void SetUp() override {
        saved_base_va = base_va;
        saved_current = __current;

        base_va = (void *)(1ul << 60);    /* every real address is "user" */
        memset(&tsk, 0, sizeof(tsk));     /* user_access_fixup == NULL */
        __current = &tsk;
        set_user_copy_fault(0, 0, -1);    /* no fault by default */
    }

    void TearDown() override {
        set_user_copy_fault(0, 0, -1);
        __current = saved_current;
        base_va = saved_base_va;
    }
};

static void fill_pattern(char *buf, size_t len)
{
    for (size_t i = 0; i < len; i++)
        buf[i] = (char)('a' + i % 26);
}

TEST_F(io_cursor_test, kernel_single)
{
    char src[32], dst[16];
    struct io_cursor c;

    fill_pattern(src, sizeof(src));
    memset(dst, '.', sizeof(dst));
    io_cursor_kernel(&c, dst, sizeof(dst));

    EXPECT_FALSE(c.user);
    EXPECT_EQ(c.left, sizeof(dst));

    EXPECT_EQ(io_copy_to(&c, src, 10), 10u);
    EXPECT_EQ(c.left, 6u);

    /* Only 6 bytes of room are left: the copy is short, with no error */
    EXPECT_EQ(io_copy_to(&c, src + 10, 10), 6u);
    EXPECT_EQ(c.left, 0u);
    EXPECT_EQ(c.err, 0);
    EXPECT_EQ(memcmp(dst, src, sizeof(dst)), 0);

    /* A full cursor moves nothing */
    EXPECT_EQ(io_copy_to(&c, src, 1), 0u);
    EXPECT_EQ(c.err, 0);
}

TEST_F(io_cursor_test, user_single)
{
    char src[32], dst[32];
    struct io_cursor c;

    fill_pattern(src, sizeof(src));
    io_cursor_user(&c, dst, sizeof(dst));

    EXPECT_TRUE(c.user);
    EXPECT_EQ(io_copy_to(&c, src, sizeof(src)), sizeof(src));
    EXPECT_EQ(c.left, 0u);
    EXPECT_EQ(c.err, 0);
    EXPECT_EQ(memcmp(dst, src, sizeof(dst)), 0);
}

TEST_F(io_cursor_test, copy_from)
{
    char mem[20], out[20];
    struct io_cursor c;

    fill_pattern(mem, sizeof(mem));
    memset(out, 0, sizeof(out));
    io_cursor_user(&c, mem, sizeof(mem));

    EXPECT_EQ(io_copy_from(&c, out, 5), 5u);
    EXPECT_EQ(io_copy_from(&c, out + 5, 100), 15u);
    EXPECT_EQ(c.left, 0u);
    EXPECT_EQ(c.err, 0);
    EXPECT_EQ(memcmp(out, mem, sizeof(mem)), 0);
}

TEST_F(io_cursor_test, segment_stepping)
{
    char s0[5], s1[7], s2[4], src[16];
    const struct iovec segs[] = {
        { s0, sizeof(s0) },
        { s1, sizeof(s1) },
        { s2, sizeof(s2) },
    };
    struct io_cursor c;
    size_t moved = 0;

    fill_pattern(src, sizeof(src));
    ASSERT_EQ(io_cursor_user_segs(&c, segs, ARRAY_SIZE(segs)), 0);
    EXPECT_EQ(c.left, sizeof(src));

    /* Pieces of 3 bytes: every segment boundary falls inside a piece */
    while (c.left > 0)
        moved += io_copy_to(&c, src + moved, MIN(3, c.left));

    EXPECT_EQ(moved, sizeof(src));
    EXPECT_EQ(c.err, 0);
    EXPECT_EQ(memcmp(s0, src, 5), 0);
    EXPECT_EQ(memcmp(s1, src + 5, 7), 0);
    EXPECT_EQ(memcmp(s2, src + 12, 4), 0);
}

TEST_F(io_cursor_test, copy_ends_at_segment_boundary)
{
    char s0[8], s1[8], src[16];
    const struct iovec segs[] = { { s0, sizeof(s0) }, { s1, sizeof(s1) } };
    struct io_cursor c;

    fill_pattern(src, sizeof(src));
    memset(s1, '.', sizeof(s1));
    ASSERT_EQ(io_cursor_user_segs(&c, segs, ARRAY_SIZE(segs)), 0);

    /* Fills the first segment exactly, and does not touch the second */
    EXPECT_EQ(io_copy_to(&c, src, 8), 8u);
    EXPECT_EQ(c.left, 8u);
    EXPECT_EQ(memcmp(s0, src, 8), 0);

    for (size_t i = 0; i < sizeof(s1); i++)
        EXPECT_EQ(s1[i], '.');

    /* The next copy starts at the beginning of the second segment */
    EXPECT_EQ(io_copy_to(&c, src + 8, 8), 8u);
    EXPECT_EQ(c.left, 0u);
    EXPECT_EQ(memcmp(s1, src + 8, 8), 0);
}

TEST_F(io_cursor_test, zero_length_segments)
{
    char s1[4], s4[4], src[8];
    const struct iovec segs[] = {
        { nullptr, 0 },
        { s1, sizeof(s1) },
        { nullptr, 0 },
        { nullptr, 0 },
        { s4, sizeof(s4) },
        { nullptr, 0 },
    };
    struct io_cursor c;

    fill_pattern(src, sizeof(src));
    ASSERT_EQ(io_cursor_user_segs(&c, segs, ARRAY_SIZE(segs)), 0);
    EXPECT_EQ(c.left, 8u);

    EXPECT_EQ(io_copy_to(&c, src, sizeof(src)), sizeof(src));
    EXPECT_EQ(c.left, 0u);
    EXPECT_EQ(c.err, 0);
    EXPECT_EQ(memcmp(s1, src, 4), 0);
    EXPECT_EQ(memcmp(s4, src + 4, 4), 0);
}

TEST_F(io_cursor_test, only_empty_segments)
{
    const struct iovec segs[] = { { nullptr, 0 }, { nullptr, 0 } };
    struct io_cursor c;
    char buf[4] = {0};

    ASSERT_EQ(io_cursor_user_segs(&c, segs, ARRAY_SIZE(segs)), 0);
    EXPECT_EQ(c.left, 0u);
    EXPECT_EQ(io_copy_to(&c, buf, sizeof(buf)), 0u);
    EXPECT_EQ(io_copy_from(&c, buf, sizeof(buf)), 0u);
    EXPECT_EQ(io_write_zero(&c, sizeof(buf)), 0u);
    EXPECT_EQ(c.err, 0);
}

TEST_F(io_cursor_test, segments_too_long)
{
    const struct iovec segs[] = {
        { nullptr, (size_t)SSIZE_MAX },
        { nullptr, 1 },
    };
    const struct iovec max_segs[] = {
        { nullptr, (size_t)SSIZE_MAX - 1 },
        { nullptr, 1 },
    };
    struct io_cursor c;

    EXPECT_EQ(io_cursor_user_segs(&c, segs, ARRAY_SIZE(segs)), -EINVAL);
    ASSERT_EQ(io_cursor_user_segs(&c, max_segs, ARRAY_SIZE(max_segs)), 0);
    EXPECT_EQ(c.left, (size_t)SSIZE_MAX);
}

TEST_F(io_cursor_test, write_zero)
{
    const size_t len = 2 * PAGE_SIZE + 100;
    vector<char> kbuf(len, 'x');
    vector<char> s0(PAGE_SIZE + 50, 'x');
    vector<char> s1(PAGE_SIZE + 50, 'x');
    const struct iovec segs[] = {
        { s0.data(), s0.size() },
        { s1.data(), s1.size() },
    };
    struct io_cursor c;

    /* Kernel memory */
    io_cursor_kernel(&c, kbuf.data(), len);
    EXPECT_EQ(io_write_zero(&c, len - 10), len - 10);

    for (size_t i = 0; i < len; i++)
        ASSERT_EQ(kbuf[i], i < len - 10 ? 0 : 'x') << "at " << i;

    /* User memory, through the pages of two segments */
    ASSERT_EQ(io_cursor_user_segs(&c, segs, ARRAY_SIZE(segs)), 0);
    EXPECT_EQ(io_write_zero(&c, 2 * PAGE_SIZE + 60), 2 * PAGE_SIZE + 60);
    EXPECT_EQ(c.left, 40u);
    EXPECT_EQ(c.err, 0);

    for (size_t i = 0; i < s0.size(); i++)
        ASSERT_EQ(s0[i], 0) << "at " << i;

    for (size_t i = 0; i < s1.size(); i++)
        ASSERT_EQ(s1[i], i < PAGE_SIZE + 10 ? 0 : 'x') << "at " << i;
}

TEST_F(io_cursor_test, mixed_copies)
{
    char dst[12], src[12];
    struct io_cursor c;

    fill_pattern(src, sizeof(src));
    io_cursor_user(&c, dst, sizeof(dst));

    EXPECT_EQ(io_copy_to(&c, src, 4), 4u);
    EXPECT_EQ(io_write_zero(&c, 4), 4u);
    EXPECT_EQ(io_copy_to(&c, src + 8, 4), 4u);

    EXPECT_EQ(memcmp(dst, src, 4), 0);
    EXPECT_EQ(memcmp(dst + 4, "\0\0\0\0", 4), 0);
    EXPECT_EQ(memcmp(dst + 8, src + 8, 4), 0);
}

TEST_F(io_cursor_test, short_copy_on_fault)
{
    char *pg = (char *) aligned_alloc(PAGE_SIZE, 3 * PAGE_SIZE);
    vector<char> src(3 * PAGE_SIZE);
    struct io_cursor c;

    ASSERT_NE(pg, nullptr);
    fill_pattern(src.data(), src.size());
    memset(pg, '.', 3 * PAGE_SIZE);

    /* The buffer starts 100 bytes into page 0; page 1 is "unmapped" */
    set_user_copy_fault((ulong)(pg+PAGE_SIZE), (ulong)(pg+2*PAGE_SIZE), 0);
    io_cursor_user(&c, pg + 100, 2 * PAGE_SIZE);

    /* The bytes of page 0 are moved, and nothing after them */
    EXPECT_EQ(io_copy_to(&c, src.data(), 2 * PAGE_SIZE), PAGE_SIZE - 100);
    EXPECT_EQ(c.err, -EFAULT);
    EXPECT_EQ(c.left, PAGE_SIZE + 100);
    EXPECT_EQ(c.seg, 0u);
    EXPECT_EQ(c.seg_done, PAGE_SIZE - 100);
    EXPECT_EQ(memcmp(pg + 100, src.data(), PAGE_SIZE - 100), 0);
    EXPECT_EQ(pg[PAGE_SIZE + PAGE_SIZE / 2], '.');

    /* After a failed copy, the cursor moves nothing, even with no fault */
    set_user_copy_fault(0, 0, -1);
    EXPECT_EQ(io_copy_to(&c, src.data(), 10), 0u);
    EXPECT_EQ(io_write_zero(&c, 10), 0u);
    EXPECT_EQ(c.left, PAGE_SIZE + 100);
    EXPECT_EQ(c.err, -EFAULT);

    free(pg);
}

TEST_F(io_cursor_test, short_copy_from_on_fault)
{
    char *pg = (char *) aligned_alloc(PAGE_SIZE, 2 * PAGE_SIZE);
    vector<char> out(2 * PAGE_SIZE, 0);
    struct io_cursor c;

    ASSERT_NE(pg, nullptr);
    fill_pattern(pg, 2 * PAGE_SIZE);

    set_user_copy_fault((ulong)(pg+PAGE_SIZE), (ulong)(pg+2*PAGE_SIZE), 0);
    io_cursor_user(&c, pg, 2 * PAGE_SIZE);

    EXPECT_EQ(io_copy_from(&c, out.data(), 2 * PAGE_SIZE), PAGE_SIZE);
    EXPECT_EQ(c.err, -EFAULT);
    EXPECT_EQ(c.left, PAGE_SIZE);
    EXPECT_EQ(memcmp(out.data(), pg, PAGE_SIZE), 0);
    free(pg);
}

TEST_F(io_cursor_test, short_copy_in_second_segment)
{
    char *pg = (char *) aligned_alloc(PAGE_SIZE, 2 * PAGE_SIZE);
    char s0[16], src[48];
    const struct iovec segs[] = {
        { s0, sizeof(s0) },
        { pg, 16 },                     /* "unmapped" */
        { pg + PAGE_SIZE, 16 },
    };
    struct io_cursor c;

    ASSERT_NE(pg, nullptr);
    fill_pattern(src, sizeof(src));
    set_user_copy_fault((ulong)pg, (ulong)(pg + PAGE_SIZE), 0);
    ASSERT_EQ(io_cursor_user_segs(&c, segs, ARRAY_SIZE(segs)), 0);

    EXPECT_EQ(io_copy_to(&c, src, sizeof(src)), sizeof(s0));
    EXPECT_EQ(c.err, -EFAULT);
    EXPECT_EQ(c.left, 32u);
    EXPECT_EQ(c.seg, 1u);
    EXPECT_EQ(c.seg_done, 0u);
    EXPECT_EQ(memcmp(s0, src, sizeof(s0)), 0);
    free(pg);
}

TEST_F(io_cursor_test, short_copy_out_of_memory)
{
    char *pg = (char *) aligned_alloc(PAGE_SIZE, 2 * PAGE_SIZE);
    vector<char> src(2 * PAGE_SIZE, 'z');
    struct io_cursor c;

    ASSERT_NE(pg, nullptr);

    /*
     * A copy-on-write page that cannot be copied for lack of memory: the
     * fault handler leaves -ENOMEM as the reason of the fault.
     */
    tsk.fault_resume_reason = -ENOMEM;
    set_user_copy_fault((ulong)(pg+PAGE_SIZE), (ulong)(pg+2*PAGE_SIZE), 0);
    io_cursor_user(&c, pg, 2 * PAGE_SIZE);

    EXPECT_EQ(io_copy_to(&c, src.data(), 2 * PAGE_SIZE), PAGE_SIZE);
    EXPECT_EQ(c.err, -ENOMEM);
    free(pg);
}

TEST_F(io_cursor_test, kernel_memory_is_not_checked)
{
    char dst[16], src[16];
    struct io_cursor c;

    /* A fault armed on a kernel buffer is never hit: no user copy is made */
    fill_pattern(src, sizeof(src));
    set_user_copy_fault((ulong)dst, (ulong)dst + sizeof(dst), 0);
    io_cursor_kernel(&c, dst, sizeof(dst));

    EXPECT_EQ(io_copy_to(&c, src, sizeof(src)), sizeof(src));
    EXPECT_EQ(c.err, 0);
    EXPECT_EQ(memcmp(dst, src, sizeof(dst)), 0);
}

TEST_F(io_cursor_test, limit)
{
    char dst[32], src[32];
    struct io_cursor c;

    fill_pattern(src, sizeof(src));
    io_cursor_user(&c, dst, sizeof(dst));
    io_cursor_limit(&c, 10);
    EXPECT_EQ(c.left, 10u);

    EXPECT_EQ(io_copy_to(&c, src, sizeof(src)), 10u);
    EXPECT_EQ(c.left, 0u);
    EXPECT_EQ(c.err, 0);

    /* A limit never raises what is left */
    io_cursor_user(&c, dst, 4);
    io_cursor_limit(&c, 10);
    EXPECT_EQ(c.left, 4u);
}

TEST_F(io_cursor_test, segments_never_modified)
{
    char *pg = (char *) aligned_alloc(PAGE_SIZE, 2 * PAGE_SIZE);
    char s0[10], s2[10], src[64];
    struct iovec segs[] = {
        { s0, sizeof(s0) },
        { nullptr, 0 },
        { s2, sizeof(s2) },
        { pg + PAGE_SIZE - 8, 16 },     /* its second page is "unmapped" */
    };
    struct iovec saved[ARRAY_SIZE(segs)];
    struct io_cursor c;

    ASSERT_NE(pg, nullptr);
    fill_pattern(src, sizeof(src));
    memcpy(saved, segs, sizeof(segs));
    set_user_copy_fault((ulong)(pg+PAGE_SIZE), (ulong)(pg+2*PAGE_SIZE), 0);
    ASSERT_EQ(io_cursor_user_segs(&c, segs, ARRAY_SIZE(segs)), 0);

    EXPECT_EQ(io_copy_to(&c, src, 7), 7u);
    EXPECT_EQ(io_write_zero(&c, 5), 5u);
    EXPECT_EQ(io_copy_from(&c, src, 6), 6u);
    EXPECT_EQ(io_copy_to(&c, src, sizeof(src)), 10u);
    EXPECT_EQ(c.err, -EFAULT);

    EXPECT_EQ(memcmp(saved, segs, sizeof(segs)), 0);
    free(pg);
}

/*
 * The upfront walk, io_cursor_prepare(): what it asks user_prepare_range() to
 * make ready, a range for each segment, from the cursor's position on.
 */
class MockingWalk : public KernelSingleton {
public:

    MOCK_METHOD(int,
                user_prepare_range,
                (void *, size_t, bool),
                (override));
};

TEST_F(io_cursor_test, prepare_from_the_position)
{
    MockingWalk mock;
    char s0[10], s2[20], s3[30], src[4] = {0};
    const struct iovec segs[] = {
        { s0, sizeof(s0) },
        { nullptr, 0 },
        { s2, sizeof(s2) },
        { s3, sizeof(s3) },
    };
    struct io_cursor c;

    ASSERT_EQ(io_cursor_user_segs(&c, segs, ARRAY_SIZE(segs)), 0);
    EXPECT_EQ(io_copy_to(&c, src, sizeof(src)), sizeof(src));
    io_cursor_limit(&c, 6 + 20 + 5);

    /* The rest of s0, all of s2, and of s3 only what the limit leaves */
    {
        InSequence seq;
        EXPECT_CALL(mock, user_prepare_range(s0 + 4, 6, true))
            .WillOnce(Return(0));
        EXPECT_CALL(mock, user_prepare_range(s2, 20, true))
            .WillOnce(Return(0));
        EXPECT_CALL(mock, user_prepare_range(s3, 5, true))
            .WillOnce(Return(0));
    }

    EXPECT_EQ(io_cursor_prepare(&c, true), 0);

    /* The walk does not move the cursor */
    EXPECT_EQ(c.seg, 0u);
    EXPECT_EQ(c.seg_done, 4u);
    EXPECT_EQ(c.left, 31u);
}

TEST_F(io_cursor_test, prepare_stops_at_the_first_failure)
{
    MockingWalk mock;
    char s0[10], s1[10], s2[10];
    const struct iovec segs[] = {
        { s0, sizeof(s0) },
        { s1, sizeof(s1) },
        { s2, sizeof(s2) },
    };
    struct io_cursor c;

    ASSERT_EQ(io_cursor_user_segs(&c, segs, ARRAY_SIZE(segs)), 0);

    {
        InSequence seq;
        EXPECT_CALL(mock, user_prepare_range(s0, 10, false))
            .WillOnce(Return(0));
        EXPECT_CALL(mock, user_prepare_range(s1, 10, false))
            .WillOnce(Return(-EFAULT));
    }

    EXPECT_EQ(io_cursor_prepare(&c, false), -EFAULT);
}

TEST_F(io_cursor_test, prepare_nothing_left)
{
    MockingWalk mock;
    char buf[8];
    const struct iovec segs[] = { { nullptr, 0 }, { nullptr, 0 } };
    struct io_cursor c;

    EXPECT_CALL(mock, user_prepare_range).Times(0);

    io_cursor_user(&c, buf, 0);
    EXPECT_EQ(io_cursor_prepare(&c, true), 0);

    ASSERT_EQ(io_cursor_user_segs(&c, segs, ARRAY_SIZE(segs)), 0);
    EXPECT_EQ(io_cursor_prepare(&c, false), 0);

    io_cursor_user(&c, buf, sizeof(buf));
    EXPECT_EQ(io_copy_to(&c, "12345678", sizeof(buf)), sizeof(buf));
    EXPECT_EQ(io_cursor_prepare(&c, true), 0);
}
