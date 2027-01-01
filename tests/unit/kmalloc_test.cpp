/* SPDX-License-Identifier: BSD-2-Clause */
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cassert>
#include <iostream>
#include <vector>
#include <unordered_map>
#include <random>
#include <memory>

#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include "expect_panic.h"
#include "fake_funcs_utils.h"
#include "kernel_init_funcs.h"
#include "mocking.h"

extern "C" {

    #include <tilck/common/atomics.h>
    #include <tilck/common/utils.h>

    #include <tilck/kernel/kmalloc.h>
    #include <tilck/kernel/kmalloc_debug.h>
    #include <tilck/kernel/paging.h>
    #include <tilck/kernel/self_tests.h>

    #include <kernel/kmalloc/kmalloc_heap_struct.h> // kmalloc private header
    #include <kernel/kmalloc/kmalloc_block_node.h>  // kmalloc private header

    extern volatile bool __in_panic;      /* as declared by in_panic() */
    extern atomic_int_t __in_irq_count;   /* as declared by in_irq() */
    extern struct kmalloc_heap *heaps[KMALLOC_HEAPS_COUNT];
    void selftest_kmalloc_perf_per_size(int size);
    void kmalloc_dump_heap_stats(void);
    void *node_to_ptr(struct kmalloc_heap *h, int node, size_t size);
}

using namespace std;
using namespace testing;


#define HALF(x) ((x) >> 1)
#define TWICE(x) ((x) << 1)

#define NODE_LEFT(n) (TWICE(n) + 1)
#define NODE_RIGHT(n) (TWICE(n) + 2)
#define NODE_PARENT(n) (HALF(n-1))
#define NODE_IS_LEFT(n) (((n) & 1) != 0)


u32 calculate_node_size(struct kmalloc_heap *h, int node)
{
    int i;
    int curr = node;

    for (i = 0; curr; i++) {
        curr = NODE_PARENT(curr);
    }

    return h->size >> i;
}

void save_heaps_metadata(unique_ptr<u8[]> *meta_before)
{
    for (int h = 0; h < KMALLOC_HEAPS_COUNT && heaps[h]; h++) {

        memcpy(meta_before[h].get(),
               heaps[h]->metadata_nodes,
               heaps[h]->metadata_size);
    }
}

void print_node_info(int h, int node)
{
    const u32 node_size = calculate_node_size(heaps[h], node);
    u8 *after = (u8*)heaps[h]->metadata_nodes;

    printf("[HEAP %i] Node #%i\n", h, node);
    printf("Node size: %u\n", node_size);
    printf("Node ptr:  %p\n", node_to_ptr(heaps[h], node, node_size));
    printf("Value:     %u\n", after[node]);
}

void check_heaps_metadata(unique_ptr<u8[]> *meta_before)
{
    for (int h = 0; h < KMALLOC_HEAPS_COUNT && heaps[h]; h++) {

        u8 *meta_ptr = meta_before[h].get();
        struct kmalloc_heap *heap = heaps[h];

        for (u32 i = 0; i < heap->metadata_size; i++) {

            if (meta_ptr[i] == ((u8*)heap->metadata_nodes)[i])
                continue;

            print_node_info(h, i);
            printf("Exp value: %i\n", meta_ptr[i]);
            FAIL();
        }
    }
}

void kmalloc_chaos_test_sub(default_random_engine &eng,
                            lognormal_distribution<> &dist)
{
    vector<pair<void *, size_t>> allocations;

    for (int i = 0; i < 1000; i++) {

        size_t s = round(dist(eng));

        if (s == 0)
            continue;

        void *r = kmalloc(s);

        if (r != NULL) {
            allocations.push_back(make_pair(r, s));
        }
    }

    for (const auto& e : allocations) {
        kfree2(e.first, e.second);
    }
}

class kmalloc_test : public Test {
public:

    void SetUp() override {
        init_kmalloc_for_tests();
    }

    void TearDown() override {
        /* do nothing, for the moment */
    }
};

#if KERNEL_SELFTESTS

TEST_F(kmalloc_test, perf_test)
{
    selftest_kmalloc_perf();
}

TEST_F(kmalloc_test, glibc_malloc_comparative_perf_test)
{
    mock_kmalloc = true;
    selftest_kmalloc_perf();
    mock_kmalloc = false;
}

#endif

