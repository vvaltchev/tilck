/* SPDX-License-Identifier: BSD-2-Clause */

#include <iostream>
#include <limits>
#include <random>
#include <string>
#include <type_traits>
#include <vector>
#include <gtest/gtest.h>
#include "mocking.h"
#include "kernel_init_funcs.h"

using namespace std;

extern "C" {
    #include <tilck/common/printk.h>
    #include <tilck/kernel/sched.h>
    #include <tilck/kernel/hal.h>
    #include <tilck/kernel/term.h>
    #include <tilck/kernel/test/tty_test.h>
    #include <tilck/mods/tracing.h>
}

template <typename ...Args>
string spk_wrapper(const char *fmt, Args&& ...args)
{
    char buf[64];
    snprintk(buf, sizeof(buf), fmt, args...);
    return buf;
}

TEST(printk, basic)
{
    EXPECT_EQ(spk_wrapper("%%"), "%");
    EXPECT_EQ(spk_wrapper("%d", 1234), "1234");
    EXPECT_EQ(spk_wrapper("%d", -2), "-2");
    EXPECT_EQ(spk_wrapper("%i", -123), "-123");
    EXPECT_EQ(spk_wrapper("%x", 0xaab3), "aab3");
    EXPECT_EQ(spk_wrapper("%X", 0xaab3), "AAB3");
    EXPECT_EQ(spk_wrapper("%o", 0755), "755");
    EXPECT_EQ(spk_wrapper("%c", 'a'), "a");
    EXPECT_EQ(spk_wrapper("%ld", (long)1234), "1234");
    EXPECT_EQ(spk_wrapper("%5d", 2), "    2");
    EXPECT_EQ(spk_wrapper("%05d", 2), "00002");
    EXPECT_EQ(spk_wrapper("%-5d", 2), "2    ");
    EXPECT_EQ(spk_wrapper("%5s", "abc"), "  abc");
    EXPECT_EQ(spk_wrapper("%-5s", "abc"), "abc  ");
    EXPECT_EQ(spk_wrapper("%5c", 'a'),  "    a");
    EXPECT_EQ(spk_wrapper("%-5c", 'a'), "a    ");
    EXPECT_EQ(spk_wrapper("%6X", 0xaab3), "  AAB3");
    EXPECT_EQ(spk_wrapper("%06X", 0xaab3), "00AAB3");

    EXPECT_EQ(spk_wrapper("%lld",9223372036854775807ll),"9223372036854775807");
    EXPECT_EQ(spk_wrapper("%llx", 0xaabbccddeeffll), "aabbccddeeff");

    /* Multi-param string */
    EXPECT_EQ(spk_wrapper("p[%s] = %d", "opt1", 1234), "p[opt1] = 1234");
}

static vector<const char *> reader_strs;    /* all that it has been asked for */

static const char *fake_str_reader(const char *str)
{
    reader_strs.push_back(str);
    return (ulong)str < 4096 ? "<bad>" : str;
}

static string spk_reader_wrapper(const char *fmt, ...)
{
    char buf[256];
    va_list args;

    reader_strs.clear();
    va_start(args, fmt);
    vsnprintk_with_reader(buf, sizeof(buf), fmt, args, &fake_str_reader);
    va_end(args);
    return buf;
}

static string spk_no_reader_wrapper(const char *fmt, ...)
{
    char buf[256];
    va_list args;

    va_start(args, fmt);
    vsnprintk(buf, sizeof(buf), fmt, args);
    va_end(args);
    return buf;
}

/*
 * The reader gets the strings, and only them, whatever is between one and the
 * next: arguments of one word or two, widths and precisions that are arguments
 * too, and sequences that have none.
 */
