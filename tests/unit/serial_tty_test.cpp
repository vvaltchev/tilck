/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * The serial terminal and the tty on top of it. It has no screen: what counts
 * is each byte that goes out on the line.
 */

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "fake_funcs_utils.h"
#include "kernel_init_funcs.h"

extern "C" {
    #include <tilck/kernel/term.h>
    #include <tilck/kernel/tty_struct.h>
    #include <tilck/kernel/test/tty_test.h>
    #include <tilck/kernel/hal.h>
    #include <tilck/common/color_defs.h>
    #include <tilck/common/printk.h>

    /* See the same declaration in console_test.cpp */
    void tty_input_init(struct tty *t);
}

using namespace std;
using namespace testing;

/* What has been sent on the line so far */
static string sent_bytes;

extern "C" void serial_write(u16 port, char c)
{
    ASSERT_EQ(port, COM2);
    sent_bytes += c;
}

class serial_tty_test : public Test {
public:

    struct tty *t;

    void SetUp() override {
        init_kmalloc_for_tests();
        init_first_serial_term(COM2);

        /* What init_console() does next, with the interrupts disabled */
        disable_interrupts_forced();
        printk_flush_ringbuf();
        enable_interrupts_forced();

        t = allocate_and_init_tty(65 /* ttyS1 */, COM2, 0);
        ASSERT_NE(t, nullptr);
        tty_input_init(t);
        sent_bytes.clear();
    }

    void TearDown() override {
        __curr_term_intf = nullptr;
    }

    /* The bytes that went out since the last call */
    string sent() {
        return exchange(sent_bytes, "");
    }

    /* A program's write */
    string sent_by_write(const string &s) {
        struct io_cursor c;
        io_cursor_kernel(&c, (void *)s.data(), s.size());
        EXPECT_EQ(t->tintf->write(t->tstate, &c, &t->curr_color), s.size());
        return sent();
    }

    /* What printk() does: see console_write_raw() in console_test.cpp */
    string sent_by_raw_write(const string &s) {
        EXPECT_FALSE(printk_begin_drawing());
        t->tintf->write_raw(t->tstate, s.data(), s.size(), DEFAULT_COLOR16);
        printk_end_drawing();
        return sent();
    }

    /* The echo of some bytes, as they come from the line */
    string echo_of(const string &s) {
        for (char c : s)
            tty_send_keyevent(t, make_key_event(0, c, true), false);
        return sent();
    }
};

TEST_F(serial_tty_test, text_goes_out_as_it_is)
{
    /* There is no filter: the terminal on the other side has its own */
    const string text = "abc\t\033[31mred\033[m \x7f\a\b\xc3\xa9\r";

    EXPECT_EQ(sent_by_write(text), text);
    EXPECT_EQ(sent_by_raw_write(text), text);
}

TEST_F(serial_tty_test, a_line_feed_goes_out_as_cr_lf)
{
    EXPECT_EQ(sent_by_write("ab\ncd\n"), "ab\r\ncd\r\n");
    EXPECT_EQ(sent_by_raw_write("ab\ncd\n"), "ab\r\ncd\r\n");
}

/*
 * termios(3), ONLCR: "Map NL to CR-NL on output", when OPOST is set too. That's
 * for programs and for the echo. The text of printk() does not depend on that.
 */
TEST_F(serial_tty_test, opost_and_onlcr)
{
    const struct {
        tcflag_t oflag;
        string newline;
    } cases[] = {
        { OPOST | ONLCR, "\r\n" },
        { OPOST,         "\n"   },
        { ONLCR,         "\n"   },
        { 0,             "\n"   },
    };

    for (const auto &c : cases) {

        t->c_term.c_oflag = c.oflag;
        tty_on_termios_change(t);

        EXPECT_EQ(sent_by_write("a\nb"), "a" + c.newline + "b");
        EXPECT_EQ(echo_of("c\n"), "c" + c.newline);
        EXPECT_EQ(sent_by_raw_write("a\nb"), "a\r\nb");
    }

    tty_reset_termios(t);
    EXPECT_EQ(sent_by_write("a\n"), "a\r\n");
}

/* What a program needs to use the port as a port, and not as a terminal */
TEST_F(serial_tty_test, in_raw_mode_all_the_bytes_go_out_as_they_are)
{
    string all;

    for (int c = 0; c < 256; c++)
        all += (char)c;

    tty_set_raw_mode(t);
    EXPECT_EQ(sent_by_write(all), all);
}

TEST_F(serial_tty_test, echo_of_typed_text)
{
    /* The Enter key sends a CR: ICRNL makes it a LF */
    EXPECT_EQ(echo_of("ab c\r"), "ab c\r\n");
    EXPECT_EQ(echo_of("\033[A"), "^[[A");

    t->c_term.c_lflag &= ~(tcflag_t)ECHO;
    EXPECT_EQ(echo_of("ab c\r"), "");
}

/* termios(3), ECHOCTL: "^X", but for TAB and NL. DEL is "^?" everywhere */
TEST_F(serial_tty_test, echo_of_the_control_chars)
{
    t->c_term.c_cc[VERASE] = '#'; /* DEL is a character as any other */
    EXPECT_EQ(echo_of("\x01\x1f\x7f\t"), "^A^_^?\t");

    t->c_term.c_lflag &= ~(tcflag_t)ECHOCTL;
    EXPECT_EQ(echo_of("\x01\x1f\x7f\t"), "\x01\x1f\x7f\t");
}

/* START and STOP are the exceptions of ECHOCTL, but not when they are 0 */
TEST_F(serial_tty_test, echo_of_start_and_stop)
{
    t->c_term.c_iflag &= ~(tcflag_t)IXON;
    EXPECT_EQ(echo_of("\x11\x13"), "\x11\x13");

    t->c_term.c_cc[VSTART] = 0;
    t->c_term.c_cc[VSTOP] = 0;
    EXPECT_EQ(echo_of(string("\x11\x13\0", 3)), "^Q^S^@");
}