TEST_F(kmalloc_test, chaos_test)
{
    random_device rdev;
    const auto seed = rdev();
    default_random_engine e(seed);
    cout << "[ INFO     ] random seed: " << seed << endl;

    lognormal_distribution<> dist(5.0, 3);

    unique_ptr<u8[]> meta_before[KMALLOC_HEAPS_COUNT];

    for (int h = 0; h < KMALLOC_HEAPS_COUNT && heaps[h]; h++) {
        u8 *buf = new u8[heaps[h]->metadata_size];
        memset(buf, 0, heaps[h]->metadata_size);
        meta_before[h].reset(buf);
    }

    for (int i = 0; i < 150; i++) {

        save_heaps_metadata(meta_before);

        ASSERT_NO_FATAL_FAILURE({
            kmalloc_chaos_test_sub(e, dist);
        }) << "i: " << i;

        ASSERT_NO_FATAL_FAILURE({
            check_heaps_metadata(meta_before);
        }) << "i: " << i;
    }
}

#define COLOR_RED           "\033[31m"
#define COLOR_YELLOW        "\033[93m"
#define COLOR_BRIGHT_GREEN  "\033[92m"
#define ATTR_BOLD           "\033[1m"
#define ATTR_FAINT          "\033[2m"
#define RESET_ATTRS         "\033[0m"

static void
dump_heap_node_head(struct block_node n, int w)
{
    printf("%s", ATTR_FAINT);
    printf("+");

    for (int i = 0; i < w-1; i++)
        printf("-");

    printf("%s", RESET_ATTRS);
}

static void
dump_heap_node_head_end()
{
    printf(ATTR_FAINT "+\n" RESET_ATTRS);
}

static void
dump_heap_node_tail(struct block_node n, int w)
{
    dump_heap_node_head(n, w);
}

static void
dump_heap_node_tail_end()
{
    dump_heap_node_head_end();
}

static void
dump_heap_node(struct block_node n, int w)
{
    int i;
    printf(ATTR_FAINT "|" RESET_ATTRS);

    for (i = 0; i < (w-1)/2-1; i++)
        printf(" ");

    printf("%s", COLOR_BRIGHT_GREEN);
    printf("%s", n.allocated ? "A" : "-");
    printf("%s", n.split ? "S" : "-");
    printf("%s", n.full ? "F" : "-");
    printf("%s", RESET_ATTRS);

    for (i += 4; i < w; i++)
        printf(" ");
}

static void
dump_heap_subtree(struct kmalloc_heap *h, int node, int levels)
{
    int width = (1 << (levels - 1)) * 4;
    int level_width = 1;
    int n = node;

    struct block_node *nodes = (struct block_node *)h->metadata_nodes;

    for (int i = 0; i < levels; i++) {

        for (int j = 0; j < level_width; j++)
            dump_heap_node_head(nodes[n + j], width);

        dump_heap_node_head_end();

        for (int j = 0; j < level_width; j++)
            dump_heap_node(nodes[n + j], width);

        printf(ATTR_FAINT "|\n" RESET_ATTRS);

        if (i == levels - 1) {
            for (int j = 0; j < level_width; j++)
                dump_heap_node_head(nodes[n + j], width);

            dump_heap_node_tail_end();
        }

        n = NODE_LEFT(n);
        level_width <<= 1;
        width >>= 1;
    }

    printf("\n");
}


static void
check_metadata_row(struct block_node *nodes, const char *row, int &cn)
{
    const char *p = row;
    assert(*p == '|');
    p++;

    for (; *p; p++) {

        if (*p == ' ')
            continue;

        assert(*p == '-' || *p == 'A' || *p == 'S' || *p == 'F');

        u8 val = 0;

        for (; *p != ' ' && *p != '|'; p++) {

            assert(*p);

            switch (*p) {
                case 'A':
                    val |= FL_NODE_ALLOCATED;
                    break;

                case 'S':
                    val |= FL_NODE_SPLIT;
                    break;

                case 'F':
                    val |= FL_NODE_FULL;
                    break;
            }
        }

        EXPECT_EQ(nodes[cn].raw, val) << "node #" << cn;
        cn++;

        while (*p == ' ')
            p++;

        assert(*p == '|');
    }

}

static void
check_metadata(struct block_node *nodes, vector<const char *> expected_vec)
{
    int cn = 0;

    for (const char *row: expected_vec) {

        if (*row == '+')
            continue;

        check_metadata_row(nodes, row, cn);
    }
}

