/* SPDX-License-Identifier: BSD-2-Clause */

#include <cstring>
#include <string>
#include <vector>

#include <gtest/gtest.h>

extern "C" {
    #include <tilck_gen_headers/config_debug.h>
    #include <tilck/common/basic_defs.h>
    #include <tilck/kernel/elf_utils.h>
    #include <tilck/kernel/kernel_image.h>
}

using namespace std;
using namespace testing;

#define MAX_SYMS          (SYMTAB_MAX_SIZE / sizeof(My_Elf_Sym))

/*
 * In the kernel, the build fills the two arrays after the link. In the unit
 * tests nothing does that and they are all zero: each test makes its table.
 */
class kernel_symbols_test : public Test {

    void clear_tables() {
        if (KRN_SYMBOLS) {
            memset(symtab_buf, 0, SYMTAB_MAX_SIZE);
            memset(strtab_buf, 0, STRTAB_MAX_SIZE);
        }
    }

    void SetUp() override {

        if (!KRN_SYMBOLS)
            GTEST_SKIP();

        clear_tables();
    }

    void TearDown() override {
        clear_tables();
    }

    size_t strtab_len = 1;

public:

    void set_sym(size_t i, const char *name, ulong value, ulong size) {

        My_Elf_Sym s = {};

        if (*name) {
            s.st_name = (Elf32_Word)strtab_len;
            strcpy(strtab_buf + strtab_len, name);
            strtab_len += strlen(name) + 1;
        }

        s.st_value = (My_Elf_Addr)value;
        s.st_size = (decltype(s.st_size))size;
        s.st_shndx = 1;
        memcpy(symtab_buf + i * sizeof(s), &s, sizeof(s));
    }
};

static int collect_symbol(struct elf_symbol_info *info, void *arg)
{
    ((vector<string> *)arg)->push_back(info->name);
    return 0;
}

static vector<string> all_symbols()
{
    vector<string> res;
    EXPECT_EQ(foreach_symbol(&collect_symbol, &res), 0);
    return res;
}

TEST_F(kernel_symbols_test, empty_table)
{
    /* Only the null symbol, the entry 0 */
    EXPECT_EQ(all_symbols(), (vector<string>{""}));
    EXPECT_EQ(find_addr_of_symbol("foo"), 0u);
    EXPECT_EQ(find_sym_at_addr(0x1000, nullptr, nullptr), nullptr);
}

TEST_F(kernel_symbols_test, ends_at_first_zero_entry)
{
    long off = 0;
    u32 size = 0;

    set_sym(1, "foo", 0x1000, 0x10);
    set_sym(2, "", 0, 0);          /* no name, but in a section: not the end */
    set_sym(3, "bar", 0x2000, 0x20);
    set_sym(5, "after_the_end", 0x3000, 0x10);

    EXPECT_EQ(all_symbols(), (vector<string>{"", "foo", "", "bar"}));

    EXPECT_EQ(find_addr_of_symbol("bar"), 0x2000u);
    EXPECT_EQ(find_addr_of_symbol("after_the_end"), 0u);

    EXPECT_STREQ(find_sym_at_addr(0x201f, &off, &size), "bar");
    EXPECT_EQ(off, 0x1f);
    EXPECT_EQ(size, 0x20u);

    EXPECT_EQ(find_sym_at_addr(0x2020, nullptr, nullptr), nullptr);
    EXPECT_EQ(find_sym_at_addr(0x3000, nullptr, nullptr), nullptr);
}

TEST_F(kernel_symbols_test, full_table)
{
    for (size_t i = 1; i < MAX_SYMS; i++)
        set_sym(i, i == MAX_SYMS - 1 ? "last" : "", 0x1000 * i, 0x10);

    EXPECT_EQ(all_symbols().size(), MAX_SYMS);
    EXPECT_EQ(find_addr_of_symbol("last"), 0x1000 * (MAX_SYMS - 1));
    EXPECT_EQ(find_addr_of_symbol("foo"), 0u);
    EXPECT_EQ(find_sym_at_addr(0x1010, nullptr, nullptr), nullptr);
}