TEST(printk, str_reader)
{
#define STRS_ARGS                                                     \
    "s0", -1, 'c', "s1", 1ll << 40, 7ull, "s2", 3L, 4ul, (size_t)5,   \
    "s3", 200, 70000, TO_PTR(0x1234), "s4", 8, "s5", 9, "s6",         \
    3, "s7long", "s8", 5, 6, "s9"

    static const char fmt[] =
        "%s %d %c %s %lld %#llx %s %ld %lu %zu "
        "%s %hhu %hd %p %5s %*s %-*s "
        "%.*s %-5s %% %y %*d %s";

    const string res = spk_reader_wrapper(fmt, STRS_ARGS);

    EXPECT_EQ(res, spk_no_reader_wrapper(fmt, STRS_ARGS));
    ASSERT_EQ(reader_strs.size(), 10u) << res;

    for (size_t i = 0; i < reader_strs.size(); i++)
        EXPECT_EQ(string(reader_strs[i]).substr(0, 2), "s" + to_string(i));

    EXPECT_EQ(spk_reader_wrapper("[%s][%lld][%8s][%.2s][%s][%d]",
                                 TO_PTR(1234), 1ll << 40, TO_PTR(1),
                                 TO_PTR(2), "good", 5),
              "[<bad>][1099511627776][   <bad>][<b][good][5]");

    /* There is nothing to read there */
    EXPECT_EQ(spk_reader_wrapper("%s", (const char *)nullptr), "(null)");
    EXPECT_TRUE(reader_strs.empty());
}

TEST(printk, rare)
{
    /* String precision */
    EXPECT_EQ(spk_wrapper("%.3s", "abcdef"), "abc");

    /* Precision for integers treated as lpad */
    EXPECT_EQ(spk_wrapper("%.4d", 1), "0001");

    /* Same as long long */
    EXPECT_EQ(spk_wrapper("%Lx", 0xaabbccddeeffll), "aabbccddeeff");
    EXPECT_EQ(spk_wrapper("%qx", 0xaabbccddeeffll), "aabbccddeeff");
    EXPECT_EQ(spk_wrapper("%jx", 0xaabbccddeeffll), "aabbccddeeff");

    /* Half (short) and half half (char) */
    EXPECT_EQ(spk_wrapper("%x", (signed char)-1), "ffffffff");
    EXPECT_EQ(spk_wrapper("%hx", (signed char)-1), "ffff");
    EXPECT_EQ(spk_wrapper("%hhx", (signed char)-1), "ff");
    EXPECT_EQ(spk_wrapper("%hd", (short)-1234), "-1234");
    EXPECT_EQ(spk_wrapper("%hhd", (signed char)-123), "-123");

    /* Corner cases */
    EXPECT_EQ(spk_wrapper("%05c", 'a'),  "    a");  /* zero-pad is ignored */
}

TEST(printk, varparam)
{
    EXPECT_EQ(spk_wrapper("%.*s", 3, "abcdef"), "abc");  /* precision */
    EXPECT_EQ(spk_wrapper("%.*s", 0, "abcdef"), "");     /* precision=0 */
    EXPECT_EQ(spk_wrapper("%*s", 6, "abc"), "   abc");   /* left-padding */
    EXPECT_EQ(spk_wrapper("%-*s", 6, "abc"), "abc   ");  /* right-padding */
    EXPECT_EQ(spk_wrapper("%0*d", 5, 23), "00023");      /* zero-pad */
    EXPECT_EQ(spk_wrapper("%*d", 5, 23), "   23");       /* numeric left-pad */
    EXPECT_EQ(spk_wrapper("%-*d", 5, 23), "23   ");      /* numeric right-pad */
    EXPECT_EQ(spk_wrapper("%*d", -5, 23), "23   ");      /* negative num lpad */
    EXPECT_EQ(spk_wrapper("%-*d", -5, 23), "23   ");     /* negative num rpad */

}

