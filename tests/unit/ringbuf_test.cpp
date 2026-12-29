#include <iostream>
#include <cstdio>
#include <random>
#include <vector>
#include <gtest/gtest.h>

using namespace std;
using namespace testing;

extern "C" {
    #include <tilck/kernel/ringbuf.h>
}

TEST(ringbuf, basicTest)
{
    int buffer[3] = {0};
    int values[] = {1,2,3,4};
    int val;
    struct ringbuf rb;
    bool success;

    ringbuf_init(&rb, ARRAY_SIZE(buffer), sizeof(buffer[0]), buffer);
    ASSERT_TRUE(ringbuf_is_empty(&rb));

    for (int i = 0; i < 3; i++) {
        success = ringbuf_write_elem(&rb, &values[i]);
        ASSERT_TRUE(success);
    }

    success = ringbuf_write_elem(&rb, &values[3]);
    ASSERT_FALSE(success);
    ASSERT_TRUE(ringbuf_is_full(&rb));

    for (int i = 0; i < 3; i++) {
        success = ringbuf_read_elem(&rb, &val);
        ASSERT_TRUE(success);
        ASSERT_EQ(val, values[i]);
    }

    success = ringbuf_read_elem(&rb, &val);
    ASSERT_FALSE(success);
    ASSERT_TRUE(ringbuf_is_empty(&rb));

    ringbuf_destory(&rb);
}

TEST(ringbuf, basicTest_1)
{
    u8 buffer[3] = {0};
    u8 values[] = {1,2,3,4};
    u8 val;
    struct ringbuf rb;
    bool success;

    ringbuf_init(&rb, ARRAY_SIZE(buffer), sizeof(buffer[0]), buffer);
    ASSERT_TRUE(ringbuf_is_empty(&rb));

    for (int i = 0; i < 3; i++) {
        success = ringbuf_write_elem1(&rb, values[i]);
        ASSERT_TRUE(success);
    }

    success = ringbuf_write_elem1(&rb, values[3]);
    ASSERT_FALSE(success);
    ASSERT_TRUE(ringbuf_is_full(&rb));

    for (int i = 0; i < 3; i++) {
        success = ringbuf_read_elem1(&rb, &val);
        ASSERT_TRUE(success);
        ASSERT_EQ(val, values[i]);
    }

    success = ringbuf_read_elem1(&rb, &val);
    ASSERT_FALSE(success);
    ASSERT_TRUE(ringbuf_is_empty(&rb));

    ringbuf_destory(&rb);
}

TEST(ringbuf, rotation)
{
    int buffer[3] = {0};
    int values[] = {1,2,3,4,5,6,7,8,9};
    int val;
    struct ringbuf rb;
    bool success;

    ringbuf_init(&rb, ARRAY_SIZE(buffer), sizeof(buffer[0]), buffer);
    ASSERT_TRUE(ringbuf_is_empty(&rb));

    /* Fill the buffer */
    for (int i = 0; i < 3; i++) {
        success = ringbuf_write_elem(&rb, &values[i]);
        ASSERT_TRUE(success);
    }

    /* Now read 2 elems */
    for (int i = 0; i < 2; i++) {
        success = ringbuf_read_elem(&rb, &val);
        ASSERT_TRUE(success);
        ASSERT_EQ(val, values[i]);
    }

    /* Now write 2 new elems */
    for (int i = 0; i < 2; i++) {
        success = ringbuf_write_elem(&rb, &values[3+i]);
        ASSERT_TRUE(success);
    }

    ASSERT_TRUE(ringbuf_is_full(&rb));

    /* Now read the whole buffer */
    for (int i = 0; i < 3; i++) {
        success = ringbuf_read_elem(&rb, &val);
        ASSERT_TRUE(success);
        ASSERT_EQ(val, values[2+i]);
    }

    ASSERT_TRUE(ringbuf_is_empty(&rb));
    ringbuf_destory(&rb);
}