TEST_F(kmalloc_test, split_block)
{
    void *ptr;
    size_t s;

    struct kmalloc_heap h;
    kmalloc_create_heap(&h,
                        MB,                           /* vaddr */
                        KMALLOC_MIN_HEAP_SIZE,        /* heap size */
                        KMALLOC_MIN_HEAP_SIZE / 16,   /* min block size */
                        0,    /* alloc block size: 0 because linear_mapping=1 */
                        true, /* linear mapping */
                        NULL, NULL, NULL);

    struct block_node *nodes = (struct block_node *)h.metadata_nodes;

    s = h.size / 2;
    ptr = per_heap_kmalloc(&h, &s, 0);
    ASSERT_TRUE(ptr != NULL);

    printf("\nAfter alloc of heap_size/2:\n");
    dump_heap_subtree(&h, 0, 5);

    check_metadata(nodes, {
        "+---------------------------------------------------------------+",
        "|                              -S-                              |",
        "+-------------------------------+-------------------------------+",
        "|              --F              |              ---              |",
        "+---------------+---------------+---------------+---------------+",
        "|      ---      |      ---      |      ---      |      ---      |",
        "+-------+-------+-------+-------+-------+-------+-------+-------+",
        "|  ---  |  ---  |  ---  |  ---  |  ---  |  ---  |  ---  |  ---  |",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+",
        "|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+"
    });


    EXPECT_TRUE(nodes[0].raw == FL_NODE_SPLIT);
    EXPECT_TRUE(nodes[1].raw == FL_NODE_FULL);


    internal_kmalloc_split_block(&h, ptr, s, h.min_block_size);

    printf("After split_block:\n");
    dump_heap_subtree(&h, 0, 5);

    check_metadata(nodes, {
        "+---------------------------------------------------------------+",
        "|                              -S-                              |",
        "+-------------------------------+-------------------------------+",
        "|              -SF              |              ---              |",
        "+---------------+---------------+---------------+---------------+",
        "|      -SF      |      -SF      |      ---      |      ---      |",
        "+-------+-------+-------+-------+-------+-------+-------+-------+",
        "|  -SF  |  -SF  |  -SF  |  -SF  |  ---  |  ---  |  ---  |  ---  |",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+",
        "|--F|--F|--F|--F|--F|--F|--F|--F|---|---|---|---|---|---|---|---|",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+"
    });

    printf("After kfree leaf node #3:\n");

    size_t actual_size = h.min_block_size;

    per_heap_kfree(&h,
                   (void *)(h.vaddr + h.min_block_size * 3),
                   &actual_size,
                   0);

    ASSERT_EQ(actual_size, h.min_block_size);

    dump_heap_subtree(&h, 0, 5);

    check_metadata(nodes, {
        "+---------------------------------------------------------------+",
        "|                              -S-                              |",
        "+-------------------------------+-------------------------------+",
        "|              -S-              |              ---              |",
        "+---------------+---------------+---------------+---------------+",
        "|      -S-      |      -SF      |      ---      |      ---      |",
        "+-------+-------+-------+-------+-------+-------+-------+-------+",
        "|  -SF  |  -S-  |  -SF  |  -SF  |  ---  |  ---  |  ---  |  ---  |",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+",
        "|--F|--F|--F|---|--F|--F|--F|--F|---|---|---|---|---|---|---|---|",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+"
    });


    kmalloc_destroy_heap(&h);
}

TEST_F(kmalloc_test, coalesce_block)
{
    void *ptr;
    size_t s;

    struct kmalloc_heap h;
    kmalloc_create_heap(&h,
                        MB,                           /* vaddr */
                        KMALLOC_MIN_HEAP_SIZE,        /* heap size */
                        KMALLOC_MIN_HEAP_SIZE / 16,   /* min block size */
                        0,    /* alloc block size: 0 because linear_mapping=1 */
                        true, /* linear mapping */
                        NULL, NULL, NULL);

    struct block_node *nodes = (struct block_node *)h.metadata_nodes;

    s = h.size / 2;
    ptr = per_heap_kmalloc(&h, &s, 0);
    ASSERT_TRUE(ptr != NULL);

    internal_kmalloc_split_block(&h, ptr, s, h.min_block_size);

    printf("After split_block:\n");
    dump_heap_subtree(&h, 0, 5);

    check_metadata(nodes, {
        "+---------------------------------------------------------------+",
        "|                              -S-                              |",
        "+-------------------------------+-------------------------------+",
        "|              -SF              |              ---              |",
        "+---------------+---------------+---------------+---------------+",
        "|      -SF      |      -SF      |      ---      |      ---      |",
        "+-------+-------+-------+-------+-------+-------+-------+-------+",
        "|  -SF  |  -SF  |  -SF  |  -SF  |  ---  |  ---  |  ---  |  ---  |",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+",
        "|--F|--F|--F|--F|--F|--F|--F|--F|---|---|---|---|---|---|---|---|",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+"
    });

    internal_kmalloc_coalesce_block(&h,
                                    (void *)(h.vaddr + h.size / 4),
                                    h.size / 4);

    printf("After coalesce node #4:\n");
    dump_heap_subtree(&h, 0, 5);

    check_metadata(nodes, {
        "+---------------------------------------------------------------+",
        "|                              -S-                              |",
        "+-------------------------------+-------------------------------+",
        "|              -SF              |              ---              |",
        "+---------------+---------------+---------------+---------------+",
        "|      -SF      |      --F      |      ---      |      ---      |",
        "+-------+-------+-------+-------+-------+-------+-------+-------+",
        "|  -SF  |  -SF  |  ---  |  ---  |  ---  |  ---  |  ---  |  ---  |",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+",
        "|--F|--F|--F|--F|---|---|---|---|---|---|---|---|---|---|---|---|",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+"
    });

    kmalloc_destroy_heap(&h);
}