/*
 * termios(3), ECHOE: "the ERASE character erases the preceding input
 * character".
 * What that is on a line: go back, write a space over it, and go back again.
 */
TEST_F(serial_tty_test, erase_of_the_echo)
{
    const string erase = "\x7f";
    const string cell = "\b \b";

    EXPECT_EQ(echo_of("ab\x01" "c"), "ab^Ac");
    EXPECT_EQ(echo_of(erase), cell);
    EXPECT_EQ(echo_of(erase), cell + cell);
    EXPECT_EQ(echo_of(erase + erase), cell + cell);

    /* The line is empty */
    EXPECT_EQ(echo_of(erase), "");
    EXPECT_EQ(t->input_ringbuf.elems, 0u);

    /* What a program writes goes out as it is */
    EXPECT_EQ(sent_by_write("ab" + erase), "ab" + erase);
}

TEST_F(serial_tty_test, erase_of_a_word_and_of_the_line)
{
    const string werase = "\x17";
    const string kill = "\x15";
    const string cell = "\b \b";
    string expected;

    echo_of("one two ");
    EXPECT_EQ(echo_of(werase), cell + cell + cell + cell);
    EXPECT_EQ(echo_of(kill), cell + cell + cell + cell);
    EXPECT_EQ(echo_of(werase + kill), "");
    EXPECT_EQ(t->input_ringbuf.elems, 0u);

    echo_of(string(200, 'x'));

    for (int i = 0; i < 200; i++)
        expected += cell;

    EXPECT_EQ(echo_of(kill), expected);
}

/*
 * A row of the terminal on the other side of the line, 80 columns wide. After a
 * character in the last one, the cursor stays there until the next character. A
 * backspace never goes to the row above.
 */
struct remote_row {

    static constexpr int cols = 80;
    string text = string(cols, ' ');
    int col = 0;
    bool wrap_pending = false;

    void receive(const string &bytes) {

        for (char c : bytes) {

            if (c == '\r') {
                col = 0;
            } else if (c == '\b') {
                col = max(col - 1, 0);
            } else if (c == '\t') {
                col = min(col / 8 * 8 + 8, cols - 1);
            } else {

                if (wrap_pending)
                    *this = remote_row();

                text[col] = c;

                if (col == cols - 1) {
                    wrap_pending = true;
                    continue;
                }

                col++;
            }

            wrap_pending = false;
        }
    }
};

/* What the user sees is always the line, also after the erase of some tabs */
TEST_F(serial_tty_test, erase_of_tabs)
{
    const string erase = "\x7f";
    const string prompts[] = { "", "> ", "name:\t", "1234567", "12345678" };
    const string lines[] = {
        "\t", "a\t", "\t\t", "\ta\t", "abcdefg\t", "abcdefgh\t", "a\tb\tc\td",
        "\t \t \t", "abc\t\x01\t", string(8, '\t'), "\t\t\t\t\t\t\t\t\t\t\t\t",
        string(60, 'x') + "\t\t\t", string(69, 'x') + "\t\t",
    };

    for (const string &prompt : prompts) {
        for (const string &line : lines) {

            vector<remote_row> rows;
            remote_row row;

            row.receive(sent_by_write("\r" + prompt));

            for (char c : line) {
                rows.push_back(row);
                row.receive(echo_of(string(1, c)));
            }

            for (; !rows.empty(); rows.pop_back()) {
                row.receive(echo_of(erase));
                ASSERT_EQ(row.text, rows.back().text) << prompt << line;
                ASSERT_EQ(row.col, rows.back().col) << prompt << line;
            }
        }
    }
}

/* After what moves the cursor in other ways, a tab counts as one cell */
TEST_F(serial_tty_test, erase_of_a_tab_in_an_unknown_column)
{
    const string erase = "\x7f";
    const string texts[] = { "\033[1mname\033[m", "\xc3\xa9" };

    for (const string &text : texts) {

        sent_by_write("\r" + text);
        EXPECT_EQ(echo_of("\t" + erase), "\t\b");

        /* It's known again from the beginning of a row on */
        sent_by_write("\n");
        EXPECT_EQ(echo_of("\t" + erase), "\t" + string(8, '\b'));
        sent_by_raw_write("abc");
        EXPECT_EQ(echo_of("\t" + erase), "\t" + string(5, '\b'));
    }
}

/* No tab ends at the cursor: it was in another row, or it had no cells */
TEST_F(serial_tty_test, erase_of_a_tab_that_is_not_there)
{
    const string erase = "\x7f";

    echo_of("ab\t");
    EXPECT_EQ(sent_by_write("\n"), "\r\n");
    EXPECT_EQ(echo_of(erase), "");
    EXPECT_EQ(sent_by_write("12345678"), "12345678");
    echo_of("\x15" "\t");
    sent_by_write("\r12345678");
    EXPECT_EQ(echo_of(erase), "");

    sent_by_write("\r" + string(80, 'x'));
    EXPECT_EQ(echo_of("\t" + erase), "\t");
}

/* The parts of a UTF-8 character, for example, are not control characters */
TEST_F(serial_tty_test, echo_of_the_bytes_over_127)
{
    const string bytes = "\x80\x9b\xc3\xa9\xff";
    char buf[16];

    EXPECT_EQ(echo_of(bytes), bytes);
    EXPECT_EQ(ringbuf_read_bytes(&t->input_ringbuf, (u8 *)buf, 16), 5u);
    EXPECT_EQ(string(buf, 5), bytes);
}
