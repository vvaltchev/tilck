/* SPDX-License-Identifier: BSD-2-Clause */

#include <gtest/gtest.h>
#include <gmock/gmock.h>
#include "mocking.h"

using namespace testing;

extern "C" {
    #include <tilck/kernel/test/tracing.h>
    #include <tilck/kernel/test/tracing_events.h>
}


class tracing_mock : public KernelSingleton {
public:
    MOCK_METHOD(int, handle_sys_trace_arg, (const char *arg), (override));
};

TEST(simple_wildcard_match, basic)
{
    ASSERT_TRUE(simple_wildcard_match("test string", "test string"));
    ASSERT_TRUE(simple_wildcard_match("test string", "test string*"));
    ASSERT_TRUE(simple_wildcard_match("test string", "tes? string"));
    ASSERT_TRUE(simple_wildcard_match("test string", "test *"));
    ASSERT_FALSE(simple_wildcard_match("test string", "?"));
    ASSERT_FALSE(simple_wildcard_match("test string", "test strin1"));
    ASSERT_FALSE(simple_wildcard_match("test string", "te*t"));
    ASSERT_FALSE(simple_wildcard_match("test string", "test string1"));
    ASSERT_TRUE(simple_wildcard_match("", ""));
}

TEST(simple_wildcard_match, questionmark)
{
    ASSERT_TRUE(simple_wildcard_match("abc", "a?c"));
    ASSERT_TRUE(simple_wildcard_match("abc", "??c"));
    ASSERT_FALSE(simple_wildcard_match("abc", "abc?"));
    ASSERT_TRUE(simple_wildcard_match("a,c", "a?c"));
    ASSERT_FALSE(simple_wildcard_match("abc", "abc??"));
    ASSERT_FALSE(simple_wildcard_match("abc", "?"));
    ASSERT_FALSE(simple_wildcard_match("abc", "?"));
    ASSERT_FALSE(simple_wildcard_match("abc", "??"));
    ASSERT_TRUE(simple_wildcard_match("abc", "???"));
    ASSERT_FALSE(simple_wildcard_match("abc", "????"));
    ASSERT_FALSE(simple_wildcard_match("", "?"));
}

TEST(simple_wildcard_match, star)
{
    ASSERT_TRUE(simple_wildcard_match("abc", "*"));
    ASSERT_TRUE(simple_wildcard_match("abc", "ab*"));
    ASSERT_TRUE(simple_wildcard_match("abc", "a*"));
    ASSERT_TRUE(simple_wildcard_match("abc", "abc*"));
    ASSERT_FALSE(simple_wildcard_match("abc", "*b"));
    ASSERT_FALSE(simple_wildcard_match("abc", "*abc"));
    ASSERT_TRUE(simple_wildcard_match("", "*"));
    ASSERT_FALSE(simple_wildcard_match("", "**"));
    ASSERT_FALSE(simple_wildcard_match("ab", "**"));
}

TEST(set_traced_syscalls_int, basic)
{
    tracing_mock mock;
    char tracing_str[TRACED_SYSCALLS_STR_LEN+1];
    bool traced_syscalls_mock[MAX_SYSCALLS] = {1};

    memset((void *) tracing_str, 'a', TRACED_SYSCALLS_STR_LEN);
    tracing_str[TRACED_SYSCALLS_STR_LEN] = '\0';
    traced_syscalls = traced_syscalls_mock;
    traced_syscalls_str = tracing_str;

    ASSERT_EQ(set_traced_syscalls_int(tracing_str), -ENAMETOOLONG);

    tracing_str[TRACED_SYSCALLS_STR_LEN-1] = '\0';
    ASSERT_EQ(set_traced_syscalls_int(tracing_str), -ENAMETOOLONG);

    EXPECT_CALL(mock, handle_sys_trace_arg(_))
        .WillOnce(Return(1));
    ASSERT_EQ(set_traced_syscalls_int(",,,"), 1);

    EXPECT_CALL(mock, handle_sys_trace_arg(_))
        .WillOnce(Return(1));
    ASSERT_EQ(set_traced_syscalls_int("abc"), 1);

    EXPECT_CALL(mock, handle_sys_trace_arg(_))
        .WillOnce(Return(0));
    ASSERT_EQ(set_traced_syscalls_int("abc"), 0);

    EXPECT_CALL(mock, handle_sys_trace_arg(_))
        .WillRepeatedly(Return(0));
    ASSERT_EQ(set_traced_syscalls_int("a, b, c"), 0);

    traced_syscalls = NULL;
    traced_syscalls_str = NULL;
}