static bool fake_alloc_fail_enabled;
static unsigned fake_alloc_fail_after_n;
static set<pair<ulong, size_t>> fake_allocs;

struct FakeAllocFailure {

    FakeAllocFailure(unsigned n) {

        if (!fake_allocs.empty())
            throw runtime_error("fake_allocs is not empty");

        fake_alloc_fail_enabled = true;
        fake_alloc_fail_after_n = n;
    }

    ~FakeAllocFailure() {
        fake_alloc_fail_enabled = false;
        fake_alloc_fail_after_n = 0;
    }
};

static bool fake_alloc_and_map_func(ulong vaddr, size_t page_count)
{
    if (fake_alloc_fail_enabled) {

        if (!fake_alloc_fail_after_n) {
            return false; /* simulate failure */
        }

        fake_alloc_fail_after_n--;
        fake_allocs.emplace(vaddr, page_count);
    }
    return true;
}

static void fake_free_and_map_func(ulong vaddr, size_t page_count)
{
    if (fake_alloc_fail_enabled) {

        auto it = fake_allocs.find({vaddr, page_count});

        if (it == fake_allocs.end())
            throw runtime_error("Unbalanced fake_free_and_map_func() call");

        fake_allocs.erase(it);
    }
}

TEST_F(kmalloc_test, multi_step_alloc)
{
    void *ptr;
    size_t s;

    struct kmalloc_heap h;
    kmalloc_create_heap(&h,
                        MB,                           /* vaddr */
                        KMALLOC_MIN_HEAP_SIZE,        /* heap size */
                        KMALLOC_MIN_HEAP_SIZE / 16,   /* min block size */
                        KMALLOC_MIN_HEAP_SIZE / 8,    /* alloc block size */
                        false,                        /* linear mapping */
                        NULL,                         /* metadata_nodes */
                        fake_alloc_and_map_func,
                        fake_free_and_map_func);

    struct block_node *nodes = (struct block_node *)h.metadata_nodes;

    s = 15 * h.min_block_size;
    ptr = per_heap_kmalloc(&h, &s, KMALLOC_FL_MULTI_STEP);

    EXPECT_EQ(s, 15 * h.min_block_size);
    EXPECT_EQ(ptr, (void *)h.vaddr);

    dump_heap_subtree(&h, 0, 5);

    check_metadata(nodes, {
        "+---------------------------------------------------------------+",
        "|                              -S-                              |",
        "+-------------------------------+-------------------------------+",
        "|              --F              |              -S-              |",
        "+---------------+---------------+---------------+---------------+",
        "|      ---      |      ---      |      --F      |      -S-      |",
        "+-------+-------+-------+-------+-------+-------+-------+-------+",
        "|  A-F  |  A-F  |  A-F  |  A-F  |  A-F  |  A-F  |  A-F  |  AS-  |",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+",
        "|---|---|---|---|---|---|---|---|---|---|---|---|---|---|--F|---|",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+"
    });

    kmalloc_destroy_heap(&h);
}


