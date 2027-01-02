/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * The checked reads of kernel/dbg/, with the page tables of i386, in the fake
 * memory of the tests: the physical address 0 is at `base_va`.
 */

#include <cstring>
#include <random>
#include <vector>

#include <gtest/gtest.h>
#include "kernel_init_funcs.h"

using namespace std;
using namespace testing;

extern "C" {
    #include <tilck/kernel/dbg.h>
    #include <tilck/kernel/paging.h>
    #include <tilck/kernel/system_mmap.h>
    #include <tilck/kernel/system_mmap_int.h>
    #include <tilck/kernel/test/dbg.h>
}

#define PRESENT          0x01u
#define BIG_PAGE         0x80u
#define NOT_RAM_BYTE     0xee

static const mem_region test_regions[] = {
    { 0 * MB,   64 * KB, MULTIBOOT_MEMORY_RESERVED,  MEM_REG_EXTRA_LOWMEM  },
    { 64 * KB, 512 * KB, MULTIBOOT_MEMORY_AVAILABLE, MEM_REG_EXTRA_DMA     },
    { 640 * KB, 64 * KB, MULTIBOOT_MEMORY_AVAILABLE, MEM_REG_EXTRA_LOWMEM  },
    { 1 * MB,    1 * MB, MULTIBOOT_MEMORY_RESERVED,  MEM_REG_EXTRA_KERNEL  },
    { 2 * MB,    2 * MB, MULTIBOOT_MEMORY_AVAILABLE, 0                     },
    { 4 * MB,    1 * MB, MULTIBOOT_MEMORY_RESERVED,  MEM_REG_EXTRA_RAMDISK },
    { 8 * MB,    1 * MB, MULTIBOOT_MEMORY_RESERVED,  0                     },
    { 127 * MB, 64 * MB, MULTIBOOT_MEMORY_AVAILABLE, 0                     },
};

class dbg_read_test : public Test {

public:

    void SetUp() override {

        init_kmalloc_for_tests();
        memcpy(saved_regions, mem_regions, sizeof(mem_regions));
        saved_count = mem_regions_count;

        set_regions(vector<mem_region>(begin(test_regions), end(test_regions)));
        memset(PA_TO_LIN_VA(0), NOT_RAM_BYTE, 16 * MB);

        for (const auto &r : ram)
            memset(PA_TO_LIN_VA(r.begin), 0, r.end - r.begin);

        ASSERT_TRUE(dbg_check_ram_map());
    }

    void TearDown() override {
        memset(PA_TO_LIN_VA(0), 0, 16 * MB);
        memcpy(mem_regions, saved_regions, sizeof(mem_regions));
        mem_regions_count = saved_count;
    }

    void set_regions(const vector<mem_region> &regions) {

        mem_regions_count = 0;

        for (const auto &r : regions)
            append_mem_region(r);

        dbg_save_ram_map();
    }

    u32 &word(ulong paddr) {
        return *(u32 *)PA_TO_LIN_VA(paddr);
    }

    /* Maps a page of 4 KB, in a page table at `pt` */
    void map(u32 vaddr, u32 paddr, u32 pt) {
        word(pdir + (vaddr >> 22) * 4) = pt | PRESENT;
        word(pt + ((vaddr >> 12) & 1023) * 4) = paddr | PRESENT;
    }

    /* What the regions above have to give */
    const vector<dbg_ram_range> ram = {
        { 64 * KB,  576 * KB },
        { 1 * MB,   5 * MB   },
        { 127 * MB, 128 * MB },
    };

    const ulong pdir = 2 * MB;

private:
    struct mem_region saved_regions[MAX_MEM_REGIONS];
    int saved_count;
};

TEST_F(dbg_read_test, ram_map)
{
    /* The adjacent ranges are one, and the last one ends with the mapping */
    ASSERT_EQ(dbg_ram_map.count, ram.size());

    for (size_t i = 0; i < ram.size(); i++) {
        EXPECT_EQ(dbg_ram_map.ranges[i].begin, ram[i].begin);
        EXPECT_EQ(dbg_ram_map.ranges[i].end, ram[i].end);
    }

    EXPECT_TRUE(dbg_is_ram(1 * MB, 4 * MB));
    EXPECT_TRUE(dbg_is_ram(5 * MB - 4, 4));
    EXPECT_FALSE(dbg_is_ram(5 * MB - 4, 5));
    EXPECT_FALSE(dbg_is_ram(5 * MB, 1));
    EXPECT_FALSE(dbg_is_ram(1 * MB - 1, 2));
    EXPECT_FALSE(dbg_is_ram(0, 1));
    EXPECT_FALSE(dbg_is_ram(640 * KB, 1));
    EXPECT_FALSE(dbg_is_ram(8 * MB, 1));
    EXPECT_FALSE(dbg_is_ram(128 * MB, 1));
    EXPECT_FALSE(dbg_is_ram(1 * MB, (size_t)-1));
    EXPECT_FALSE(dbg_is_ram((ulong)-1, 2));

    EXPECT_TRUE(dbg_has_ram(0, 4 * MB));
    EXPECT_TRUE(dbg_has_ram(4 * MB, 4 * MB));
    EXPECT_TRUE(dbg_has_ram(4 * MB - 1, 1));
    EXPECT_TRUE(dbg_has_ram(1 * MB - 1, 2));
    EXPECT_FALSE(dbg_has_ram(1 * MB - 1, 1));
    EXPECT_FALSE(dbg_has_ram(5 * MB, 122 * MB));
    EXPECT_TRUE(dbg_has_ram(5 * MB, 123 * MB));
}

