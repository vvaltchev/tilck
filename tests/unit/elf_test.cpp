/* SPDX-License-Identifier: BSD-2-Clause */

#include <gtest/gtest.h>

extern "C" {
    #include <tilck_gen_headers/config_mm.h>
    #include <tilck/kernel/errno.h>
    #include <tilck/kernel/paging.h>
    #include <tilck/kernel/test/elf.h>

    extern void *base_va;
}

/* The checks of the ELF loader, with the user space of i386: 3 GB */
class elf_segment : public ::testing::Test {
protected:

    const ulong top = 0xc0000000;
    void *saved_base_va;

    void SetUp() override {
        saved_base_va = base_va;
        base_va = TO_PTR(top);
    }

    void TearDown() override {
        base_va = saved_base_va;
    }

    int check(ulong vaddr, ulong memsz, ulong filesz = 0, ulong prev_end = 0) {

        My_Elf_Phdr phdr = {};

        phdr.p_type = PT_LOAD;
        phdr.p_vaddr = vaddr;
        phdr.p_memsz = memsz;
        phdr.p_filesz = filesz;
        return check_segment_memory(&phdr, prev_end);
    }
};

TEST_F(elf_segment, in_the_user_space)
{
    EXPECT_EQ(check(PAGE_SIZE, 1), 0);
    EXPECT_EQ(check(0x08048123, 0x12345), 0);
    EXPECT_EQ(check(top - 64 * MB, 32 * MB), 0);
}

TEST_F(elf_segment, out_of_the_user_space)
{
    /* In the page of NULL */
    EXPECT_EQ(check(0, 1), -ENOEXEC);
    EXPECT_EQ(check(1, 1), -ENOEXEC);
    EXPECT_EQ(check(PAGE_SIZE - 1, 2), -ENOEXEC);

    /* Past the end */
    EXPECT_EQ(check(top - 1, 2), -ENOEXEC);
    EXPECT_EQ(check(top, 1), -ENOEXEC);
    EXPECT_EQ(check(top + 16 * MB, PAGE_SIZE), -ENOEXEC);
    EXPECT_EQ(check(-1ul, 1), -ENOEXEC);
    EXPECT_EQ(check(PAGE_SIZE, top), -ENOEXEC);
}

TEST_F(elf_segment, end_that_wraps)
{
    EXPECT_EQ(check(PAGE_SIZE, -1ul), -ENOEXEC);
    EXPECT_EQ(check(PAGE_SIZE, -1ul - PAGE_SIZE), -ENOEXEC);
    EXPECT_EQ(check(top, -top), -ENOEXEC);
    EXPECT_EQ(check(top, -top + PAGE_SIZE), -ENOEXEC);
    EXPECT_EQ(check(-1ul, 2 * PAGE_SIZE), -ENOEXEC);
}

TEST_F(elf_segment, empty)
{
    /* Nothing is loaded, so the address doesn't matter */
    EXPECT_EQ(check(0, 0), 0);
    EXPECT_EQ(check(0x08048000, 0), 0);
    EXPECT_EQ(check(-1ul, 0), 0);
}

TEST_F(elf_segment, size_in_the_file)
{
    const ulong va = 0x08048000;

    EXPECT_EQ(check(va, 100, 99), 0);
    EXPECT_EQ(check(va, 100, 100), 0);
    EXPECT_EQ(check(va, 100, 101), -ENOEXEC);
    EXPECT_EQ(check(va, PAGE_SIZE, -1ul), -ENOEXEC);
    EXPECT_EQ(check(va, 0, 1), -ENOEXEC);
}

TEST_F(elf_segment, after_the_ones_before_it)
{
    const ulong prev_end = 0x08050000;

    EXPECT_EQ(check(prev_end, 1, 0, prev_end), 0);
    EXPECT_EQ(check(prev_end + 1, 1, 0, prev_end), 0);
    EXPECT_EQ(check(prev_end + PAGE_SIZE, 1, 0, prev_end), 0);

    /* In the last page before it, or just before that */
    EXPECT_EQ(check(prev_end - 1, 1, 0, prev_end), -ENOEXEC);
    EXPECT_EQ(check(prev_end - PAGE_SIZE - 1, 1, 0, prev_end), -ENOEXEC);

    /* An empty one is not loaded */
    EXPECT_EQ(check(0, 0, 0, prev_end), 0);
}

TEST_F(elf_segment, area_for_the_mappings)
{
    const ulong area = USER_MMAP_BEGIN;
    const ulong area_end = area + USER_MMAP_MAX_SZ;

    EXPECT_EQ(check(area - 1, 1), 0);
    EXPECT_EQ(check(area_end, 1), 0);

    EXPECT_EQ(check(area - 1, 2), -ENOEXEC);
    EXPECT_EQ(check(area, 1), -ENOEXEC);
    EXPECT_EQ(check(area_end - 1, 1), -ENOEXEC);
    EXPECT_EQ(check(area_end - 1, 2), -ENOEXEC);
    EXPECT_EQ(check(PAGE_SIZE, top - PAGE_SIZE), -ENOEXEC);
}

TEST_F(elf_segment, stack)
{
    const ulong stack = top - KRN_USER_STACK_PAGES * PAGE_SIZE;

    EXPECT_EQ(check(stack - 1, 1), 0);
    EXPECT_EQ(check(stack - PAGE_SIZE, PAGE_SIZE), 0);

    EXPECT_EQ(check(stack - 1, 2), -ENOEXEC);
    EXPECT_EQ(check(stack, 1), -ENOEXEC);
    EXPECT_EQ(check(top - 1, 1), -ENOEXEC);
    EXPECT_EQ(check(stack - 8 * MB, top - stack + 8 * MB), -ENOEXEC);
}