/*
 * The log line of a trace event lost in the copy to its reader: one per type.
 */

class syscall_name_mock : public KernelSingleton {
public:
    MOCK_METHOD(const char *, tracing_get_syscall_name, (u32 n), (override));
};

static const char lost_prefix[] =
    "tracing: lost event (copy to reader failed): time 4.987654, tid 7, ";

static struct trace_event lost_event(enum trace_event_type type)
{
    struct trace_event e = {};

    e.type = type;
    e.tid = 7;
    e.sys_time = 4987654321ull;      /* ns */
    return e;
}

static std::string render_lost(const struct trace_event &e)
{
    char buf[200];

    tracing_render_lost_event(&e, buf, sizeof(buf));
    return buf;
}

TEST(tracing_lost_event, syscall)
{
    syscall_name_mock mock;
    struct trace_event e = lost_event(te_sys_enter);

    EXPECT_CALL(mock, tracing_get_syscall_name(3))
        .WillRepeatedly(Return("sys_read"));

    e.sys_ev.sys = 3;
    EXPECT_EQ(render_lost(e),
              std::string(lost_prefix) + "syscall 3 (sys_read) enter");

    e.type = te_sys_exit;
    e.sys_ev.retval = -14;
    EXPECT_EQ(render_lost(e),
              std::string(lost_prefix) + "syscall 3 (sys_read) exit, ret -14");

    /* A number the kernel has no name for */
    EXPECT_CALL(mock, tracing_get_syscall_name(999))
        .WillRepeatedly(Return(nullptr));

    e.sys_ev.sys = 999;
    e.sys_ev.retval = 0;
    EXPECT_EQ(render_lost(e),
              std::string(lost_prefix) + "syscall 999 exit, ret 0");
}

TEST(tracing_lost_event, printk)
{
    struct trace_event e = lost_event(te_printk);
    const char text[] = "tty: hello\nworld\t!\n";

    memcpy(e.p_ev.buf, text, sizeof(text));
    EXPECT_EQ(render_lost(e),
              std::string(lost_prefix) + "printk \"tty: hello\\nworld?!\"");

    /* A full buffer has no NUL: the text is cut, and says so */
    memset(e.p_ev.buf, 'x', sizeof(e.p_ev.buf));
    EXPECT_EQ(render_lost(e),
              std::string(lost_prefix) + "printk \"" +
              std::string(96, 'x') + "...\"");
}

TEST(tracing_lost_event, signals)
{
    struct trace_event e = lost_event(te_signal_delivered);

    e.sig_ev.signum = 11;
    EXPECT_EQ(render_lost(e),
              std::string(lost_prefix) + "signal 11 (SIGSEGV) delivered");

    e.type = te_killed;
    e.sig_ev.signum = 9;
    EXPECT_EQ(render_lost(e),
              std::string(lost_prefix) + "killed by signal 9 (SIGKILL)");

    /* Not a signal: no name */
    e.sig_ev.signum = 1000;
    EXPECT_EQ(render_lost(e),
              std::string(lost_prefix) + "killed by signal 1000");
}

TEST(tracing_lost_event, other_types_and_short_buffers)
{
    struct trace_event e = lost_event(te_invalid);
    char buf[16];

    EXPECT_EQ(render_lost(e), std::string(lost_prefix) + "type 0");

    /* The line is cut to fit the buffer */
    tracing_render_lost_event(&e, buf, sizeof(buf));
    EXPECT_STREQ(buf, "tracing: lost e");
}
