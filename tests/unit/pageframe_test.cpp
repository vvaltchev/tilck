/* SPDX-License-Identifier: BSD-2-Clause */
/* style_check: disable switch_case_indent, no_packed_case_labels */

#include <signal.h>
#include <unistd.h>
#include <functional>

#include <gtest/gtest.h>
#include "kernel_init_funcs.h"

extern "C" {
    #include <tilck/common/basic_defs.h>
    #include <tilck/kernel/kmalloc.h>
    #include <tilck/kernel/kmalloc_debug.h>
    #include <tilck/kernel/paging.h>
    #include <tilck/kernel/pageframe.h>
    #include <tilck/kernel/system_mmap_int.h>
}

using namespace std;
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

static int kind_of(ulong paddr)
{
    return __pf_of(paddr)->kind;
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

TEST_F(pageframe_test, kind_at_boot)
{
    const int saved_count = mem_regions_count;
    const ulong zero_paddr = KERNEL_VA_TO_PA(&zero_page);
    const ulong begin = zero_paddr - 8 * PAGE_SIZE;

    /* A RAM disk of two pages, and the page after it that comes with it */
    append_mem_region((struct mem_region) {
        .addr = begin + 2 * PAGE_SIZE,
        .len = 2 * PAGE_SIZE,
        .type = MULTIBOOT_MEMORY_RESERVED,
        .extra = MEM_REG_EXTRA_RAMDISK,
    });

    append_mem_region((struct mem_region) {
        .addr = begin + 4 * PAGE_SIZE,
        .len = PAGE_SIZE,
        .type = MULTIBOOT_MEMORY_AVAILABLE,
        .extra = MEM_REG_EXTRA_RAMDISK,
    });

    const bool success = init_pageframes(begin, 16 * PAGE_SIZE);
    mem_regions_count = saved_count;
    ASSERT_TRUE(success);

    for (ulong i = 0; i < 16; i++) {

        const int expected =
            i >= 2 && i <= 4 ? PF_RAMDISK : (i == 8 ? PF_ZERO_PAGE : PF_HEAP);

        ASSERT_EQ(kind_of(begin + i * PAGE_SIZE), expected) << "page " << i;
    }
}

/* The tests below use a page of the heap */
class pageframe_kind_test : public Test {
public:

    void *page;
    ulong paddr;
    size_t used_mem;

    void SetUp() override {

        init_kmalloc_for_tests();

        /*
         * In the unit tests, the first heap is a buffer that is not part of the
         * memory in the array: skip its pages.
         */
        do {

            used_mem = debug_kmalloc_get_used_mem();
            page = kmalloc(PAGE_SIZE);
            ASSERT_TRUE(page != nullptr);
            paddr = LIN_VA_TO_PA(page);

        } while (!pf_has_ref_count(paddr));
    }
};

TEST_F(pageframe_kind_test, set_and_free)
{
    for (enum pf_kind kind : { PF_PTABLE, PF_USER }) {

        ASSERT_EQ(kind_of(paddr), PF_HEAP);
        pf_set_kind(paddr, kind);
        ASSERT_EQ(kind_of(paddr), kind);
        ASSERT_EQ(kind_of(paddr + PAGE_SIZE), PF_HEAP);

        /* The kind and the count do not touch each other */
        ASSERT_EQ(pf_ref_count_inc(paddr), 1u);
        ASSERT_EQ(kind_of(paddr), kind);
        ASSERT_EQ(pf_ref_count_dec(paddr), 0u);
        ASSERT_EQ(kind_of(paddr), kind);

        pf_free(paddr, kind);
        ASSERT_EQ(kind_of(paddr), PF_HEAP);
        ASSERT_EQ(debug_kmalloc_get_used_mem(), used_mem);

        /* The heap gives the same page again */
        ASSERT_EQ(kmalloc(PAGE_SIZE), page);
    }
}

TEST_F(pageframe_kind_test, frame_not_in_the_array)
{
    /* As the page tables made before init_pageframes(): no kind to set */
    pf_set_kind(pageframes_count << PAGE_SHIFT, PF_PTABLE);
    ASSERT_FALSE(pf_has_ref_count(pageframes_count << PAGE_SHIFT));
}

/*
 * Expect `func` to panic with a message that contains `msg`. The fake panic()
 * writes on the stdout, while gtest looks at the stderr of the process that
 * dies, and it calls abort(): exit instead, as a core dump is of no use here.
 */
static void expect_panic(const char *msg, const function<void()> &func)
{
    const auto func_in_child = [&]() {
        dup2(STDERR_FILENO, STDOUT_FILENO);
        signal(SIGABRT, [](int) { _exit(1); });
        func();
    };

    EXPECT_DEATH(func_in_child(), msg);
}

/* Giving back the frame of another owner stops the kernel (debug builds) */
TEST_F(pageframe_kind_test, wrong_owner)
{
    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    pf_set_kind(paddr, PF_RAMDISK);

    /* The last mapping of a page of the RAM disk goes away (D-91) */
    expect_panic("RAM disk, expected: user page", [&]() {
        pf_free(paddr, PF_USER);
    });

    /* It is given to kfree(), with its size or without */
    expect_panic("RAM disk, expected: heap", [&]() {
        kfree2(page, PAGE_SIZE);
    });

    expect_panic("RAM disk, expected: heap", [&]() {
        kfree(page);
    });

    /* It gets another owner: a frame has one at a time */
    expect_panic("RAM disk, expected: heap", [&]() {
        pf_set_kind(paddr, PF_USER);
    });
}

TEST_F(pageframe_kind_test, wrong_owner_inside_a_block)
{
    char *const block = (char *)kmalloc(4 * PAGE_SIZE);

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    ASSERT_TRUE(block != nullptr);
    pf_set_kind(LIN_VA_TO_PA(block + 3 * PAGE_SIZE), PF_PTABLE);

    expect_panic("page table, expected: heap", [&]() {
        kfree2(block, 4 * PAGE_SIZE);
    });
}