TEST_F(dbg_read_test, too_many_ranges)
{
    vector<mem_region> regions;
    u32 val;

    for (u32 i = 0; i < 100; i++)
        regions.push_back({ i * MB, 4 * KB, MULTIBOOT_MEMORY_AVAILABLE, 0 });

    set_regions(regions);
    EXPECT_TRUE(dbg_check_ram_map());
    EXPECT_TRUE(dbg_read_phys(31 * MB, &val, sizeof(val)));
    EXPECT_FALSE(dbg_read_phys(32 * MB, &val, sizeof(val)));
}

/*
 * Something has written on the copy, or nobody has made it yet. What is left is
 * the image of the kernel. There is none here, but we know where it begins.
 */
TEST_F(dbg_read_test, broken_ram_map)
{
    const ulong image_begin = KERNEL_VA_TO_PA(KERNEL_VADDR);
    u32 val;

    /* The count is garbage, and nobody has checked it: no more than that */
    dbg_ram_map.count = (u32)-1;
    EXPECT_FALSE(dbg_is_ram(128 * MB, 1));
    EXPECT_FALSE(dbg_has_ram(128 * MB, 4 * MB));
    dbg_ram_map.count = (u32)ram.size();

    EXPECT_TRUE(dbg_read_phys(64 * KB, &val, sizeof(val)));
    dbg_ram_map.ranges[1].end += 4;

    EXPECT_FALSE(dbg_check_ram_map());
    EXPECT_FALSE(dbg_read_phys(64 * KB, &val, sizeof(val)));
    EXPECT_EQ(dbg_ram_map.count, 1u);
    EXPECT_EQ(dbg_ram_map.ranges[0].begin, image_begin);

    bzero(&dbg_ram_map, sizeof(dbg_ram_map));
    EXPECT_FALSE(dbg_check_ram_map());
    EXPECT_FALSE(dbg_read_phys(64 * KB, &val, sizeof(val)));
    EXPECT_EQ(dbg_ram_map.count, 1u);
    EXPECT_EQ(dbg_ram_map.ranges[0].begin, image_begin);
}

/* No table is read there: it doesn't matter where the page directory is */
TEST_F(dbg_read_test, linear_mapping)
{
    const ulong vaddr = (ulong)PA_TO_LIN_VA(3 * MB - 4);
    u32 val[2];

    word(3 * MB - 4) = 123;
    word(3 * MB) = 456;

    ASSERT_TRUE(dbg_read(0xdead0000, vaddr, val, sizeof(val)));
    EXPECT_EQ(val[0], 123u);
    EXPECT_EQ(val[1], 456u);

    EXPECT_TRUE(dbg_read(pdir, (ulong)PA_TO_LIN_VA(5 * MB - 4), val, 4));
    EXPECT_FALSE(dbg_read(pdir, (ulong)PA_TO_LIN_VA(5 * MB - 4), val, 8));
    EXPECT_FALSE(dbg_read(pdir, (ulong)PA_TO_LIN_VA(640 * KB), val, 4));
}