TEST(printk, hashsign)
{
    EXPECT_EQ(spk_wrapper("%#x",   0x123), "0x123");    // Just prepend "0x"
    EXPECT_EQ(spk_wrapper("%#08x", 0x123), "0x000123"); // "0x" counted in lpad
    EXPECT_EQ(spk_wrapper("%#8x",  0x123), "   0x123"); // "0x" counted in lpad
    EXPECT_EQ(spk_wrapper("%#-8x", 0x123), "0x123   "); // "0x" counted in rpad
    EXPECT_EQ(spk_wrapper("%#08X", 0xabc), "0x000ABC"); // "0x" counted in lpad

    EXPECT_EQ(spk_wrapper("%#o",   0755), "0755");      // Just prepend "0"
    EXPECT_EQ(spk_wrapper("%#08o", 0755), "00000755");  // "0" counted in lpad
    EXPECT_EQ(spk_wrapper("%#8o",  0755), "    0755");  // "0" counted in lpad
    EXPECT_EQ(spk_wrapper("%#-8o", 0755), "0755    ");  // "0" counted in rpad

    /* Corner cases */
    EXPECT_EQ(spk_wrapper("%##x",  0x123), "0x123");
    EXPECT_EQ(spk_wrapper("%###x", 0x123), "0x123");
}

TEST(printk, truncated_seq)
{
    EXPECT_EQ(spk_wrapper("%z"), "");
    EXPECT_EQ(spk_wrapper("%l"), "");
    EXPECT_EQ(spk_wrapper("%ll"), "");
    EXPECT_EQ(spk_wrapper("%0"), "");
    EXPECT_EQ(spk_wrapper("%5"), "");
    EXPECT_EQ(spk_wrapper("%5"), "");
    EXPECT_EQ(spk_wrapper("%-5"), "");
    EXPECT_EQ(spk_wrapper("%h"), "");
    EXPECT_EQ(spk_wrapper("%hh"), "");
}

TEST(printk, incomplete_seq)
{
    EXPECT_EQ(spk_wrapper("%z, hello"), "%, hello");
    EXPECT_EQ(spk_wrapper("%l, hello"), "%, hello");
    EXPECT_EQ(spk_wrapper("%ll, hello"), "%, hello");
    EXPECT_EQ(spk_wrapper("%0, hello"), "%0, hello");
    EXPECT_EQ(spk_wrapper("%5, hello"), "%5, hello");
    EXPECT_EQ(spk_wrapper("%-5, hello"), "%-5, hello");
    EXPECT_EQ(spk_wrapper("%-0, hello"), "%, hello"); /* should be: %-, hello */
    EXPECT_EQ(spk_wrapper("%h, hello"), "%, hello");
    EXPECT_EQ(spk_wrapper("%hh, hello"), "%, hello");
    EXPECT_EQ(spk_wrapper("%#, hello"), "%#, hello"); /* note: %# is kept */
}

TEST(printk, invalid_seq)
{
    EXPECT_EQ(spk_wrapper("%w", 123), "%w");
    EXPECT_EQ(spk_wrapper("%lll", 123ll), "%l");
    EXPECT_EQ(spk_wrapper("%#"), "%#");
    EXPECT_EQ(spk_wrapper("%##"), "%#");
    EXPECT_EQ(spk_wrapper("%###"), "%#");
    EXPECT_EQ(spk_wrapper("%l#d"), "%#d");
    EXPECT_EQ(spk_wrapper("%lh"), "%h");
    EXPECT_EQ(spk_wrapper("%hl"), "%l");
    EXPECT_EQ(spk_wrapper("%hld"), "%ld");
    EXPECT_EQ(spk_wrapper("%lhd"), "%hd");
}

TEST(printk, pointers)
{
    if (NBITS == 32) {

        EXPECT_EQ(spk_wrapper("%p", TO_PTR(0xc0aabbc0)), "0xc0aabbc0");
        EXPECT_EQ(
            spk_wrapper("%20p", TO_PTR(0xc0aabbc0)), "            0xc0aabbc0"
        );
        EXPECT_EQ(
            spk_wrapper("%-20p", TO_PTR(0xc0aabbc0)), "0xc0aabbc0            "
        );

    } else {

        EXPECT_EQ(spk_wrapper("%p", TO_PTR(0xc0aabbc0)), "0x00000000c0aabbc0");
        EXPECT_EQ(
            spk_wrapper("%20p", TO_PTR(0xc0aabbc0)), "    0x00000000c0aabbc0"
        );
        EXPECT_EQ(
            spk_wrapper("%-20p", TO_PTR(0xc0aabbc0)), "0x00000000c0aabbc0    "
        );
    }
}