TEST(ringbuf, rotation_1)
{
    u8 buffer[3] = {0};
    u8 values[] = {1,2,3,4,5,6,7,8,9};
    u8 val;
    struct ringbuf rb;
    bool success;

    ringbuf_init(&rb, ARRAY_SIZE(buffer), sizeof(buffer[0]), buffer);
    ASSERT_TRUE(ringbuf_is_empty(&rb));

    /* Fill the buffer */
    for (int i = 0; i < 3; i++) {
        success = ringbuf_write_elem1(&rb, values[i]);
        ASSERT_TRUE(success);
    }

    /* Now read 2 elems */
    for (int i = 0; i < 2; i++) {
        success = ringbuf_read_elem1(&rb, &val);
        ASSERT_TRUE(success);
        ASSERT_EQ(val, values[i]);
    }

    /* Now write 2 new elems */
    for (int i = 0; i < 2; i++) {
        success = ringbuf_write_elem1(&rb, values[3+i]);
        ASSERT_TRUE(success);
    }

    ASSERT_TRUE(ringbuf_is_full(&rb));

    /* Now read the whole buffer */
    for (int i = 0; i < 3; i++) {
        success = ringbuf_read_elem1(&rb, &val);
        ASSERT_TRUE(success);
        ASSERT_EQ(val, values[2+i]);
    }

    ASSERT_TRUE(ringbuf_is_empty(&rb));
    ringbuf_destory(&rb);
}

TEST(ringbuf, unwrite)
{
    int buffer[3] = {0};
    int values[] = {10, 20, 30};
    int val;
    struct ringbuf rb;
    bool success;

    ringbuf_init(&rb, ARRAY_SIZE(buffer), sizeof(buffer[0]), buffer);
    ASSERT_TRUE(ringbuf_is_empty(&rb));

    /* Fill the buffer */
    for (int i = 0; i < 3; i++) {
        success = ringbuf_write_elem(&rb, &values[i]);
        ASSERT_TRUE(success);
    }

    ASSERT_TRUE(ringbuf_is_full(&rb));

    for (int i = 2; i >= 0; i--) {
        success = ringbuf_unwrite_elem(&rb, &val);
        ASSERT_TRUE(success);
        ASSERT_EQ(val, values[i]) << "[FAIL for i: " << i << "]";
    }

    success = ringbuf_unwrite_elem(&rb, &val);
    ASSERT_FALSE(success);

    ASSERT_TRUE(ringbuf_is_empty(&rb));
    ringbuf_destory(&rb);
}

/* An element where it is in the ring, also when the ring wraps around */
TEST(ringbuf, elem_at)
{
    struct elem {
        u8 a;
        u8 b;
    };

    struct elem buffer[3];
    struct ringbuf rb;
    struct elem e;

    ringbuf_init(&rb, ARRAY_SIZE(buffer), sizeof(buffer[0]), buffer);

    for (u8 first = 0; first < 6; first++) {

        for (u8 i = 0; i < 3; i++) {
            e = { (u8)(first + i), i };
            ASSERT_TRUE(ringbuf_write_elem(&rb, &e));
        }

        for (u8 i = 0; i < 3; i++) {

            struct elem *const p = (struct elem *)ringbuf_elem_at(&rb, i);

            ASSERT_EQ(p->a, first + i);
            ASSERT_EQ(p->b, i);
            p->b = 10 + i;
        }

        for (u8 i = 0; i < 3; i++) {
            ASSERT_TRUE(ringbuf_read_elem(&rb, &e));
            ASSERT_EQ(e.a, first + i);
            ASSERT_EQ(e.b, 10 + i);
        }

        /* The next time, the first one is one place after */
        ASSERT_TRUE(ringbuf_write_elem(&rb, &e));
        ASSERT_TRUE(ringbuf_read_elem(&rb, &e));
    }
}

