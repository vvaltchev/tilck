/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * The serial terminal and the tty on top of it. It has no screen: what counts
 * is each byte that goes out on the line.
 */

#include <algorithm>
#include <random>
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

/* What the remote terminal does after a character in the last column */
enum class remote_wrap {

    pending,                /* the cursor stays there, up to the next one */
    pending_until_a_tab,    /* the same, but a tab ends that: then, no wrap */
    after_the_last_column,  /* the cursor goes on: a backspace is back there */
};

static const remote_wrap all_remote_wraps[] = {
    remote_wrap::pending,
    remote_wrap::pending_until_a_tab,
    remote_wrap::after_the_last_column,
};

/*
 * A row of the terminal on the other side of the line. It knows the text and
 * the sequences that we send, and nothing else. When the row is full, what most
 * of them do depends on the terminal: then, it must get only the other one.
 * A backspace never goes to the row above.
 */
struct remote_row {

    int cols;
    remote_wrap wrap = remote_wrap::pending;
    string text;
    int col = 0;
    bool full = false;
    int rows_above = 0;

    explicit remote_row(int n = 80) : cols(n), text((size_t)n, ' ') { }

    void next_row() {
        text = string((size_t)cols, ' ');
        full = false;
        rows_above++;
    }

    void receive_char(char c) {

        if (c == '\r') {

            col = 0;
            full = false;

        } else if (c == '\b') {

            if (!full || wrap != remote_wrap::after_the_last_column)
                col = max(col - 1, 0);

            full = false;

        } else if (c == '\t') {

            col = min(col / 8 * 8 + 8, cols - 1);

            if (wrap == remote_wrap::pending_until_a_tab)
                full = false;

        } else {

            ASSERT_TRUE(isprint(c)) << "byte: " << (int)(u8)c;

            if (full) {
                next_row();
                col = 0;
            }

            text[col] = c;
            full = col == cols - 1;
            col += !full;
        }
    }