TEST(printk, size_t)
{
    EXPECT_EQ(spk_wrapper("%zd", (size_t)1234), "1234");
    EXPECT_EQ(spk_wrapper("%zu", (size_t)123), "123");
    EXPECT_EQ(spk_wrapper("%zx", (size_t)0xaab3), "aab3");

#if NBITS == 64
    EXPECT_EQ(spk_wrapper("%zu",(size_t)9223372036854775ll),"9223372036854775");
#endif
}

TEST(printk, ptrdiff_t)
{
    EXPECT_EQ(spk_wrapper("%td", (size_t)1234), "1234");
    EXPECT_EQ(spk_wrapper("%tu", (size_t)123), "123");
    EXPECT_EQ(spk_wrapper("%tx", (size_t)0xaab3), "aab3");

#if NBITS == 64
    EXPECT_EQ(spk_wrapper("%tu",(size_t)9223372036854775ll),"9223372036854775");
#endif
}

/*
 * printk()'s drawing bit may only be held with the preemption disabled: a task
 * switched away while holding it would leave it set, and the next task that
 * starts drawing would find it set (a draw unit VERIFY()s it is not; CI saw
 * that panic). The test runs the real printk() from a context that can be
 * preempted, as a task's, on a fake terminal, and looks from inside it: in
 * get_sys_time(), which printk() calls for the "[ t.ttt] " prefix once it has
 * set the bit, and in the terminal's write_raw(), every call must find the
 * preemption disabled and the bit set.
 */
class printk_drawing_bit_probe : public KernelSingleton {
public:

    int with_bit = 0;
    int preemptible = 0;

    void probe() {

        if (is_preemption_enabled())
            preemptible++;
        else if (printk_begin_drawing())
            with_bit++;           /* the bit was set: we changed nothing */
    }

    /* The real printk(), instead of the test binary's stand-in */
    void tilck_vprintk(u32 flags, const char *fmt, va_list args) override {
        __real_tilck_vprintk(flags, fmt, args);
    }

    u64 get_sys_time() override {
        probe();
        return __real_get_sys_time();
    }
};

static printk_drawing_bit_probe *bit_probe;

static bool fake_term_is_initialized(term *t)
{
    return true;
}

static void fake_term_write_raw(term *t, const char *buf, size_t len, u8 c)
{
    bit_probe->probe();
}

TEST(printk, drawing_bit_held_only_with_preemption_disabled)
{
    printk_drawing_bit_probe probe;
    struct term_interface fake_intf = { };
    const struct term_interface *const saved_intf = __curr_term_intf;
    const int saved_trace_lvl = tracing_get_printk_lvl();

    /* No tty in the test binary: printk() draws on the current term */
    ASSERT_EQ(get_curr_tty(), nullptr);

    init_kmalloc_for_tests();
    alloc_trace_printk_buf();          /* for the first flush of the ring */

    /*
     * No trace event for the probe's printk(): the trace's buffer was
     * allocated from the test heap by whichever test needed it first in this
     * process, and other tests rebuild that heap.
     */
    tracing_set_printk_lvl(0);

    fake_intf.is_initialized = &fake_term_is_initialized;
    fake_intf.write_raw = &fake_term_write_raw;
    __curr_term_intf = &fake_intf;
    bit_probe = &probe;

    /* What init_console() does once the first terminal exists */
    disable_interrupts_forced();
    printk_flush_ringbuf();
    enable_interrupts_forced();

    force_enable_preemption();         /* a task's context */
    {
        printk("drawing bit probe\n");
    }
    disable_preemption();              /* the test binary's initial state */

    __curr_term_intf = saved_intf;
    bit_probe = nullptr;
    tracing_set_printk_lvl(saved_trace_lvl);

    EXPECT_EQ(probe.preemptible, 0);
    EXPECT_GE(probe.with_bit, 2);      /* the prefix's time, the drawing */
}