TEST_F(dbg_read_test, page_tables)
{
    const u32 pt = 2 * MB + 64 * KB;
    u32 val[2];

    /* Two pages in a row, that are far from each other in the memory */
    map(0x08049000, 3 * MB, pt);
    map(0x0804a000, 1 * MB, pt);
    word(3 * MB + 4092) = 123;
    word(1 * MB) = 456;

    ASSERT_TRUE(dbg_read(pdir, 0x08049ffc, val, sizeof(val)));
    EXPECT_EQ(val[0], 123u);
    EXPECT_EQ(val[1], 456u);

    /* The next page is not there, and neither is the table after this one */
    EXPECT_TRUE(dbg_read(pdir, 0x0804affc, val, 4));
    EXPECT_FALSE(dbg_read(pdir, 0x0804affc, val, 8));
    EXPECT_FALSE(dbg_read(pdir, 0x08400000, val, 4));

    /* The end of the address space: the last byte of it, and then 0 */
    map(0xfffff000, 3 * MB, pt);

    if (sizeof(long) == 4) {
        EXPECT_TRUE(dbg_read(pdir, (ulong)-4, val, 4));
        EXPECT_FALSE(dbg_read(pdir, (ulong)-4, val, 8));
    }

    EXPECT_FALSE(dbg_read(pdir, 0x08049000, val, (size_t)-1));
    EXPECT_TRUE(dbg_read(pdir, 0x08049000, val, 0));

    /* The page is not in the RAM, then its table is not, then the directory */
    map(0x08049000, 8 * MB, pt);
    EXPECT_FALSE(dbg_read(pdir, 0x08049000, val, 4));
    word(pdir + (0x08049000 >> 22) * 4) = (8 * MB) | PRESENT;
    EXPECT_FALSE(dbg_read(pdir, 0x08049000, val, 4));
    EXPECT_FALSE(dbg_read(8 * MB, 0x08049000, val, 4));
}

TEST_F(dbg_read_test, big_page)
{
    u32 val;

    word(pdir + (0x40000000 >> 22) * 4) = 0 | BIG_PAGE | PRESENT;
    word(3 * MB + 0x1234) = 789;

    ASSERT_TRUE(dbg_read(pdir, 0x40000000 + 3 * MB + 0x1234, &val, 4));
    EXPECT_EQ(val, 789u);
    EXPECT_FALSE(dbg_read(pdir, 0x40000000, &val, 4));

    /* The bits of the address above 4 GB, and one that has to be 0 */
    for (u32 bit = 13; bit <= 21; bit++) {
        word(pdir + (0x40000000 >> 22) * 4) = 1u << bit | BIG_PAGE | PRESENT;
        EXPECT_FALSE(dbg_read(pdir, 0x40000000 + 3 * MB + 0x1234, &val, 4));
    }
}

TEST_F(dbg_read_test, strings)
{
    const ulong vaddr = (ulong)PA_TO_LIN_VA(5 * MB - 4);
    char buf[16];

    strcpy((char *)PA_TO_LIN_VA(3 * MB), "hello");
    ASSERT_TRUE(dbg_read_str(pdir, (ulong)PA_TO_LIN_VA(3 * MB), buf, 16));
    EXPECT_STREQ(buf, "hello");
    ASSERT_TRUE(dbg_read_str(pdir, (ulong)PA_TO_LIN_VA(3 * MB), buf, 4));
    EXPECT_STREQ(buf, "hel");
    ASSERT_TRUE(dbg_read_str(pdir, (ulong)PA_TO_LIN_VA(3 * MB + 5), buf, 16));
    EXPECT_STREQ(buf, "");

    /* It goes on after the end of the RAM, and then it begins there */
    memcpy(TO_PTR(vaddr), "abcd", 4);
    ASSERT_TRUE(dbg_read_str(pdir, vaddr, buf, 16));
    EXPECT_STREQ(buf, "abcd");
    EXPECT_FALSE(dbg_read_str(pdir, vaddr + 4, buf, 16));
    EXPECT_STREQ(buf, "");

    /* No room, not even for the end of the string: nothing is written */
    strcpy(buf, "old");
    EXPECT_FALSE(dbg_read_str(pdir, vaddr, buf, 0));
    EXPECT_STREQ(buf, "old");
}

/* With page tables that are all garbage, nothing is read outside of the RAM */
TEST_F(dbg_read_test, garbage)
{
    mt19937 rnd(1234);
    int done = 0, refused = 0;
    u8 buf[64];

    /* Half of the entries point near the RAM, and a few are for big pages */
    for (ulong paddr = 2 * MB; paddr < 4 * MB; paddr += 4) {

        word(paddr) = rnd() % 2 ? rnd() : (u32)(rnd() % (6 * MB)) | PRESENT;

        if (rnd() % 8)
            word(paddr) &= ~BIG_PAGE;
    }

    for (int i = 0; i < 200 * 1000; i++) {

        const ulong vaddr = rnd() % (3072u * MB);
        const ulong dir = (ulong)(rnd() % 1024) * PAGE_SIZE + 2 * MB;

        if (!dbg_read(dir, vaddr, buf, sizeof(buf))) {
            refused++;
            continue;
        }

        done++;

        /* In the RAM, no more than one byte in a row can have this value */
        EXPECT_FALSE(buf[0] == NOT_RAM_BYTE && !memcmp(buf, buf + 1, 63));
    }

    EXPECT_GT(done, 1000);
    EXPECT_GT(refused, 1000);
}