TEST(ringbuf, read_write_bytes)
{
    struct ringbuf rb;
    char buffer[9] = "--------";
    char rbuf[9] = {0};
    u32 rc;

    ringbuf_init(&rb, 8, 1, buffer);
    ASSERT_TRUE(ringbuf_is_empty(&rb));

    rc = ringbuf_read_bytes(&rb, (u8 *)rbuf, 8);
    ASSERT_EQ(rc, 0U);

    rc = ringbuf_write_bytes(&rb, (u8 *)"12345", 5);
    ASSERT_EQ(rc, 5U);

    ASSERT_STREQ(buffer, "12345---");

    rc = ringbuf_read_bytes(&rb, (u8 *)rbuf, 3);
    ASSERT_EQ(rc, 3U);
    rbuf[rc] = 0;

    ASSERT_STREQ(rbuf, "123");

    rc = ringbuf_write_bytes(&rb, (u8 *)"6789abcdef", 10);
    ASSERT_EQ(rc, 6U);

    rc = ringbuf_write_bytes(&rb, (u8 *)"XYZ", 3);
    ASSERT_EQ(rc, 0U);

    ASSERT_STREQ(buffer, "9ab45678");

    rc = ringbuf_read_bytes(&rb, (u8 *)rbuf, 4);
    ASSERT_EQ(rc, 4U);
    rbuf[rc] = 0;

    ASSERT_STREQ(rbuf, "4567");

    rc = ringbuf_write_bytes(&rb, (u8 *)"qwerty", 6);
    ASSERT_EQ(rc, 4U);

    ASSERT_STREQ(buffer, "9abqwer8");

    rc = ringbuf_read_bytes(&rb, (u8 *)rbuf, 8);
    ASSERT_EQ(rc, 8U);
    rbuf[rc] = 0;

    ASSERT_STREQ(rbuf, "89abqwer");

    ASSERT_TRUE(ringbuf_is_empty(&rb));
    ringbuf_destory(&rb);
}

TEST(ringbuf, spans)
{
    u8 buffer[8];
    struct ringbuf rb;
    size_t len;
    u8 *span;

    ringbuf_init(&rb, ARRAY_SIZE(buffer), 1, buffer);

    /* Empty: nothing to read, all the room in one run */
    EXPECT_EQ(ringbuf_read_span(&rb, &span), 0u);
    ASSERT_EQ(ringbuf_write_span(&rb, &span), 8u);
    ASSERT_EQ(span, buffer);

    memcpy(span, "abcdef", 6);
    ringbuf_write_commit(&rb, 6);
    EXPECT_EQ(ringbuf_get_elems(&rb), 6u);

    ASSERT_EQ(ringbuf_read_span(&rb, &span), 6u);
    EXPECT_EQ(memcmp(span, "abcdef", 6), 0);
    ringbuf_read_commit(&rb, 4);

    /* The room wraps around: first the 2 bytes up to the end */
    ASSERT_EQ(ringbuf_write_span(&rb, &span), 2u);
    ASSERT_EQ(span, buffer + 6);
    memcpy(span, "gh", 2);
    ringbuf_write_commit(&rb, 2);

    /* Then the 4 at the start, up to the bytes not read yet */
    ASSERT_EQ(ringbuf_write_span(&rb, &span), 4u);
    ASSERT_EQ(span, buffer);
    memcpy(span, "ijkl", 4);
    ringbuf_write_commit(&rb, 4);
    EXPECT_TRUE(ringbuf_is_full(&rb));
    EXPECT_EQ(ringbuf_write_span(&rb, &span), 0u);

    /* The bytes to read wrap around too: "efgh", then "ijkl" */
    ASSERT_EQ(ringbuf_read_span(&rb, &span), 4u);
    EXPECT_EQ(memcmp(span, "efgh", 4), 0);

    /* A commit of part of a run: the rest of the run comes next */
    ringbuf_read_commit(&rb, 3);
    ASSERT_EQ(ringbuf_read_span(&rb, &span), 1u);
    EXPECT_EQ(*span, 'h');

    /* A commit of nothing changes nothing */
    ringbuf_read_commit(&rb, 0);
    ASSERT_EQ(ringbuf_read_span(&rb, &span), 1u);
    ringbuf_read_commit(&rb, 1);

    len = ringbuf_read_span(&rb, &span);
    ASSERT_EQ(len, 4u);
    EXPECT_EQ(memcmp(span, "ijkl", 4), 0);

    /* The spans and the byte functions see the same ring */
    {
        char rbuf[8] = {0};
        EXPECT_EQ(ringbuf_read_bytes(&rb, (u8 *)rbuf, 8), 4u);
        EXPECT_STREQ(rbuf, "ijkl");
        EXPECT_TRUE(ringbuf_is_empty(&rb));
    }
}