TEST_F(kmalloc_test, multi_step_alloc2)
{
    void *ptr;
    size_t s;

    struct kmalloc_heap h;
    kmalloc_create_heap(&h,
                        MB,                           /* vaddr */
                        KMALLOC_MIN_HEAP_SIZE,        /* heap size */
                        KMALLOC_MIN_HEAP_SIZE / 16,   /* min block size */
                        KMALLOC_MIN_HEAP_SIZE / 8,    /* alloc block size */
                        false,                        /* linear mapping */
                        NULL,                         /* metadata_nodes */
                        fake_alloc_and_map_func,
                        fake_free_and_map_func);

    struct block_node *nodes = (struct block_node *)h.metadata_nodes;

    s = 11 * h.min_block_size;
    ptr = per_heap_kmalloc(&h, &s, KMALLOC_FL_MULTI_STEP);

    EXPECT_EQ(s, 11 * h.min_block_size);
    EXPECT_EQ(ptr, (void *)h.vaddr);

    dump_heap_subtree(&h, 0, 5);

    check_metadata(nodes, {
        "+---------------------------------------------------------------+",
        "|                              -S-                              |",
        "+-------------------------------+-------------------------------+",
        "|              --F              |              -S-              |",
        "+---------------+---------------+---------------+---------------+",
        "|      ---      |      ---      |      -S-      |      ---      |",
        "+-------+-------+-------+-------+-------+-------+-------+-------+",
        "|  A-F  |  A-F  |  A-F  |  A-F  |  A-F  |  AS-  |  ---  |  ---  |",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+",
        "|---|---|---|---|---|---|---|---|---|---|--F|---|---|---|---|---|",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+"
    });

    kmalloc_destroy_heap(&h);
}

TEST_F(kmalloc_test, multi_step_alloc3)
{
    void *ptr;
    size_t s;

    struct kmalloc_heap h;
    kmalloc_create_heap(&h,
                        MB,                           /* vaddr */
                        KMALLOC_MIN_HEAP_SIZE,        /* heap size */
                        KMALLOC_MIN_HEAP_SIZE / 16,   /* min block size */
                        KMALLOC_MIN_HEAP_SIZE / 8,    /* alloc block size */
                        false,                        /* linear mapping */
                        NULL,                         /* metadata_nodes */
                        fake_alloc_and_map_func,
                        fake_free_and_map_func);

    struct block_node *nodes = (struct block_node *)h.metadata_nodes;

    s = 11 * h.min_block_size;

    EXPECT_NO_THROW({
        FakeAllocFailure f(5);
        ptr = per_heap_kmalloc(&h, &s, KMALLOC_FL_MULTI_STEP);
    });

    EXPECT_TRUE(fake_allocs.empty());
    EXPECT_EQ(ptr, nullptr);
    dump_heap_subtree(&h, 0, 5);
    check_metadata(nodes, {
        "+---------------------------------------------------------------+",
        "|                              ---                              |",
        "+-------------------------------+-------------------------------+",
        "|              ---              |              ---              |",
        "+---------------+---------------+---------------+---------------+",
        "|      ---      |      ---      |      ---      |      ---      |",
        "+-------+-------+-------+-------+-------+-------+-------+-------+",
        "|  ---  |  ---  |  ---  |  ---  |  ---  |  ---  |  ---  |  ---  |",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+",
        "|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+"
    });

    kmalloc_destroy_heap(&h);
}

TEST_F(kmalloc_test, multi_step_and_split)
{
    void *ptr;
    size_t s;

    struct kmalloc_heap h;
    kmalloc_create_heap(&h,
                        MB,                           /* vaddr */
                        KMALLOC_MIN_HEAP_SIZE,        /* heap size */
                        KMALLOC_MIN_HEAP_SIZE / 16,   /* min block size */
                        KMALLOC_MIN_HEAP_SIZE / 8,    /* alloc block size */
                        false,                        /* linear mapping */
                        NULL,                         /* metadata_nodes */
                        fake_alloc_and_map_func,
                        fake_free_and_map_func);

    struct block_node *nodes = (struct block_node *)h.metadata_nodes;

    s = 15 * h.min_block_size;
    ptr = per_heap_kmalloc(&h, &s, KMALLOC_FL_MULTI_STEP | h.min_block_size);

    EXPECT_EQ(s, 15 * h.min_block_size);
    EXPECT_EQ(ptr, (void *)h.vaddr);

    dump_heap_subtree(&h, 0, 5);

    check_metadata(nodes, {
        "+---------------------------------------------------------------+",
        "|                              -S-                              |",
        "+-------------------------------+-------------------------------+",
        "|              -SF              |              -S-              |",
        "+---------------+---------------+---------------+---------------+",
        "|      -SF      |      -SF      |      -SF      |      -S-      |",
        "+-------+-------+-------+-------+-------+-------+-------+-------+",
        "|  ASF  |  ASF  |  ASF  |  ASF  |  ASF  |  ASF  |  ASF  |  AS-  |",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+",
        "|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|---|",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+"
    });

    kmalloc_destroy_heap(&h);
}