    void receive(const string &bytes) {

        for (size_t i = 0; i < bytes.size(); i++) {

            if (bytes[i] != '\033') {
                receive_char(bytes[i]);
                continue;
            }

            const size_t end = bytes.find_first_not_of("[0123456789", i + 1);
            ASSERT_NE(end, string::npos);
            const string seq = bytes.substr(i + 1, end - i);

            if (seq == "[80G") {                /* HPA: to that column */
                col = 79;
                full = false;
            } else if (seq == "[K") {           /* EL: erase in line */
                ASSERT_FALSE(full);
                fill(text.begin() + col, text.end(), ' ');
            } else {
                FAIL() << "sequence: " << seq;
            }

            i = end;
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

/*
 * After a character in the last column, the cell to erase is the one where the
 * cursor is. The next character has to go there.
 */
TEST_F(serial_tty_test, erase_after_a_full_row)
{
    const string erase = "\x7f";
    const string kill = "\x15";
    const string prompt(40, 'P');
    const char *const ends[] = {
        "a", "ab", "\t", "\t\t", "a\t", "\ta", "\x01",
    };

    for (const remote_wrap wrap : all_remote_wraps) {
        for (const char *end : ends) {
            for (int fill = 77; fill <= 80; fill++) {
                for (bool one_by_one : {true, false}) {

                    const string line = string((size_t)fill - 40, 'x') + end;
                    const string what =
                        "fill: " + to_string(fill) + ", then: '" + end + "'";

                    remote_row row, expected;
                    row.wrap = wrap;

                    row.receive(sent_by_write("\r" + prompt));
                    expected = row;
                    row.receive(echo_of(line));

                    /*
                     * The line has gone on the next row: there is no way to
                     * come back. A character after a full row and a tab does
                     * that too, or not: it depends on the terminal.
                     */
                    const bool tab_and_text = fill == 80 && end == ends[5];

                    if (row.rows_above || tab_and_text) {
                        echo_of(kill);
                        continue;
                    }

                    row.receive(
                        echo_of(one_by_one ? string(line.size(), 0x7f) : kill)
                    );

                    ASSERT_EQ(row.text, expected.text) << what;
                    ASSERT_EQ(row.col, expected.col) << what;
                    ASSERT_EQ(row.rows_above, 0) << what;
                    ASSERT_EQ(t->input_ringbuf.elems, 0u) << what;
                }
            }
        }
    }

    /* The bytes: just the last cell changes. The next character goes there */
    sent_by_write("\r" + string(79, 'P'));
    EXPECT_EQ(echo_of("x" + erase), "x" "\033[80G\033[K");
    EXPECT_EQ(echo_of("y" + erase), "y" "\033[80G\033[K");
    EXPECT_EQ(echo_of(erase), "");
}

/*
 * Any line that stays in the row of its prompt: each ERASE takes the row back
 * to what it was before that character. WERASE and KILL do it for many of them.
 */
TEST_F(serial_tty_test, the_erase_undoes_the_typing)
{
    struct step {
        remote_row row;
        bool full;                  /* is the row full, for the line? */
    };

    static const char keys[] = "abcdefgh    \t\t\t\x01\x02";
    static const char edit_keys[] = "\x7f\x7f\x7f\x17\x15";
    mt19937 rng(1);

    const auto pick = [&](const char *s) { return s[rng() % strlen(s)]; };

    for (int n = 0; n < 3000; n++) {

        const string prompt(rng() % 80, 'P');
        vector<step> steps(1);
        string typed;

        steps[0].row.wrap = all_remote_wraps[rng() % 3];
        steps[0].row.receive(sent_by_write("\r" + prompt));
        steps[0].full = false;

        remote_row row = steps[0].row;

        for (int i = 0; i < 120; i++) {

            const bool last = i == 119;
            const bool edit = last || rng() % 6 == 0;
            const char key = last ? '\x15' : pick(edit ? edit_keys : keys);
            const bool two_cells = key < ' ' && key != '\t';

            if (!edit) {

                step s = { row, steps.back().full };

                /* What does not go in this row anymore */
                if (key != '\t' && (s.full || (two_cells && row.col == 79)))
                    continue;

                typed += key;
                row.receive(echo_of(string(1, key)));
                s.row = row;
                s.full = s.full || row.full;
                steps.push_back(s);
                continue;
            }

            typed += key;
            row.receive(echo_of(string(1, key)));
            steps.resize(1 + (size_t)t->input_ringbuf.elems);
            ASSERT_EQ(row.text, steps.back().row.text) << prompt << typed;
            ASSERT_EQ(row.col, steps.back().row.col) << prompt << typed;
            ASSERT_EQ(row.rows_above, 0) << prompt << typed;
        }

        ASSERT_EQ(t->input_ringbuf.elems, 0u);
    }
}

/*
 * We say 80 columns to the programs, but the other side can have more of them,
 * as any window has. Then, after 80 the row is not full, and the text goes on.
 */
TEST_F(serial_tty_test, erase_on_a_wider_terminal)
{
    for (int prompt_len : { 0, 40, 79, 80, 81 }) {
        for (int len = 1; len <= 45; len++) {
            for (bool one_by_one : { true, false }) {

                const string prompt((size_t)prompt_len, 'P');
                const string line = string((size_t)len - 1, 'x') + "\x01";
                remote_row row(132), expected(132);

                row.receive(sent_by_write("\r" + prompt));
                expected = row;
                row.receive(echo_of(line));
                row.receive(
                    echo_of(one_by_one ? string(line.size(), 0x7f) : "\x15")
                );

                ASSERT_EQ(row.text, expected.text) << prompt_len << ", " << len;
                ASSERT_EQ(row.col, expected.col) << prompt_len << ", " << len;
                ASSERT_EQ(row.rows_above, 0);
            }
        }
    }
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

/* What goes out to undo each echo. It depends on the column where it began */
TEST_F(serial_tty_test, the_bytes_that_undo_an_echo)
{
    const string cell = "\b \b";
    const string last_cell = "\033[80G\033[K";

    const struct {
        string text;            /* from the beginning of a row */
        string echo;
        string undone;
    } cases[] = {

        { "",               "a",     cell                },
        { "abc",            "^A",    cell + cell         },
        { "abc",            "\xc3",  cell                },

        /* The last column, and after it */
        { string(79, 'x'),  "a",     last_cell           },
        { string(78, 'x'),  "^A",    last_cell + cell    },
        { string(80, 'x'),  "a",     cell                },

        /* Tabs. In the last column, they have no cells */
        { "",               "\t",    string(8, '\b')     },
        { "abc",            "\t",    string(5, '\b')     },
        { string(72, 'x'),  "\t",    string(7, '\b')     },
        { string(79, 'x'),  "\t",    ""                  },
        { string(80, 'x'),  "\t",    ""                  },

        /* What goes back. In the first column, a backspace does nothing */
        { "",               "\b",    ""                  },
        { "abc",            "\b",    "\033[1C"           },
        { string(80, 'x'),  "\b",    "\033[81G"          },
        { "",               "\r",    ""                  },
        { "abc",            "\r",    "\033[3C"           },
        { string(79, 'x'),  "\r",    "\033[79C"          },
        { string(80, 'x'),  "\r",    "\033[81G"          },

        /* What goes down */
        { "abc",            "\v",    "\033[A"            },
        { "abc",            "\f",    "\033[A"            },

        /* What does nothing, or can do anything */
        { "abc",            "\a",    ""                  },
        { "abc",            "\x7f",  ""                  },
        { "abc",            "\x0e",  ""                  },
        { "abc",            "\033",  ""                  },

        /* The column is not known */
        { "\033[mabc",      "a",     cell                },
        { "\033[mabc",      "\t",    "\b"                },
        { "\033[mabc",      "\b",    "\033[C"            },
        { "\033[mabc",      "\r",    ""                  },
    };

    for (const auto &c : cases) {

        u16 val;

        sent_by_write("\r" + c.text);
        val = t->tintf->echo(t->tstate,
                             c.echo.data(),
                             c.echo.size(),
                             &t->curr_color);

        ASSERT_EQ(sent(), c.echo) << "text: '" << c.text << "'";
        ASSERT_EQ(!val, c.undone.empty()) << "text: '" << c.text << "'";
        t->tintf->undo_echo(t->tstate, &val, 1);
        ASSERT_EQ(sent(), c.undone)
            << "text: '" << c.text << "', echo: '" << c.echo << "'";
    }
}

/* Any value does no more than that, also when the terminal did not make it */
TEST_F(serial_tty_test, any_value_can_be_given_back)
{
    for (int col : { 0, 1, 40, 79, 80 }) {
        for (u32 val = 0; val <= 0xffff; val++) {

            const u16 val16 = (u16)val;
            string bytes;

            sent_by_write("\r" + string((size_t)col, 'x'));
            t->tintf->undo_echo(t->tstate, &val16, 1);
            bytes = sent();
            ASSERT_LE(bytes.size(), 14u) << hex << val;

            /* It never goes on a new row, and it writes nothing but spaces */
            ASSERT_EQ(bytes.find_first_of("\r\n\t"), string::npos);
            ASSERT_EQ(bytes.find('x'), string::npos);
        }
    }
}