TEST(ringbuf, room_filled_before_commit)
{
    u8 buffer[8];
    struct ringbuf rb;
    char rbuf[9] = {0};
    u8 *span;

    ringbuf_init(&rb, ARRAY_SIZE(buffer), 1, buffer);

    /* "ef" in the ring, at 4 and 5: the room is 6..7, then 0..3 */
    ringbuf_write_bytes(&rb, (u8 *)"abcdef", 6);
    ringbuf_read_bytes(&rb, (u8 *)rbuf, 4);

    /* Offset 0 is the first run, as ringbuf_write_span() gives it */
    ASSERT_EQ(ringbuf_write_span_at(&rb, 0, &span), 2u);
    EXPECT_EQ(span, buffer + 6);
    ASSERT_EQ(ringbuf_write_span_at(&rb, 1, &span), 1u);
    EXPECT_EQ(span, buffer + 7);

    /* Past the first run: the second one, from the start of the buffer */
    ASSERT_EQ(ringbuf_write_span_at(&rb, 2, &span), 4u);
    EXPECT_EQ(span, buffer);
    ASSERT_EQ(ringbuf_write_span_at(&rb, 5, &span), 1u);
    EXPECT_EQ(span, buffer + 3);

    /* At the end of the room, nothing is left */
    EXPECT_EQ(ringbuf_write_span_at(&rb, 6, &span), 0u);

    /* Both runs filled, nothing committed: the ring has not changed */
    ringbuf_write_span_at(&rb, 0, &span);
    memcpy(span, "gh", 2);
    ringbuf_write_span_at(&rb, 2, &span);
    memcpy(span, "ijkl", 4);

    EXPECT_EQ(ringbuf_get_elems(&rb), 2u);
    ASSERT_EQ(ringbuf_read_span(&rb, &span), 2u);
    EXPECT_EQ(memcmp(span, "ef", 2), 0);

    /* One commit takes both runs, across the end of the buffer */
    ringbuf_write_commit(&rb, 6);
    EXPECT_TRUE(ringbuf_is_full(&rb));
    EXPECT_EQ(ringbuf_write_span_at(&rb, 0, &span), 0u);

    EXPECT_EQ(ringbuf_read_bytes(&rb, (u8 *)rbuf, 8), 8u);
    EXPECT_STREQ(rbuf, "efghijkl");
    EXPECT_TRUE(ringbuf_is_empty(&rb));
}

TEST(ringbuf, write_commit_across_the_end)
{
    u8 buffer[8];
    struct ringbuf rb;
    char rbuf[9] = {0};
    u8 *span;

    ringbuf_init(&rb, ARRAY_SIZE(buffer), 1, buffer);

    /* Empty, with the positions at 6: the room is 6..7, then 0..5 */
    ringbuf_write_bytes(&rb, (u8 *)"xxxxxx", 6);
    ringbuf_read_bytes(&rb, (u8 *)rbuf, 6);

    ringbuf_write_span_at(&rb, 0, &span);
    memcpy(span, "ab", 2);
    ringbuf_write_span_at(&rb, 2, &span);
    memcpy(span, "c", 1);

    /* A commit of part of the room: the next write starts after it */
    ringbuf_write_commit(&rb, 3);
    EXPECT_EQ(ringbuf_get_elems(&rb), 3u);
    ASSERT_EQ(ringbuf_write_span(&rb, &span), 5u);
    EXPECT_EQ(span, buffer + 1);

    memset(rbuf, 0, sizeof(rbuf));
    EXPECT_EQ(ringbuf_read_bytes(&rb, (u8 *)rbuf, 8), 3u);
    EXPECT_STREQ(rbuf, "abc");
}
