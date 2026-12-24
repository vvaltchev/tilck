/* SPDX-License-Identifier: BSD-2-Clause */

#include <gtest/gtest.h>
#include "kernel_init_funcs.h"

extern "C" {
    #include <tilck/common/basic_defs.h>
    #include <tilck/kernel/paging.h>
    #include <tilck/kernel/pageframe.h>
}

using namespace testing;

/* As on riscv64, the memory does not begin at the physical address 0 */
#define TEST_MEM_BEGIN                 ((ulong)0x80200000)
#define TEST_MEM_PAGES                         ((ulong)16)
#define TEST_MEM_SIZE         (TEST_MEM_PAGES * PAGE_SIZE)
#define TEST_MEM_END      (TEST_MEM_BEGIN + TEST_MEM_SIZE)

static ulong test_page(ulong n)
{
    return TEST_MEM_BEGIN + n * PAGE_SIZE;
}

class pageframe_test : public Test {

    /* Each test makes the array that it needs, and leaves none behind */
    void forget_pageframes() {
        pageframes = nullptr;
        pageframes_first = 0;
        pageframes_count = 0;
    }

    void SetUp() override {
        init_kmalloc_for_tests();
        forget_pageframes();
    }

    void TearDown() override {
        forget_pageframes();
    }
};

TEST_F(pageframe_test, no_array)
{
    /* What maps a page before init_pageframes() finds no counts */
    ASSERT_FALSE(pf_has_ref_count(0));
    ASSERT_FALSE(pf_has_ref_count(TEST_MEM_BEGIN));
    ASSERT_EQ(pf_ref_count_inc(TEST_MEM_BEGIN), 0u);
    ASSERT_EQ(pf_ref_count_get(TEST_MEM_BEGIN), 0u);
}

TEST_F(pageframe_test, not_enough_memory)
{
    ASSERT_FALSE(init_pageframes(TEST_MEM_BEGIN, (size_t)1024 * 1024 * MB));
    ASSERT_FALSE(pf_has_ref_count(TEST_MEM_BEGIN));
}

TEST_F(pageframe_test, range)
{
    const ulong outside[] = {
        0,
        TEST_MEM_BEGIN - PAGE_SIZE,
        TEST_MEM_BEGIN - 1,
        TEST_MEM_END,
        TEST_MEM_END + PAGE_SIZE,
        TEST_MEM_BEGIN + (ulong)4096 * MB,
        (ulong)-PAGE_SIZE,
    };

    ASSERT_TRUE(init_pageframes(TEST_MEM_BEGIN, TEST_MEM_SIZE));

    for (ulong i = 0; i < TEST_MEM_PAGES; i++) {
        ASSERT_TRUE(pf_has_ref_count(test_page(i)));
        ASSERT_TRUE(pf_has_ref_count(test_page(i) + PAGE_SIZE - 1));
        ASSERT_EQ(pf_ref_count_get(test_page(i)), 0u);
    }

    for (ulong paddr : outside) {
        ASSERT_FALSE(pf_has_ref_count(paddr));
        ASSERT_EQ(pf_ref_count_inc(paddr), 0u);
        ASSERT_EQ(pf_ref_count_get(paddr), 0u);
        ASSERT_EQ(pf_ref_count_dec(paddr), 0u);
    }

    /* Nothing of the above has changed the count of a frame */
    for (ulong i = 0; i < TEST_MEM_PAGES; i++)
        ASSERT_EQ(pf_ref_count_get(test_page(i)), 0u);
}

TEST_F(pageframe_test, ref_count)
{
    const ulong last = TEST_MEM_PAGES - 1;

    ASSERT_TRUE(init_pageframes(TEST_MEM_BEGIN, TEST_MEM_SIZE));

    for (ulong n : { (ulong)0, (ulong)5, last }) {

        ASSERT_EQ(pf_ref_count_inc(test_page(n)), 1u);
        ASSERT_EQ(pf_ref_count_inc(test_page(n)), 2u);
        ASSERT_EQ(pf_ref_count_get(test_page(n)), 2u);

        /* The other frames have no references */
        for (ulong i = 0; i < TEST_MEM_PAGES; i++) {
            if (i != n) {
                ASSERT_EQ(pf_ref_count_get(test_page(i)), 0u);
            }
        }

        ASSERT_EQ(pf_ref_count_dec(test_page(n)), 1u);
        ASSERT_EQ(pf_ref_count_dec(test_page(n)), 0u);
        ASSERT_EQ(pf_ref_count_get(test_page(n)), 0u);
    }
}

TEST_F(pageframe_test, zero_page)
{
    const ulong paddr = KERNEL_VA_TO_PA(&zero_page);

    ASSERT_TRUE(init_pageframes(paddr - 2 * PAGE_SIZE, 4 * PAGE_SIZE));
    ASSERT_EQ(pf_ref_count_get(paddr - PAGE_SIZE), 0u);
    ASSERT_EQ(pf_ref_count_get(paddr), 1u);
    ASSERT_EQ(pf_ref_count_get(paddr + PAGE_SIZE), 0u);
}

TEST_F(pageframe_test, retain_and_release_mapped)
{
    const ulong va = 0x10000000;
    const size_t len = 4 * PAGE_SIZE;

    ASSERT_TRUE(init_pageframes(TEST_MEM_BEGIN, TEST_MEM_SIZE));

    /* The third page of the four is not mapped */
    ASSERT_EQ(map_page(nullptr, TO_PTR(va), test_page(3), 0), 0);
    ASSERT_EQ(map_page(nullptr, TO_PTR(va + PAGE_SIZE), test_page(7), 0), 0);
    ASSERT_EQ(map_page(nullptr, TO_PTR(va+3*PAGE_SIZE), test_page(1), 0), 0);

    retain_pageframes_mapped_at(nullptr, TO_PTR(va), len);

    for (ulong i = 0; i < TEST_MEM_PAGES; i++) {
        const u32 expected = i == 1 || i == 3 || i == 7;
        ASSERT_EQ(pf_ref_count_get(test_page(i)), expected);
    }

    release_pageframes_mapped_at(nullptr, TO_PTR(va), len);

    for (ulong i = 0; i < TEST_MEM_PAGES; i++)
        ASSERT_EQ(pf_ref_count_get(test_page(i)), 0u);
}
