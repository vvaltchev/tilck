/* SPDX-License-Identifier: BSD-2-Clause */

#include <iostream>
#include <vector>
#include <string>
#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include "mocking.h"

using namespace std;
using namespace testing;

extern "C" {
    #include <tilck/kernel/cmdline.h>
    #include <tilck/kernel/elf_utils.h>
    #include <tilck/kernel/test/cmdline.h>
}

using tvec = vector<string>;
static tvec args;

static const tvec& parse_wrapper(const char *cmdline)
{
    args.clear();
    parse_kernel_cmdline(cmdline);
    return args;
}

void use_kernel_arg(arg_parse_ctx *, int arg_num, const char *arg)
{
    ASSERT_EQ(arg_num, (int)args.size());
    args.push_back(arg);
}

TEST(cmdline, basic)
{
    EXPECT_EQ(parse_wrapper(""), (tvec{}));
    EXPECT_EQ(parse_wrapper("a"), (tvec{"a"}));
    EXPECT_EQ(parse_wrapper("a b c"), (tvec{"a", "b", "c"}));
}

TEST(cmdline, space_should_be_ignored)
{
    EXPECT_EQ(parse_wrapper(" "), (tvec{}));
    EXPECT_EQ(parse_wrapper("  "), (tvec{}));
    EXPECT_EQ(parse_wrapper("   a"), (tvec{"a"}));
    EXPECT_EQ(parse_wrapper("a   "), (tvec{"a"}));
    EXPECT_EQ(parse_wrapper("   a   "), (tvec{"a"}));
    EXPECT_EQ(parse_wrapper("   a    b    "), (tvec{"a", "b"}));
}

TEST(cmdline, arg_truncation)
{
    string long_arg;
    string truncated;
    string long_line;

    for (int i = 0; i <= MAX_CMD_ARG_LEN / 10; i++)
        long_arg += "0123456789";

    ASSERT_GT((int)long_arg.size(), MAX_CMD_ARG_LEN);

    truncated = long_arg;
    truncated.resize(MAX_CMD_ARG_LEN);

    EXPECT_EQ(parse_wrapper(long_arg.c_str()), (tvec{truncated}));

    long_line += "   a ";
    long_line += long_arg;

    EXPECT_EQ(parse_wrapper(long_line.c_str()), (tvec{"a", truncated}));

    long_line += "   ";
    EXPECT_EQ(parse_wrapper(long_line.c_str()), (tvec{"a", truncated}));

    long_line += "last";
    EXPECT_EQ(parse_wrapper(long_line.c_str()), (tvec{"a", truncated, "last"}));
}

class selftest_kopt_mock : public KernelSingleton {
public:
    MOCK_METHOD(ulong, find_addr_of_symbol, (const char *), (override));
};

/*
 * The selftest to run is looked up by its name with a prefix: the longest
 * value that the parser keeps, MAX_CMD_ARG_LEN characters, fits with it.
 */
TEST(cmdline, selftest_of_the_longest_name)
{
    selftest_kopt_mock mock;
    const string name(MAX_CMD_ARG_LEN, 'x');

    EXPECT_CALL(mock, find_addr_of_symbol(StrEq(SELFTEST_PREFIX + name)))
        .WillOnce(Return(0));

    kopt_selftest = name.c_str();
    parse_kernel_cmdline("");
    kopt_selftest = nullptr;
}