TEST_F(kmalloc_test, multi_step_free)
{
    void *ptr;
    size_t s;

    struct kmalloc_heap h;
    kmalloc_create_heap(&h,
                        MB,                           /* vaddr */
                        KMALLOC_MIN_HEAP_SIZE,        /* heap size */
                        KMALLOC_MIN_HEAP_SIZE / 16,   /* min block size */
                        KMALLOC_MIN_HEAP_SIZE / 8,    /* alloc block size */
                        false,                        /* linear mapping */
                        NULL,                         /* metadata_nodes */
                        fake_alloc_and_map_func,
                        fake_free_and_map_func);

    struct block_node *nodes = (struct block_node *)h.metadata_nodes;

    s = 15 * h.min_block_size;
    ptr = per_heap_kmalloc(&h, &s, KMALLOC_FL_MULTI_STEP | h.min_block_size);

    EXPECT_EQ(s, 15 * h.min_block_size);
    EXPECT_EQ(ptr, (void *)h.vaddr);

    dump_heap_subtree(&h, 0, 5);

    check_metadata(nodes, {
        "+---------------------------------------------------------------+",
        "|                              -S-                              |",
        "+-------------------------------+-------------------------------+",
        "|              -SF              |              -S-              |",
        "+---------------+---------------+---------------+---------------+",
        "|      -SF      |      -SF      |      -SF      |      -S-      |",
        "+-------+-------+-------+-------+-------+-------+-------+-------+",
        "|  ASF  |  ASF  |  ASF  |  ASF  |  ASF  |  ASF  |  ASF  |  AS-  |",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+",
        "|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|---|",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+"
    });

    size_t actual_size = h.min_block_size * 7;
    per_heap_kfree(&h,
                   (void *)((ulong)ptr + h.min_block_size * 4),
                   &actual_size,
                   KFREE_FL_ALLOW_SPLIT | KFREE_FL_MULTI_STEP);

    ASSERT_EQ(actual_size, h.min_block_size * 7);

    printf("After multi-step free:\n");
    dump_heap_subtree(&h, 0, 5);

    check_metadata(nodes, {
        "+---------------------------------------------------------------+",
        "|                              -S-                              |",
        "+-------------------------------+-------------------------------+",
        "|              -S-              |              -S-              |",
        "+---------------+---------------+---------------+---------------+",
        "|      -SF      |      ---      |      -S-      |      -S-      |",
        "+-------+-------+-------+-------+-------+-------+-------+-------+",
        "|  ASF  |  ASF  |  ---  |  ---  |  ---  |  AS-  |  ASF  |  AS-  |",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+",
        "|--F|--F|--F|--F|---|---|---|---|---|---|---|--F|--F|--F|--F|---|",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+"
    });

    kmalloc_destroy_heap(&h);
}

/*
 * A multi-step chunk as big as the whole heap, freed at once: it is the root
 * block, and the free of the root must not look at a parent it does not have.
 * The metadata gets a guard byte before it, as a parent of the root would be.
 */
TEST_F(kmalloc_test, multi_step_free_whole_heap)
{
    const size_t md_size =
        calculate_heap_metadata_size(KMALLOC_MIN_HEAP_SIZE,
                                     KMALLOC_MIN_HEAP_SIZE / 16);

    const u8 guard = FL_NODE_SPLIT_AND_FULL;
    vector<u8> md(1 + md_size);
    struct kmalloc_heap h;
    void *ptr;
    size_t s;

    md[0] = guard;
    kmalloc_create_heap(&h,
                        MB,                           /* vaddr */
                        KMALLOC_MIN_HEAP_SIZE,        /* heap size */
                        KMALLOC_MIN_HEAP_SIZE / 16,   /* min block size */
                        KMALLOC_MIN_HEAP_SIZE / 8,    /* alloc block size */
                        false,                        /* linear mapping */
                        &md[1],                       /* metadata_nodes */
                        fake_alloc_and_map_func,
                        fake_free_and_map_func);

    struct block_node *nodes = (struct block_node *)h.metadata_nodes;

    s = h.size;
    ptr = per_heap_kmalloc(&h, &s, KMALLOC_FL_MULTI_STEP | h.min_block_size);

    ASSERT_EQ(ptr, (void *)h.vaddr);
    ASSERT_EQ(s, h.size);
    EXPECT_EQ(h.mem_allocated, h.size);

    per_heap_kfree(&h, ptr, &s, KFREE_FL_ALLOW_SPLIT | KFREE_FL_MULTI_STEP);

    ASSERT_EQ(s, h.size);
    dump_heap_subtree(&h, 0, 5);

    check_metadata(nodes, {
        "+---------------------------------------------------------------+",
        "|                              ---                              |",
        "+-------------------------------+-------------------------------+",
        "|              ---              |              ---              |",
        "+---------------+---------------+---------------+---------------+",
        "|      ---      |      ---      |      ---      |      ---      |",
        "+-------+-------+-------+-------+-------+-------+-------+-------+",
        "|  ---  |  ---  |  ---  |  ---  |  ---  |  ---  |  ---  |  ---  |",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+",
        "|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+"
    });

    EXPECT_EQ(h.mem_allocated, 0u);
    EXPECT_EQ(md[0], guard);

    /* The heap is whole again: a chunk as big as it fits again */
    s = h.size;
    ptr = per_heap_kmalloc(&h, &s, KMALLOC_FL_MULTI_STEP | h.min_block_size);
    EXPECT_EQ(ptr, (void *)h.vaddr);
}

