/* SPDX-License-Identifier: BSD-2-Clause */

#include <cstdlib>
#include <string>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>
#include <gmock/gmock.h>
#include "mocking.h"
#include "fake_funcs_utils.h"

using namespace testing;

extern "C" {
    #include <tilck/kernel/sched.h>
    #include <tilck/kernel/test/tracing.h>
    #include <tilck/kernel/test/tracing_events.h>
}

/* The buffers are the ones that init_tracing() allocates in the kernel */
class tracing_mock : public KernelSingleton {
public:

    bool table[MAX_SYSCALLS] = {};
    bool new_table[MAX_SYSCALLS] = {};
    char str[TRACED_SYSCALLS_STR_LEN] = {};

    tracing_mock() {
        traced_syscalls = table;
        new_traced_syscalls = new_table;
        traced_syscalls_str = str;
    }

    ~tracing_mock() {
        traced_syscalls = nullptr;
        new_traced_syscalls = nullptr;
        traced_syscalls_str = nullptr;
    }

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

    memset((void *) tracing_str, 'a', TRACED_SYSCALLS_STR_LEN);
    tracing_str[TRACED_SYSCALLS_STR_LEN] = '\0';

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
}

/*
 * An element has to fit a buffer of 32 bytes with its final NUL, no matter
 * where it is in the list: the last one has no separator after it.
 */
TEST(set_traced_syscalls_int, the_longest_element)
{
    tracing_mock mock;
    const std::string longest(31, 'a');
    const std::string too_long(32, 'a');

    EXPECT_CALL(mock, handle_sys_trace_arg(StrEq(longest)))
        .Times(3)
        .WillRepeatedly(Return(0));

    EXPECT_EQ(set_traced_syscalls_int((longest + "," + longest).c_str()), 0);
    EXPECT_EQ(set_traced_syscalls_int((longest + ",").c_str()), 0);

    EXPECT_EQ(set_traced_syscalls_int(too_long.c_str()), -ENAMETOOLONG);
    EXPECT_EQ(set_traced_syscalls_int((too_long + ",").c_str()), -ENAMETOOLONG);
}

/* The list of the system calls to trace: its string, its table, its count */
typedef std::tuple<std::string, std::vector<int>, int> traced_list;

/* The list that the rest of the kernel sees now */
static traced_list live_list()
{
    char str[TRACED_SYSCALLS_STR_LEN];
    std::vector<int> table;

    for (int i = 0; i < MAX_SYSCALLS; i++)
        if (tracing_is_enabled_on_sys(i))
            table.push_back(i);

    get_traced_syscalls_str(str, sizeof(str));
    return traced_list(str, table, get_traced_syscalls_count());
}

/* In these tests a pattern is just the number of a system call */
static int add_sys_number(const char *arg)
{
    new_traced_syscalls[atoi(arg)] = true;
    return 0;
}

/*
 * The list is made again with a mutex held, not with the preemption disabled:
 * the patterns are compared with the names of all the system calls.
 */
TEST(set_traced_syscalls, the_list_is_made_with_the_preemption_enabled)
{
    tracing_mock mock;
    bool preemption_enabled = false;
    const int saved_count = get_preempt_disable_count();

    force_enable_preemption();         /* a task's context */

    EXPECT_CALL(mock, handle_sys_trace_arg(_))
        .WillOnce(Invoke([&](const char *) {
            preemption_enabled = is_preemption_enabled();
            return 0;
        }));

    ASSERT_EQ(set_traced_syscalls("abc"), 0);
    ASSERT_TRUE(preemption_enabled);
    ASSERT_TRUE(is_preemption_enabled());

    while (get_preempt_disable_count() < saved_count)
        disable_preemption();
}

/* Who looks at the list while the new one is made finds the old one, whole */
TEST(set_traced_syscalls, the_old_list_stays_until_the_new_one_is_ready)
{
    tracing_mock mock;
    const traced_list old_list("3,4,5", {3, 4, 5}, 3);
    const traced_list new_list("5,6", {5, 6}, 2);

    EXPECT_CALL(mock, handle_sys_trace_arg(_))
        .WillRepeatedly(Invoke(add_sys_number));

    ASSERT_EQ(set_traced_syscalls("3,4,5"), 0);
    ASSERT_EQ(live_list(), old_list);

    EXPECT_CALL(mock, handle_sys_trace_arg(_))
        .Times(2)
        .WillRepeatedly(Invoke([&](const char *arg) {
            add_sys_number(arg);
            EXPECT_EQ(live_list(), old_list);
            return 0;
        }));

    ASSERT_EQ(set_traced_syscalls("5,6"), 0);
    EXPECT_EQ(live_list(), new_list);
}

/* The old list stays, also when a part of the string is valid */
TEST(set_traced_syscalls, a_string_that_is_not_valid_changes_nothing)
{
    tracing_mock mock;
    const traced_list old_list("3,4,5", {3, 4, 5}, 3);
    const std::string long_element = "6,7," + std::string(33, 'a');
    std::string long_str;

    EXPECT_CALL(mock, handle_sys_trace_arg(_))
        .WillRepeatedly(Invoke(add_sys_number));

    while (long_str.size() < TRACED_SYSCALLS_STR_LEN)
        long_str += "8,";

    ASSERT_EQ(set_traced_syscalls("3,4,5"), 0);

    EXPECT_EQ(set_traced_syscalls(long_element.c_str()), -ENAMETOOLONG);
    EXPECT_EQ(live_list(), old_list);

    EXPECT_EQ(set_traced_syscalls(long_str.c_str()), -ENAMETOOLONG);
    EXPECT_EQ(live_list(), old_list);

    /* One character less, and it's valid. Nothing is left of the 6 and the 7 */
    long_str.pop_back();
    EXPECT_EQ(set_traced_syscalls(long_str.c_str()), 0);
    EXPECT_EQ(live_list(), traced_list(long_str, {8}, 1));
}

/* The text that trace_printk() puts in the event of a message, NUL excluded */
static std::string traced_text(const std::string &msg)
{
    struct trace_event e;

    trace_printk_int(1, "%s", msg.c_str());
    EXPECT_TRUE(read_trace_event_noblock(&e));
    return std::string(e.p_ev.buf, strnlen(e.p_ev.buf, sizeof(e.p_ev.buf)));
}

/*
 * The text of a message ends with a newline and a NUL. When there is no room
 * for both, it is cut.
 */
TEST(trace_printk, the_longest_message)
{
    const size_t buf_sz = sizeof(((struct trace_event *)0)->p_ev.buf);
    const std::string longest(buf_sz - 2, 'a');
    const std::string cut =
        std::string(buf_sz - sizeof(TRACE_PRINTK_TRUNC_STR), 'a') +
        TRACE_PRINTK_TRUNC_STR;

    mock_kmalloc = true;
    alloc_trace_printk_buf();
    mock_kmalloc = false;
    init_trace_printk();

    EXPECT_EQ(traced_text(longest), longest + "\n");
    EXPECT_EQ(traced_text(longest + "\n"), longest + "\n");
    EXPECT_EQ(traced_text(longest + "a"), cut);
    EXPECT_EQ(traced_text(longest + "aa"), cut);

    __trace_printk_initialized = false;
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