/*
 * A part of a multi-step chunk that does not start at the alignment of the
 * biggest power of two in its size: two blocks from the second one, then
 * three from the eleventh. Exactly those blocks become free.
 */
TEST_F(kmalloc_test, multi_step_free_unaligned_part)
{
    void *ptr;
    size_t s, part;

    struct kmalloc_heap h;
    kmalloc_create_heap(&h,
                        MB,                           /* vaddr */
                        KMALLOC_MIN_HEAP_SIZE,        /* heap size */
                        KMALLOC_MIN_HEAP_SIZE / 16,   /* min block size */
                        KMALLOC_MIN_HEAP_SIZE / 8,    /* alloc block size */
                        false,                        /* linear mapping */
                        NULL,                         /* metadata_nodes */
                        fake_alloc_and_map_func,
                        fake_free_and_map_func);

    struct block_node *nodes = (struct block_node *)h.metadata_nodes;

    s = 15 * h.min_block_size;
    ptr = per_heap_kmalloc(&h, &s, KMALLOC_FL_MULTI_STEP | h.min_block_size);

    ASSERT_EQ(ptr, (void *)h.vaddr);
    ASSERT_EQ(s, 15 * h.min_block_size);

    part = 2 * h.min_block_size;
    per_heap_kfree(&h,
                   (void *)(h.vaddr + h.min_block_size),
                   &part,
                   KFREE_FL_ALLOW_SPLIT | KFREE_FL_MULTI_STEP);

    part = 3 * h.min_block_size;
    per_heap_kfree(&h,
                   (void *)(h.vaddr + 11 * h.min_block_size),
                   &part,
                   KFREE_FL_ALLOW_SPLIT | KFREE_FL_MULTI_STEP);

    dump_heap_subtree(&h, 0, 5);

    check_metadata(nodes, {
        "+---------------------------------------------------------------+",
        "|                              -S-                              |",
        "+-------------------------------+-------------------------------+",
        "|              -S-              |              -S-              |",
        "+---------------+---------------+---------------+---------------+",
        "|      -S-      |      -SF      |      -S-      |      -S-      |",
        "+-------+-------+-------+-------+-------+-------+-------+-------+",
        "|  AS-  |  AS-  |  ASF  |  ASF  |  ASF  |  AS-  |  ---  |  AS-  |",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+",
        "|--F|---|---|--F|--F|--F|--F|--F|--F|--F|--F|---|---|---|--F|---|",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+"
    });

    EXPECT_EQ(h.mem_allocated, 10 * h.min_block_size);
    kmalloc_destroy_heap(&h);
}


TEST_F(kmalloc_test, partial_free)
{
    void *ptr;
    size_t s;

    struct kmalloc_heap h;
    kmalloc_create_heap(&h,
                        MB,                           /* vaddr */
                        KMALLOC_MIN_HEAP_SIZE,        /* heap size */
                        KMALLOC_MIN_HEAP_SIZE / 16,   /* min block size */
                        KMALLOC_MIN_HEAP_SIZE / 8,    /* alloc block size */
                        false,                        /* linear mapping */
                        NULL,                         /* metadata_nodes */
                        fake_alloc_and_map_func,
                        fake_free_and_map_func);

    struct block_node *nodes = (struct block_node *)h.metadata_nodes;

    s = h.size;
    ptr = per_heap_kmalloc(&h, &s, h.min_block_size);

    EXPECT_EQ(s, 16 * h.min_block_size);
    EXPECT_EQ(ptr, (void *)h.vaddr);

    dump_heap_subtree(&h, 0, 5);

    check_metadata(nodes, {
        "+---------------------------------------------------------------+",
        "|                              -SF                              |",
        "+-------------------------------+-------------------------------+",
        "|              -SF              |              -SF              |",
        "+---------------+---------------+---------------+---------------+",
        "|      -SF      |      -SF      |      -SF      |      -SF      |",
        "+-------+-------+-------+-------+-------+-------+-------+-------+",
        "|  ASF  |  ASF  |  ASF  |  ASF  |  ASF  |  ASF  |  ASF  |  ASF  |",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+",
        "|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+"
    });

    EXPECT_EQ(h.mem_allocated, h.size);

    s = h.min_block_size;
    ptr = (void *)(h.vaddr + 2 * h.min_block_size);
    per_heap_kfree(&h, ptr, &s, 0);

    dump_heap_subtree(&h, 0, 5);

    check_metadata(nodes, {
        "+---------------------------------------------------------------+",
        "|                              -S-                              |",
        "+-------------------------------+-------------------------------+",
        "|              -S-              |              -SF              |",
        "+---------------+---------------+---------------+---------------+",
        "|      -S-      |      -SF      |      -SF      |      -SF      |",
        "+-------+-------+-------+-------+-------+-------+-------+-------+",
        "|  ASF  |  AS-  |  ASF  |  ASF  |  ASF  |  ASF  |  ASF  |  ASF  |",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+",
        "|--F|--F|---|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+"
    });

    EXPECT_EQ(h.mem_allocated, h.size - h.min_block_size);

    s = h.min_block_size * 2;
    ptr = (void *)(h.vaddr + 2 * h.min_block_size);
    per_heap_kfree(&h, ptr, &s, KFREE_FL_ALLOW_SPLIT);

    dump_heap_subtree(&h, 0, 5);

    check_metadata(nodes, {
        "+---------------------------------------------------------------+",
        "|                              -S-                              |",
        "+-------------------------------+-------------------------------+",
        "|              -S-              |              -SF              |",
        "+---------------+---------------+---------------+---------------+",
        "|      -S-      |      -SF      |      -SF      |      -SF      |",
        "+-------+-------+-------+-------+-------+-------+-------+-------+",
        "|  ASF  |  ---  |  ASF  |  ASF  |  ASF  |  ASF  |  ASF  |  ASF  |",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+",
        "|--F|--F|---|---|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|--F|",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+"
    });

    EXPECT_EQ(h.mem_allocated, h.size - h.min_block_size * 2);

    s = h.min_block_size * 8;
    ptr = (void *)(h.vaddr);
    per_heap_kfree(&h, ptr, &s, KFREE_FL_ALLOW_SPLIT);

    dump_heap_subtree(&h, 0, 5);

    check_metadata(nodes, {
        "+---------------------------------------------------------------+",
        "|                              -S-                              |",
        "+-------------------------------+-------------------------------+",
        "|              ---              |              -SF              |",
        "+---------------+---------------+---------------+---------------+",
        "|      ---      |      ---      |      -SF      |      -SF      |",
        "+-------+-------+-------+-------+-------+-------+-------+-------+",
        "|  ---  |  ---  |  ---  |  ---  |  ASF  |  ASF  |  ASF  |  ASF  |",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+",
        "|---|---|---|---|---|---|---|---|--F|--F|--F|--F|--F|--F|--F|--F|",
        "+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+---+"
    });

    EXPECT_EQ(h.mem_allocated, h.size - h.min_block_size * 8);

    kmalloc_destroy_heap(&h);
}

/* The allocator is for the tasks. A block refused there is still allocated */
TEST_F(kmalloc_test, in_an_interrupt_handler)
{
    const size_t used_mem = debug_kmalloc_get_used_mem();
    void *ptr;

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    ptr = kmalloc(100);
    ASSERT_TRUE(ptr != nullptr);

    atomic_store(&__in_irq_count, 1);
    {
        expect_panic("!in_irq", [&]() { kmalloc(100); });
        expect_panic("!in_irq", [&]() { kfree(ptr); });
    }
    atomic_store(&__in_irq_count, 0);

    kfree(ptr);
    EXPECT_EQ(debug_kmalloc_get_used_mem(), used_mem);
}

/* The exception: a panic in a handler can have to initialize the console */
TEST_F(kmalloc_test, in_an_interrupt_handler_that_panics)
{
    const size_t used_mem = debug_kmalloc_get_used_mem();
    void *ptr;

    atomic_store(&__in_irq_count, 1);
    __in_panic = true;
    {
        ptr = kmalloc(100);
        EXPECT_TRUE(ptr != nullptr);
        kfree(ptr);
    }
    __in_panic = false;
    atomic_store(&__in_irq_count, 0);
    EXPECT_EQ(debug_kmalloc_get_used_mem(), used_mem);
}
