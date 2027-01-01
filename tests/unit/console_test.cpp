/* SPDX-License-Identifier: BSD-2-Clause */
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cassert>
#include <iostream>
#include <vector>
#include <string>
#include <random>
#include <memory>
#include <map>
#include <set>
#include <deque>
#include <algorithm>
#include <functional>

#include <sys/ioctl.h>

#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include "fake_funcs_utils.h"
#include "kernel_init_funcs.h"
#include "mocking.h"

extern "C" {
    #include <tilck/kernel/term.h>
    #include <tilck/kernel/tty_struct.h>
    #include <tilck/kernel/test/tty_test.h>
    #include <tilck/kernel/term_aux.h>
    #include <tilck/kernel/ringbuf.h>
    #include <tilck/kernel/sched.h>
    #include <tilck/kernel/process.h>
    #include <tilck/kernel/process_int.h>
    #include <tilck/kernel/errno.h>
    #include <tilck/kernel/io_cursor.h>
    #include <tilck/kernel/fs/devfs.h>
    #include <tilck/kernel/hal.h>
    #include <tilck/kernel/kmalloc_debug.h>
    #include <tilck/common/color_defs.h>
    #include <tilck/common/printk.h>
    #include <tilck/mods/tracing.h>

    /* Fault-injection knob of the arch_user_copy() fake (asm_fake_funcs.c). */
    void set_user_copy_fault(ulong lo, ulong hi, int fault_after);
}

using namespace std;
using namespace testing;

#define TEST_TERM_ROWS  5
#define TEST_TERM_COLS 20

static u16 test_video_framebuffer[TEST_TERM_ROWS][TEST_TERM_COLS];
static u16 cursor_row;
static u16 cursor_col;
static int cursor_color;          /* the foreground one, a VGA color */

/* Records the data passed to set_row() for the bottom row (see the
 * scroll_blanks_bottom_row_before_redraw test). */
static u16 captured_bottom_row[TEST_TERM_COLS];
static bool capture_bottom_set_row;
static bool cursor_enabled = true;

static void console_test_dump_char(int row, int col, bool safe)
{
    if (cursor_enabled && row == cursor_row && col == cursor_col) {

        printf("$");

    } else {

        char c = vgaentry_get_char(test_video_framebuffer[row][col]);

        if (safe) {
            if (!isprint(c))
                c = '.';
        }

        printf("%c", c);
    }
}

static void console_test_dump_screen(bool safe)
{
    printf("+");
    for (int j = 0; j < TEST_TERM_COLS; j++) {
        printf("-");
    }
    printf("+");
    printf("\n");

    for (int i = 0; i < TEST_TERM_ROWS; i++) {
        printf("|");
        for (int j = 0; j < TEST_TERM_COLS; j++) {
            console_test_dump_char(i, j, safe);
        }
        printf("|\n");
    }

    printf("+");
    for (int j = 0; j < TEST_TERM_COLS; j++) {
        printf("-");
    }
    printf("+");
    printf("\n");
}

static void check_screen_vs_expected(const char *exp_screen)
{
    const char *p = exp_screen;
    bool cursor_checked = false;

    /* Test check that expected screen border is correct */
    ASSERT_EQ(*p++, '\n');
    while (*p == ' ') p++;
    ASSERT_EQ(*p++, '+');
    for (int i = 0; i < TEST_TERM_COLS; i++) {
        ASSERT_EQ(*p++, '-');
    }
    ASSERT_EQ(*p++, '+');
    ASSERT_EQ(*p++, '\n');

    for (int i = 0; i < TEST_TERM_ROWS; i++) {

        while (*p == ' ') p++;
        ASSERT_EQ(*p++, '|');
        for (int j = 0; j < TEST_TERM_COLS; j++) {

            char have = vgaentry_get_char(test_video_framebuffer[i][j]);
            char expected = *p++;

            if (expected != '$') {

                if (cursor_enabled && cursor_row == i && cursor_col == j) {
                    /* We didn't expect the cursor, but it's there */
                    FAIL() << "Unexpected cursor at row " << i+1
                           << ", col " << j+1;
                }

                ASSERT_EQ(have, expected)
                    << "WRONG char at row " << i+1 << ", col " << j+1;

            } else {

                /* $ stands for the cursor */
                ASSERT_FALSE(cursor_checked)
                    << "BAD TEST: cannot have multiple cursors on the screen";

                ASSERT_TRUE(cursor_enabled);
                ASSERT_EQ(cursor_row, i) << "Cursor ROW does not match";
                ASSERT_EQ(cursor_col, j) << "Cursor COL does not match";
                cursor_checked = true;
            }
        }
        ASSERT_EQ(*p++, '|');
        ASSERT_EQ(*p++, '\n');
    }

    /* Test check that expected screen border is correct */
    while (*p == ' ') p++;
    ASSERT_EQ(*p++, '+');
    for (int i = 0; i < TEST_TERM_COLS; i++) {
        ASSERT_EQ(*p++, '-');
    }
    ASSERT_EQ(*p++, '+');
    ASSERT_EQ(*p++, '\n');
}

static void check_color_at(int row, int col, u8 expected_color)
{
    ASSERT_LT(row, TEST_TERM_ROWS);
    ASSERT_LT(col, TEST_TERM_COLS);

    u16 entry = test_video_framebuffer[row][col];
    u8 actual = vgaentry_get_color(entry);

    ASSERT_EQ(actual, expected_color)
        << "Color mismatch at row " << row << ", col " << col
        << " (fg=" << (int)get_color_fg(actual)
        << " bg=" << (int)get_color_bg(actual)
        << " vs expected fg=" << (int)get_color_fg(expected_color)
        << " bg=" << (int)get_color_bg(expected_color) << ")";
}

/*
 * What is drawn out of the screen fails the test, and is not written anywhere.
 *
 * That's what ASSERT_LT() does too, but a compiler cannot know it: a failed
 * check is what a function of gtest has returned, and that could also mean a
 * success. So, for GCC 13 there is a way to go on from there, with a row that
 * the array does not have, and with _FORTIFY_SOURCE that's a warning. FAIL() is
 * just a return.
 */
static void test_vi_set_char_at(u16 row, u16 col, u16 entry)
{
    if (row >= TEST_TERM_ROWS || col >= TEST_TERM_COLS)
        FAIL() << "cell out of the screen: " << row << ", " << col;

    test_video_framebuffer[row][col] = entry;
}

static void test_vi_set_row(u16 row, u16 *data, bool fpu_allowed)
{
    if (row >= TEST_TERM_ROWS)
        FAIL() << "row out of the screen: " << row;

    memcpy(&test_video_framebuffer[row],
           data,
           TEST_TERM_COLS * sizeof(u16));

    if (capture_bottom_set_row && row == TEST_TERM_ROWS - 1)
        memcpy(captured_bottom_row, data, TEST_TERM_COLS * sizeof(u16));
}

static void test_vi_clear_row(u16 row, u8 color)
{
    if (row >= TEST_TERM_ROWS)
        FAIL() << "row out of the screen: " << row;

    fill_n(test_video_framebuffer[row],
           TEST_TERM_COLS,
           make_vgaentry(' ', color));
}

static void test_vi_move_cursor(u16 row, u16 col, int color)
{
    ASSERT_LT(row, TEST_TERM_ROWS);
    ASSERT_LT(col, TEST_TERM_COLS);

    cursor_row = row;
    cursor_col = col;
    cursor_color = color;
}

static void test_vi_enable_cursor()
{
    cursor_enabled = true;
}

static void test_vi_disable_cursor()
{
    cursor_enabled = false;
}

static const struct video_interface test_console_vi =
{
    test_vi_set_char_at,
    test_vi_set_row,
    test_vi_clear_row,
    test_vi_move_cursor,
    test_vi_enable_cursor,
    test_vi_disable_cursor,
    NULL, /* textmode_scroll_one_line_up */
    NULL, /* redraw_static_elements */
    NULL, /* disable_static_elems_refresh */
    NULL, /* enable_static_elems_refresh */
    NULL, /* set_term_size */
};

class console_test : public Test {
public:

    /* Rows of history beyond the screen: < 0 means the default */
    virtual int history_rows() {
        return -1;
    }

    virtual void init_first_term() {
        init_first_video_term(&test_console_vi,
                              TEST_TERM_ROWS,
                              TEST_TERM_COLS,
                              history_rows());
    }

    void SetUp() override {
        init_kmalloc_for_tests();
        alloc_trace_printk_buf();
        suppress_printk = true;
        init_first_term();

        /* What init_console() does next, with the interrupts disabled */
        disable_interrupts_forced();
        printk_flush_ringbuf();
        enable_interrupts_forced();

        suppress_printk = false;
        t = allocate_and_init_tty(1, false, 0);
        ASSERT_NE(t, nullptr);
    }

    void TearDown() override {
        __curr_term_intf = nullptr;
    }

    /* Changes of the termios, as tcsetattr() does them */
    void set_lflags(tcflag_t flags, bool enabled) {

        struct termios tio = t->c_term;

        if (enabled)
            tio.c_lflag |= flags;
        else
            tio.c_lflag &= ~flags;

        tty_set_termios(t, &tio);
    }

    void set_cc(int which, u8 c) {
        struct termios tio = t->c_term;
        tio.c_cc[which] = c;
        tty_set_termios(t, &tio);
    }

    size_t console_write(const char *buf, size_t n) {
        struct io_cursor c;
        io_cursor_kernel(&c, (void *)buf, n);
        return t->tintf->write(t->tstate, &c, &t->curr_color, false);
    }

    size_t console_write(const char *buf) {
        return console_write(buf, strlen(buf));
    }

    /*
     * What printk() does: a raw write, without the tty's escape parser, while
     * holding the drawing bit with the preemption disabled.
     */
    void console_write_raw(const char *buf, u8 color = DEFAULT_COLOR16) {

        ASSERT_FALSE(is_preemption_enabled());
        ASSERT_FALSE(printk_begin_drawing());
        t->tintf->write_raw(t->tstate, buf, strlen(buf), color);
        printk_end_drawing();
    }

    /* Writes the lines "row00", "row01", ... each one ending with CR LF */
    void write_numbered_rows(int count) {
        for (int i = 0; i < count; i++) {
            char buf[16];
            snprintf(buf, sizeof(buf), "row%02d\r\n", i);
            console_write(buf);
        }
    }

    void set_cursor_to(int row, int col) {
        char buf[16];
        int n = snprintf(buf, sizeof(buf), "\033[%d;%dH", row + 1, col + 1);
        console_write(buf, (size_t)n);
    }

    size_t drain_tty_input(char *out, size_t maxlen) {
        size_t count = 0;
        struct tty_input_elem e;
        while (count < maxlen && ringbuf_read_elem(&t->input_ringbuf, &e))
            out[count++] = (char)e.c;
        return count;
    }

    /*
     * The terminal as a new one, and the default termios with no input. ESC c
     * does the first thing only.
     */
    void reset_tty() {
        console_write("\033c");
        tty_reset_termios(t);
        tty_inbuf_reset(t);
    }

    /* Inject one input byte as if typed (drives the tty line discipline). */
    void feed_key(u8 c) {
        struct key_event ke = {};
        ke.pressed = true;
        ke.print_char = (char)c;
        tty_send_keyevent(t, ke);
    }

    /*
     * Pre-fill the screen with a known pattern so erase/insert/delete tests
     * can see the effect clearly. Uses uppercase letters, one per cell,
     * wrapping A..Z..A.. The last cell is intentionally left blank so the
     * cursor advance at the end of the fill doesn't trigger a scroll.
     */
    void fill_screen_pattern() {
        /*
         * Emit all cells in ONE write so the vterm's end-of-write move_cursor
         * call sees a safe position (the last cell is skipped for that reason).
         */
        const int last = TEST_TERM_ROWS * TEST_TERM_COLS - 1;
        char buf[TEST_TERM_ROWS * TEST_TERM_COLS];
        for (int i = 0; i < last; i++)
            buf[i] = (char)('A' + (i % 26));
        console_write(buf, (size_t)last);
        console_write("\033[1;1H");
    }

public:
    struct tty *t;
};

TEST_F(console_test, hello)
{
    console_write("hello");
    console_test_dump_screen(true);
    check_screen_vs_expected(R"(
      +--------------------+
      |hello$              |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, wraparound)
{
    console_write("this is a longer string which will wrap around");
    console_test_dump_screen(true);
    check_screen_vs_expected(R"(
      +--------------------+
      |this is a longer str|
      |ing which will wrap |
      |around$             |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, cursor_move)
{
    console_write("this is a longer string which will wrap around");
    console_write("\033[1;1H");
    console_test_dump_screen(true);
    check_screen_vs_expected(R"(
      +--------------------+
      |$his is a longer str|
      |ing which will wrap |
      |around              |
      |                    |
      |                    |
      +--------------------+
   )");
}

/* =============================================================== */
/* Cluster 1: default-state control characters                     */
/* =============================================================== */

TEST_F(console_test, ctrl_cr)
{
    console_write("abc\r");
    check_screen_vs_expected(R"(
      +--------------------+
      |$bc                 |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, ctrl_lf_no_onlcr)
{
    t->c_term.c_oflag &= ~(tcflag_t)(OPOST | ONLCR);
    console_write("abc\n");
    check_screen_vs_expected(R"(
      +--------------------+
      |abc                 |
      |   $                |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, ctrl_lf_with_onlcr)
{
    /* OPOST|ONLCR are set in default_termios */
    console_write("abc\n");
    check_screen_vs_expected(R"(
      +--------------------+
      |abc                 |
      |$                   |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, ctrl_backspace)
{
    /* '\b' only moves the cursor; does not erase. */
    console_write("abc\b");
    check_screen_vs_expected(R"(
      +--------------------+
      |ab$                 |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, ctrl_tab)
{
    /* tabsize is 8; tab from col 0 advances cursor to col 8. */
    console_write("\t");
    check_screen_vs_expected(R"(
      +--------------------+
      |        $           |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, ctrl_form_feed)
{
    /* '\f' is treated as a raw linefeed: move down, preserve col. */
    console_write("abc\f");
    check_screen_vs_expected(R"(
      +--------------------+
      |abc                 |
      |   $                |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, ctrl_vertical_tab)
{
    console_write("abc\v");
    check_screen_vs_expected(R"(
      +--------------------+
      |abc                 |
      |   $                |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, ctrl_bell_ignored)
{
    console_write("a\ab");
    check_screen_vs_expected(R"(
      +--------------------+
      |ab$                 |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, ctrl_so_si_switch_charset)
{
    /*
     * Default tables: G0 = ASCII (identity), G1 = graphics (box-drawing).
     * SO (\016) selects G1, SI (\017) selects G0. The character 'q' is
     * an identity under G0 but is a different glyph under G1.
     */
    console_write("q");        /* (0,0): 'q' under G0 */
    console_write("\016q");    /* SO + q => G1 translation at (0,1) */
    console_write("\017q");    /* SI + q => back to G0 at (0,2) */

    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][0]), 'q');
    ASSERT_NE(vgaentry_get_char(test_video_framebuffer[0][1]), 'q');
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][2]), 'q');
}

/*
 * The control characters that have no function on a terminal do nothing. In the
 * output of a program they are not keys, no matter what the termios say.
 */
TEST_F(console_test, ctrl_chars_without_a_function_are_ignored)
{
    const string with_function = "\b\t\n\v\f\r\016\017\033";
    string text = "a";

    for (int c = 0; c < 32; c++) {
        if (with_function.find((char)c) == string::npos)
            text += (char)c;
    }

    ASSERT_EQ(text.size(), 1u + 32 - with_function.size());
    text += "\x7f" "b";

    /* As they are by default, all disabled, all the same one */
    for (int cc : {-1, 0, 1, 0x7f}) {

        if (cc >= 0)
            memset(t->c_term.c_cc, cc, sizeof(t->c_term.c_cc));

        console_write("\033[2J\033[1;1H");
        console_write(text.c_str(), text.size());
        console_write("\016");
        console_write(text.substr(1, text.size() - 2).c_str(),
                      text.size() - 2);
        console_write("\017");

        check_screen_vs_expected(R"(
          +--------------------+
          |ab$                 |
          |                    |
          |                    |
          |                    |
          |                    |
          +--------------------+
       )");
    }
}

/* =============================================================== */
/* Cluster 2: cursor-movement CSI sequences                        */
/* =============================================================== */

TEST_F(console_test, csi_cuu_cud_cuf_cub)
{
    /* Start at (0,0), down 2, right 5 -> (2,5)
     * -> up 1 -> (1,5) -> left 3 -> (1,2) */
    console_write("\033[2B");   /* CUD: down 2 */
    console_write("\033[5C");   /* CUF: right 5 */
    console_write("\033[A");    /* CUU: up 1 (default param) */
    console_write("\033[3D");   /* CUB: left 3 */
    check_screen_vs_expected(R"(
      +--------------------+
      |                    |
      |  $                 |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, csi_cuu_clamp_at_top)
{
    console_write("\033[99A");  /* way more than 5 rows */
    check_screen_vs_expected(R"(
      +--------------------+
      |$                   |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, csi_cuf_clamp_at_right)
{
    /* move right by a huge amount; clamps at col 19 */
    console_write("\033[99C");
    check_screen_vs_expected(R"(
      +--------------------+
      |                   $|
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, csi_cup_H_explicit_and_default)
{
    console_write("\033[3;5H");  /* CUP row 3, col 5 (1-based) -> (2, 4) */
    console_write("x");
    console_write("\033[H");     /* CUP with no params -> (0, 0) */
    check_screen_vs_expected(R"(
      +--------------------+
      |$                   |
      |                    |
      |    x               |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, csi_cup_f_equivalent_to_H)
{
    console_write("\033[2;4fZ");  /* `f` is alias for `H` */
    check_screen_vs_expected(R"(
      +--------------------+
      |                    |
      |   Z$               |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, csi_cha_G_and_backtick_same)
{
    /* Write 'X' at row 0 col 5 via CHA (G),
     * then 'Y' at row 0 col 15 via HPA (`). */
    console_write("\033[6GX");
    console_write("\033[16`Y");
    check_screen_vs_expected(R"(
      +--------------------+
      |     X         Y$   |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, csi_vpa_d)
{
    /* Move to row 3 (1-based) keeping col 0, write 'X'. */
    console_write("\033[3dX");
    check_screen_vs_expected(R"(
      +--------------------+
      |                    |
      |                    |
      |X$                  |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, csi_cpl_F_at_top_clamps)
{
    /*
     * CPL (F) should clamp at row 0 when already at the top. Used to wrap
     * to the bottom row because the helper used unsigned arithmetic on a
     * negative delta.
     */
    set_cursor_to(0, 5);
    console_write("\033[F");
    console_write("X");
    check_screen_vs_expected(R"(
      +--------------------+
      |X$                  |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, csi_cpl_F_partial_clamp)
{
    /*
     * Cursor at row 2, CPL 5 (more than rows above): clamp at row 0.
     */
    set_cursor_to(2, 7);
    console_write("\033[5F");
    console_write("Y");
    check_screen_vs_expected(R"(
      +--------------------+
      |Y$                  |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, csi_cnl_cpl_EF)
{
    /* CNL(E) moves down N and col=0; CPL(F) moves up N and col=0. */
    console_write("\033[3;5HX"); /* (2,4) = X, cursor (2,5) */
    console_write("\033[E");     /* down 1, col 0 -> (3, 0) */
    console_write("A");
    console_write("\033[2F");    /* up 2, col 0 -> (1, 0) */
    console_write("B");
    check_screen_vs_expected(R"(
      +--------------------+
      |                    |
      |B$                  |
      |    X               |
      |A                   |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, csi_hpr_vpr_ae)
{
    /* a = HPR move right N cols; e = VPR move down N rows. */
    console_write("\033[3a");   /* right 3 -> (0, 3) */
    console_write("X");          /* write X at (0,3), cursor (0,4) */
    console_write("\033[2e");   /* down 2 -> (2, 4) */
    console_write("Y");          /* write Y at (2,4), cursor (2,5) */
    check_screen_vs_expected(R"(
      +--------------------+
      |   X                |
      |                    |
      |    Y$              |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, csi_save_restore_cursor_su)
{
    console_write("ab");
    console_write("\033[s");       /* save */
    console_write("\033[4;10H");   /* jump far */
    console_write("Z");
    console_write("\033[u");       /* restore -> back where 'c' goes */
    console_write("c");
    check_screen_vs_expected(R"(
      +--------------------+
      |abc$                |
      |                    |
      |                    |
      |         Z          |
      |                    |
      +--------------------+
   )");
}

/* =============================================================== */
/* Cluster 3: erase (ED, EL, ECH)                                  */
/* =============================================================== */

TEST_F(console_test, csi_ed_0_J_clears_to_end_of_display)
{
    fill_screen_pattern();
    console_write("\033[2;5H");  /* cursor at (1, 4) */
    console_write("\033[0J");    /* erase from cursor to end of display */
    /* row 0 intact; row 1 cleared from col 4 on; rows 2-4 cleared */
    check_screen_vs_expected(R"(
      +--------------------+
      |ABCDEFGHIJKLMNOPQRST|
      |UVWX$               |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, csi_ed_1_J_clears_to_start_of_display)
{
    fill_screen_pattern();
    console_write("\033[2;5H");  /* cursor at (1, 4) */
    console_write("\033[1J");    /* erase from start of display to cursor */
    ASSERT_EQ(cursor_row, 1);
    ASSERT_EQ(cursor_col, 4);
    console_write("\033[1;1H");  /* to see the cell where the cursor was */

    /*
     * Row 0 and the columns 0..4 of the row 1, "up to and including the active
     * presentation position" (ECMA-48, 8.3.39). The rest does not change.
     */
    check_screen_vs_expected(R"(
      +--------------------+
      |$                   |
      |     ZABCDEFGHIJKLMN|
      |OPQRSTUVWXYZABCDEFGH|
      |IJKLMNOPQRSTUVWXYZAB|
      |CDEFGHIJKLMNOPQRSTU |
      +--------------------+
   )");
}

TEST_F(console_test, csi_ed_2_J_clears_all)
{
    fill_screen_pattern();
    console_write("\033[3;5H");
    console_write("\033[2J");    /* erase whole display; cursor preserved */
    check_screen_vs_expected(R"(
      +--------------------+
      |                    |
      |                    |
      |    $               |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, csi_el_0_K_clears_to_eol)
{
    fill_screen_pattern();
    console_write("\033[2;5H");
    console_write("\033[0K");    /* clear current line from cursor to EOL */
    check_screen_vs_expected(R"(
      +--------------------+
      |ABCDEFGHIJKLMNOPQRST|
      |UVWX$               |
      |OPQRSTUVWXYZABCDEFGH|
      |IJKLMNOPQRSTUVWXYZAB|
      |CDEFGHIJKLMNOPQRSTU |
      +--------------------+
   )");
}

TEST_F(console_test, csi_el_1_K_clears_sol_to_cursor)
{
    fill_screen_pattern();
    console_write("\033[2;5H");
    console_write("\033[1K");  /* clear row 1 cols 0..4: ECMA-48, 8.3.41 */
    ASSERT_EQ(cursor_row, 1);
    ASSERT_EQ(cursor_col, 4);
    console_write("\033[1;1H");
    check_screen_vs_expected(R"(
      +--------------------+
      |$BCDEFGHIJKLMNOPQRST|
      |     ZABCDEFGHIJKLMN|
      |OPQRSTUVWXYZABCDEFGH|
      |IJKLMNOPQRSTUVWXYZAB|
      |CDEFGHIJKLMNOPQRSTU |
      +--------------------+
   )");
}

TEST_F(console_test, csi_el_2_K_clears_whole_line)
{
    fill_screen_pattern();
    console_write("\033[2;5H");
    console_write("\033[2K");   /* clear whole line */
    check_screen_vs_expected(R"(
      +--------------------+
      |ABCDEFGHIJKLMNOPQRST|
      |    $               |
      |OPQRSTUVWXYZABCDEFGH|
      |IJKLMNOPQRSTUVWXYZAB|
      |CDEFGHIJKLMNOPQRSTU |
      +--------------------+
   )");
}

TEST_F(console_test, csi_ech_X_erases_chars)
{
    fill_screen_pattern();
    console_write("\033[2;5H");
    console_write("\033[3X");   /* erase 3 chars from cursor */
    check_screen_vs_expected(R"(
      +--------------------+
      |ABCDEFGHIJKLMNOPQRST|
      |UVWX$  BCDEFGHIJKLMN|
      |OPQRSTUVWXYZABCDEFGH|
      |IJKLMNOPQRSTUVWXYZAB|
      |CDEFGHIJKLMNOPQRSTU |
      +--------------------+
   )");
}

/* =============================================================== */
/* Cluster 4: insert/delete (ICH, DCH, IL, DL)                     */
/* =============================================================== */

TEST_F(console_test, csi_ich_at_inserts_blanks)
{
    fill_screen_pattern();
    console_write("\033[2;5H");
    console_write("\033[3@");   /* insert 3 blanks; rest shifts */
    check_screen_vs_expected(R"(
      +--------------------+
      |ABCDEFGHIJKLMNOPQRST|
      |UVWX$  YZABCDEFGHIJK|
      |OPQRSTUVWXYZABCDEFGH|
      |IJKLMNOPQRSTUVWXYZAB|
      |CDEFGHIJKLMNOPQRSTU |
      +--------------------+
   )");
}

TEST_F(console_test, csi_dch_P_deletes_chars)
{
    fill_screen_pattern();
    console_write("\033[2;5H");
    console_write("\033[3P");
    /*
     * Row 1 starts as "UVWXYZABCDEFGHIJKLMN". Cursor at col 4 (Y).
     * DCH 3 deletes 3 chars at cursor: drop YZA, shift BCD..MN left, blank
     * the trailing 3 cells (cols 17..19).
     */
    check_screen_vs_expected(R"(
      +--------------------+
      |ABCDEFGHIJKLMNOPQRST|
      |UVWX$CDEFGHIJKLMN   |
      |OPQRSTUVWXYZABCDEFGH|
      |IJKLMNOPQRSTUVWXYZAB|
      |CDEFGHIJKLMNOPQRSTU |
      +--------------------+
   )");
}

TEST_F(console_test, csi_il_L_inserts_blank_lines)
{
    fill_screen_pattern();
    console_write("\033[2;1H");  /* cursor at (1, 0) */
    console_write("\033[2L");    /* insert 2 blank lines at cursor */
    check_screen_vs_expected(R"(
      +--------------------+
      |ABCDEFGHIJKLMNOPQRST|
      |$                   |
      |                    |
      |UVWXYZABCDEFGHIJKLMN|
      |OPQRSTUVWXYZABCDEFGH|
      +--------------------+
   )");
}

TEST_F(console_test, csi_dl_M_deletes_lines)
{
    fill_screen_pattern();
    console_write("\033[2;1H");
    console_write("\033[2M");   /* delete 2 lines from cursor; rest shifts up */
    check_screen_vs_expected(R"(
      +--------------------+
      |ABCDEFGHIJKLMNOPQRST|
      |$JKLMNOPQRSTUVWXYZAB|
      |CDEFGHIJKLMNOPQRSTU |
      |                    |
      |                    |
      +--------------------+
   )");
}

/* =============================================================== */
/* Cluster 5: scroll (SU, SD, DECSTBM)                             */
/* =============================================================== */

TEST_F(console_test, csi_su_S_scrolls_up)
{
    fill_screen_pattern();
    /* scroll up 2: top 2 rows gone, blanks at bottom */
    console_write("\033[2S");
    console_write("\033[1;1H");
    check_screen_vs_expected(R"(
      +--------------------+
      |$PQRSTUVWXYZABCDEFGH|
      |IJKLMNOPQRSTUVWXYZAB|
      |CDEFGHIJKLMNOPQRSTU |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, csi_sd_T_scrolls_down)
{
    fill_screen_pattern();
    /* scroll down 2: bottom 2 rows gone, blanks at top */
    console_write("\033[2T");
    console_write("\033[1;1H");
    check_screen_vs_expected(R"(
      +--------------------+
      |$                   |
      |                    |
      |ABCDEFGHIJKLMNOPQRST|
      |UVWXYZABCDEFGHIJKLMN|
      |OPQRSTUVWXYZABCDEFGH|
      +--------------------+
   )");
}

TEST_F(console_test, csi_scroll_region_r_invalid_ignored)
{
    /*
     * tty_csi_r_handler guards with s >= e and silently ignores. Use (5,2):
     * s = 4, e = 1 -> s > e -> no-op. Screen stays default.
     */
    console_write("\033[5;2r");
    console_write("X");
    check_screen_vs_expected(R"(
      +--------------------+
      |X$                  |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, csi_scroll_region_r_valid_homes_cursor)
{
    /*
     * set_scroll_region moves the cursor to (0, 0) as a side-effect.
     * Start with a non-zero cursor, issue a valid region, then verify
     * that the next write lands at (0, 0).
     */
    console_write("\033[3;5Habc");    /* cursor at (2, 7) */
    console_write("\033[2;4r");        /* set region rows 2..4 (1-based) */
    console_write("X");
    check_screen_vs_expected(R"(
      +--------------------+
      |X$                  |
      |                    |
      |    abc             |
      |                    |
      |                    |
      +--------------------+
   )");
}

/* =============================================================== */
/* Cluster 6: SGR (colors and attributes)                          */
/* =============================================================== */

TEST_F(console_test, sgr_reset_0)
{
    console_write("\033[31m");  /* set fg red */
    console_write("\033[0mX");  /* reset, write X */
    check_color_at(0, 0, DEFAULT_COLOR16);
}

TEST_F(console_test, sgr_no_params_equals_reset)
{
    console_write("\033[31m");  /* set fg red */
    console_write("\033[mX");   /* empty params == 0 == reset */
    check_color_at(0, 0, DEFAULT_COLOR16);
}

TEST_F(console_test, sgr_bold_1)
{
    /* Bold brightens fg: fg=7 (white) -> fg=15 (bright white). */
    console_write("\033[1mX");
    check_color_at(0, 0, make_color(COLOR_BRIGHT_WHITE, COLOR_BLACK));
}

TEST_F(console_test, sgr_reverse_7)
{
    /* Reverse swaps fg/bg. */
    console_write("\033[7mX");
    check_color_at(0, 0, make_color(COLOR_BLACK, COLOR_WHITE));
}

TEST_F(console_test, sgr_clear_bold_22)
{
    /* Bold then 22: bold cleared, fg back to non-bright. */
    console_write("\033[1;31mA");           /* bold + red */
    check_color_at(0, 0, make_color(COLOR_BRIGHT_RED, COLOR_BLACK));
    console_write("\033[22mB");             /* clear bold; red stays */
    check_color_at(0, 1, make_color(COLOR_RED, COLOR_BLACK));
}

TEST_F(console_test, sgr_clear_reverse_27)
{
    /* Reverse on, then 27: fg/bg back to normal. */
    console_write("\033[7;31;42mA");        /* reverse + red on green */
    check_color_at(0, 0, make_color(COLOR_GREEN, COLOR_RED));
    console_write("\033[27mB");             /* clear reverse */
    check_color_at(0, 1, make_color(COLOR_RED, COLOR_GREEN));
}

TEST_F(console_test, sgr_fg_colors_30_to_37)
{
    /* Expected fg after each SGR ESC[Nm for N in 30..37. */
    const u8 expected_fg[8] = {
        COLOR_BLACK, COLOR_RED, COLOR_GREEN, COLOR_YELLOW,
        COLOR_BLUE, COLOR_MAGENTA, COLOR_CYAN, COLOR_WHITE
    };
    for (int i = 0; i < 8; i++) {
        char seq[16];
        int n = snprintf(seq, sizeof(seq), "\033[%dmX", 30 + i);
        console_write(seq, (size_t)n);
        check_color_at(0, i, make_color(expected_fg[i], COLOR_BLACK));
    }
}

TEST_F(console_test, sgr_fg_bright_90_to_97)
{
    const u8 expected_fg[8] = {
        COLOR_BRIGHT_BLACK, COLOR_BRIGHT_RED, COLOR_BRIGHT_GREEN,
        COLOR_BRIGHT_YELLOW, COLOR_BRIGHT_BLUE, COLOR_BRIGHT_MAGENTA,
        COLOR_BRIGHT_CYAN, COLOR_BRIGHT_WHITE
    };
    for (int i = 0; i < 8; i++) {
        char seq[16];
        int n = snprintf(seq, sizeof(seq), "\033[%dmX", 90 + i);
        console_write(seq, (size_t)n);
        check_color_at(0, i, make_color(expected_fg[i], COLOR_BLACK));
    }
}

TEST_F(console_test, sgr_bg_colors_40_to_47)
{
    const u8 expected_bg[8] = {
        COLOR_BLACK, COLOR_RED, COLOR_GREEN, COLOR_YELLOW,
        COLOR_BLUE, COLOR_MAGENTA, COLOR_CYAN, COLOR_WHITE
    };
    for (int i = 0; i < 8; i++) {
        char seq[16];
        int n = snprintf(seq, sizeof(seq), "\033[%dmX", 40 + i);
        console_write(seq, (size_t)n);
        check_color_at(0, i, make_color(COLOR_WHITE, expected_bg[i]));
    }
}

TEST_F(console_test, sgr_bg_bright_100_to_107)
{
    const u8 expected_bg[8] = {
        COLOR_BRIGHT_BLACK, COLOR_BRIGHT_RED, COLOR_BRIGHT_GREEN,
        COLOR_BRIGHT_YELLOW, COLOR_BRIGHT_BLUE, COLOR_BRIGHT_MAGENTA,
        COLOR_BRIGHT_CYAN, COLOR_BRIGHT_WHITE
    };
    for (int i = 0; i < 8; i++) {
        char seq[16];
        int n = snprintf(seq, sizeof(seq), "\033[%dmX", 100 + i);
        console_write(seq, (size_t)n);
        check_color_at(0, i, make_color(COLOR_WHITE, expected_bg[i]));
    }
}

TEST_F(console_test, sgr_reset_fg_39)
{
    console_write("\033[31m");       /* fg red */
    console_write("\033[39mX");      /* reset fg to default */
    check_color_at(0, 0, DEFAULT_COLOR16);
}

TEST_F(console_test, sgr_reset_bg_49)
{
    console_write("\033[41m");       /* bg red */
    console_write("\033[49mX");      /* reset bg to default */
    check_color_at(0, 0, DEFAULT_COLOR16);
}

TEST_F(console_test, sgr_multiple_params)
{
    /* ESC[1;31;42m applies bold, fg=red, bg=green in one sequence. */
    console_write("\033[1;31;42mX");
    check_color_at(0, 0, make_color(COLOR_BRIGHT_RED, COLOR_GREEN));
}

TEST_F(console_test, sgr_unknown_param_is_noop)
{
    /* 99 is not in any handled range: current color is unchanged. */
    console_write("\033[99mX");
    check_color_at(0, 0, DEFAULT_COLOR16);
}

/*
 * SGR 38 and 48 set a color that is in the parameters after them: a number, or
 * three. Whatever that is, those are not attributes. ECMA-48 has `:` between a
 * parameter and what belongs to it (5.4.2), and most programs write `;`.
 */
TEST_F(console_test, sgr_colors_with_parameters)
{
    const struct {
        const char *params;
        u8 fg;
        u8 bg;
    } cases[] = {

        /* The first 16 of the 256 colors are the ones that we have */
        { "38;5;0",             COLOR_BLACK,          COLOR_BLUE         },
        { "38;5;2",             COLOR_GREEN,          COLOR_BLUE         },
        { "38;5;7",             COLOR_WHITE,          COLOR_BLUE         },
        { "38;5;8",             COLOR_BRIGHT_BLACK,   COLOR_BLUE         },
        { "38;5;9",             COLOR_BRIGHT_RED,     COLOR_BLUE         },
        { "38;5;15",            COLOR_BRIGHT_WHITE,   COLOR_BLUE         },
        { "48;5;0",             COLOR_RED,            COLOR_BLACK        },
        { "48;5;2",             COLOR_RED,            COLOR_GREEN        },
        { "48;5;11",            COLOR_RED,            COLOR_BRIGHT_YELLOW },
        { "38;5;3;48;5;6",      COLOR_YELLOW,         COLOR_CYAN         },
        { "38:5:2",             COLOR_GREEN,          COLOR_BLUE         },
        { "48:5:15",            COLOR_RED,            COLOR_BRIGHT_WHITE },

        /* The other ones change nothing */
        { "38;5;16",            COLOR_RED,            COLOR_BLUE         },
        { "48;5;255",           COLOR_RED,            COLOR_BLUE         },
        { "38;5;4294967296",    COLOR_RED,            COLOR_BLUE         },
        { "38;2;1;7;42",        COLOR_RED,            COLOR_BLUE         },
        { "48;2;0;0;0",         COLOR_RED,            COLOR_BLUE         },
        { "38:2:1:7:42",        COLOR_RED,            COLOR_BLUE         },
        { "48:2::1:7:42",       COLOR_RED,            COLOR_BLUE         },
        { "38;2;1;7;42;48;2;0;0;0", COLOR_RED,        COLOR_BLUE         },

        /* The parameters that come after them are the ones of others */
        { "38;5;2;1",           COLOR_BRIGHT_GREEN,   COLOR_BLUE         },
        { "38;5;100;32",        COLOR_GREEN,          COLOR_BLUE         },
        { "38;2;1;7;42;32",     COLOR_GREEN,          COLOR_BLUE         },
        { "38:5:2;1",           COLOR_BRIGHT_GREEN,   COLOR_BLUE         },
        { "38:2::0:0:0;7",      COLOR_BLUE,           COLOR_RED          },
        { "32;38;5;100;45",     COLOR_GREEN,          COLOR_MAGENTA      },

        /* Not complete, or of a kind that we don't know */
        { "38",                 COLOR_RED,            COLOR_BLUE         },
        { "38;5",               COLOR_RED,            COLOR_BLUE         },
        { "38;2;1",             COLOR_RED,            COLOR_BLUE         },
        { "38:5;7",             COLOR_BLUE,           COLOR_RED          },
        { "38;3;1;7;42",        COLOR_RED,            COLOR_BLUE         },
        { "48:4:1:7:42:0",      COLOR_RED,            COLOR_BLUE         },
        { "32;48;1;7",          COLOR_GREEN,          COLOR_BLUE         },

        /* The kind of an underline, that we don't have */
        { "4:3",                COLOR_RED,            COLOR_BLUE         },
        { "4:7;32",             COLOR_GREEN,          COLOR_BLUE         },
        { "4:0",                COLOR_RED,            COLOR_BLUE         },
    };

    for (const auto &c : cases) {
        console_write("\033c\033[31;44m");
        console_write((string("\033[") + c.params + "mX").c_str());
        EXPECT_EQ(vgaentry_get_color(test_video_framebuffer[0][0]),
                  make_color(c.fg, c.bg)) << "params: " << c.params;
    }

    /* Out of SGR, a parameter with another one inside has no meaning */
    console_write("\033c\033[3:3HX");
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][0]), 'X');
}

/* =============================================================== */
/* Cluster 7: ESC non-CSI sequences                                */
/* =============================================================== */

TEST_F(console_test, esc_c_RIS_full_reset)
{
    /* Put the terminal in a non-default state: colored text, moved cursor. */
    console_write("\033[31m");          /* fg red */
    console_write("\033[3;7Hhello");    /* move cursor + write */
    console_write("\033c");             /* RIS: full reset */
    console_write("X");                /* lands at (0,0) with default color */

    check_color_at(0, 0, DEFAULT_COLOR16);
    check_screen_vs_expected(R"(
      +--------------------+
      |X$                  |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, esc_D_IND_default_onlcr)
{
    /*
     * ESC D (IND) is index: cursor goes one line down, column preserved.
     * OPOST|ONLCR is termios output processing for raw '\n' bytes; IND
     * must bypass it.
     */
    console_write("ab");
    console_write("\033D");
    console_write("X");
    check_screen_vs_expected(R"(
      +--------------------+
      |ab                  |
      |  X$                |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, esc_D_IND_in_scroll_region_preserves_col)
{
    /*
     * IND at the last row of an active scroll region should scroll the
     * region up by one and leave the column unchanged. incr_row used to
     * call term_int_move_cur(t, t->r, 0) inside the scroll-region branch,
     * which clobbered the column.
     */
    fill_screen_pattern();
    console_write("\033[1;3r");      /* scroll region rows 0..2 */
    console_write("\033[3;6H");      /* cursor at (2, 5), last row of region */
    console_write("\033D");          /* IND: scroll region up by one */
    console_write("X");              /* X at (2, 5) */
    check_screen_vs_expected(R"(
      +--------------------+
      |UVWXYZABCDEFGHIJKLMN|
      |OPQRSTUVWXYZABCDEFGH|
      |     X$             |
      |IJKLMNOPQRSTUVWXYZAB|
      |CDEFGHIJKLMNOPQRSTU |
      +--------------------+
   )");
}

TEST_F(console_test, esc_D_IND_no_onlcr_preserves_col)
{
    /* Same as above but with ONLCR cleared: behavior is identical. */
    t->c_term.c_oflag &= ~(tcflag_t)(OPOST | ONLCR);
    console_write("ab");
    console_write("\033D");
    console_write("X");
    check_screen_vs_expected(R"(
      +--------------------+
      |ab                  |
      |  X$                |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, esc_M_RI_middle_moves_cursor_up)
{
    console_write("\033[3;5Hab");   /* cursor at (2, 6) */
    console_write("\033M");         /* RI: up one line (not at top) */
    console_write("X");
    check_screen_vs_expected(R"(
      +--------------------+
      |                    |
      |      X$            |
      |    ab              |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, esc_M_RI_top_scrolls)
{
    /* At top row, RI scrolls the content down by one row. */
    console_write("ABCDEFGHIJ");   /* row 0: "ABCDEFGHIJ" + spaces */
    console_write("\033[1;1H");    /* cursor back to (0, 0) */
    console_write("\033M");        /* RI at top: scroll down */
    /* Row 0 becomes blank, row 1 now has the original row 0 content. */
    check_screen_vs_expected(R"(
      +--------------------+
      |$                   |
      |ABCDEFGHIJ          |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

/* =============================================================== */
/* Cluster 8: character-set selection                              */
/* =============================================================== */

TEST_F(console_test, charset_g0_select_graphics)
{
    /* ESC ( 0 selects the graphics (line-drawing) table for G0. */
    console_write("q");           /* G0 = ASCII: renders 'q' */
    console_write("\033(0");      /* select graphics for G0 */
    console_write("q");           /* now 'q' maps to a box-drawing glyph */
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][0]), 'q');
    ASSERT_NE(vgaentry_get_char(test_video_framebuffer[0][1]), 'q');
}

TEST_F(console_test, charset_g0_select_ascii)
{
    /* Switch to graphics, then back to ASCII. */
    console_write("\033(0");
    console_write("q");              /* graphics */
    console_write("\033(B");         /* back to ASCII */
    console_write("q");              /* identity */
    ASSERT_NE(vgaentry_get_char(test_video_framebuffer[0][0]), 'q');
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][1]), 'q');
}

TEST_F(console_test, charset_g1_graphics_with_so)
{
    /*
     * G1 defaults to the graphics table. ESC ) 0 re-asserts that.
     * SO (0x0E) selects G1; SI (0x0F) selects G0.
     */
    console_write("\033)0");        /* set G1 = graphics */
    console_write("q");             /* still G0 = ASCII */
    console_write("\016q");         /* SO + q -> G1 graphics */
    console_write("\017q");         /* SI + q -> G0 ASCII */
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][0]), 'q');
    ASSERT_NE(vgaentry_get_char(test_video_framebuffer[0][1]), 'q');
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][2]), 'q');
}

TEST_F(console_test, charset_unknown_letter_noop)
{
    /* ESC ( U and ESC ( K are recognized but
     * leave the current table unchanged. */
    console_write("q");               /* ASCII 'q' */
    console_write("\033(U");          /* no-op */
    console_write("q");               /* still ASCII 'q' */
    console_write("\033(K");          /* no-op */
    console_write("q");               /* still ASCII 'q' */
    for (int i = 0; i < 3; i++)
        ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][i]), 'q');
}

/* =============================================================== */
/* Cluster 9: private CSI extensions                               */
/* =============================================================== */

TEST_F(console_test, csi_pvt_cursor_hide_show_25)
{
    console_write("\033[?25l");
    ASSERT_FALSE(cursor_enabled);
    console_write("\033[?25h");
    ASSERT_TRUE(cursor_enabled);
}

TEST_F(console_test, csi_pvt_c_is_ignored)
{
    /* ESC [ ? 6 c is a Linux-specific cursor hint;
     * handler returns early. */
    console_write("\033[?6c");
    console_write("X");
    check_screen_vs_expected(R"(
      +--------------------+
      |X$                  |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, csi_pvt_alt_buffer_1049)
{
    console_write("MAIN");            /* main: "MAIN", cursor (0, 4) */
    console_write("\033[?1049h");     /* enter alt buffer: snapshot is saved */
    console_write("\033[1;1HALT");    /* overwrite (0,0..2) with "ALT" */

    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][0]), 'A');
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][1]), 'L');
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][2]), 'T');

    console_write("\033[?1049l");     /* leave alt: snapshot restored */

    check_screen_vs_expected(R"(
      +--------------------+
      |MAIN$               |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

/* ECMA-48, 8.3.125 (SM): each of the parameters is a mode */
TEST_F(console_test, csi_pvt_with_many_modes)
{
    for (const char *modes : {"1049;25", "25;1049", "1;25;2004;1049;7777"}) {

        const string seq = string("\033[?") + modes;

        console_write("\033c" "MAIN\033[?25h");
        console_write((seq + "l").c_str());
        ASSERT_FALSE(cursor_enabled) << modes;

        console_write((seq + "h").c_str());
        console_write("\033[1;1HALT");
        ASSERT_TRUE(cursor_enabled) << modes;
        ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][0]), 'A');

        console_write((seq + "l").c_str());
        ASSERT_FALSE(cursor_enabled) << modes;
        ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][0]), 'M');
    }
}

/* =============================================================== */
/* Cluster 10: device status reports                               */
/* =============================================================== */

/*
 * The terminal's replies go in the tty's input ring without blocking and
 * without echo (tty_send_reply()). ECHO is turned off anyway, so that a
 * regression that echoed them would not also change what the screen shows
 * in the tests that only look at the input.
 */
class console_test_reply_path : public console_test {
public:
    void SetUp() override {
        console_test::SetUp();
        t->c_term.c_lflag &= ~(tcflag_t)ECHO;
    }
};

TEST_F(console_test_reply_path, dsr_cpr_6n_reports_cursor_position)
{
    console_write("\033[2;5H");     /* cursor at (1, 4); 1-based (2, 5) */
    console_write("\033[6n");       /* CPR */

    char buf[32] = {0};
    size_t n = drain_tty_input(buf, sizeof(buf) - 1);
    ASSERT_STREQ(buf, "\033[2;5R");
    ASSERT_EQ(n, 6u);
}

TEST_F(console_test_reply_path, dsr_status_5n_reports_ok)
{
    console_write("\033[5n");

    char buf[32] = {0};
    size_t n = drain_tty_input(buf, sizeof(buf) - 1);
    ASSERT_STREQ(buf, "\033[0n");
    ASSERT_EQ(n, 4u);
}

TEST_F(console_test_reply_path, csi_da_c_reports_vt102)
{
    console_write("\033[c");        /* device attributes query */

    char buf[32] = {0};
    size_t n = drain_tty_input(buf, sizeof(buf) - 1);
    ASSERT_STREQ(buf, "\033[?6c");
    ASSERT_EQ(n, 5u);
}

TEST_F(console_test_reply_path, reply_is_never_echoed)
{
    t->c_term.c_lflag |= ECHO;           /* echo on, as in a shell */
    console_write("AB\033[6nCD");

    check_screen_vs_expected(R"(
      +--------------------+
      |ABCD$               |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");

    char buf[32] = {0};
    drain_tty_input(buf, sizeof(buf) - 1);
    ASSERT_STREQ(buf, "\033[1;3R");
}

TEST_F(console_test_reply_path, reply_is_dropped_when_input_is_full)
{
    struct ringbuf *const rb = &t->input_ringbuf;
    struct tty_input_elem x = { 'x', false };

    /* Leave room for 5 bytes: the 6-byte reply does not fit */
    while (ringbuf_get_elems(rb) < rb->max_elems - 5)
        ASSERT_TRUE(ringbuf_write_elem(rb, &x));

    console_write("\033[6n");
    ASSERT_EQ(ringbuf_get_elems(rb), rb->max_elems - 5);

    /* With room for it, the whole reply goes in */
    ringbuf_reset(rb);
    console_write("\033[6n");
    ASSERT_EQ(ringbuf_get_elems(rb), 6u);
}

/*
 * The lock of the drawing comes after all the other ones, except the FPU's. So,
 * nobody acquires `lock` while drawing. This looks at each acquire of any lock:
 * the first one of a drawing is its own, and then the count of `lock` must not
 * grow up to the end of it.
 */
class not_while_drawing : public KernelSingleton {

    struct preempt_lock *const lock;
    u32 last_count = 0;

public:

    int wrong_acquires = 0;

    explicit not_while_drawing(struct preempt_lock *l) : lock(l) { }

    void debug_preempt_lock_acquired(struct preempt_lock *l) override {

        if (preempt_lock_is_held(&drawing_lock) && lock->count > last_count)
            wrong_acquires++;

        last_count = lock->count;
        KernelSingleton::debug_preempt_lock_acquired(l);
    }
};

/*
 * A query can be anywhere in a text, together with other ones. All the replies
 * go in the input, in the order of the queries, and each one is sent when the
 * draw unit with its query has ended.
 */
TEST_F(console_test_reply_path, replies_are_sent_after_the_drawing)
{
    string many_queries, many_replies;

    for (int i = 0; i < 50; i++) {
        many_queries += i % 2 ? "\033[6n" : "\033[c";
        many_replies += i % 2 ? "\033[1;1R" : "\033[?6c";
    }

    const struct {
        string text;
        string on_screen;
        string replies;
    } cases[] = {
        { "\033[6n", "", "\033[1;1R" },
        { "ab\033[5n", "ab", "\033[0n" },
        {
            "ab\033[6n\033[ccd\033[5n\033[6ne",
            "abcde",
            "\033[1;3R\033[?6c\033[0n\033[1;5R"
        },
        { "\033[4095;4095H\033[6n\033[H", "", "\033[5;20R" },
        { many_queries + "x", "x", many_replies },
    };

    not_while_drawing tty_lock(&t->tty_lock);

    for (const auto &c : cases) {
        for (bool can_sleep : { false, true }) {

            char buf[512] = {0};

            console_write("\033c");

            if (can_sleep)
                force_enable_preemption();

            EXPECT_EQ(console_write(c.text.data(), c.text.size()),
                      c.text.size());

            if (can_sleep)
                disable_preemption();

            drain_tty_input(buf, sizeof(buf) - 1);
            EXPECT_EQ(string(buf), c.replies);
            EXPECT_EQ(cursor_row, 0);
            EXPECT_EQ(cursor_col, c.on_screen.size());

            for (size_t i = 0; i < c.on_screen.size(); i++) {
                EXPECT_EQ(vgaentry_get_char(test_video_framebuffer[0][i]),
                          c.on_screen[i]);
            }
        }
    }

    /* The same for a query that is typed, with the echo as it is */
    console_write("\033c");
    set_lflags(ICANON | ECHOCTL, false);
    set_lflags(ECHO, true);

    for (char c : string("\033[6n"))
        feed_key((u8)c);

    char buf[32] = {0};
    drain_tty_input(buf, sizeof(buf) - 1);
    EXPECT_STREQ(buf, "\033[6\033[1;1Rn");
    EXPECT_EQ(tty_lock.wrong_acquires, 0);
}

/* =============================================================== */
/* Cluster 11: state-machine edge cases                            */
/* =============================================================== */

TEST_F(console_test, sm_esc_interrupts_csi)
{
    /*
     * Start a partial CSI (ESC [ 3), then send a new ESC before any final
     * byte. tty_pre_filter aborts the old sequence and starts fresh.
     */
    console_write("\033[3");         /* partial CSI */
    console_write("\033[1;1HX");     /* new CUP wins, write X at (0,0) */
    check_screen_vs_expected(R"(
      +--------------------+
      |X$                  |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, sm_unknown_csi_final_byte_silently_dropped)
{
    /* 'z' has no handler; the sequence is silently consumed. */
    console_write("\033[z");
    console_write("X");
    check_screen_vs_expected(R"(
      +--------------------+
      |X$                  |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, sm_byte_9b_is_not_csi)
{
    /*
     * 0x9b is CSI among the 8-bit controls of ECMA-48, but here it's the second
     * byte of many UTF-8 characters, as U+00DB: the text after it is just text.
     */
    console_write("\xc3\x9b" "123 hello");
    check_screen_vs_expected(R"(
      +--------------------+
      |??123 hello$        |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

/*
 * An escape sequence that the console does not know, or that means nothing for
 * it, is ignored as a whole, and the text after it is text.
 */
class console_test_ignored_seq : public console_test {
public:

    /* What a program writes: in one write, and then one byte at a time */
    void write_in_two_ways(const string &s, function<void()> check) {

        for (bool split : {false, true}) {

            console_write("\033c");

            for (size_t i = 0; i < s.size(); i += split ? 1 : s.size())
                console_write(s.data() + i, split ? 1 : s.size());

            check();
        }
    }

    void check_ignored(const string &seq) {

        write_in_two_ways("a" + seq + "text", [&]() {

            const string expected = "atext";

            for (int row = 0; row < TEST_TERM_ROWS; row++) {
                for (int col = 0; col < TEST_TERM_COLS; col++) {

                    const char c =
                        row == 0 && col < (int)expected.size()
                            ? expected[col]
                            : ' ';

                    ASSERT_EQ(test_video_framebuffer[row][col],
                              make_vgaentry(c, DEFAULT_COLOR16))
                        << "sequence: '" << seq << "', at row " << row
                        << ", col " << col;
                }
            }

            ASSERT_EQ(cursor_row, 0) << "sequence: '" << seq << "'";
            ASSERT_EQ(cursor_col, 5) << "sequence: '" << seq << "'";
            ASSERT_TRUE(cursor_enabled) << "sequence: '" << seq << "'";
            ASSERT_EQ(t->input_ringbuf.elems, 0u)
                << "reply for '" << seq << "'";
        });
    }
};

/*
 * ECMA-35, 13.2: an escape sequence is ESC, any number of intermediate bytes
 * from 0x20 to 0x2f, and one final byte from 0x30 to 0x7e.
 */
TEST_F(console_test_ignored_seq, esc_and_one_final_byte)
{
    const string known = "[]PX^_cDEM78H";

    for (char c = 0x30; c <= 0x7e; c++) {
        if (known.find(c) == string::npos)
            check_ignored(string("\033") + c);
    }
}

TEST_F(console_test_ignored_seq, esc_with_intermediate_bytes)
{
    const string seqs[] = {
        "#8", "*0", "+0", " F", "%@", "%G", "(A", ")A", "(%5", "$(C", "(((B",
        "#[", "#]", " P", "!c", "%D", string(100, ' ') + "M",
    };

    for (const string &s : seqs)
        check_ignored("\033" + s);
}

/*
 * ECMA-48, 5.6: the control strings OSC, DCS, APC, PM and SOS go on until ST,
 * which is ESC \. An OSC ends at a BEL too, as many programs write it.
 */
TEST_F(console_test_ignored_seq, control_strings)
{
    const string st = "\033\\";
    const string seqs[] = {
        "\033]0;my title\a", "\033]0;my title" + st, "\033]\a", "\033]" + st,
        "\033]8;;http://a.b/c?d=[e]" + st, "\033]0;caf\xc3\xa9\x9b\x7f\a",
        "\033]2;" + string(300, 'x') + "\a", "\033]0;a\r\n\t\b\v\016b\a",
        "\033Pq#0;2;0;0;0#0~~@@vv" + st, "\033P1$r0m\a[2J" + st, "\033P" + st,
        "\033_Gdata=ABC" + st, "\033^private\a" + st, "\033Xsos\a\r\n" + st,

        /* CAN and SUB cancel them, and any ESC ends them */
        "\033]0;title\030", "\033]\032", "\033Pabc\032", "\033_abc\030",
        "\033]0;title\033[m", "\033Pabc\033(B", "\033]\033]\a", "\033X\033=",
    };

    for (const string &s : seqs)
        check_ignored(s);
}

/*
 * initc and oc, in the terminal's entry in terminfo: they have a fixed length,
 * and nothing that ends them. The palette does not change.
 */
TEST_F(console_test_ignored_seq, palette)
{
    const string seqs[] = {
        "\033]R", "\033]P1ff0000", "\033]Pfabcdef", "\033]P7AAAAAA\033]R",
        "\033]P1ff\030", "\033]P1ff\033[m", "\033]P\033]R",
    };

    for (const string &s : seqs)
        check_ignored(s);

    /* rs1, what `tput reset` writes */
    write_in_two_ways("abc\033c\033]RX", [&]() {
        check_screen_vs_expected(R"(
          +--------------------+
          |X$                  |
          |                    |
          |                    |
          |                    |
          |                    |
          +--------------------+
       )");
    });
}

/* The first byte that is not one of its seven hex digits is text again */
TEST_F(console_test_ignored_seq, palette_without_all_of_its_digits)
{
    const struct {
        string text;
        string row;
    } cases[] = {
        { "\033]Phello world",     "hello world" },
        { "\033]P1ff00zz",         "zz"          },
        { "\033]P1ff000G",         "G"           },
        { "\033]P1ff0000zz",       "zz"          },
        { "\033]P1ff00001",        "1"           },
        { "\033]P@",               "@"           },
        { "\033]P1`a",             "`a"          },
        { "\033]P1ff:0000",        ":0000"       },
        { "\033]P x",              " x"          },
        { "\033]P1\xc3\xa9",       "??"          },
    };

    for (const auto &c : cases) {

        write_in_two_ways(c.text, [&]() {

            string s;

            for (u16 entry : test_video_framebuffer[0])
                s += (char)vgaentry_get_char(entry);

            EXPECT_EQ(s.substr(0, s.find_last_not_of(' ') + 1), c.row)
                << "text: '" << c.text << "'";
        });
    }
}

/*
 * A control character in the middle of a sequence does what it does anywhere,
 * and the sequence goes on. CAN and SUB cancel it: what comes next is text. The
 * same for a byte that cannot be in any sequence.
 */
TEST_F(console_test_ignored_seq, control_chars_in_a_sequence)
{
    const u8 plain = DEFAULT_COLOR16;
    const u8 red = make_color(COLOR_RED, DEFAULT_BG_COLOR);

    const struct {
        string text;
        string rows[2];
        u8 color;               /* of the character X */
    } cases[] = {
        { "ab\033[3\r1mX",             { "Xb",        ""   }, red   },
        { "ab\033[3\n1mX",             { "ab",        "X"  }, red   },
        { "ab\033[3\v1mX",             { "ab",        "  X"}, red   },
        { "ab\033[3\b1mX",             { "aX",        ""   }, red   },
        { "ab\033[3\t1mX",             { "ab      X", ""   }, red   },
        { "ab\033\r[31mX",             { "Xb",        ""   }, red   },
        { "ab\033[31\a\x01\x7f\x1fmX", { "abX",       ""   }, red   },
        { "ab\033[?\r25hX",            { "Xb",        ""   }, plain },
        { "ab\033(\rBX",               { "Xb",        ""   }, plain },
        { "ab\033]P1ff\r0000X",       { "Xb",        ""   }, plain },
        { "ab\033]P1\nff0000X",       { "ab",        "X"  }, plain },
        { "ab\033]P1ff\a\x7f" "0000X", { "abX",       ""   }, plain },
        { "ab\033#\n8X",               { "ab",        "X"  }, plain },
        { "ab\033[31\030mX",           { "abmX",      ""   }, plain },
        { "ab\033[31\032mX",           { "abmX",      ""   }, plain },
        { "ab\033\030X",               { "abX",       ""   }, plain },
        { "ab\033#\032X",              { "abX",       ""   }, plain },
        { "ab\033(\030X",              { "abX",       ""   }, plain },
        { "ab\033[3\xc3\xa9mX",        { "ab??mX",    ""   }, plain },
        { "ab\033\xc3\xa9X",           { "ab??X",     ""   }, plain },
    };

    for (const auto &c : cases) {

        write_in_two_ways(c.text, [&]() {

            for (int row = 0; row < 2; row++) {

                string s;

                for (u16 entry : test_video_framebuffer[row]) {

                    s += (char)vgaentry_get_char(entry);

                    if (s.back() == 'X') {
                        EXPECT_EQ(vgaentry_get_color(entry), c.color)
                            << "text: '" << c.text << "'";
                    }
                }

                EXPECT_EQ(s.substr(0, s.find_last_not_of(' ') + 1), c.rows[row])
                    << "text: '" << c.text << "', row " << row;
            }
        });
    }
}

/*
 * ECMA-48, 5.4: a CSI sequence has parameter bytes from 0x30 to 0x3f, and then
 * intermediate bytes from 0x20 to 0x2f, before its final byte. It's a private
 * one when it begins with one of < = > ?. We know some with ? and none of the
 * other ones, nor any with an intermediate byte: they are not the plain ones.
 */
TEST_F(console_test_ignored_seq, csi_with_other_bytes)
{
    const string seqs[] = {
        ">c", ">0c", "=c", "=1c", "?c", "5c", "1;2c",       /* DA and so on */
        ">4;2m", ">31m", "?31m", "=7m", "<7m", " m", "0 m", "7 m", "7!m",
        " q", "2 q", "!p", "\"p", "?25$p", "2$r", "<u", ">1u", "?1u",
        "3;3>H", "3?3H", "?2?J", "2 1J", "2 J", "2 @", "2$J", "  J", "?J",
        string(100, '3') + "J", string(80, ';') + "31m", string(100, ' ') + "J",
    };

    for (const string &s : seqs)
        check_ignored("\033[" + s);

    /* On a row with some text after the cursor, and with a color */
    for (const string &s : seqs) {

        console_write("\033cabcdef\033[1;3H\033[31m");
        console_write(("\033[" + s + "X").c_str());

        check_screen_vs_expected(R"(
          +--------------------+
          |abX$ef              |
          |                    |
          |                    |
          |                    |
          |                    |
          +--------------------+
       )");
        check_color_at(0, 2, make_color(COLOR_RED, DEFAULT_BG_COLOR));
    }
}

TEST_F(console_test, sm_param_bytes_overflow_recovers)
{
    /*
     * param_bytes[] is 64 bytes; write 70 params to trigger overflow. The
     * sequence is silently dropped and the filter returns to default. We
     * then reset the screen via CLR + HOME, and write X to confirm the
     * filter has recovered correctly.
     */
    std::string s = "\033[";
    for (int i = 0; i < 70; i++)
        s += "1;";
    s += "m";
    console_write(s.c_str(), s.size());

    console_write("\033[2J\033[1;1HX");
    check_screen_vs_expected(R"(
      +--------------------+
      |X$                  |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, sm_unknown_private_csi_extension)
{
    /* ESC [ ? <n> h/l where n isn't 25 or 1049 hits the default arm. */
    console_write("\033[?999h");
    console_write("X");
    check_screen_vs_expected(R"(
      +--------------------+
      |X$                  |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, sm_esc_interrupts_esc1)
{
    /* ESC then ESC (no intermediate): pre_filter in esc1 should restart. */
    console_write("\033\033[1;1HX");
    check_screen_vs_expected(R"(
      +--------------------+
      |X$                  |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, sm_esc_interrupts_unknown_esc)
{
    /*
     * ESC and an intermediate byte, with no final one: then another ESC starts
     * a fresh sequence.
     */
    console_write("\033#");
    console_write("\033[1;1HX");     /* new ESC aborts unknown, CUP+X */
    check_screen_vs_expected(R"(
      +--------------------+
      |X$                  |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, sm_esc_interrupts_charset_selection)
{
    /* ESC ( opens G0 charset state; a second ESC restarts. */
    console_write("\033(");              /* enter esc2_par0 */
    console_write("\033[1;1HX");          /* new ESC aborts, CUP + X */
    check_screen_vs_expected(R"(
      +--------------------+
      |X$                  |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, sm_esc_interrupts_g1_charset_selection)
{
    console_write("\033)");              /* enter esc2_par1 */
    console_write("\033[1;1HX");
    check_screen_vs_expected(R"(
      +--------------------+
      |X$                  |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, sm_interm_bytes_overflow_recovers)
{
    /* interm_bytes[] is 64 bytes; 70 intermediate bytes overflow. */
    std::string s = "\033[";
    for (int i = 0; i < 70; i++)
        s += ' ';
    s += "m";
    console_write(s.c_str(), s.size());

    console_write("\033[2J\033[1;1HX");
    check_screen_vs_expected(R"(
      +--------------------+
      |X$                  |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, scroll_blanks_bottom_row_before_redraw)
{
    /*
     * A newline at the bottom scrolls the screen up by one line. The ring slot
     * that becomes the new bottom row still holds the line that scrolled off
     * the top of the scrollback; the scroll must blank it before (re)drawing
     * it, or the redraw briefly shows that stale line. Fill the whole ring with
     * non-blank rows so the recycled slot is deterministically non-blank, then
     * capture what the next scroll draws for the bottom row: it must be blank.
     */
    /* > total_buffer_rows lines, so the ring buffer wraps around. */
    for (int i = 0; i < 1000; i++)
        console_write("XXXXXXXXXXXXXXXXXXX\r\n");

    capture_bottom_set_row = true;
    console_write("\n");
    capture_bottom_set_row = false;

    for (int j = 0; j < TEST_TERM_COLS; j++)
        ASSERT_EQ((char)vgaentry_get_char(captured_bottom_row[j]), ' ')
            << "bottom row col " << j << " redrawn with stale content";
}

/*
 * Direct tests of the video terminal's scrollback, exercised through the term
 * interface's scroll_up()/scroll_down() (keyboard-driven in production) rather
 * than escape sequences -- this whole path was previously uncovered. Each test
 * writes 14 numbered lines: the first five fill rows 0..4, the rest scroll, so
 * "row10".."row13" end up on screen with the cursor on the fresh bottom line.
 */
TEST_F(console_test, scrollback_scroll_up_and_down)
{
    for (int i = 0; i < 14; i++) {
        char buf[8];
        snprintf(buf, sizeof(buf), "row%02d\r\n", i);
        console_write(buf);
    }

    check_screen_vs_expected(R"(
      +--------------------+
      |row10               |
      |row11               |
      |row12               |
      |row13               |
      |$                   |
      +--------------------+
   )");

    /* One line back into history: the cursor hides, an older line appears. */
    t->tintf->scroll_up(t->tstate, 1);
    check_screen_vs_expected(R"(
      +--------------------+
      |row09               |
      |row10               |
      |row11               |
      |row12               |
      |row13               |
      +--------------------+
   )");

    /* Three more lines back. */
    t->tintf->scroll_up(t->tstate, 3);
    check_screen_vs_expected(R"(
      +--------------------+
      |row06               |
      |row07               |
      |row08               |
      |row09               |
      |row10               |
      +--------------------+
   )");

    /* Forward two lines. */
    t->tintf->scroll_down(t->tstate, 2);
    check_screen_vs_expected(R"(
      +--------------------+
      |row08               |
      |row09               |
      |row10               |
      |row11               |
      |row12               |
      +--------------------+
   )");

    /* Forward past the end clamps to the bottom; the cursor returns. */
    t->tintf->scroll_down(t->tstate, 100);
    check_screen_vs_expected(R"(
      +--------------------+
      |row10               |
      |row11               |
      |row12               |
      |row13               |
      |$                   |
      +--------------------+
   )");
}

TEST_F(console_test, scrollback_clamps_at_the_top)
{
    for (int i = 0; i < 14; i++) {
        char buf[8];
        snprintf(buf, sizeof(buf), "row%02d\r\n", i);
        console_write(buf);
    }

    /* Scroll far past the top: ts_set_scroll() clamps at the oldest line. */
    t->tintf->scroll_up(t->tstate, 1000);
    check_screen_vs_expected(R"(
      +--------------------+
      |row00               |
      |row01               |
      |row02               |
      |row03               |
      |row04               |
      +--------------------+
   )");

    /* Already clamped: scrolling up further is a no-op. */
    t->tintf->scroll_up(t->tstate, 10);
    check_screen_vs_expected(R"(
      +--------------------+
      |row00               |
      |row01               |
      |row02               |
      |row03               |
      |row04               |
      +--------------------+
   )");
}

TEST_F(console_test, scroll_up_then_new_output_snaps_to_bottom)
{
    for (int i = 0; i < 14; i++) {
        char buf[8];
        snprintf(buf, sizeof(buf), "row%02d\r\n", i);
        console_write(buf);
    }

    t->tintf->scroll_up(t->tstate, 5);   /* scroll into history */

    /* New output snaps the view back to the newest line. */
    console_write("new\r\n");
    check_screen_vs_expected(R"(
      +--------------------+
      |row11               |
      |row12               |
      |row13               |
      |new                 |
      |$                   |
      +--------------------+
   )");
}

TEST_F(console_test, pause_output_buffers_then_restart_redraws)
{
    console_write("\033[2J\033[1;1Hbefore");
    check_screen_vs_expected(R"(
      +--------------------+
      |before$             |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");

    /* While paused, output is processed into the buffer but not drawn. */
    t->tintf->pause_output(t->tstate);
    console_write("\r\nPAUSED");
    check_screen_vs_expected(R"(
      +--------------------+
      |before              |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");

    /* Restart redraws the whole buffer, revealing the buffered output. */
    t->tintf->restart_output(t->tstate);
    check_screen_vs_expected(R"(
      +--------------------+
      |before              |
      |PAUSED$             |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, secondary_term_alloc_init_dispose)
{
    term *t2 = t->tintf->alloc();
    ASSERT_NE(t2, nullptr);

    /* A non-first term gets the no-output video interface internally. */
    ASSERT_EQ(t->tintf->video_term_init(t2, &test_console_vi, 8, 30, -1), 0);

    struct term_params p;
    t->tintf->get_params(t2, &p);
    ASSERT_EQ(p.rows, 8);
    ASSERT_EQ(p.cols, 30);

    /* Writing to it exercises the buffer path (drawing is a no-op). */
    {
        struct io_cursor c;
        io_cursor_kernel(&c, (void *)"hi\r\nthere\r\n", 11);
        ASSERT_EQ(t->tintf->write(t2, &c, &t->curr_color, false), 11u);
    }

    t->tintf->dispose(t2);
    t->tintf->free(t2);
}

TEST_F(console_test, canon_erase_handles_caret_control_char)
{
    /* ESC echoes as "^[" (two cells); a single backspace must clear both. */
    feed_key(0x1B);
    check_screen_vs_expected(R"(
      +--------------------+
      |^[$                 |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");

    feed_key((u8)t->c_term.c_cc[VERASE]);
    check_screen_vs_expected(R"(
      +--------------------+
      |$                   |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

/*
 * Ctrl+C, Ctrl+\ and Ctrl+Z discard the input that nobody has read yet, unless
 * NOFLSH is set. Without ISIG, they are characters as any other.
 */
TEST_F(console_test, signal_chars_and_pending_input)
{
    static const int chars[] = { VINTR, VQUIT, VSUSP };

    for (int cc : chars) {

        const char ctrl_char = (char)t->c_term.c_cc[cc];
        char buf[16] = {0};
        size_t n;

        const auto type_all = [&]() {

            for (char c : string("abc") + ctrl_char + "def\n")
                feed_key((u8)c);

            n = drain_tty_input(buf, sizeof(buf));
        };

        type_all();
        ASSERT_EQ(string(buf, n), "def\n");
        tty_inbuf_reset(t);

        t->c_term.c_lflag |= NOFLSH;
        type_all();
        ASSERT_EQ(string(buf, n), "abcdef\n");
        tty_inbuf_reset(t);

        t->c_term.c_lflag &= ~(tcflag_t)ISIG;
        type_all();
        ASSERT_EQ(string(buf, n), string("abc") + ctrl_char + "def\n");
        tty_inbuf_reset(t);

        tty_reset_termios(t);
    }
}

/*
 * What programs get from the input of a terminal, with non-blocking handles.
 * The expected values are the ones of Linux, measured with a pseudo terminal.
 */
class console_test_read : public console_test {
public:

    struct devfs_handle h1 = {};
    struct devfs_handle h2 = {};

    void SetUp() override {
        console_test::SetUp();
        t->c_term.c_lflag &= ~(tcflag_t)ECHO;
        vfs_change_fl_flags(&h1, O_NONBLOCK, O_NONBLOCK);
        vfs_change_fl_flags(&h2, O_NONBLOCK, O_NONBLOCK);
    }

    void type(const string &s) {
        for (char c : s)
            feed_key((u8)c);
    }

    /* read() of up to `n` bytes. An error is returned as "error: <errno>" */
    string read_tty(struct devfs_handle *h, size_t n = 2048) {

        const int saved_count = get_preempt_disable_count();
        vector<char> buf(n);
        struct io_cursor c;
        ssize_t rc;

        io_cursor_kernel(&c, buf.data(), n);
        force_enable_preemption();         /* a task's context */
        rc = tty_read_int(t, h, &c);

        while (get_preempt_disable_count() < saved_count)
            disable_preemption();

        return rc < 0 ? "error: " + to_string(-rc) : string(buf.data(), rc);
    }

    const string nothing = "error: " + to_string(EAGAIN);
};

/* The rest of a line that a program has read in part is unread input as well */
TEST_F(console_test_read, signal_chars_discard_the_rest_of_a_line)
{
    for (int cc : { VINTR, VQUIT, VSUSP }) {

        const string ctrl_char(1, (char)t->c_term.c_cc[cc]);

        type("abcdef\n");
        EXPECT_EQ(read_tty(&h1, 2), "ab");
        type(ctrl_char);
        EXPECT_EQ(read_tty(&h1), nothing);
        type("x\n");
        EXPECT_EQ(read_tty(&h1), "x\n");

        /* The same without ICANON */
        set_lflags(ICANON, false);
        type("abc");
        EXPECT_EQ(read_tty(&h1, 1), "a");
        type(ctrl_char);
        EXPECT_EQ(read_tty(&h1, 1), nothing);
        set_lflags(ICANON | NOFLSH, true);

        type("abcdef\n");
        EXPECT_EQ(read_tty(&h1, 2), "ab");
        type(ctrl_char + "x\n");
        EXPECT_EQ(read_tty(&h1), "cdef\n");
        EXPECT_EQ(read_tty(&h1), "x\n");
        t->c_term.c_lflag &= ~(tcflag_t)NOFLSH;
    }
}

TEST_F(console_test_read, unread_input_is_of_the_terminal)
{
    type("abcdef\n");
    EXPECT_EQ(read_tty(&h1, 2), "ab");
    EXPECT_TRUE(tty_read_ready_int(t));
    EXPECT_EQ(read_tty(&h2, 2), "cd");
    EXPECT_EQ(read_tty(&h1), "ef\n");
    EXPECT_FALSE(tty_read_ready_int(t));
    EXPECT_EQ(read_tty(&h2), nothing);
    EXPECT_EQ(read_tty(&h1), nothing);
}

/*
 * What a program writes does not change what the others read, nor how. ESC c is
 * for the terminal: the termios, the input and the mode of the keyboard are not
 * a part of it. The tests of what it does there are the ones of the console.
 */
TEST_F(console_test_read, a_reset_of_the_terminal_does_not_touch_the_tty)
{
    struct termios saved = t->c_term;

    saved.c_iflag &= ~(tcflag_t)ICRNL;
    saved.c_oflag &= ~(tcflag_t)ONLCR;
    saved.c_lflag &= ~(tcflag_t)(ECHOE | ISIG);
    saved.c_cc[VEOL] = 'x';
    saved.c_cc[VERASE] = 'y';
    tty_set_termios(t, &saved);

    type("one\ntwoxthrey");
    console_write("\033[31mtext\033c");
    check_screen_vs_expected(R"(
      +--------------------+
      |$                   |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
    EXPECT_EQ(t->curr_color, DEFAULT_COLOR16);
    EXPECT_EQ(memcmp(&t->c_term, &saved, sizeof(saved)), 0);

    /* The lines, and the one that is being typed */
    type("ee\n");
    EXPECT_EQ(read_tty(&h1), "one\n");
    EXPECT_EQ(read_tty(&h1), "twox");
    EXPECT_EQ(read_tty(&h1), "three\n");
    EXPECT_EQ(read_tty(&h1), nothing);

    /* The scancodes, as they are, for who has asked for them */
    tty_set_medium_raw_mode(t, true);
    saved = t->c_term;
    type("ab");
    console_write("\033c");
    EXPECT_TRUE(t->mediumraw_mode);
    EXPECT_EQ(memcmp(&t->c_term, &saved, sizeof(saved)), 0);
    EXPECT_EQ(read_tty(&h1), "ab");
    EXPECT_EQ(read_tty(&h1), nothing);
}

/*
 * Without ICANON, VMIN says how many bytes a read() waits for, but it never
 * waits for more than it asks for, and it takes all that is there. The values
 * are the ones of Linux, measured with a pseudo terminal, but for the last row:
 * when VMIN is over 64, Linux returns 64 bytes, and not even as many as VMIN.
 */
TEST_F(console_test_read, vmin)
{
    const int blocking = 0;
    const int nonblock = O_NONBLOCK;

    const struct {
        u8 vmin;
        string typed;
        bool ready;                 /* what poll() and select() say */
        int flags;
        size_t n;                   /* how much each read() asks for */
        vector<string> reads;       /* what each read() gets */
    } cases[] = {
        { 1,   "",               false, nonblock, 64,  {nothing}          },
        { 1,   "abcdef",         true,  blocking, 64,  {"abcdef"}         },
        { 1,   "abcdef",         true,  blocking, 3,   {"abc", "def"}     },
        { 5,   "abc",            false, blocking, 3,   {"abc"}            },
        { 5,   "abc",            false, blocking, 2,   {"ab"}             },
        { 5,   "abc",            false, nonblock, 64,  {"abc", nothing}   },
        { 5,   "abcde",          true,  blocking, 64,  {"abcde"}          },
        { 5,   "abcdefgh",       true,  blocking, 64,  {"abcdefgh"}       },
        { 0,   "",               false, blocking, 64,  {""}               },
        { 0,   "",               false, nonblock, 64,  {""}               },
        { 0,   "abc",            true,  blocking, 64,  {"abc", ""}        },
        { 0,   "abc",            true,  nonblock, 64,  {"abc", ""}        },
        { 255, string(254, 'x'), false, nonblock, 9,   {string(9, 'x')}   },
        { 255, string(255, 'x'), true,  blocking, 256, {string(255, 'x')} },
    };

    set_lflags(ICANON, false);

    for (const auto &c : cases) {

        const string ctx = "VMIN: " + to_string(c.vmin) + ", " + c.typed +
                           ", n: " + to_string(c.n);

        tty_inbuf_reset(t);
        set_cc(VMIN, c.vmin);
        type(c.typed);
        EXPECT_EQ(tty_read_ready_int(t), c.ready) << ctx;
        vfs_change_fl_flags(&h1, O_NONBLOCK, c.flags);

        for (const string &s : c.reads)
            EXPECT_EQ(read_tty(&h1, c.n), s) << ctx;
    }
}

/* When a read() goes to sleep, something happens, once, and wakes it up */
class read_that_waits : public KernelSingleton {
public:

    function<void()> meanwhile;

    bool kcond_wait_sig_atomic(struct kcond *c,
                               struct preempt_lock *l,
                               u32 timeout_ticks) override {

        if (!meanwhile) {
            ADD_FAILURE() << "the read() waits again";
            abort();
        }

        preempt_lock_release(l);
        exchange(meanwhile, nullptr)();
        preempt_lock_acquire(l);
        return true;
    }
};

/*
 * A read() waits for VMIN bytes. Then O_NONBLOCK gets set on its open file, by
 * a process that shares it, and some bytes come, less than VMIN. It gets them,
 * and not an error: from Linux, measured with a pseudo terminal.
 */
TEST_F(console_test_read, nonblock_is_set_while_a_read_waits)
{
    for (const string s : { "a", "ab", "abcd", "abcdef" }) {

        read_that_waits w;

        set_lflags(ICANON, false);
        set_cc(VMIN, 4);
        vfs_change_fl_flags(&h1, O_NONBLOCK, 0);

        w.meanwhile = [&]() {
            vfs_change_fl_flags(&h1, O_NONBLOCK, O_NONBLOCK);
            type(s);
        };

        EXPECT_EQ(read_tty(&h1, 8), s);
        EXPECT_EQ(read_tty(&h1, 8), nothing);
    }
}

/*
 * A program that calls poll() or select() before each read() of just one byte,
 * as the `read` of a shell does. The handle is a blocking one: with the wrong
 * answer from tty_read_ready_int(), such a program waits forever.
 */
TEST_F(console_test_read, one_byte_at_a_time)
{
    string all;

    vfs_change_fl_flags(&h1, O_NONBLOCK, 0);
    type("hello");
    EXPECT_FALSE(tty_read_ready_int(t));
    type("\nabc\n");

    while (tty_read_ready_int(t))
        all += read_tty(&h1, 1);

    EXPECT_EQ(all, "hello\nabc\n");
}

TEST_F(console_test_read, lines_and_eof)
{
    const string eof(1, (char)t->c_term.c_cc[VEOF]);
    const string erase(1, (char)t->c_term.c_cc[VERASE]);

    type("ab\ncd\n");
    EXPECT_EQ(read_tty(&h1), "ab\n");
    EXPECT_EQ(read_tty(&h1, 1), "c");
    EXPECT_EQ(read_tty(&h1), "d\n");
    EXPECT_EQ(read_tty(&h1), nothing);

    /* An EOF ends a line, and is not in what a program reads */
    type("abc" + eof);
    EXPECT_EQ(read_tty(&h1, 2), "ab");
    EXPECT_EQ(read_tty(&h1), "c");
    EXPECT_EQ(read_tty(&h1), nothing);

    /* Right after the bytes that a read takes, it is not for the next one */
    type("abc" + eof);
    EXPECT_EQ(read_tty(&h1, 3), "abc");
    EXPECT_EQ(read_tty(&h1), nothing);

    type(eof + "x\n");
    EXPECT_EQ(read_tty(&h1), "");
    EXPECT_EQ(read_tty(&h1), "x\n");

    type("abc\n");
    EXPECT_EQ(read_tty(&h1, 3), "abc");
    EXPECT_EQ(read_tty(&h1), "\n");

    /* A line can be read, and is not editable anymore, only after its end */
    type("ab\ncd");
    EXPECT_EQ(read_tty(&h1, 1), "a");
    EXPECT_EQ(read_tty(&h1), "b\n");
    EXPECT_EQ(read_tty(&h1), nothing);
    type(erase + "e\n");
    EXPECT_EQ(read_tty(&h1), "ce\n");

    type("abc\n" + erase + "x\n");
    EXPECT_EQ(read_tty(&h1), "abc\n");
    EXPECT_EQ(read_tty(&h1), "x\n");
}

/*
 * A special character set to 0 is disabled: then a NUL, which can come from a
 * serial line, is a byte as any other. EOL and EOL2 are so by default.
 */
TEST_F(console_test_read, a_special_char_set_to_0_is_disabled)
{
    static const int all_chars[] = {
        VINTR, VQUIT, VSUSP, VERASE, VWERASE, VKILL, VEOF, VEOL, VEOL2,
        VSTART, VSTOP, VREPRINT, VDISCARD, VLNEXT,
    };

    const string line("ab\0cd\n", 6);

    for (int cc : all_chars) {

        t->c_term.c_cc[cc] = 0;
        type(line);
        EXPECT_EQ(read_tty(&h1), line) << "c_cc[" << cc << "] = 0";
        EXPECT_EQ(read_tty(&h1), nothing);

        tty_reset_termios(t);
        t->c_term.c_lflag &= ~(tcflag_t)ECHO;
    }
}

/* termios(3): EOL2 ends a line only with IEXTEN */
TEST_F(console_test_read, eol_and_eol2)
{
    t->c_term.c_cc[VEOL] = 'x';
    t->c_term.c_cc[VEOL2] = 'y';

    type("axbyc\n");
    EXPECT_EQ(read_tty(&h1), "ax");
    EXPECT_EQ(read_tty(&h1), "by");
    EXPECT_EQ(read_tty(&h1), "c\n");

    t->c_term.c_lflag &= ~(tcflag_t)IEXTEN;
    type("axbyc\n");
    EXPECT_EQ(read_tty(&h1), "ax");
    EXPECT_EQ(read_tty(&h1), "byc\n");
    EXPECT_EQ(read_tty(&h1), nothing);
}

/* There is always a place for the end of a line: what comes before is cut */
TEST_F(console_test_read, line_longer_than_the_buffer)
{
    const size_t max = t->input_ringbuf.max_elems;

    type(string(max + 10, 'a'));
    EXPECT_EQ(t->input_ringbuf.elems, max - 1);
    EXPECT_EQ(read_tty(&h1), nothing);
    type("\n");
    EXPECT_EQ(t->input_ringbuf.elems, max);
    EXPECT_EQ(read_tty(&h1), string(max - 1, 'a') + "\n");
    EXPECT_EQ(read_tty(&h1), nothing);
    type("x\n");
    EXPECT_EQ(read_tty(&h1), "x\n");

    /* Many lines, and the last one is the first with no place for its end */
    type("ab\n" + string(max, 'a') + "\n");
    EXPECT_EQ(read_tty(&h1), "ab\n");
    EXPECT_EQ(read_tty(&h1), string(max - 4, 'a') + "\n");
    EXPECT_EQ(read_tty(&h1), nothing);

    /* An erase makes room in it. An EOF is an end as any other */
    type(string(max + 10, 'a') + "\x7f" "bc\x04");
    EXPECT_EQ(read_tty(&h1), string(max - 2, 'a') + "b");
    EXPECT_EQ(read_tty(&h1), nothing);

    /* It's full of lines, and there is nobody that reads them */
    type(string(max, '\n') + "\na");
    EXPECT_EQ(t->input_ringbuf.elems, max);

    /* A reply is there with all of its bytes, or not at all */
    for (size_t room : { 4, 5 }) {
        tty_inbuf_reset(t);
        type(string(max - room, 'a'));
        tty_send_reply(t, "\033[0n", 4);
        EXPECT_EQ(t->input_ringbuf.elems, room == 4 ? max - 4 : max - 1);
    }
}

/*
 * A switch of ICANON. What was typed before it can be read at once in any case,
 * and nobody can erase it anymore. The values are the ones of Linux, measured
 * with a pseudo terminal.
 */
TEST_F(console_test_read, a_switch_of_icanon)
{
    const auto canon = [&](bool on) { set_lflags(ICANON, on); };
    const string kill(1, (char)t->c_term.c_cc[VKILL]);

    /* Typed without it, read with it */
    canon(false);
    type("abc");
    canon(true);
    EXPECT_TRUE(tty_read_ready_int(t));
    type("\x7f" + kill);
    EXPECT_EQ(read_tty(&h1, 2), "ab");
    EXPECT_EQ(read_tty(&h1), "c");
    EXPECT_EQ(read_tty(&h1), nothing);
    type("def\n");
    EXPECT_EQ(read_tty(&h1), "def\n");

    /* A line with no end yet */
    type("abc");
    EXPECT_FALSE(tty_read_ready_int(t));
    canon(false);
    EXPECT_TRUE(tty_read_ready_int(t));
    canon(true);
    EXPECT_TRUE(tty_read_ready_int(t));
    type("\x7f");
    EXPECT_EQ(read_tty(&h1), "abc");
    type("d\n");
    EXPECT_EQ(read_tty(&h1), "d\n");

    /* With nothing there, there is no line */
    canon(false);
    canon(true);
    EXPECT_FALSE(tty_read_ready_int(t));
    EXPECT_EQ(read_tty(&h1), nothing);
}

/*
 * The line that is being typed is not looked at again when other characters end
 * a line: that's for what is typed from there on. As on Linux.
 */
TEST_F(console_test_read, another_eol_and_the_line_that_is_being_typed)
{
    type("axb");
    set_cc(VEOL, 'x');
    EXPECT_FALSE(tty_read_ready_int(t));
    EXPECT_EQ(read_tty(&h1), nothing);

    type("\x7f\x7f\x7f" "cx");
    EXPECT_EQ(read_tty(&h1), "cx");
    EXPECT_EQ(read_tty(&h1), nothing);
}

/*
 * What was typed with some termios, and is read with others. The values are the
 * ones of Linux, measured with a pseudo terminal.
 */
TEST_F(console_test_read, what_was_typed_with_other_termios)
{
    /* The steps that are not a text to type: ICANON, VEOL and VEOF */
    static const string on = "<icanon>";
    static const string off = "<-icanon>";
    static const string eol_x = "<eol x>";
    static const string no_eol = "<no eol>";
    static const string eof_y = "<eof y>";
    static const string eof_4 = "<eof ^D>";
    static const string no_eof = "<no eof>";

    const map<string, function<void()>> termios = {
        { on,     [&] { set_lflags(ICANON, true); }  },
        { off,    [&] { set_lflags(ICANON, false); } },
        { eol_x,  [&] { set_cc(VEOL, 'x'); }         },
        { no_eol, [&] { set_cc(VEOL, 0); }           },
        { eof_y,  [&] { set_cc(VEOF, 'y'); }         },
        { eof_4,  [&] { set_cc(VEOF, 4); }           },
        { no_eof, [&] { set_cc(VEOF, 0); }           },
    };

    const struct {
        vector<string> steps;
        vector<string> reads;       /* what each read() gets */
        size_t n = 64;              /* how much each read() asks for */
    } cases[] = {

        /* With ICANON, and read without it. An end of file is a 0 there */
        { {"abc\4", off},                     {"abc\0"s}              },
        { {"\4", off},                        {"\0"s}                 },
        { {"abc\4def\n", off},                {"abc\0def\n"s}         },

        /* Without it, and read with ICANON. It's all one line */
        { {off, "abc", on},                   {"abc"}                 },
        { {off, "abc", on, "def\n"},          {"abc", "def\n"}        },
        { {off, "ab\ncd", on},                {"ab\ncd"}              },
        { {off, "a\4b", on},                  {"a\4b"}                },
        { {off, "ab\4", on},                  {"ab\4"}                },

        /* A 0 that comes last is an end of file, even if it was data */
        { {off, "ab\0"s, on},                 {"ab"}                  },
        { {off, "ab\0"s, on},                 {"ab"},               2 },
        { {off, "\0"s, on},                   {""}                    },
        { {off, "a\0b"s, on},                 {"a\0b"s}               },
        { {off, "a\0\0"s, on},                {"a\0"s}                },
        { {off, "ab\0"s, on, "c\n"},          {"ab", "c\n"}           },
        { {"ab\0"s, off, on},                 {"ab"}                  },

        /* With ICANON, and it's not on all the time. It's one line, again */
        { {"one\ntwo\n", off, on},            {"one\ntwo\n"}          },
        { {"one\ntwo\n", off, on},            {"one\nt", "wo\n"},   5 },
        { {"one\ntwo\n", off, on, "three\n"}, {"one\ntwo\n", "three\n"} },
        { {"one\ntwo\nabc", off, on},         {"one\ntwo\nabc"}       },
        { {"one\ntwo\n\4", off, on},          {"one\ntwo\n"}          },
        { {"one\n", off, "xy", on},           {"one\nxy"}             },
        { {"abc\4def\n", off, on},            {"abc\0def\n"s}         },
        { {"abc\4", off, "d", on},            {"abc\0d"s}             },
        { {"abc\4", off, on},                 {"abc"}                 },
        { {"abc\4", off, on},                 {"abc"},              3 },
        { {"abc\4\4", off, on},               {"abc\0"s}              },
        { {"\4", off, on},                    {""}                    },
        { {"\4\4", off, on},                  {"\0"s}                 },
        { {"\4", off, on, "x\n"},             {"", "x\n"}             },

        /* ICANON stays on: each line is what it was when it was typed */
        { {eol_x, "axb\n", no_eol},           {"ax", "b\n"}           },
        { {"axb\n", eol_x},                   {"axb\n"}               },
        { {"abc\4", eof_y},                   {"abc"}                 },
        { {eof_y, "aby", eof_4},              {"ab"}                  },
        { {"aby\n", eof_y},                   {"aby\n"}               },
        { {no_eof, "a\4b\n", eof_4},          {"a\4b\n"}              },
        { {"one\ntwo\n", on},                 {"one\n", "two\n"}      },
        { {"ab\0\n"s},                        {"ab\0\n"s}             },
        { {"ab\0\4"s},                        {"ab\0"s}               },
    };

    for (const auto &c : cases) {

        vector<string> reads;
        string s;

        tty_reset_termios(t);
        tty_inbuf_reset(t);
        set_lflags(ECHO, false);

        for (const string &step : c.steps) {
            if (termios.count(step))
                termios.at(step)();
            else
                type(step);
        }

        while ((s = read_tty(&h1, c.n)) != nothing)
            reads.push_back(s);

        EXPECT_EQ(reads, c.reads) << PrintToString(c.steps) << ", " << c.n;
    }

    /* The rest of a line, and the next one */
    tty_reset_termios(t);
    set_lflags(ECHO, false);
    type("abc\ndef\n");
    EXPECT_EQ(read_tty(&h1, 2), "ab");
    set_lflags(ICANON, false);
    set_lflags(ICANON, true);
    EXPECT_EQ(read_tty(&h1), "c\ndef\n");
    EXPECT_EQ(read_tty(&h1), nothing);
}

/*
 * The input of a terminal, as the programs see it. With ICANON: the lines that
 * can be read, each one with its end, and the one that is being typed. Without
 * it, just the bytes. A 0 at the end of a line is an end of file.
 */
struct input_model {

    const size_t max;       /* how many bytes the terminal can keep */
    const char eof;
    const char eol;         /* 0 if it's disabled */
    bool canon;
    deque<string> lines;    /* with ICANON */
    string line;
    string bytes;           /* without it */
    size_t vmin;

    size_t size() const {

        size_t tot = line.size() + bytes.size();

        for (const string &s : lines)
            tot += s.size();

        return tot;
    }

    bool is_end(char c) const {
        return canon && (c == '\n' || c == eof || (eol && c == eol));
    }

    /* For poll(). Without ICANON, VMIN counts, but 0 is as 1 */
    bool ready() const {
        return canon ? !lines.empty() : bytes.size() >= (vmin ? vmin : 1);
    }

    void switch_canon() {

        if (canon) {

            for (const string &s : lines)
                bytes += s;

            bytes += line;
            lines.clear();
            line.clear();

        } else if (!bytes.empty()) {

            lines.push_back(bytes);
            bytes.clear();
        }

        canon = !canon;
    }

    void add(char c) {

        /* The last place is only for an end */
        if (size() + !is_end(c) >= max)
            return;

        if (!canon) {
            bytes += c;
            return;
        }

        line += c == eof ? '\0' : c;

        if (is_end(c)) {
            lines.push_back(line);
            line.clear();
        }
    }

    void reply(const string &s) {
        if (size() + s.size() < max)
            for (char c : s)
                add(c);
    }

    void erase() {
        if (!line.empty())
            line.pop_back();
    }

    void erase_word() {
        line.erase(line.find_last_not_of(" \t") + 1);
        line.erase(line.find_last_of(" \t") + 1);
    }

    void flush() {
        lines.clear();
        line.clear();
        bytes.clear();
    }

    /* Is there nothing for a read() that does not wait? */
    bool must_wait() const {
        return canon ? lines.empty() : vmin && bytes.empty();
    }

    string read_bytes(size_t n) {
        const string res = bytes.substr(0, n);
        bytes.erase(0, res.size());
        return res;
    }

    /* A line, or a part of it. An EOF ends it, and is not a part of it */
    string read_line(size_t n) {

        string &first = lines.front();
        const size_t len = first.size() - (first.back() == '\0');
        const string res = first.substr(0, min(n, len));

        if (res.size() == len)
            lines.pop_front();
        else
            first.erase(0, res.size());

        return res;
    }
};

/*
 * Any sequence of what can happen to the input: keys, replies of the terminal,
 * a flush, a switch of ICANON, another VMIN, and two programs that read it, a
 * part of a line at a time or more. The buffer gets full, sometimes. After each
 * step, there must be something to read, or not, as in the model, and what a
 * program gets must be the same.
 */
TEST_F(console_test_read, any_sequence_of_operations)
{
    static const char text_keys[] = "aab  \tn"; /* and the 0 at the end */
    const string reply = "\033[0n";
    mt19937 rng(1);

    const auto rnd = [&](u32 n) { return (u32)rng() % n; };

    for (int i = 0; i < 100; i++) {

        input_model m = {
            t->input_ringbuf.max_elems,
            (char)t->c_term.c_cc[VEOF],
            i % 2 ? 'n' : '\0',
            true,
            {},
            {},
            {},
            1,
        };

        /* With ICANON, a key that erases. Without it, a byte as the others */
        const auto type_erase = [&](int cc, function<void()> erase) {

            const char key = (char)t->c_term.c_cc[cc];
            type(string(1, key));

            if (m.canon)
                erase();
            else
                m.add(key);
        };

        tty_inbuf_reset(t);
        set_lflags(ICANON, true);
        set_cc(VEOL, (u8)m.eol);
        set_cc(VMIN, (u8)m.vmin);

        for (int j = 0; j < 1000; j++) {

            const u32 what = rnd(100);
            const string ctx = "sequence " + to_string(i) + ", step " +
                               to_string(j) + ", what: " + to_string(what);

            if (what < 45) {

                const char key = text_keys[rnd(sizeof(text_keys))];
                type(string(1, key));
                m.add(key);

            } else if (what < 53) {

                const char key = rnd(4) ? '\n' : m.eof;
                type(string(1, key));
                m.add(key);

            } else if (what < 63) {

                type_erase(VERASE, [&] { m.erase(); });

            } else if (what < 66) {

                type_erase(VWERASE, [&] { m.erase_word(); });

            } else if (what < 68) {

                type_erase(VKILL, [&] { m.line.clear(); });

            } else if (what < 76) {

                tty_send_reply(t, reply.data(), reply.size());
                m.reply(reply);

            } else if (what < 78) {

                /* A long line, that often does not fit */
                for (u32 n = rnd(2 * TTY_INPUT_BS); n > 0; n--) {
                    type("x");
                    m.add('x');
                }

            } else if (what < 79) {

                if (rnd(2))
                    type(string(1, (char)t->c_term.c_cc[VINTR]));
                else
                    tty_inbuf_reset(t);

                m.flush();

            } else if (what < 82) {

                set_lflags(ECHO, !(t->c_term.c_lflag & ECHO));

            } else if (what < 85) {

                set_lflags(ICANON, !m.canon);
                m.switch_canon();

            } else if (what < 87) {

                m.vmin = rnd(8);
                set_cc(VMIN, (u8)m.vmin);

            } else {

                const size_t n = rnd(4) ? 1 + rnd(8) : 2 * TTY_INPUT_BS;
                const string exp = m.must_wait() ? nothing :
                                   m.canon ? m.read_line(n) : m.read_bytes(n);

                ASSERT_EQ(read_tty(rnd(2) ? &h1 : &h2, n), exp) << ctx;
            }

            ASSERT_EQ(tty_read_ready_int(t), m.ready()) << ctx;
            ASSERT_EQ(t->input_ringbuf.elems, m.size()) << ctx;
        }
    }
}

/*
 * A driver that can hold its bytes back, as the one of the serial ports does:
 * they stay in the port while the terminal does not want them. When it calls,
 * the driver's job is in the queue. That runs here when the test says it.
 */
class console_test_source : public console_test_read {
public:

    string port;            /* the bytes that have come and are still there */
    int calls = 0;

    void SetUp() override {
        console_test_read::SetUp();
        tty_set_input_source(t, &resume, this);
    }

    static void resume(void *ctx) {
        static_cast<console_test_source *>(ctx)->calls++;
    }

    void run_job() {

        size_t n = 0;

        while (n < port.size() && tty_wants_input(t))
            type(string(1, port[n++]));

        port.erase(0, n);
    }

    /*
     * How much the terminal takes from the driver. There is one place more, but
     * it's for the end of a line, and nobody knows what the next byte is.
     */
    size_t max_taken() {
        return t->input_ringbuf.max_elems - 1;
    }

    /* Many lines, more than what the terminal takes, by `extra` bytes */
    string lines_that_do_not_fit(size_t extra) {

        const size_t len = max_taken() + extra;
        string s;

        for (int i = 0; s.size() < len; i++)
            s += "line " + to_string(i) + "\n";

        s.resize(len);
        return s;
    }
};

TEST_F(console_test_source, one_call_for_each_refusal)
{
    const string all = lines_that_do_not_fit(100);
    string got;

    port = all;
    run_job();
    EXPECT_EQ(port, all.substr(all.size() - 100));

    /* It's still the same refusal, for a driver that asks more than once */
    run_job();
    EXPECT_EQ(port, all.substr(all.size() - 100));
    EXPECT_EQ(calls, 0);

    /* The first reader calls. Before the job runs, nobody else has to */
    got += read_tty(&h1, 5);
    EXPECT_EQ(calls, 1);
    got += read_tty(&h1, 1);
    EXPECT_EQ(calls, 1);

    run_job();
    EXPECT_EQ(port, all.substr(all.size() - 100 + got.size()));
    got += read_tty(&h1);
    EXPECT_EQ(calls, 2);

    while (tty_read_ready_int(t)) {
        run_job();
        got += read_tty(&h1);
    }

    /* The end of the last line has not been typed yet */
    port += "\n";
    run_job();
    got += read_tty(&h1);
    EXPECT_EQ(got, all + "\n");
}

TEST_F(console_test_source, no_call_without_a_refusal)
{
    port = lines_that_do_not_fit(0);
    run_job();
    EXPECT_EQ(port, "");

    read_tty(&h1);
    set_lflags(ECHO, false);
    tty_inbuf_reset(t);
    EXPECT_EQ(calls, 0);
}

/*
 * A line with no end that fills the buffer. There is nothing to wait for, as no
 * reader can make room: the terminal takes what comes, and drops it.
 */
TEST_F(console_test_source, a_long_line_does_not_stop_the_source)
{
    const size_t max = t->input_ringbuf.max_elems;
    const string kill(1, (char)t->c_term.c_cc[VKILL]);
    const string intr(1, (char)t->c_term.c_cc[VINTR]);
    const string too_long(max + 100, 'a');

    const struct {
        string end;             /* what is typed next */
        string line;            /* what a program gets */
    } cases[] = {
        { "\n",              string(max - 1, 'a') + "\n" },
        { kill + "bc\n",     "bc\n"                      },
        { intr + "bc\n",     "bc\n"                      },
    };

    for (const auto &c : cases) {

        port = too_long;
        run_job();
        EXPECT_EQ(port, "");
        EXPECT_EQ(read_tty(&h1), nothing);

        port = c.end;
        run_job();
        EXPECT_EQ(port, "");
        EXPECT_EQ(read_tty(&h1), c.line);
        EXPECT_EQ(calls, 0);
    }
}

/* What can make the terminal want some bytes that it has refused */
TEST_F(console_test_source, what_ends_a_refusal)
{
    const string intr(1, (char)t->c_term.c_cc[VINTR]);

    const struct {
        const char *what;
        function<void()> func;
    } cases[] = {
        { "a reader", [&] { read_tty(&h1); } },
        { "a flush", [&] { tty_inbuf_reset(t); } },
        { "a flush, after a signal", [&] { type(intr); } },
        { "another mode of the keyboard", [&] {
            tty_set_medium_raw_mode(t, false);
        } },
    };

    const auto refuse_one = [&](const char *what) {

        /* Without ICANON, what is typed can be read, also without its end */
        tty_reset_termios(t);
        tty_inbuf_reset(t);
        set_lflags(ICANON | ECHO, false);

        calls = 0;
        port = string(max_taken() + 1, 'a');
        run_job();
        ASSERT_EQ(port, "a") << what;
        ASSERT_EQ(calls, 0) << what;
    };

    for (const auto &c : cases) {
        refuse_one(c.what);
        c.func();
        EXPECT_EQ(calls, 1) << c.what;
        run_job();
        EXPECT_EQ(port, "") << c.what;
    }

    /*
     * The termios are a part of the question, so new ones make the driver ask
     * again. It's refused again, as there is still something to read.
     */
    refuse_one("new termios");
    set_lflags(ICANON, true);
    EXPECT_EQ(calls, 1);
    run_job();
    EXPECT_EQ(port, "a");
    EXPECT_EQ(read_tty(&h1), string(max_taken(), 'a'));
    EXPECT_EQ(calls, 2);
    run_job();
    EXPECT_EQ(port, "");
}

/*
 * Bytes that come at any time, two readers, and the job of the driver. It runs
 * when it's in the queue: after an interrupt, for new bytes, or after a call of
 * the terminal. Nothing is lost, and at the end nothing is left behind, in a
 * port that nobody looks at anymore.
 */
TEST_F(console_test_source, no_byte_is_lost_nor_forgotten)
{
    mt19937 rng(1);
    const auto rnd = [&](u32 n) { return (u32)rng() % n; };

    for (int i = 0; i < 100; i++) {

        string typed, got;
        bool raw = i % 2;
        bool irq = false;

        const auto read_some = [&]() {

            const string s = read_tty(rnd(2) ? &h1 : &h2, 1 + rnd(2000));

            if (s == nothing)
                return false;

            got += s;
            return true;
        };

        const auto run_job_if_queued = [&]() {

            const bool queued = irq || calls > 0;

            irq = false;
            calls = 0;

            if (queued)
                run_job();

            return queued;
        };

        set_lflags(ICANON, !raw);

        for (int j = 0; j < 300; j++) {

            switch (rnd(3)) {

                case 0: {
                    const string s = string(rnd(300), 'a') + "\n";
                    port += s;
                    typed += s;
                    irq = true;
                    break;
                }

                case 1:
                    run_job_if_queued();
                    break;

                case 2:
                    read_some();
                    break;
            }
        }

        while (run_job_if_queued() || read_some()) { }

        ASSERT_EQ(port, "") << "sequence " << i;
        ASSERT_EQ(got, typed) << "sequence " << i;
    }
}

TEST_F(console_test, canon_erase_full_arrow_key_sequence)
{
    /*
     * An UP-arrow arrives as the bytes ESC '[' 'A' and echoes "^[[A" (4 cells
     * over 3 bytes). Three backspaces (one per byte) must clear all four cells:
     * ESC is worth two, '[' and 'A' one each.
     */
    feed_key(0x1B);
    feed_key('[');
    feed_key('A');
    check_screen_vs_expected(R"(
      +--------------------+
      |^[[A$               |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");

    for (int i = 0; i < 3; i++)
        feed_key((u8)t->c_term.c_cc[VERASE]);

    check_screen_vs_expected(R"(
      +--------------------+
      |$                   |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, canon_tab_erase_is_exact)
{
    /*
     * A tab from column 0 advances to the next tab stop (8). Backspacing it
     * must put the cursor back exactly at column 0 in one step -- the term
     * stored the tab's width, so there is no walk-back heuristic to overshoot.
     */
    feed_key('\t');
    check_screen_vs_expected(R"(
      +--------------------+
      |        $           |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");

    feed_key((u8)t->c_term.c_cc[VERASE]);
    check_screen_vs_expected(R"(
      +--------------------+
      |$                   |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, canon_erase_stops_at_input_start)
{
    /*
     * With col_offset gone, the line discipline alone must stop erasing once
     * its input buffer is empty -- an already-printed prompt is never touched,
     * even when more VERASEs arrive than characters were typed.
     */
    console_write("# ");        /* a fake shell prompt (output path) */
    feed_key('a');
    feed_key('b');
    feed_key('c');
    check_screen_vs_expected(R"(
      +--------------------+
      |# abc$              |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");

    for (int i = 0; i < 6; i++)   /* three more erases than typed */
        feed_key((u8)t->c_term.c_cc[VERASE]);

    check_screen_vs_expected(R"(
      +--------------------+
      |# $                 |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, canon_tab_erase_after_text)
{
    /* "ab" then a tab: the tab spans columns 2..7. Backspacing it must return
     * the cursor to column 2 (right after 'b'), not to column 0. */
    feed_key('a');
    feed_key('b');
    feed_key('\t');
    check_screen_vs_expected(R"(
      +--------------------+
      |ab      $           |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");

    feed_key((u8)t->c_term.c_cc[VERASE]);
    check_screen_vs_expected(R"(
      +--------------------+
      |ab$                 |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, canon_consecutive_tabs_erase)
{
    /* Two tabs land at cols 8 and 16; each erases back one full stop. */
    feed_key('\t');
    feed_key('\t');
    check_screen_vs_expected(R"(
      +--------------------+
      |                $   |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");

    feed_key((u8)t->c_term.c_cc[VERASE]);
    check_screen_vs_expected(R"(
      +--------------------+
      |        $           |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");

    feed_key((u8)t->c_term.c_cc[VERASE]);
    check_screen_vs_expected(R"(
      +--------------------+
      |$                   |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, backspace_wraps_to_previous_row)
{
    /*
     * A line longer than the screen width wraps onto the next row; backspacing
     * across the wrap must step back onto the previous row's last column and
     * keep erasing there, rather than stalling at the left margin.
     */
    for (char c = 'a'; c <= 'y'; c++)   /* 20 on row 0, 5 on row 1 */
        feed_key((u8)c);

    check_screen_vs_expected(R"(
      +--------------------+
      |abcdefghijklmnopqrst|
      |uvwxy$              |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");

    for (int i = 0; i < 6; i++)   /* erase uvwxy, then wrap and erase t */
        feed_key((u8)t->c_term.c_cc[VERASE]);

    check_screen_vs_expected(R"(
      +--------------------+
      |abcdefghijklmnopqrs$|
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, canon_erase_unwraps_without_touching_prompt)
{
    /*
     * Wrapping meets the discipline's bound: an input line that wrapped onto a
     * second row must erase back across the wrap and stop exactly at the
     * prompt, never wrapping up into the prompt's own text.
     */
    console_write("PROMPT> ");          /* prompt on row 0, cols 0..7 */

    for (int i = 0; i < 15; i++)        /* 12 fill row 0, 3 wrap to row 1 */
        feed_key((u8)('a' + i % 26));

    for (int i = 0; i < 18; i++)        /* erase all 15, plus 3 extra no-ops */
        feed_key((u8)t->c_term.c_cc[VERASE]);

    check_screen_vs_expected(R"(
      +--------------------+
      |PROMPT> $           |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, canon_edit_mixed_line_erases_exactly)
{
    /*
     * One line mixing a normal char, a tab, more normals and a control char:
     * erasing it must undo each echo exactly -- two cells for the caret-echoed
     * control char, the tab's full width, one cell per normal char.
     */
    feed_key('a');
    feed_key('b');
    feed_key('\t');            /* tab spans cols 2..7  */
    feed_key('c');
    feed_key('d');
    feed_key(0x1b);            /* ESC echoes "^[" at cols 10,11 */
    check_screen_vs_expected(R"(
      +--------------------+
      |ab      cd^[$       |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");

    for (int i = 0; i < 6; i++)   /* ESC, d, c, tab, b, a */
        feed_key((u8)t->c_term.c_cc[VERASE]);

    check_screen_vs_expected(R"(
      +--------------------+
      |$                   |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, termios_reset_restores_the_control_chars)
{
    char buf[16];

    t->fg_pgid = 12345; /* no such group: nobody gets the signal of Ctrl+C */

    /* A program changes INTR and ERASE */
    t->c_term.c_cc[VINTR] = 'x';
    t->c_term.c_cc[VERASE] = '#';

    /* What the kernel does when a signal kills that program */
    tty_reset_termios(t);

    /* Ctrl+C is INTR again: it's not input and it drops the input before it */
    feed_key('a');
    feed_key(0x03);
    EXPECT_EQ(drain_tty_input(buf, sizeof(buf)), 0u);

    /* The two characters are ordinary ones again, as input and as output */
    feed_key('x');
    feed_key('#');
    EXPECT_EQ(drain_tty_input(buf, sizeof(buf)), 2u);
    console_write("12#3");

    check_screen_vs_expected(R"(
      +--------------------+
      |a^Cx#12#3$          |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

/* =============================================================== */
/* The editing of a line in canonical mode, on the video terminal  */
/* =============================================================== */

class console_test_editing : public console_test {
public:

    const string erase = "\x7f";     /* the default ones */
    const string werase = "\x17";
    const string kill = "\x15";

    void type(const string &s) {
        for (char c : s)
            feed_key((u8)c);
    }

    /* The input that nobody has read yet */
    string input() {

        struct ringbuf *const rb = &t->input_ringbuf;
        string res;

        for (u32 i = 0; i < rb->elems; i++)
            res += (char)((struct tty_input_elem *)ringbuf_elem_at(rb, i))->c;

        return res;
    }

    /* The text on a row of the screen, without the spaces at its end */
    static string text_at(int row) {

        string s;

        for (u16 entry : test_video_framebuffer[row])
            s += (char)vgaentry_get_char(entry);

        return s.substr(0, s.find_last_not_of(' ') + 1);
    }

    /* The first row, the column of the cursor, which is there, and the input */
    void check(const string &text, int col, const string &exp_input) {
        EXPECT_EQ(text_at(0), text);
        EXPECT_EQ(cursor_row, 0);
        EXPECT_EQ(cursor_col, col);
        EXPECT_EQ(input(), exp_input);
    }
};

/*
 * An erase takes from the screen what the echo of that byte drew. Nothing, if
 * it was not echoed: what is on the screen before the cursor is something else.
 */
TEST_F(console_test_editing, erase_of_what_was_not_echoed)
{
    /* The reply to a query of the cursor's position: input that nobody typed */
    console_write("abc> \033[6n");
    check("abc>", 5, "\033[1;6R");
    type("x");
    check("abc> x", 6, "\033[1;6Rx");

    for (int i = 0; i < 9; i++)
        type(erase);

    check("abc>", 5, "");

    /* A part of the line typed with ECHO off, as while asking for a password */
    set_lflags(ECHO, false);
    type("12");
    set_lflags(ECHO, true);
    type("34");
    check("abc> 34", 7, "1234");

    for (int i = 0; i < 5; i++)
        type(erase);

    check("abc>", 5, "");

    /* Not in the raw mode of a shell: that's not a part of the line at all */
    set_lflags(ECHO | ICANON, false);
    type("12\t");
    set_lflags(ECHO | ICANON, true);
    type(erase + erase + erase);
    check("abc>", 5, "12\t");
}

/* The flags of now don't say how the echo was when a byte was typed */
TEST_F(console_test_editing, erase_after_a_change_of_echoctl)
{
    console_write("> ");
    type("a\x01");
    check("> a^A", 5, "a\x01");
    set_lflags(ECHOCTL, false);
    type(erase);
    check("> a", 3, "a");
    type(erase);
    check(">", 2, "");

    /* A control character that is echoed as it is does not draw anything */
    type("a\x01" "b");
    check("> ab", 4, "a\x01" "b");
    set_lflags(ECHOCTL, true);
    type(erase);
    check("> a", 3, "a\x01");
    type(erase);
    check("> a", 3, "a");
    type(erase);
    check(">", 2, "");
}

/*
 * The key that erases is for the line discipline: what a program writes is not
 * a key. With `stty erase ^H`, the two have the same code: one takes away a
 * character and the other one just moves the cursor, as ash does for the left
 * arrow.
 */
TEST_F(console_test_editing, the_erase_key_is_only_for_the_input)
{
    for (char key : {'\b', '%', '\t', '\033', '\x7f'}) {

        const string what = "key " + to_string((int)key);

        t->c_term.c_cc[VERASE] = (u8)key;

        /* A program goes back by two cells, and writes over them */
        console_write("\033[2J\033[1;1H12%\t456\b\bX");
        EXPECT_EQ(text_at(0), "12%     4X6") << what;
        EXPECT_EQ(cursor_col, 10) << what;

        /* The user types three characters and takes them away, and no more */
        console_write("\033[2J\033[1;1H> ");
        type("abc" + string(1, key));
        check("> ab", 4, "ab");
        type(string(5, key));
        check(">", 2, "");
    }
}

/*
 * The erase is the opposite of the typing: after each one, the screen is as it
 * was before that character was typed. For the tabs as well, with cells or not,
 * as at the end of a row, and when a program wrote the ones before.
 */
TEST_F(console_test_editing, erase_goes_back_step_by_step)
{
    const string prompts[] = {
        "", "> ", "name:\t", "\t\t\t", "123456789\t\t\t",
    };
    vector<string> lines = {
        "\t\t\t\t\t", "0123456789abcdefgh\t\t", "0123456789abcdefghi\t\t",
        "0123456789abcdefghij\t\t", "0123456789abcdef\t\ti\t\tj\t",
    };

    for (u32 seed = 0; seed < 300; seed++) {

        mt19937 rng(seed);
        string line;

        for (u32 n = rng() % 50; n > 0; n--)
            line += "x \t\t\x01"[rng() % 5];

        lines.push_back(line);
    }

    for (const string &prompt : prompts) {
        for (const string &line : lines) {

            vector<vector<int>> screens;

            const auto screen = [&]() {
                const u16 *const fb = &test_video_framebuffer[0][0];
                vector<int> s(fb, fb + TEST_TERM_ROWS * TEST_TERM_COLS);
                s.insert(s.end(), { cursor_row, cursor_col });
                return s;
            };

            console_write("\033[2J\033[1;1H");
            console_write(prompt.c_str());

            for (char c : line) {

                if (cursor_row == TEST_TERM_ROWS - 1)
                    break; /* before the screen scrolls */

                screens.push_back(screen());
                type(string(1, c));
            }

            for (; !screens.empty(); screens.pop_back()) {
                type(erase);
                ASSERT_EQ(screen(), screens.back())
                    << "prompt: '" << prompt << "', line: '" << line
                    << "', characters left: " << screens.size() - 1;
            }
        }
    }
}

/* termios(3), ECHOE: without it, ERASE is echoed as any other character */
TEST_F(console_test_editing, erase_without_echoe)
{
    set_lflags(ECHOE, false);
    type("a\x01" + erase);
    check("a^A^?", 5, "a");

    /* There is nothing to erase the second time */
    type(erase + erase);
    check("a^A^?^?", 7, "");

    /* Nothing is shown without ECHO, and the line changes the same */
    set_lflags(ECHOE, true);
    set_lflags(ECHO, false);
    type("bc" + erase);
    check("a^A^?^?", 7, "b");
}

/*
 * termios(3), WERASE and ECHOE: "WERASE erases the preceding word". That's the
 * blanks before the cursor, and then what is there up to the previous blank.
 */
TEST_F(console_test_editing, werase_erases_the_last_word)
{
    const struct {
        const char *line;
        const char *after;      /* after one WERASE */
        const char *shown;
        int col;
    } cases[] = {
        { "one two",          "one ",       "> one",    6  },
        { "one two  ",        "one ",       "> one",    6  },
        { "one",              "",           ">",        2  },
        { "  one",            "  ",         ">",        4  },
        { "   ",              "",           ">",        2  },
        { "",                 "",           ">",        2  },
        { "one\ttwo",         "one\t",      "> one",    8  },
        { "one two \t ",      "one ",       "> one",    6  },
        { "\tone\t\t",        "\t",         ">",        8  },
        { "a,b c-d\x01.e",    "a,b ",       "> a,b",    6  },
        { "\x01 \x01\x1b",    "\x01 ",      "> ^A",     5  },
        { "one\xc3\xa9" "a",  "",           ">",        2  },
    };

    for (const auto &c : cases) {

        console_write("\033[2J\033[1;1H> ");
        type(c.line + werase);
        check(c.shown, c.col, c.after);

        /* Many of them don't go beyond the beginning of the line */
        type(werase + werase + werase + werase + werase);
        check(">", 2, "");
    }
}

/* termios(3), KILL: "This erases the input since ... beginning-of-line" */
TEST_F(console_test_editing, kill_erases_the_line)
{
    for (const char *line : {"one two", "\tone\x01\t\ttwo", " ", ""}) {
        console_write("\033[2J\033[1;1Ha b> ");
        type(line + kill);
        check("a b>", 5, "");
        type(kill);
        check("a b>", 5, "");
    }

    /* Not the lines before it, that have their end */
    console_write("\033[2J\033[1;1H> ");
    type("one\ntwo" + kill + "three");
    EXPECT_EQ(input(), "one\nthree");
    EXPECT_EQ(text_at(0), "> one");
    EXPECT_EQ(text_at(1), "three");
    type(werase + werase + kill);
    EXPECT_EQ(input(), "one\n");
    EXPECT_TRUE(tty_read_ready_int(t));
}

/* A line, or a word, that takes most of the screen */
TEST_F(console_test_editing, erase_of_a_long_line)
{
    const string word(90, 'x');
    const string many_words = string(30, 'x') + "\t" + string(30, 'y') + " z";

    for (const auto &key : {werase, kill}) {
        console_write("\033[2J\033[1;1H> ");
        type(word);
        type(key);
        check(">", 2, "");

        for (int row = 1; row < TEST_TERM_ROWS; row++)
            EXPECT_EQ(text_at(row), "");
    }

    type(many_words + kill);
    check(">", 2, "");
}

/*
 * termios(3): what each flag does to the echo of the two. The line changes in
 * the same way in all of the cases.
 */
TEST_F(console_test_editing, echo_of_werase_and_kill)
{
    const struct {
        const char *what;
        tcflag_t off;
        string werase_row;
        string kill_row;
        int kill_cursor_row;
    } cases[] = {
        { "all on",          0,             "one",         "",          0 },
        { "no ECHO",         ECHO,          "",            "",          0 },
        { "no ECHOE",        ECHOE,         "one two^W",   "one two^U", 1 },
        { "no ECHOKE",       ECHOKE,        "one",         "one two^U", 1 },
        { "no ECHOK",        ECHOK,         "one",         "one two^U", 0 },
        { "no ECHOK/ECHOKE", ECHOK|ECHOKE,  "one",         "one two^U", 0 },
    };

    for (const auto &c : cases) {

        set_lflags(ECHO | ECHOE | ECHOK | ECHOKE, true);
        set_lflags(c.off, false);

        console_write("\033[2J\033[1;1H");
        type("one two" + werase);
        EXPECT_EQ(input(), "one ") << c.what;
        EXPECT_EQ(text_at(0), c.werase_row) << c.what;
        tty_inbuf_reset(t);

        console_write("\033[2J\033[1;1H");
        type("one two" + kill);
        EXPECT_EQ(input(), "") << c.what;
        EXPECT_EQ(text_at(0), c.kill_row) << c.what;
        EXPECT_EQ(cursor_row, c.kill_cursor_row) << c.what;

        /* There is nothing left to erase: they do nothing */
        type(kill + werase + erase);
        EXPECT_EQ(text_at(0), c.kill_row) << c.what;
        EXPECT_EQ(cursor_row, c.kill_cursor_row) << c.what;
    }
}

/* WERASE needs IEXTEN too. In raw mode, the three are ordinary characters */
TEST_F(console_test_editing, when_the_erase_keys_are_ordinary)
{
    set_lflags(IEXTEN, false);
    type("one two" + werase);
    check("one two^W", 9, "one two" + werase);
    type(erase + kill);
    check("", 0, "");

    set_lflags(IEXTEN, true);
    set_lflags(ICANON, false);
    type("a" + erase + werase + kill);
    check("a^?^W^U", 7, "a" + erase + werase + kill);
}

/*
 * REPRINT (Ctrl+R) and LNEXT (Ctrl+V) do nothing here. As termios(3) says, they
 * are recognized with both ICANON and IEXTEN, and then not passed as input.
 */
TEST_F(console_test_editing, reprint_and_lnext_are_ignored)
{
    const string chars = "\x12\x16";

    type("ab" + chars + "c");
    check("abc", 3, "abc");
    tty_inbuf_reset(t);

    /* Ordinary characters */
    console_write("\r");
    set_lflags(IEXTEN, false);
    type("ab" + chars);
    check("ab^R^V", 6, "ab" + chars);
    tty_inbuf_reset(t);

    /* What a program that edits its line has: ash, for example, or vi */
    set_lflags(ICANON | ECHO, false);

    for (bool iexten : {false, true}) {
        set_lflags(IEXTEN, iexten);
        type(chars);
        EXPECT_EQ(input(), chars) << "IEXTEN: " << iexten;
        tty_inbuf_reset(t);
    }
}

/* =============================================================== */
/* Raw writes: what printk() draws, without the tty's parser       */
/* =============================================================== */

TEST_F(console_test, raw_write_newline_starts_a_line_at_column_0)
{
    console_write("ab");
    console_write_raw("cd\nef\n");
    check_screen_vs_expected(R"(
      +--------------------+
      |abcd                |
      |ef                  |
      |$                   |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, raw_write_moves_the_cursor_to_its_end)
{
    console_write("\033[3;5H");
    console_write_raw("kmsg");
    check_screen_vs_expected(R"(
      +--------------------+
      |                    |
      |                    |
      |    kmsg$           |
      |                    |
      |                    |
      +--------------------+
   )");
}

TEST_F(console_test, raw_write_leaves_a_hidden_cursor_hidden)
{
    console_write("\033[?25l");
    console_write_raw("kmsg\n");
    ASSERT_FALSE(cursor_enabled);
}

TEST_F(console_test, raw_write_leaves_an_escape_sequence_intact)
{
    /* A program has written half of "ESC [ 3 1 m" when printk() arrives */
    console_write("\033[3");
    console_write_raw("kmsg", COLOR_GREEN);
    console_write("1mX");

    check_screen_vs_expected(R"(
      +--------------------+
      |kmsgX$              |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");

    check_color_at(0, 0, COLOR_GREEN);
    check_color_at(0, 4, make_color(COLOR_RED, COLOR_BLACK));
}

TEST_F(console_test, raw_write_ignores_the_tty_charset_and_color)
{
    /* The program selected the graphics charset and red; printk() did not */
    console_write("\033(0\033[31m");
    console_write_raw("q", COLOR_GREEN);
    console_write("q");

    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][0]), 'q');
    ASSERT_NE(vgaentry_get_char(test_video_framebuffer[0][1]), 'q');
    check_color_at(0, 0, COLOR_GREEN);
    check_color_at(0, 1, make_color(COLOR_RED, COLOR_BLACK));
}

TEST_F(console_test, raw_write_while_scrolled_back_keeps_the_view)
{
    write_numbered_rows(14);
    t->tintf->scroll_up(t->tstate, 3);

    /* The text goes into the buffer only: the view does not move */
    console_write_raw("kmsg\n");
    check_screen_vs_expected(R"(
      +--------------------+
      |row07               |
      |row08               |
      |row09               |
      |row10               |
      |row11               |
      +--------------------+
   )");

    /* Back at the bottom, the text is where it was written */
    t->tintf->scroll_down(t->tstate, 100);
    check_screen_vs_expected(R"(
      +--------------------+
      |row11               |
      |row12               |
      |row13               |
      |kmsg                |
      |$                   |
      +--------------------+
   )");
}

TEST_F(console_test, program_output_while_scrolled_back_snaps_to_bottom)
{
    write_numbered_rows(14);
    t->tintf->scroll_up(t->tstate, 3);

    console_write_raw("kmsg\n");
    console_write("prog");
    check_screen_vs_expected(R"(
      +--------------------+
      |row11               |
      |row12               |
      |row13               |
      |kmsg                |
      |prog$               |
      +--------------------+
   )");
}

/* A terminal with 3 rows of history: new lines soon reuse the viewed rows */
class console_test_short_history : public console_test {
public:
    int history_rows() override {
        return 3;
    }
};

TEST_F(console_test_short_history, raw_write_moves_a_view_whose_rows_are_reused)
{
    write_numbered_rows(8);

    /* The oldest view: three rows above the live screen */
    t->tintf->scroll_up(t->tstate, 100);
    check_screen_vs_expected(R"(
      +--------------------+
      |row01               |
      |row02               |
      |row03               |
      |row04               |
      |row05               |
      +--------------------+
   )");

    /*
     * Two new lines reuse the rows of "row01" and "row02": the view moves
     * forward by two lines, still above the live screen.
     */
    console_write_raw("k1\nk2\n");
    check_screen_vs_expected(R"(
      +--------------------+
      |row03               |
      |row04               |
      |row05               |
      |row06               |
      |row07               |
      +--------------------+
   )");

    t->tintf->scroll_down(t->tstate, 100);
    check_screen_vs_expected(R"(
      +--------------------+
      |row06               |
      |row07               |
      |k1                  |
      |k2                  |
      |$                   |
      +--------------------+
   )");
}

/* =============================================================== */
/* Draw units: a write from a task that can sleep                   */
/* =============================================================== */

TEST(term_units, a_unit_ends_at_a_newline_or_at_the_limit)
{
    const char text[] = "abc\ndef";
    char long_line[100];

    memset(long_line, 'x', sizeof(long_line));

    ASSERT_EQ(term_unit_len(text, 7, 80), 4u);          /* "abc\n" */
    ASSERT_EQ(term_unit_len(text + 4, 3, 80), 3u);      /* "def" */
    ASSERT_EQ(term_unit_len("\n\n", 2, 80), 1u);
    ASSERT_EQ(term_unit_len(long_line, 100, 80), 80u);
    ASSERT_EQ(term_unit_len(long_line, 100, 64), 64u);
    ASSERT_EQ(term_unit_len(text, 7, 2), 2u);            /* before "\n" */
}

/* The units of a write of `text`, when they have 10 bytes at most */
static vector<string> cut_in_units(const string &text)
{
    vector<string> units;

    for (size_t i = 0, n; i < text.size(); i += n) {
        n = term_unit_len(text.data() + i, text.size() - i, 10);
        units.push_back(text.substr(i, n));
    }

    return units;
}

/* A character of UTF-8 has up to four bytes: a unit has all of them, or none */
TEST(term_units, a_unit_does_not_end_inside_a_character)
{
    const string two = "\xc3\xa9";                  /* e with acute accent */
    const string three = "\xe2\x82\xac";            /* the Euro sign */
    const string four = "\xf0\x9f\x98\x80";         /* a smiley */

    const struct {
        string text;
        vector<string> units;
    } cases[] = {

        /* The limit is inside, and then right after */
        { "abcdefghi" + two,        { "abcdefghi", two }                      },
        { "abcdefgh" + two + "X",   { "abcdefgh" + two, "X" }                 },
        { "abcdefghi" + three,      { "abcdefghi", three }                    },
        { "abcdefgh" + three,       { "abcdefgh", three }                     },
        { "abcdefg" + three + "X",  { "abcdefg" + three, "X" }                },
        { "abcdefghi" + four,       { "abcdefghi", four }                     },
        { "abcdefg" + four,         { "abcdefg", four }                       },
        { "abcdef" + four + "X",    { "abcdef" + four, "X" }                  },

        /* Many of them, a sequence, and a newline, which ends a unit */
        { three + three + three + three, { three + three + three, three }     },
        { "abcd" + two + "\033[31m", { "abcd" + two, "\033[31m" }             },
        { "ab" + three + "\n" + two, { "ab" + three + "\n", two }             },

        /* The text ends in the middle of one: what is there has to go out */
        { "abc\xe2\x82",            { "abc", "\xe2\x82" }                     },
        { "\xf0",                   { "\xf0" }                                },

        /* In other charsets, each byte is a character: they all go out */
        { "abcdefghi\xe9 bc",       { "abcdefghi", "\xe9 bc" }                },
        { "abcdefgh\xe9 bc",        { "abcdefgh\xe9 ", "bc" }                 },
        { string(11, '\xe9'),       { string(9, '\xe9'), "\xe9", "\xe9" }     },
        { "abcdefghi\xa4\xff",      { "abcdefghi\xa4", "\xff" }               },
        { string(11, '\x80'),       { string(10, '\x80'), "\x80" }            },
        { "\xc3\n",                 { "\xc3\n" }                              },
    };

    for (const auto &c : cases)
        EXPECT_EQ(cut_in_units(c.text), c.units);
}

/* When the limit is inside an escape sequence, the unit ends before that */
TEST(term_units, a_unit_does_not_end_inside_an_escape_sequence)
{
    const struct {
        string text;
        vector<string> units;
    } cases[] = {

        /* The three kinds of sequences, and the limit right after them */
        { "abcdefghi\033DX",        { "abcdefghi", "\033DX" }                 },
        { "abcdefgh\033DX",         { "abcdefgh\033D", "X" }                  },
        { "abcdefgh\033(0X",        { "abcdefgh", "\033(0X" }                 },
        { "abcdefg\033[31mX",       { "abcdefg", "\033[31mX" }                },
        { "abcde\033[31mX",         { "abcde\033[31m", "X" }                  },
        { "abcdef\033[1 qX",        { "abcdef", "\033[1 qX" }                 },
        { "abcde\033]0;t\aX",       { "abcde", "\033]0;t\aX" }                },
        { "abc\033]0;tt\aX",        { "abc\033]0;tt\a", "X" }                 },
        { "abcde\033P0t\033\\X",    { "abcde", "\033P0t\033\\X" }             },
        { "abcd\033_0t\033\\X",     { "abcd\033_0t\033\\", "X" }              },

        /* The limit is right after the first byte of a sequence, or of ST */
        { "abcdefghi\033[mX",       { "abcdefghi", "\033[mX" }                },
        { "abcd\033]0;t\033\\X",    { "abcd", "\033]0;t\033\\X" }             },

        /* More than one, and one that begins in the middle of another one */
        { "abc\033[1m\033[31mX",    { "abc\033[1m", "\033[31mX" }             },
        { "abcde\033[3\033[1mX",    { "abcde\033[3", "\033[1mX" }             },

        /* A new color for the palette of `linux`: it has no end */
        { "\033]P0123456\033[1mX",  { "\033]P0123456", "\033[1mX" }           },
        { "\033]P0123456hello",     { "\033]P0123456", "hello" }              },

        /* A newline ends a unit in any case, but it's not one in a string */
        { "ab\033[1m\ncd",          { "ab\033[1m\n", "cd" }                   },
        { "ab\033[3\n1mX",          { "ab\033[3\n", "1mX" }                   },
        { "abc\033]0;\n\n\aX",      { "abc\033]0;\n\n\a", "X" }               },

        /* The text ends in the middle of a sequence, that has to go out */
        { "ab\033[3",               { "ab", "\033[3" }                        },
        { "\033",                   { "\033" }                                },

        /* A string that is longer than a unit */
        { "ab\033]0;01234567\aX",   { "ab", "\033]0;012345", "67\aX" }        },

        /* This byte is not CSI: it can be a part of a character */
        { "abcdefgh\x9b" "31mX",    { "abcdefgh\x9b" "3", "1mX" }             },
    };

    for (const auto &c : cases)
        EXPECT_EQ(cut_in_units(c.text), c.units);
}

/*
 * The test binary runs with the preemption disabled, which is the context of
 * a caller that cannot sleep: there, a write is one unit. These tests enable
 * it around a write, as for a task in write().
 */
class console_test_units : public console_test {
public:

    void sleepable_write(const char *buf, size_t len) {
        force_enable_preemption();
        console_write(buf, len);
        disable_preemption();
    }

    int units_of(const char *buf, size_t len, bool can_sleep) {

        const int before = printk_end_drawing_calls;

        if (can_sleep)
            sleepable_write(buf, len);
        else
            console_write(buf, len);

        return printk_end_drawing_calls - before;
    }
};

TEST_F(console_test_units, a_write_is_drawn_unit_by_unit)
{
    char buf[170];

    memset(buf, 'x', sizeof(buf));
    ASSERT_EQ(units_of(buf, 170, true), 3);          /* 80 + 80 + 10 */

    console_write("\033[2J\033[H");
    ASSERT_EQ(units_of("ab\ncd\nef", 8, true), 3);   /* "ab\n" "cd\n" "ef" */
    ASSERT_EQ(units_of("ab\n", 3, true), 1);
}

/*
 * "User" memory for a cursor: static data of the test binary, below the test
 * heap that BASE_VA points to (see ramfs_io_test.cpp).
 */
alignas(PAGE_SIZE) static char console_ubuf[2 * PAGE_SIZE];

TEST_F(console_test_units, a_write_ends_where_a_copy_stops)
{
    char *const text = console_ubuf + PAGE_SIZE - 6;
    struct io_cursor c;
    size_t drawn;
    int units;

    if ((ulong)console_ubuf + sizeof(console_ubuf) > BASE_VA)
        GTEST_SKIP() << "static data above BASE_VA on this host";

    /* "ab\ncd\n" before a page of the caller's memory that is "unmapped" */
    memcpy(text, "ab\ncd\nef", 8);
    set_user_copy_fault((ulong)console_ubuf + PAGE_SIZE,
                        (ulong)console_ubuf + 2 * PAGE_SIZE,
                        0);

    io_cursor_user(&c, text, 8);
    units = printk_end_drawing_calls;
    force_enable_preemption();
    drawn = t->tintf->write(t->tstate, &c, &t->curr_color, false);
    disable_preemption();
    units = printk_end_drawing_calls - units;
    set_user_copy_fault(0, 0, -1);

    /* The two lines before the fault, each its own unit, and nothing else */
    EXPECT_EQ(drawn, 6u);
    EXPECT_EQ(c.err, -EFAULT);
    EXPECT_EQ(units, 2);
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][0]), 'a');
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][1]), 'b');
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[1][0]), 'c');
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[1][1]), 'd');
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[2][0]), ' ');

    /* A write of kernel memory draws all of it */
    EXPECT_EQ(console_write("xyz"), 3u);
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[2][0]), 'x');
}

TEST_F(console_test_units, a_write_that_cannot_sleep_is_one_unit)
{
    char buf[170];

    memset(buf, 'x', sizeof(buf));
    ASSERT_EQ(units_of(buf, 170, false), 1);
    ASSERT_EQ(units_of("ab\ncd\nef", 8, false), 1);
}

TEST_F(console_test_units, an_escape_sequence_at_the_limit_of_a_unit)
{
    char buf[90];

    /* 79 cells, then "ESC [ 3 1 m X": the limit is after the ESC */
    memset(buf, 'a', 79);
    memcpy(buf + 79, "\033[31mX", 6);
    ASSERT_EQ(units_of(buf, 85, true), 2);

    check_color_at(3, 19, make_color(COLOR_RED, COLOR_BLACK));
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[3][19]), 'X');
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[3][18]), 'a');
}

TEST_F(console_test_units, the_color_carries_over_to_the_next_unit)
{
    char buf[100];

    /* Red set in the first unit; 75 cells in it, 20 in the second one */
    memcpy(buf, "\033[31m", 5);
    memset(buf + 5, 'r', 95);
    ASSERT_EQ(units_of(buf, 100, true), 2);

    check_color_at(0, 0, make_color(COLOR_RED, COLOR_BLACK));
    check_color_at(4, 14, make_color(COLOR_RED, COLOR_BLACK));
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[4][14]), 'r');
}

/* What happens after each draw unit, before who has drawn it goes on */
class after_each_unit : public KernelSingleton {
public:

    function<void()> func;

    void printk_end_drawing() override {

        const function<void()> now = exchange(func, nullptr);
        KernelSingleton::printk_end_drawing();

        if (now)
            now(); /* it can draw: then, that unit comes back here */

        func = now;
    }
};

/*
 * The echo of a key goes between two units of a program's write, and it's a
 * character more there. All the rest is as without it, also the colors: so, no
 * escape sequence was broken.
 */
TEST_F(console_test_units, an_echo_does_not_break_a_sequence)
{
    static const char *const seqs[] = {
        "\033[31m", "\033[1;44m", "\033[m", "\033[38;5;1m", "\033[?25h",
        "\033[1 q", "\033(B", "\0337", "\033=", "\033]0;title\a",
        "\033]0;a title\033\\", "\033Panything\033\\",
    };

    after_each_unit unit;
    mt19937 rng(1);

    /* The cells of the text: not the empty ones, nor the ones of the keys */
    const auto cells = []() {

        vector<int> res;

        for (const auto &row : test_video_framebuffer) {
            for (u16 entry : row) {
                if (!strchr(" k", vgaentry_get_char(entry)))
                    res.push_back(entry);
            }
        }

        return res;
    };

    for (int i = 0; i < 2000; i++) {

        vector<int> expected;
        string text;

        /* It has to stay on the screen, together with the keys */
        for (int n = 0; n < 60; n++) {

            text += (char)('a' + rng() % 10);

            if (rng() % 4 == 0)
                text += seqs[rng() % ARRAY_SIZE(seqs)];
        }

        console_write("\033c");
        console_write(text.data(), text.size());
        expected = cells();
        ASSERT_EQ(expected.size(), 60u);

        reset_tty(); /* the keys need some room */
        unit.func = [&]() {

            /* The key comes after the unit: see kb_irq_bottom_half() */
            preempt_lock_release(&drawing_lock);
            feed_key('k');
            preempt_lock_acquire(&drawing_lock);
        };

        sleepable_write(text.data(), text.size());
        unit.func = nullptr;
        ASSERT_EQ(cells(), expected) << "text: " << text;
    }
}


/* =============================================================== */
/* The counts of the escape sequences: any value, in any place      */
/* =============================================================== */

/*
 * A kmalloc() that puts a guard zone before and after each block. A write out
 * of the bounds of a terminal's buffer changes one of them, no matter how much
 * space the real kmalloc() would have left there. Each byte of a zone depends
 * on its position: copying one place of a zone over another one changes it too.
 */
class guarded_kmalloc : public KernelSingleton {

    static constexpr size_t zone = 512;
    map<u8 *, size_t> blocks;

    static u8 zone_byte(size_t i) {
        return (u8)(1 + i % 251);
    }

    static bool is_zone_intact(const u8 *z) {

        for (size_t i = 0; i < zone; i++) {
            if (z[i] != zone_byte(i))
                return false;
        }

        return true;
    }

public:

    size_t max_size = SIZE_MAX;     /* there is no memory for more than this */

    void *general_kmalloc(size_t *size, u32 flags) override {

        if (*size > max_size)
            return nullptr;

        u8 *const ptr = (u8 *)malloc(zone + *size + zone) + zone;

        for (size_t i = 0; i < zone; i++)
            ptr[i - zone] = ptr[*size + i] = zone_byte(i);

        blocks[ptr] = *size;
        return ptr;
    }

    void general_kfree(void *ptr, size_t *size, u32 flags) override {
        const auto it = blocks.find((u8 *)ptr);
        ASSERT_NE(it, blocks.end());
        free(it->first - zone);
        blocks.erase(it);
    }

    ~guarded_kmalloc() override {
        for (const auto &b : blocks)
            free(b.first - zone);
    }

    bool are_guard_zones_intact() const {
        return all_of(blocks.begin(), blocks.end(), [](const auto &b) {
            return is_zone_intact(b.first - zone) &&
                   is_zone_intact(b.first + b.second);
        });
    }
};

/* A count comes from a program, so it can be anything */
static const char *const all_counts[] =
{
    "", "0", "1", "2", "3", "4", "5", "6", "19", "20", "21",

    /* Around the greatest number of 12, 16, 24, 31, 32 and 64 bits */
    "4095", "4096", "4097", "4098", "32768", "65535", "65536", "65537",
    "16777216", "16777217", "2147483647", "2147483648", "4294967295",
    "4294967296", "4294967297", "18446744073709551617",
};

class console_test_counts : public console_test {
public:

    guarded_kmalloc kmalloc_with_guards;
    const vector<string> rows = { "r0", "r1", "r2", "r3", "r4" };

    /* The number that a parameter means, when it's a count: never 0 */
    static int count_of(const char *param) {
        return (int)CLAMP(strtod(param, nullptr), 1.0, 9999.0);
    }

    void write_csi(const string &params, char op) {
        console_write(("\033[" + params + op).c_str());
    }

    /* The whole screen as the scroll region, with the text in `rows` */
    void draw_rows() {

        console_write("\033[r\033[2J");

        for (int i = 0; i < TEST_TERM_ROWS; i++) {
            set_cursor_to(i, 0);
            console_write(rows[i].c_str());
        }
    }

    /* The text on the screen, without the spaces at the end of each row */
    static vector<string> screen() {

        vector<string> res;

        for (const auto &fb_row : test_video_framebuffer) {

            string s;

            for (u16 entry : fb_row)
                s += (char)vgaentry_get_char(entry);

            res.push_back(s.substr(0, s.find_last_not_of(' ') + 1));
        }

        return res;
    }

    /* Both what is on the screen and what the terminal has in its buffer */
    void check_screen(const vector<string> &expected, const string &what) {

        ASSERT_EQ(screen(), expected) << what << ": on the screen";

        t->tintf->pause_output(t->tstate);
        t->tintf->restart_output(t->tstate);
        ASSERT_EQ(screen(), expected) << what << ": in the buffer";

        ASSERT_TRUE(kmalloc_with_guards.are_guard_zones_intact())
            << what << ": wrote out of the bounds of a buffer";
    }

    /*
     * What the sequences on whole rows do: DL (M) and SU (S) take `n` rows out
     * and put as many empty ones at the end, IL (L) and SD (T) do the opposite.
     * DL and IL begin at the cursor's row, SU and SD at the region's first one.
     */
    vector<string> rows_after(char op, int top, int end, int row, int n) {

        const bool at_cursor = op == 'M' || op == 'L';
        const bool up = op == 'M' || op == 'S';
        const int begin = at_cursor ? row : top;
        vector<string> res = rows;

        if (at_cursor && (row < top || row >= end))
            return res;

        n = min(n, end - begin);

        const auto first_out = res.begin() + (up ? begin : end - n);
        res.erase(first_out, first_out + n);
        res.insert(res.begin() + (up ? end - n : begin), n, "");
        return res;
    }

    /* A sequence on whole rows, for a region, a row of the cursor, a count */
    void check_rows_op(char op, int top, int end, int row, const char *count) {

        const string what =
            string("CSI ") + count + op + ", cursor at row " + to_string(row) +
            ", region " + to_string(top) + ".." + to_string(end - 1);

        draw_rows();
        write_csi(to_string(top + 1) + ";" + to_string(end), 'r');
        set_cursor_to(row, 0);
        write_csi(count, op);

        ASSERT_EQ(cursor_row, row) << what;
        ASSERT_EQ(cursor_col, 0) << what;
        check_screen(rows_after(op, top, end, row, count_of(count)), what);
    }

    /* All of the regions, rows of the cursor and counts */
    void check_rows_op_on_screen(char op) {

        for (int top = 0; top < TEST_TERM_ROWS; top++) {
            for (int end = top + 2; end <= TEST_TERM_ROWS; end++) {
                for (int row = 0; row < TEST_TERM_ROWS; row++) {
                    for (const char *count : all_counts) {

                        check_rows_op(op, top, end, row, count);

                        if (HasFatalFailure())
                            return;
                    }
                }
            }
        }
    }

    /* The same, on both the main screen and the alternate one */
    void check_rows_op_everywhere(char op) {
        ASSERT_NO_FATAL_FAILURE(check_rows_op_on_screen(op));
        console_write("\033[?1049h");
        ASSERT_NO_FATAL_FAILURE(check_rows_op_on_screen(op));
        console_write("\033[?1049l");
    }

};

TEST_F(console_test_counts, dl_M_deletes_the_rows_from_the_cursor_on)
{
    check_rows_op_everywhere('M');
}

TEST_F(console_test_counts, su_S_scrolls_the_region_up)
{
    check_rows_op_everywhere('S');
}

TEST_F(console_test_counts, sd_T_scrolls_the_region_down)
{
    check_rows_op_everywhere('T');
}

TEST_F(console_test_counts, il_L_inserts_rows_at_the_cursor)
{
    check_rows_op_everywhere('L');
}

TEST_F(console_test_counts, params_that_have_no_place_are_ignored)
{
    /* As many as a sequence can have, and then too many for it to be one */
    for (size_t n = 1; n <= 80; n++) {
        write_csi(string(n, ';'), 'm');
        write_csi(string(n, '1'), 'm');
        write_csi(string(n, ' '), 'm');
    }

    /* The first 16 are the ones that count */
    console_write("\033[0m\033[2J\033[1;1H");
    write_csi(string(15, ';') + "31;32", 'm');
    console_write("X");
    check_color_at(0, 0, make_color(COLOR_RED, DEFAULT_BG_COLOR));
    check_screen({"X", "", "", "", ""}, "after all of the sequences");
}

TEST_F(console_test_counts, ops_on_the_cells_of_a_row)
{
    const string text = "ABCDEFGHIJKLMNOPQRST";
    const int cols = TEST_TERM_COLS;

    const auto check = [&](char op, const char *count, int row, int col) {

        const string what =
            string("CSI ") + count + op + ", cursor at row " + to_string(row) +
            ", col " + to_string(col);

        /* After a full row, the cursor is on the last cell */
        const int from = min(col, cols - 1);
        const int n = min(count_of(count), cols - from);
        vector<string> expected(TEST_TERM_ROWS);
        string s = text;

        if (op == 'P')
            s.erase(from, n);
        else if (op == '@')
            s.insert(from, n, ' ').resize(cols);
        else
            s.replace(from, n, n, ' ');

        expected[row] = s.substr(0, s.find_last_not_of(' ') + 1);

        console_write("\033[2J");
        set_cursor_to(row, 0);
        console_write(text.c_str());

        if (col < cols)
            set_cursor_to(row, col);

        write_csi(count, op);
        check_screen(expected, what);
    };

    for (char op : {'P', '@', 'X'}) {
        for (int row : {0, TEST_TERM_ROWS - 1}) {
            for (int col : {0, 7, cols - 1, cols}) {
                for (const char *count : all_counts)
                    ASSERT_NO_FATAL_FAILURE(check(op, count, row, col));
            }
        }
    }
}

TEST_F(console_test_counts, erase_with_an_unknown_mode_does_nothing)
{
    for (int row : {0, TEST_TERM_ROWS - 1}) {
        for (const char *mode : all_counts) {

            if (atof(mode) <= 3)
                continue; /* it's a known one */

            for (char op : {'J', 'K'}) {
                draw_rows();
                set_cursor_to(row, 1);
                write_csi(mode, op);
                ASSERT_NO_FATAL_FAILURE(
                    check_screen(rows, string("CSI ") + mode + op)
                );
            }
        }
    }
}

TEST_F(console_test_counts, cursor_moves_stop_at_the_edges)
{
    const int last_row = TEST_TERM_ROWS - 1;
    const int last_col = TEST_TERM_COLS - 1;

    const auto check = [&](int row, int col, const char *count) {

        const int n = count_of(count);
        const struct {
            char op;
            int row;
            int col;
        } moves[] = {
            { 'A', max(row - n, 0),        col                    },
            { 'B', min(row + n, last_row), col                    },
            { 'e', min(row + n, last_row), col                    },
            { 'C', row,                    min(col + n, last_col) },
            { 'a', row,                    min(col + n, last_col) },
            { 'D', row,                    max(col - n, 0)        },
            { 'E', min(row + n, last_row), 0                      },
            { 'F', max(row - n, 0),        0                      },
            { 'G', row,                    min(n - 1, last_col)   },
            { '`', row,                    min(n - 1, last_col)   },
            { 'd', min(n - 1, last_row),   col                    },
            { 'H', min(n - 1, last_row),   0                      },
        };

        for (const auto &m : moves) {
            set_cursor_to(row, col);
            write_csi(count, m.op);
            ASSERT_EQ(cursor_row, m.row) << "CSI " << count << m.op;
            ASSERT_EQ(cursor_col, m.col) << "CSI " << count << m.op;
        }
    };

    for (int row : {0, 2, last_row}) {
        for (int col : {0, 7, last_col}) {
            for (const char *count : all_counts)
                ASSERT_NO_FATAL_FAILURE(check(row, col, count));
        }
    }
}

TEST_F(console_test_counts, a_scroll_region_ends_on_the_screen)
{
    const int rows_count = TEST_TERM_ROWS;

    for (const char *first : all_counts) {
        for (const char *last : all_counts) {

            /* With no number, or 0, it goes from the first row to the last */
            int top = count_of(first) - 1;
            int end = atof(last) ? min(count_of(last), rows_count) : rows_count;

            /* One with less than two rows leaves there the one before it */
            if (end - top < 2) {
                top = 0;
                end = rows_count;
            }

            draw_rows();
            write_csi(string(first) + ";" + last, 'r');
            write_csi("1", 'S');
            ASSERT_NO_FATAL_FAILURE(
                check_screen(rows_after('S', top, end, 0, 1),
                             string("region ") + first + ";" + last)
            );
        }
    }
}

TEST_F(console_test_counts, a_tab_after_a_full_row_does_nothing)
{
    const string full(TEST_TERM_COLS, 'x');

    /* The next character goes on the next row, as without the tab */
    console_write((full + "\tab").c_str());
    ASSERT_NO_FATAL_FAILURE(
        check_screen({full, "ab", "", "", ""}, "text after the tab")
    );

    /* The erase of a typed one does nothing as well: then, there is the text */
    draw_rows();
    set_cursor_to(4, 0);
    console_write(full.substr(1).c_str());
    feed_key('x');
    feed_key('\t');
    feed_key(0x7f);
    ASSERT_NO_FATAL_FAILURE(
        check_screen({"r0", "r1", "r2", "r3", full}, "after the first erase")
    );
    feed_key(0x7f);
    ASSERT_EQ(cursor_row, 4);
    ASSERT_EQ(cursor_col, TEST_TERM_COLS - 1);
    console_write("y");
    check_screen({"r0", "r1", "r2", "r3", full.substr(1) + "y"},
                 "text after the second one");
}

/*
 * After a character in the last column, the cursor's column is the number of
 * the columns: there is no cell there, and what comes next in the memory is the
 * first cell of another row. Without history, for the last row of the screen
 * that's out of the terminal's buffer: in the guard zone.
 *
 * To read from there does not change anything, but what was read does show up:
 * it's the color of the cursor, or of a cell. No row has the color of its next
 * one here, nor the one that the bytes of the guard zone make.
 */
class console_test_full_row : public console_test_counts {
public:

    const u8 full_row_color = make_color(COLOR_RED, COLOR_BLUE);
    const string full_row = string(TEST_TERM_COLS, 'x');

    int history_rows() override {
        return 0;
    }

    /* All of the rows, and then the given one, with the cursor at its end */
    void draw_full_row(int row) {
        console_write("\033[0;36m");
        draw_rows();
        console_write("\033[31;44m");
        set_cursor_to(row, 0);
        console_write(full_row.c_str());
    }

    /* What CSI 6 n answers for a position, which has to be 0-based here */
    static string report_of(int row, int col) {
        return "\033[" + to_string(row + 1) + ";" + to_string(col + 1) + "R";
    }

    /* What it answers now */
    string reported_position() {
        char buf[32] = {0};
        console_write("\033[6n");
        drain_tty_input(buf, sizeof(buf) - 1);
        return buf;
    }
};

TEST_F(console_test_full_row, the_cursor_has_the_color_of_the_last_cell)
{
    const struct {
        const char *what;
        function<void()> draw_cursor;
    } cases[] = {
        { "a write",          [&] { } },
        { "show the cursor",  [&] { console_write("\033[?25l\033[?25h"); } },
        { "scroll up",        [&] { t->tintf->scroll_up(t->tstate, 1); } },
        { "scroll down",      [&] { t->tintf->scroll_down(t->tstate, 1); } },
        { "alternate screen", [&] {
            console_write("\033[?1049h\033[1;1H");
            console_write("\033[?1049l");
        } },
        { "a redraw",         [&] {
            t->tintf->pause_output(t->tstate);
            t->tintf->restart_output(t->tstate);
        } },
    };

    for (int row = 0; row < TEST_TERM_ROWS; row++) {

        for (const auto &c : cases) {
            draw_full_row(row);
            c.draw_cursor();
            ASSERT_EQ(cursor_color, get_color_fg(full_row_color))
                << c.what << ", at row " << row;
        }

        /* What printk() does */
        draw_full_row(row);
        set_cursor_to(row, 0);
        console_write_raw(full_row.c_str(), full_row_color);
        ASSERT_EQ(cursor_color, get_color_fg(full_row_color))
            << "a raw write, at row " << row;
    }
}

/*
 * The sequences that change the text, after a full row: they act on the last
 * cell, where the cursor is. After them, the wrap is not pending: there is an
 * empty cell in the row now, and the next character goes there.
 */
TEST_F(console_test_full_row, the_text_changes_from_the_last_cell)
{
    for (int row = 0; row < TEST_TERM_ROWS; row++) {
        for (const char *seq : {"J", "1J", "2J", "K", "1K", "2K",
                                "@", "9@", "P", "9P", "X", "9X"})
        {
            const string s = seq;
            const string what = "CSI " + s + ", at row " + to_string(row);
            vector<string> expected = rows;

            /* The whole row, or just its last cell */
            expected[row] = s == "1J" || s == "2J" || s == "1K" || s == "2K"
                ? ""
                : full_row.substr(1);

            for (int i = 0; i < TEST_TERM_ROWS; i++) {

                const bool other_side = s == "J" ? i > row : i < row;

                if (s == "2J" || (s.back() == 'J' && other_side))
                    expected[i] = "";
            }

            draw_full_row(row);
            console_write(("\033[" + s).c_str());
            ASSERT_NO_FATAL_FAILURE(check_screen(expected, what));

            console_write("Z");
            const u16 cell = test_video_framebuffer[row][TEST_TERM_COLS - 1];
            ASSERT_EQ((char)vgaentry_get_char(cell), 'Z') << what;
        }

        /* The ones that move the rows, and the cursor's one with them */
        for (const char *seq : {"L", "M", "S", "T"}) {
            draw_full_row(row);
            console_write((string("\033[") + seq + "Z").c_str());
            const u16 cell = test_video_framebuffer[row][TEST_TERM_COLS - 1];
            ASSERT_EQ((char)vgaentry_get_char(cell), 'Z') << "CSI " << seq;
        }
    }
}

TEST_F(console_test_full_row, the_cursor_has_the_color_of_the_cell_it_moves_to)
{
    for (int row = 0; row < TEST_TERM_ROWS; row++) {
        for (const char *seq : {"[A", "[B", "[C", "[D", "[E", "[F", "[G", "[H",
                                "[99G", "[99;99H", "[a", "[d", "[e", "[`",
                                "[s\033[u", "[L", "[M", "[S", "[T", "D", "M"})
        {
            draw_full_row(row);
            console_write((string("\033") + seq).c_str());

            /* Some of them leave the cursor after the last column */
            const u16 cell = test_video_framebuffer[cursor_row][cursor_col];

            ASSERT_EQ(cursor_color, vgaentry_get_fg(cell))
                << "ESC " << seq << ", at row " << row;
        }
    }
}

TEST_F(console_test_full_row, the_cursor_reports_the_last_column)
{
    for (int row = 0; row < TEST_TERM_ROWS; row++) {

        const string last_cell = report_of(row, TEST_TERM_COLS - 1);

        draw_full_row(row);
        ASSERT_EQ(reported_position(), last_cell);

        /* To ask does not move it: the next character goes on the next row */
        console_write("Z");
        ASSERT_EQ(cursor_col, 1);

        /* In any other column, it's just the column */
        set_cursor_to(row, 7);
        ASSERT_EQ(reported_position(), report_of(row, 7));
    }
}

/*
 * Where each sequence that moves the cursor goes, from the end of a full row:
 * it's a move from the last column. After that, the wrap is not pending now:
 * the next character stays in that cell. A tab is the exception: there is no
 * place for it to go to, so it does not move the cursor and the wrap remains.
 */
TEST_F(console_test_full_row, the_moves_begin_from_the_last_column)
{
    const int last = TEST_TERM_COLS - 1;
    const int row = 2;
    const struct {
        const char *seq;
        int row;
        int col;
    } moves[] = {

        /* To the left: the ones that a program uses to go back by some cells */
        { "\b",         row,     last - 1 },
        { "\b\b\b",     row,     last - 3 },
        { "\033[D",     row,     last - 1 },
        { "\033[0D",    row,     last - 1 },
        { "\033[5D",    row,     last - 5 },
        { "\033[99D",   row,     0        },

        /* To the right: the cursor is on the margin */
        { "\033[C",     row,     last     },
        { "\033[a",     row,     last     },

        /* To another row, on the same column */
        { "\033[A",     row - 1, last     },
        { "\033[B",     row + 1, last     },
        { "\033[e",     row + 1, last     },
        { "\033[5d",    4,       last     },
        { "\033M",      row - 1, last     },

        /* To a column that does not depend on where the cursor is */
        { "\r",         row,     0        },
        { "\n",         row + 1, 0        },
        { "\r\n",       row + 1, 0        },
        { "\033[E",     row + 1, 0        },
        { "\033[F",     row - 1, 0        },
        { "\033[7G",    row,     6        },
        { "\033[7`",    row,     6        },
        { "\033[2;3H",  1,       2        },
    };

    for (const auto &m : moves) {

        const string what = PrintToString(string(m.seq));

        draw_full_row(row);
        console_write(m.seq);
        EXPECT_EQ(reported_position(), report_of(m.row, m.col)) << what;
        EXPECT_EQ(cursor_row, m.row) << what;
        EXPECT_EQ(cursor_col, m.col) << what;

        console_write("Z");
        EXPECT_EQ(screen()[m.row].substr(m.col, 1), "Z") << what;
    }

    draw_full_row(row);
    console_write("\tZ");
    ASSERT_EQ(screen()[row], full_row);
    ASSERT_EQ(screen()[row + 1].substr(0, 1), "Z");
}

/*
 * The same for the line feeds: they move the cursor to the next row, in the
 * same column. On the last row the text moves instead, and the cursor stays.
 */
TEST_F(console_test_full_row, a_line_feed_keeps_the_last_column)
{
    const int last = TEST_TERM_COLS - 1;

    t->c_term.c_oflag &= ~(tcflag_t)(OPOST | ONLCR);

    for (int row : {2, TEST_TERM_ROWS - 1}) {
        for (const char *seq : {"\n", "\v", "\f", "\033D"}) {

            const string what = PrintToString(string(seq));
            const int next_row = min(row + 1, TEST_TERM_ROWS - 1);

            draw_full_row(row);
            console_write(seq);
            EXPECT_EQ(reported_position(), report_of(next_row, last)) << what;

            console_write("Z");
            const u16 cell = test_video_framebuffer[next_row][last];
            EXPECT_EQ((char)vgaentry_get_char(cell), 'Z') << what;
            EXPECT_EQ(screen()[next_row - 1], full_row) << what;
        }
    }
}

/*
 * The line feeds, for each scroll region and row of the cursor. On the last row
 * of the region, ESC D moves the text up; on the first, ESC M moves it down.
 * Anywhere else, also out of the region, they just move the cursor by one row,
 * if there is one. ESC E is ESC D, and then to the first column.
 */
TEST_F(console_test_counts, line_feeds_and_the_scroll_region)
{
    const int last_row = TEST_TERM_ROWS - 1;

    const auto check = [&](const char *seq, int top, int end, int row) {

        const string what =
            string("ESC ") + (seq + 1) + ", cursor at row " + to_string(row) +
            ", region " + to_string(top) + ".." + to_string(end - 1);

        const bool down = seq[1] != 'M';
        const bool scroll = row == (down ? end - 1 : top);
        const int next = down ? min(row + 1, last_row) : max(row - 1, 0);

        draw_rows();
        write_csi(to_string(top + 1) + ";" + to_string(end), 'r');
        set_cursor_to(row, 7);
        console_write(seq);

        ASSERT_EQ(cursor_row, scroll ? row : next) << what;
        ASSERT_EQ(cursor_col, seq[1] == 'E' ? 0 : 7) << what;
        check_screen(
            scroll ? rows_after(down ? 'S' : 'T', top, end, row, 1) : rows, what
        );
    };

    for (const char *seq : {"\033D", "\033E", "\033M"}) {
        for (int top = 0; top < TEST_TERM_ROWS; top++) {
            for (int end = top + 2; end <= TEST_TERM_ROWS; end++) {
                for (int row = 0; row < TEST_TERM_ROWS; row++)
                    ASSERT_NO_FATAL_FAILURE(check(seq, top, end, row));
            }
        }
    }
}

TEST_F(console_test_full_row, a_reverse_line_feed_keeps_the_last_column)
{
    const int last = TEST_TERM_COLS - 1;

    /* On the first row, the text moves down and the cursor stays there */
    for (int row : {0, 2}) {

        const int next_row = max(row - 1, 0);

        draw_full_row(row);
        console_write("\033M");
        ASSERT_EQ(reported_position(), report_of(next_row, last));

        console_write("Z");
        const u16 cell = test_video_framebuffer[next_row][last];
        ASSERT_EQ((char)vgaentry_get_char(cell), 'Z');
        ASSERT_EQ(screen()[next_row + 1], full_row);
    }
}

TEST_F(console_test, csi_ed_3_J_erases_the_history_too)
{
    write_numbered_rows(12);
    console_write("\033[3;6H\033[3JX");

    /* The cursor stays where it is, and the next character goes there */
    const char *const after = R"(
      +--------------------+
      |                    |
      |                    |
      |     X$             |
      |                    |
      |                    |
      +--------------------+
   )";
    check_screen_vs_expected(after);

    /* There is nothing to scroll back to */
    t->tintf->scroll_up(t->tstate, 100);
    ASSERT_TRUE(cursor_enabled);
    check_screen_vs_expected(after);

    /* What goes out of the screen from now on is history, as usual */
    console_write("\033[5;1Hlast\r\nnew\r\n");
    check_screen_vs_expected(R"(
      +--------------------+
      |     X              |
      |                    |
      |last                |
      |new                 |
      |$                   |
      +--------------------+
   )");

    t->tintf->scroll_up(t->tstate, 100);
    check_screen_vs_expected(R"(
      +--------------------+
      |                    |
      |                    |
      |     X              |
      |                    |
      |last                |
      +--------------------+
   )");

    t->tintf->scroll_down(t->tstate, 100);
    ASSERT_EQ(cursor_row, 4);
    ASSERT_EQ(cursor_col, 0);
}

/*
 * What the two `clear` programs write. The one of ncurses has the sequence for
 * the history after the one for the screen, and the one of BusyBox does not.
 */
TEST_F(console_test, the_clear_programs)
{
    const char *const empty = R"(
      +--------------------+
      |$                   |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )";

    write_numbered_rows(12);
    console_write("\033[H\033[J");
    check_screen_vs_expected(empty);
    t->tintf->scroll_up(t->tstate, 100);
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][0]), 'r');
    t->tintf->scroll_down(t->tstate, 100);
    check_screen_vs_expected(empty);

    write_numbered_rows(12);
    console_write("\033[H\033[J\033[3J");
    check_screen_vs_expected(empty);
    t->tintf->scroll_up(t->tstate, 100);
    check_screen_vs_expected(empty);
}

/*
 * A terminal after a reset is like a new one. For each piece of state that it
 * has: change that, reset, and then do something that depends on it. What that
 * draws must be the same as on a terminal where nothing had happened before.
 */
TEST_F(console_test_counts, a_reset_terminal_is_like_a_new_one)
{
    const string rows_to_scroll = "a\r\nb\r\nc\r\nd\r\ne\r\nf\r\n";

    const struct {
        const char *what;
        string change;
        string use;
    } cases[] = {
        { "text",            "\033[3;5Habc",           "X"                   },
        { "pending wrap",    string(20, 'x'),          "X"                   },
        { "color",           "\033[31;44m",            "X"                   },
        { "bold",            "\033[1m",                "\033[31mX"           },
        { "reverse",         "\033[7m",                "\033[31mX"           },
        { "charset",         "\033(0",                 "q"                   },
        { "other charset",   "\033)B",                 "\016q"               },
        { "shift out",       "\016",                   "q"                   },
        { "saved cursor",    "\033[3;5H\033[s",        "\033[uX"             },
        { "hidden cursor",   "\033[?25l",              "X"                   },
        { "scroll region",   "\033[2;4r",              rows_to_scroll        },
        { "alternate screen", "main\033[?1049h",       "X\033[?1049lY"       },
        { "alternate region", "\033[?1049h\033[2;4r",  "\033[?1049h" +
                                                       rows_to_scroll        },
        { "parser",          "\033[31",                "X"                   },
    };

    const auto draw = [&](const string &s) {

        console_write(s.c_str(), s.size());


        const u16 *const fb = &test_video_framebuffer[0][0];
        vector<int> state(fb, fb + TEST_TERM_ROWS * TEST_TERM_COLS);

        state.insert(state.end(), {
            cursor_enabled, cursor_row, cursor_col, cursor_color
        });
        return state;
    };

    for (const auto &c : cases) {

        /* A new terminal */
        TearDown();
        SetUp();
        const vector<int> expected = draw(c.use);

        /* All in one write, and then in different ones */
        TearDown();
        SetUp();
        EXPECT_EQ(draw(c.change + "\033c" + c.use), expected)
            << c.what;

        TearDown();
        SetUp();
        draw(c.change);
        draw("\033c");
        EXPECT_EQ(draw(c.use), expected)
            << c.what << ", in three writes";
    }
}

TEST_F(console_test, a_reset_terminal_has_no_history)
{
    const char *const empty = R"(
      +--------------------+
      |$                   |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )";

    write_numbered_rows(12);
    console_write("\033[3J\r\nabc\r\n\033c");
    check_screen_vs_expected(empty);
    t->tintf->scroll_up(t->tstate, 100);
    check_screen_vs_expected(empty);
}

TEST_F(console_test_full_row, il_and_dl_do_not_move_the_cursor)
{
    for (const char *seq : {"\033[L", "\033[M", "\033[9L", "\033[9M"}) {

        draw_rows();
        set_cursor_to(2, 7);
        console_write(seq);
        ASSERT_EQ(reported_position(), report_of(2, 7)) << seq + 1;

        draw_full_row(2);
        console_write(seq);
        ASSERT_EQ(reported_position(), report_of(2, TEST_TERM_COLS - 1))
            << seq + 1 << ", after a full row";
    }
}

/*
 * A screen of any size, for a terminal that may have no memory for it. This
 * video interface does as the framebuffer console: it draws whole rows, with as
 * many cells as the columns of the terminal, that the terminal tells it.
 */
static struct term_params big_screen;
static vector<vector<u16>> big_fb;

static void big_vi_set_char_at(u16 row, u16 col, u16 entry)
{
    ASSERT_LT(row, big_screen.rows);
    ASSERT_LT(col, big_screen.cols);
    big_fb[row][col] = entry;
}

static void big_vi_set_row(u16 row, u16 *data, bool fpu_allowed)
{
    ASSERT_LT(row, big_screen.rows);
    copy_n(data, big_screen.cols, big_fb[row].begin());
}

static void big_vi_clear_row(u16 row, u8 color)
{
    ASSERT_LT(row, big_screen.rows);
    fill(big_fb[row].begin(), big_fb[row].end(), make_vgaentry(' ', color));
}

static void big_vi_move_cursor(u16 row, u16 col, int color)
{
    ASSERT_LT(row, big_screen.rows);
    ASSERT_LT(col, big_screen.cols);
    cursor_row = row;
    cursor_col = col;
}

static void big_vi_set_term_size(u16 rows, u16 cols)
{
    big_screen.rows = rows;
    big_screen.cols = cols;
}

static const struct video_interface big_screen_vi =
{
    big_vi_set_char_at,
    big_vi_set_row,
    big_vi_clear_row,
    big_vi_move_cursor,
    test_vi_enable_cursor,
    test_vi_disable_cursor,
    NULL, /* scroll_one_line_up */
    NULL, /* redraw_static_elements */
    NULL, /* disable_static_elems_refresh */
    NULL, /* enable_static_elems_refresh */
    big_vi_set_term_size,
};

class console_test_big_screen : public console_test_counts {
public:

    int rows = TEST_TERM_ROWS;
    int cols = TEST_TERM_COLS;
    bool enough_memory = true;

    void init_first_term() override {

        big_screen = {};     /* nobody can draw before knowing the size */
        big_fb.assign(rows, vector<u16>(cols));

        if (!enough_memory)
            kmalloc_with_guards.max_size = 2 * KB;

        init_first_video_term(&big_screen_vi, (u16)rows, (u16)cols, -1);
        kmalloc_with_guards.max_size = SIZE_MAX;
    }

    static string row_text(int row) {

        string s;

        for (u16 entry : big_fb[row])
            s += (char)vgaentry_get_char(entry);

        return s.substr(0, s.find_last_not_of(' ') + 1);
    }
};

TEST_F(console_test_big_screen, the_terminal_is_not_bigger_than_its_buffer)
{
    const auto check = [&]() {

        const int max_rows = enough_memory ? rows : min(rows, 25);
        const int max_cols = enough_memory ? cols : min(cols, 80);
        const int last = max_rows - 1;

        ASSERT_EQ(big_screen.rows, max_rows);
        ASSERT_EQ(big_screen.cols, max_cols);
        ASSERT_EQ(t->tparams.rows, max_rows);
        ASSERT_EQ(t->tparams.cols, max_cols);

        /* More text than the screen: it scrolls, and the last row is empty */
        for (int i = 0; i < 99; i++)
            console_write(("line " + to_string(i) + "\r\n").c_str());

        const auto check_lines = [&]() {
            for (int i = 0; i < last; i++)
                ASSERT_EQ(row_text(i), "line " + to_string(99 - last + i));
        };

        ASSERT_NO_FATAL_FAILURE(check_lines());
        ASSERT_EQ(row_text(last), "");
        ASSERT_EQ(cursor_row, last);

        /* The whole screen is the scroll region: rows move up to the last */
        console_write("\033[1;1H\033[M");
        ASSERT_EQ(row_text(last - 2), "line 98");
        console_write("\033[L");
        ASSERT_EQ(row_text(last - 1), "line 98");
        console_write("\033[T\033[S");
        ASSERT_EQ(row_text(last - 1), "line 98");
        ASSERT_EQ(row_text(last), "");
        console_write(("\rline " + to_string(99 - last)).c_str());
        ASSERT_NO_FATAL_FAILURE(check_lines());

        /* The alternate screen, down to its last cell, and then back */
        console_write("\033[?1049h");

        for (int i = 0; i < rows + 5; i++)
            console_write("\n");

        ASSERT_EQ(cursor_row, last);

        for (int i = 0; i < cols; i++)
            console_write("\t");

        ASSERT_EQ(cursor_row, last);
        ASSERT_EQ(cursor_col, max_cols - 1);
        console_write("\033[99S\033[99T\033[99L\033[99M");
        console_write("\033[?1049l");
        ASSERT_NO_FATAL_FAILURE(check_lines());
        ASSERT_TRUE(kmalloc_with_guards.are_guard_zones_intact());
    };

    const struct {
        int rows;
        int cols;
    } sizes[] = { {10, 40}, {25, 80}, {37, 100}, {25, 100}, {37, 80} };

    for (const auto &s : sizes) {
        for (bool mem : {true, false}) {

            TearDown();
            rows = s.rows;
            cols = s.cols;
            enough_memory = mem;
            SetUp();

            check();

            if (HasFatalFailure()) {
                FAIL() << "with a screen of " << rows << "x" << cols
                       << (mem ? "" : ", and no memory for it");
            }
        }
    }
}

TEST_F(console_test_full_row, csi_s_saves_the_pending_wrap_too)
{
    const int last = TEST_TERM_COLS - 1;

    for (int row = 0; row < TEST_TERM_ROWS; row++) {

        /* From the end of a full row, the text goes on where it was */
        draw_full_row(row);
        console_write("\033[s\033[1;1H\033[u");
        ASSERT_EQ(reported_position(), report_of(row, last));
        console_write("Z");
        ASSERT_EQ(cursor_col, 1);
        ASSERT_EQ(screen()[cursor_row - 1], full_row);
        ASSERT_EQ(screen()[cursor_row].substr(0, 1), "Z");

        /* On the last column, but with no wrap pending there */
        draw_full_row(row);
        set_cursor_to(row, last);
        console_write("\033[s\033[1;1H" "\033[uZ");
        const u16 cell = test_video_framebuffer[row][last];
        ASSERT_EQ((char)vgaentry_get_char(cell), 'Z');
    }
}

/*
 * terminfo(5), back_color_erase: "screen erased with background color". All the
 * cells that a sequence makes empty have the colors that the program has set by
 * then, and the other ones keep their own. Bold and reverse video do not count:
 * they are for the characters that are written.
 */
TEST_F(console_test_counts, the_empty_cells_have_the_current_background)
{
    const int last_row = TEST_TERM_ROWS - 1;
    const int last_col = TEST_TERM_COLS - 1;

    const struct {
        const char *what;
        int row;                 /* the cursor's position */
        int col;
        const char *region;
        const char *seq;
        function<bool(int, int)> is_empty;
    } cases[] = {
        { "EL 0", 2, 7, "", "\033[K",  [](int r, int c) {
            return r == 2 && c >= 7;
        }},
        { "EL 1", 2, 7, "", "\033[1K", [](int r, int c) {
            return r == 2 && c <= 7;
        }},
        { "EL 2", 2, 7, "", "\033[2K", [](int r, int c) {
            return r == 2;
        }},
        { "ED 0", 2, 7, "", "\033[J",  [](int r, int c) {
            return r > 2 || (r == 2 && c >= 7);
        }},
        { "ED 1", 2, 7, "", "\033[1J", [](int r, int c) {
            return r < 2 || (r == 2 && c <= 7);
        }},
        { "ED 2", 2, 7, "", "\033[2J", [](int r, int c) { return true; } },
        { "ED 3", 2, 7, "", "\033[3J", [](int r, int c) { return true; } },
        { "ECH",  2, 7, "", "\033[3X", [](int r, int c) {
            return r == 2 && IN_RANGE(c, 7, 10);
        }},
        { "ICH",  2, 7, "", "\033[3@", [](int r, int c) {
            return r == 2 && IN_RANGE(c, 7, 10);
        }},
        { "DCH",  2, 7, "", "\033[3P", [=](int r, int c) {
            return r == 2 && c > last_col - 3;
        }},
        { "IL",   2, 7, "", "\033[2L", [](int r, int c) {
            return r == 2 || r == 3;
        }},
        { "DL",   2, 7, "", "\033[2M", [=](int r, int c) {
            return r > last_row - 2;
        }},
        { "SU",   2, 7, "", "\033[2S", [=](int r, int c) {
            return r > last_row - 2;
        }},
        { "SD",   2, 7, "", "\033[2T", [](int r, int c) { return r < 2; } },
        { "SU in a region", 0, 0, "2;4", "\033[S", [](int r, int c) {
            return r == 3;
        }},
        { "SD in a region", 0, 0, "2;4", "\033[T", [](int r, int c) {
            return r == 1;
        }},
        { "LF",   last_row, 7, "",  "\n", [=](int r, int c) {
            return r == last_row;
        }},
        { "IND",  last_row, 7, "",  "\033D", [=](int r, int c) {
            return r == last_row;
        }},
        { "NEL",  last_row, 7, "",  "\033E", [=](int r, int c) {
            return r == last_row;
        }},
        { "VT",   last_row, 7, "",  "\v", [=](int r, int c) {
            return r == last_row;
        }},
        { "RI",   0, 7, "", "\033M", [](int r, int c) { return r == 0; } },
        { "LF in a region", 3, 7, "2;4", "\n", [](int r, int c) {
            return r == 3;
        }},
        { "RI in a region", 1, 7, "2;4", "\033M", [](int r, int c) {
            return r == 1;
        }},
        { "1049", 2, 7, "", "\033[?1049h", [](int r, int c) { return true; } },
    };

    const u8 yellow_on_blue = make_color(COLOR_YELLOW, COLOR_BLUE);
    const u8 red_on_blue = make_color(COLOR_RED, COLOR_BLUE);
    const u8 on_blue = make_color(DEFAULT_FG_COLOR, COLOR_BLUE);
    const u8 both_bright =
        make_color(COLOR_BRIGHT_MAGENTA, COLOR_BRIGHT_YELLOW);

    const struct {
        const char *seq;
        u8 color;
    } colors[] = {
        { "\033[33;44m",                       yellow_on_blue            },
        { "\033[44m",                          on_blue                   },
        { "\033[44m\033[m",                    DEFAULT_COLOR16           },
        { "\033[33;44m\033[39;49m",            DEFAULT_COLOR16           },
        { "\033[38;5;1;48;5;4m",               red_on_blue               },
        { "\033[95;103m",                      both_bright               },

        /* Bold, reverse, and both: they are of the characters */
        { "\033[1m",                           DEFAULT_COLOR16           },
        { "\033[7m",                           DEFAULT_COLOR16           },
        { "\033[1;7m",                         DEFAULT_COLOR16           },
        { "\033[1;33;44m",                     yellow_on_blue            },
        { "\033[33;44;7m",                     yellow_on_blue            },
        { "\033[7m\033[33;1;44m",              yellow_on_blue            },
        { "\033[7;44m\033[27m",                on_blue                   },

        /* The color that comes back with the cursor */
        { "\033[7;44m\0337\033[0;41m\0338",    on_blue                   },
        { "\033[7m\0337\033[44m\0338",         DEFAULT_COLOR16           },
    };

    for (const char *screen : {"\033[?1049l", "\033[?1049h"}) {
        for (const auto &color : colors) {
            for (const auto &c : cases) {

                console_write("\033c");
                console_write(screen);

                for (int row = 0; row < TEST_TERM_ROWS; row++) {
                    set_cursor_to(row, 0);
                    console_write(string(TEST_TERM_COLS, 'x').c_str());
                }

                write_csi(c.region, 'r');
                set_cursor_to(c.row, c.col);
                console_write(color.seq);
                console_write(c.seq);

                /* Also in the terminal's buffer, for what it draws again */
                t->tintf->pause_output(t->tstate);
                t->tintf->restart_output(t->tstate);

                for (int row = 0; row < TEST_TERM_ROWS; row++) {
                    for (int col = 0; col < TEST_TERM_COLS; col++) {

                        const u16 expected =
                            c.is_empty(row, col)
                                ? make_vgaentry(' ', color.color)
                                : make_vgaentry('x', DEFAULT_COLOR16);

                        ASSERT_EQ(test_video_framebuffer[row][col], expected)
                            << c.what << ", at row " << row << ", col " << col;
                    }
                }
            }
        }
    }
}

/* The row that a full one scrolls in, in one write with the change of color */
TEST_F(console_test_counts, a_wrapped_line_brings_in_a_row_with_its_color)
{
    const int row = TEST_TERM_ROWS - 1;
    const u8 on_blue = make_color(DEFAULT_FG_COLOR, COLOR_BLUE);

    const struct {
        const char *attrs;
        u8 y_color;             /* of the character that goes on that row */
    } cases[] = {
        { "",          on_blue                                    },
        { "\033[1m",   make_color(COLOR_BRIGHT_WHITE, COLOR_BLUE) },
        { "\033[7m",   make_color(COLOR_BLUE, DEFAULT_FG_COLOR)   },
        { "\033[1;7m", make_color(COLOR_BLUE, COLOR_BRIGHT_WHITE) },
    };

    for (const auto &c : cases) {

        console_write("\033c");
        set_cursor_to(row, 0);
        console_write((string(TEST_TERM_COLS, 'x') + "\033[44m" +
                       c.attrs + "y").c_str());

        check_color_at(row, 0, c.y_color);

        for (int col = 1; col < TEST_TERM_COLS; col++)
            ASSERT_NO_FATAL_FAILURE(check_color_at(row, col, on_blue));
    }
}

/* printk() has its own color, also for the rows that its text brings in */
TEST_F(console_test_counts, raw_write_ignores_the_background_of_the_program)
{
    const int row = TEST_TERM_ROWS - 1;

    set_cursor_to(row, 0);
    console_write("\033[44m");
    console_write_raw("message\n");
    check_color_at(row, 0, DEFAULT_COLOR16);

    console_write("\n");
    check_color_at(row, 0, make_color(DEFAULT_FG_COLOR, COLOR_BLUE));
}

/*
 * DECSC and DECRC, `sc` and `rc` in terminfo: they are about the cursor and how
 * the next character looks like, that is position, pending wrap, attributes,
 * colors and charsets.
 */
TEST_F(console_test_counts, esc_7_and_8_save_and_restore_the_cursor)
{
    const string full_row(TEST_TERM_COLS, 'x');
    const u8 blue = make_color(DEFAULT_FG_COLOR, COLOR_BLUE);
    const u8 yellow = make_color(COLOR_BRIGHT_YELLOW, COLOR_BLUE);
    const u8 dark_yellow = make_color(COLOR_YELLOW, COLOR_BLUE);
    const u8 reversed = make_color(COLOR_BLUE, DEFAULT_FG_COLOR);
    const u8 line = 0xc4;       /* 'q' in the DEC special graphics */

    const struct {
        const char *what;
        string text;            /* the last character is the one to look at */
        int row;
        int col;
        u8 c;
        u8 color;
    } cases[] = {

        { "position",       "\033[3;5H\0337\033[H" "ab\0338x",
           2, 4, 'x', DEFAULT_COLOR16 },
        { "twice",          "\033[3;5H\0337\033[H\0338\033[H\0338x",
           2, 4, 'x', DEFAULT_COLOR16 },
        { "pending wrap",   full_row + "\0337\033[4;4H\0338x",
           1, 0, 'x', DEFAULT_COLOR16 },
        { "last column",    "\033[1;20H\0337\033[4;4H\0338x",
           0, TEST_TERM_COLS - 1, 'x', DEFAULT_COLOR16 },
        { "colors",         "\033[44m\0337\033[31;42m\0338x",
           0, 0, 'x', blue },
        { "bold",           "\033[1;33;44m\0337\033[m\0338x",
           0, 0, 'x', yellow },
        { "not only shown", "\033[1;33;44m\0337\033[m\0338\033[22mx",
           0, 0, 'x', dark_yellow },
        { "reverse",        "\033[7;44m\0337\033[m\0338x",
           0, 0, 'x', reversed },
        { "not reversed",   "\033[44m\0337\033[7m\0338x",
           0, 0, 'x', blue },
        { "G0",             "\033(0\0337\033(B\0338q",
           0, 0, line, DEFAULT_COLOR16 },
        { "G1 in use",      "\016\0337\017\0338q",
           0, 0, line, DEFAULT_COLOR16 },
        { "G0 in use",      "\0337\016\0338q",
           0, 0, 'q', DEFAULT_COLOR16 },
        { "G1",             "\033)B\0337\033)0\0338\016q",
           0, 0, 'q', DEFAULT_COLOR16 },

        /* Nothing saved: the top left, and all the rest as at the beginning */
        { "never saved",    "\033[3;5H\033[1;44m\016\0338q",
           0, 0, 'q', DEFAULT_COLOR16 },
        { "before a reset", "\033[3;5H\033[44m\016\0337\033c\033[2;2H\0338q",
           0, 0, 'q', DEFAULT_COLOR16 },

        /* CSI s and CSI u: the same position, and nothing else */
        { "CSI s, CSI u",   "\033[3;5H\033[44m\033[s\033[H\033[m\033[ux",
           2, 4, 'x', DEFAULT_COLOR16 },
        { "ESC 7, CSI u",   "\033[3;5H\033[44m\0337\033[H\033[m\033[ux",
           2, 4, 'x', DEFAULT_COLOR16 },
        { "CSI s, ESC 8",   "\033[44m\0337\033[m\033[3;5H\033[s\033[H\0338x",
           2, 4, 'x', blue },

        /* Each screen has its own */
        { "main screen",    "\033[3;5H\033[44m\0337\033[?1049h\033[H\033[42m"
                            "\0337\033[?1049l\033[H\0338x",
           2, 4, 'x', blue },
        { "CSI s there",    "\033[3;5H\033[s\033[?1049h\033[H\033[s"
                            "\033[?1049l\033[H\033[ux",
           2, 4, 'x', DEFAULT_COLOR16 },
        { "never there",    "\033[3;5H\033[44m\0337\033[?1049h\0338x",
           0, 0, 'x', DEFAULT_COLOR16 },
    };

    for (const auto &c : cases) {

        const u16 expected = make_vgaentry(c.c, c.color);

        console_write("\033c");
        console_write(c.text.c_str());
        EXPECT_EQ(test_video_framebuffer[c.row][c.col], expected) << c.what;
        EXPECT_EQ(cursor_row, c.row) << c.what;
        console_write("\033[?1049l");
    }
}

/*
 * The alternate screen, by the private modes 47, 1047 and 1049 of xterm: see
 * "XTerm Control Sequences", in DECSET and DECRST.
 */
class console_test_alt_screen : public console_test_counts {
public:

    static constexpr const char *all_modes[] = { "47", "1047", "1049" };

    void set_mode(const string &mode, bool on) {
        write_csi("?" + mode, on ? 'h' : 'l');
    }

    /* `text` at the beginning of the row, and the cursor after it */
    void write_at(int row, const string &text) {
        set_cursor_to(row, 0);
        console_write(text.c_str());
    }

    /* All that the user can see going back, from the oldest row */
    vector<string> history() {

        vector<string> res;
        t->tintf->scroll_up(t->tstate, 100000);

        for (int i = 0; i < 1000; i++) {

            const vector<string> before = screen();

            res.push_back(before[0]);
            t->tintf->scroll_down(t->tstate, 1);

            if (screen() == before)
                break;
        }

        return res;
    }
};

constexpr const char *console_test_alt_screen::all_modes[];

TEST_F(console_test_alt_screen, there_are_two_screens)
{
    const vector<string> main = { "", "main", "", "", "" };
    const vector<string> alt = { "", "", "", "alt", "" };
    const vector<string> empty(TEST_TERM_ROWS);

    for (const string mode : all_modes) {

        console_write("\033c");
        write_at(1, "main");
        set_mode(mode, true);
        ASSERT_NO_FATAL_FAILURE(check_screen(empty, mode + ": first time"));

        write_at(3, "alt");
        set_mode(mode, false);
        ASSERT_NO_FATAL_FAILURE(check_screen(main, mode + ": back"));

        /* The mode 47 clears nothing, and the others do it, but not when... */
        set_mode("47", true);
        ASSERT_NO_FATAL_FAILURE(
            check_screen(mode == "1047" ? empty : alt, mode + ": as it was")
        );
        set_mode("47", false);

        /* ...we are on the main screen already */
        set_mode(mode, false);
        ASSERT_NO_FATAL_FAILURE(check_screen(main, mode + ": twice off"));

        set_mode(mode, true);
        write_at(3, "alt");
        set_mode("47", true);
        ASSERT_NO_FATAL_FAILURE(check_screen(alt, mode + ": twice on"));

        set_mode("1049", true);
        ASSERT_NO_FATAL_FAILURE(check_screen(empty, mode + ": 1049 clears"));

        /* A reset is for both of them */
        write_at(3, "alt");
        console_write("\033c");
        ASSERT_NO_FATAL_FAILURE(check_screen(empty, mode + ": reset"));
        set_mode("47", true);
        ASSERT_NO_FATAL_FAILURE(check_screen(empty, mode + ": reset, alt"));
    }
}

TEST_F(console_test_alt_screen, the_cursor_is_saved_only_by_1049)
{
    const u8 blue = make_color(DEFAULT_FG_COLOR, COLOR_BLUE);
    const u8 red = make_color(DEFAULT_FG_COLOR, COLOR_RED);

    for (const string mode : all_modes) {

        const bool saved = mode == "1049";

        console_write("\033c\033[3;5H\033[44m");
        set_mode(mode, true);
        ASSERT_EQ(cursor_row, 2) << mode;
        ASSERT_EQ(cursor_col, 4) << mode;

        /* The mode 1049 clears with the background of the program */
        check_color_at(4, 4, saved ? blue : DEFAULT_COLOR16);

        console_write("\033[2;2H\033[41m\0337");
        set_mode(mode, false);
        ASSERT_EQ(cursor_row, saved ? 2 : 1) << mode;
        ASSERT_EQ(cursor_col, saved ? 4 : 1) << mode;

        console_write("x");
        ASSERT_NO_FATAL_FAILURE(
            check_color_at(saved ? 2 : 1, saved ? 4 : 1, saved ? blue : red)
        ) << mode;

        /* Nothing to leave: the cursor stays */
        console_write("\033[4;4H");
        set_mode(mode, false);
        ASSERT_EQ(cursor_row, 3) << mode;
    }

    /* Also with a wrap pending */
    console_write("\033c");
    console_write(string(TEST_TERM_COLS, 'x').c_str());
    set_mode("1049", true);
    console_write("\033[4;4H");
    set_mode("1049", false);
    console_write("y");
    ASSERT_EQ(cursor_row, 1);
    ASSERT_EQ(cursor_col, 1);
}

/* What scrolls there is lost: the history is the one of the main screen */
TEST_F(console_test_alt_screen, the_history_is_of_the_main_screen)
{
    for (const string mode : all_modes) {
        for (int lines : {0, 7, 300}) {

            vector<string> before;

            console_write("\033c");

            for (int i = 0; i < lines; i++)
                console_write(("main " + to_string(i) + "\r\n").c_str());

            before = history();
            set_mode(mode, true);

            for (int i = 0; i < 300; i++)
                console_write(("\r\nalt " + to_string(i)).c_str());

            ASSERT_NO_FATAL_FAILURE(
                check_screen({"alt 295", "alt 296", "alt 297", "alt 298",
                              "alt 299"}, mode)
            );

            /* Nothing to go back to */
            t->tintf->scroll_up(t->tstate, 100);
            ASSERT_EQ(screen()[0], "alt 295") << mode;
            ASSERT_TRUE(cursor_enabled) << mode;
            t->tintf->scroll_down(t->tstate, 100);

            set_mode(mode, false);
            ASSERT_EQ(history(), before) << mode << ", lines: " << lines;
        }
    }
}

/* The user was looking at the history when a program changed the screen */
TEST_F(console_test_alt_screen, the_view_goes_to_the_alternate_screen)
{
    for (int i = 0; i < 20; i++)
        console_write(("main " + to_string(i) + "\r\n").c_str());

    t->tintf->scroll_up(t->tstate, 3);
    ASSERT_EQ(screen()[0], "main 13");

    set_mode("1049", true);
    write_at(0, "alt");
    ASSERT_NO_FATAL_FAILURE(check_screen({"alt", "", "", "", ""}, "alt"));

    set_mode("1049", false);
    ASSERT_NO_FATAL_FAILURE(
        check_screen({"main 16", "main 17", "main 18", "main 19", ""}, "main")
    );
}

/* The allocations, that nobody can do while drawing */
class allocs_not_while_drawing : public not_while_drawing {
public:

    int allocs = 0;

    allocs_not_while_drawing() : not_while_drawing(&kmalloc_lock) { }

    void *general_kmalloc(size_t *size, u32 flags) override {
        allocs++;
        return KernelSingleton::general_kmalloc(size, flags);
    }
};

/*
 * The alternate screen gets its memory when a program goes there for the first
 * time, and that's in the middle of a text: what comes before the sequence is
 * for the main screen, and what comes after it is for the alternate one.
 */
TEST_F(console_test, the_alternate_screen_is_not_allocated_while_drawing)
{
    const auto check = [](const string &what, const string &row0) {

        for (size_t i = 0; i < TEST_TERM_COLS; i++) {
            ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][i]),
                      i < row0.size() ? row0[i] : ' ') << what << ", col " << i;
        }

        ASSERT_TRUE(cursor_enabled) << what;
        ASSERT_EQ(cursor_row, 0) << what;
        ASSERT_EQ(cursor_col, row0.size()) << what;
    };

    const struct {
        string what;
        function<void(const string &)> write;
    } writers[] = {
        {
            "a write that cannot sleep",
            [&](const string &s) { console_write(s.data(), s.size()); }
        },
        {
            "a write that can sleep",
            [&](const string &s) {
                force_enable_preemption();
                console_write(s.data(), s.size());
                disable_preemption();
            }
        },
        {
            "the echo of what is typed",
            [&](const string &s) {
                set_lflags(ECHOCTL, false);
                for (char c : s)
                    feed_key((u8)c);
            }
        },
    };

    for (const auto &w : writers) {

        TearDown();
        SetUp();
        allocs_not_while_drawing mem;

        w.write("main\033[?25h\033[?1049l\033[?47l");
        EXPECT_EQ(mem.allocs, 0) << w.what;

        w.write("!\033[?1049h\033[Halt");
        EXPECT_EQ(mem.allocs, 1) << w.what;
        check(w.what + ": alternate", "alt");

        w.write("\033[?1049l+");
        check(w.what + ": main", "main!+");

        w.write("\033[?47h\033[4G");
        check(w.what + ": alternate again", "alt");
        EXPECT_EQ(mem.allocs, 1) << w.what;
        EXPECT_EQ(mem.wrong_acquires, 0) << w.what;
    }
}

/*
 * The tab stops: `hts` (ESC H) and `tbc` (CSI 3 g) in terminfo, HTS and TBC in
 * ECMA-48 (8.3.62 and 8.3.154).
 */
TEST_F(console_test_counts, tab_stops)
{
    const int last = TEST_TERM_COLS - 1;

    const struct {
        string text;                /* what a program writes */
        vector<int> stops;          /* where the tabs go after that */
    } cases[] = {

        { "",                                   { 8, 16, last }             },
        { "\033[1;4H\033H",                     { 3, 8, 16, last }          },
        { "\033[3;4H\033H\033[2;11H\033H",      { 3, 8, 10, 16, last }      },
        { "\033[1;4H\033H\033H",                { 3, 8, 16, last }          },
        { "\033[1;9H\033[g",                    { 16, last }                },
        { "\033[1;9H\033[0g",                   { 16, last }                },
        { "\033[1;8H\033[g",                    { 8, 16, last }             },
        { "\033[3g",                            { last }                    },
        { "\033[3g\033[1;6H\033H",              { 5, last }                 },

        /* From the last column, also after a full row */
        { "\033[1;20H\033H",                    { 8, 16, last }             },
        { string(20, 'x') + "\033H",            { 8, 16, last }             },

        /* The other ones of ECMA-48, that nobody uses */
        { "\033[1;9H\033[1g",                   { 8, 16, last }             },
        { "\033[1;9H\033[4g",                   { 8, 16, last }             },

        /* The two screens have the same ones */
        { "\033[1;4H\033H\033[?1049h",          { 3, 8, 16, last }          },
        { "\033[?1049h\033[3g\033[?1049l",      { last }                    },

        /* What clears the screen or moves the text does nothing to them */
        { "\033[1;4H\033H\033[2J\033[3J",       { 3, 8, 16, last }          },
        { "\033[1;4H\033H\033[99S\n\n\n\n\n\n", { 3, 8, 16, last }          },

        /* A reset does */
        { "\033[1;4H\033H\033c",                { 8, 16, last }             },
        { "\033[3g\033c",                       { 8, 16, last }             },
    };

    for (const auto &c : cases) {

        vector<int> stops;

        console_write("\033c");
        console_write(c.text.c_str());
        console_write("\033[2;1H\033[2K");

        for (size_t i = 0; i < c.stops.size(); i++) {
            feed_key('\t');
            stops.push_back(cursor_col);
        }

        EXPECT_EQ(stops, c.stops) << "text: '" << c.text << "'";

        /* The erase goes back over them, whatever the stops are now */
        console_write("\033[3g");

        for (size_t i = stops.size(); i > 0; i--) {
            feed_key(0x7f);
            EXPECT_EQ(cursor_col, i > 1 ? stops[i - 2] : 0) << c.text;
        }

        console_write("\033[?1049l");
        ASSERT_TRUE(kmalloc_with_guards.are_guard_zones_intact());
    }
}

/*
 * The insert mode: `smir` and `rmir` in terminfo, IRM in ECMA-48 (7.2.10). A
 * character moves the ones from the cursor on, instead of taking their place.
 */
TEST_F(console_test_counts, insert_mode)
{
    const string full = "abcdefghijklmnopqrst";
    const vector<vector<string>> cases = {

        /* text, then the first rows of the screen */
        { "abcd\033[1;3H\033[4hXY",               "abXYcd"                 },
        { "abcd\033[1;3H\033[4hX\033[4lY",        "abXYd"                  },
        { "abcd\033[1;3H\033[4;20hXY",            "abXYcd"                 },
        { "abcd\033[1;3H\033[20;4hXY",            "abXYcd"                 },
        { "abcd\033[1;3H\033[4h\033[1;4lXY",      "abXY"                   },
        { "abcd\033[1;3H\033[4h\033cXY",          "XY"                     },

        /* Not that mode */
        { "abcd\033[1;3H\033[?4hXY",              "abXY"                   },
        { "abcd\033[1;3H\033[40hXY",              "abXY"                   },
        { "abcd\033[1;3H\033[hXY",                "abXY"                   },
        { "abcd\033[1;3H\033[4h\033[?4lXY",       "abXYcd"                 },

        /* What goes out of the row is lost, and the next one doesn't move */
        { full + "12\033[1;1H\033[4hXY",     "XY" + full.substr(0, 18), "12" },
        { full + "12\033[1;20H\033[4hX",     full.substr(0, 19) + "X",  "12" },
        { full + "12\033[1;20H\033[4hXYZ",
          full.substr(0, 19) + "X", "YZ12"                         },

        /* Nor what's not a character to write */
        { "abcd\033[1;3H\033[4h\rX\b\tY",         "Xabcd   Y"              },
        { "abcd\033[1;3H\033[4h\nX",              "abcd",       "  X" },
    };

    t->c_term.c_oflag &= ~(tcflag_t)OPOST;

    for (const auto &c : cases) {

        vector<string> expected(TEST_TERM_ROWS);
        copy(c.begin() + 1, c.end(), expected.begin());

        console_write("\033c");
        console_write(c[0].c_str());
        ASSERT_NO_FATAL_FAILURE(check_screen(expected, c[0]));
    }

    /* The colors move with their characters */
    console_write("\033c\033[41ma\t\033[m\033[1;1H\033[4h12");
    check_color_at(0, 2, make_color(DEFAULT_FG_COLOR, COLOR_RED));
}

TEST_F(console_test_counts, raw_write_ignores_the_insert_mode)
{
    console_write("abcd\r\033[4h");
    console_write_raw("XY");
    console_write("Z");
    ASSERT_EQ(screen()[0], "XYZcd");
}

/*
 * The private mode 7, DECAWM: `smam` and `rmam` in terminfo. Without it, the
 * cursor stays on the last column, and each character takes the place of the
 * last one there.
 */
TEST_F(console_test_counts, autowrap)
{
    const string full = "abcdefghijklmnopqrst";
    const string cut = full.substr(0, 19);
    const vector<vector<string>> cases = {

        /* text, then the first rows of the screen */
        { "\033[?7l" + full + "123",                cut + "3"              },
        { full + "\033[?7l" "123",                  cut + "3"              },
        { "\033[?7l" + full + "12\033[?7h" "3",     cut + "3"              },
        { "\033[?7l" + full + "12\033[?7h" "34",    cut + "3", "4"         },
        { "\033[?7l\033[?7h" + full + "12",         full, "12"             },
        { "\033[?7l\033c" + full + "12",            full, "12"             },
        { "\033[?25;7l" + full + "123",             cut + "3"              },

        /* Not that mode */
        { "\033[7l" + full + "12",                  full, "12"             },

        /* A wrap that is pending is not lost, if the mode was already on */
        { full + "\033[?7h" "12",                   full, "12"             },

        /* What goes on another row does the same as before */
        { "\033[?7l" + full + "12\r\n34",           cut + "2", "34"        },
        { "\033[?7l" + full + "12\b3",
          full.substr(0, 18) + "32"                                        },
        { "\033[?7l" + full + "12\t3",              cut + "3"              },

        /* ESC 7 saves a position, and no wrap */
        { "\033[?7l" + full + "\0337\033[?7h\033[H\0338" "12",
          cut + "1", "2"                                                   },
        { full + "\0337\033[?7l\033[H\0338" "12",   cut + "2"              },

        /* In the insert mode, too */
        { "\033[?7l\033[4h" + full + "12",          cut + "2"              },

        /* On both screens */
        { "\033[?7l\033[?47h\r" + full + "12",      cut + "2"              },
    };

    for (const auto &c : cases) {

        vector<string> expected(TEST_TERM_ROWS);
        copy(c.begin() + 1, c.end(), expected.begin());

        console_write("\033c");
        console_write(c[0].c_str());
        ASSERT_NO_FATAL_FAILURE(check_screen(expected, c[0]));
    }
}

TEST_F(console_test_counts, raw_write_wraps_in_any_mode)
{
    console_write("\033[?7l");
    console_write_raw("a kernel message that is long");
    ASSERT_EQ(screen()[0], "a kernel message tha");
    ASSERT_EQ(screen()[1], "t is long");

    console_write(string(30, 'x').c_str());
    ASSERT_EQ(screen()[2], "");
}

/*
 * The DEC special graphics: `acsc` in terminfo. The glyphs are the ones of code
 * page 437, that all of our fonts have.
 */
TEST_F(console_test_counts, the_graphic_characters)
{
    const struct {
        char c;
        u8 glyph;
    } glyphs[] = {

        /* All the characters that the entry of `linux` has in `acsc` */
        { '+', 0x1a }, { ',', 0x1b }, { '-', 0x18 }, { '.', 0x19 },
        { '0', 0xdb }, { '_', ' '  }, { '`', 0x04 }, { 'a', 0xb1 },
        { 'c', 0x9c }, { 'f', 0xf8 }, { 'g', 0xf1 }, { 'h', 0xb0 },
        { 'i', 0xce }, { 'j', 0xd9 }, { 'k', 0xbf }, { 'l', 0xda },
        { 'm', 0xc0 }, { 'n', 0xc5 }, { 'o', '~'  }, { 'p', 0xc4 },
        { 'q', 0xc4 }, { 'r', 0xc4 }, { 's', '_'  }, { 't', 0xc3 },
        { 'u', 0xb4 }, { 'v', 0xc1 }, { 'w', 0xc2 }, { 'x', 0xb3 },
        { 'y', 0xf3 }, { 'z', 0xf2 }, { '{', 0xe3 }, { '|', 0xd8 },
        { '~', 0x07 },

        /* In other entries, and in the table of DEC, the pound is there */
        { '}', 0x9c },
    };

    string replaced;

    for (const auto &g : glyphs) {
        console_write((string("\r\033(0") + g.c + "\033(B").c_str());
        EXPECT_EQ(vgaentry_get_char(test_video_framebuffer[0][0]), g.glyph)
            << "character: " << g.c;
        replaced += g.c;
    }

    /* All the other ones are themselves, both in G0 and in G1 */
    for (const char *charset : {"\033(0", "\033)0\016"}) {

        console_write("\033c");
        console_write(charset);

        for (char c = ' '; c < 0x7f; c++) {
            if (replaced.find(c) == string::npos) {
                console_write((string("\r") + c).c_str());
                EXPECT_EQ(vgaentry_get_char(test_video_framebuffer[0][0]), c);
            }
        }

        console_write("\rAB12\xc3");
        EXPECT_EQ(screen()[0], "AB12?");
    }
}

/*
 * Two writes at the same time: the second one finds the terminal's write mutex
 * taken, and waits there until the first one, `first`, has been drawn.
 */
class write_mutex_taken : public KernelSingleton {
public:

    function<void()> first;

    void kmutex_lock(struct kmutex *m) override {

        if (first)
            exchange(first, nullptr)();

        KernelSingleton::kmutex_lock(m);
    }
};

/* The colors that a write leaves are for the text that comes after it */
TEST_F(console_test_units, the_color_is_read_when_the_write_begins_to_draw)
{
    const u8 red = make_color(COLOR_RED, DEFAULT_BG_COLOR);
    write_mutex_taken mutex;
    struct io_cursor c;

    const auto write_A_in_red = [&]() { console_write("\033[31mA"); };

    /* A program's write */
    mutex.first = write_A_in_red;
    io_cursor_kernel(&c, (void *)"b", 1);
    force_enable_preemption();
    EXPECT_EQ(tty_write_int(t, nullptr, &c), 1);
    disable_preemption();

    ASSERT_EQ(test_video_framebuffer[0][0], make_vgaentry('A', red));
    ASSERT_EQ(test_video_framebuffer[0][1], make_vgaentry('b', red));
}

/*
 * Who types does not wait for a program: the echo does not even look at the
 * mutex, also when the caller could sleep. On a serial tty it's the same: see
 * serial_tty_test.cpp.
 */
TEST_F(console_test_units, an_echo_does_not_wait_for_a_write)
{
    write_mutex_taken mutex;

    mutex.first = []() { ADD_FAILURE() << "the echo waits"; };
    force_enable_preemption();
    feed_key('a');
    disable_preemption();
    feed_key('b');
    mutex.first = nullptr;

    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][0]), 'a');
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][1]), 'b');
}

/* The current task, as long as this object exists: one that can get signals */
class signalled_task {

    struct task *const prev = get_curr_task();
    struct task ti;

public:

    signalled_task() {
        memset((void *)&ti, 0, sizeof(ti));
        set_curr_task(&ti);
    }

    ~signalled_task() {
        set_curr_task(prev);
    }

    void send_sigkill() {
        ti.sa_pending[0] = 1ul << (SIGKILL - 1);
    }

    void send_sigstop() {
        ti.stop_pending = true;
    }

    void forget_signals() {
        ti.sa_pending[0] = 0;
        ti.stop_pending = false;
    }
};

/* What write() returns to a program */
static ssize_t program_write(struct tty *t, const string &text)
{
    struct io_cursor c;
    ssize_t rc;

    io_cursor_kernel(&c, (void *)text.data(), text.size());
    force_enable_preemption();
    rc = tty_write_int(t, nullptr, &c);
    disable_preemption();
    return rc;
}

/*
 * A signal or a stop ends a program's write between two units. The program gets
 * how much of the text was drawn, and the cursor is where that ends. When it
 * writes the others, the screen is as with one write.
 */
TEST_F(console_test_units, a_write_ends_early_for_a_signal)
{
    const string text = "one\ntwo\n\033[31mthree\nfour\nfi";
    const ssize_t end_of_unit[] = { 4, 8, 19, 24, 26 };
    const int col_after_unit[] = { 0, 0, 0, 0, 2 };
    signalled_task task;
    after_each_unit unit;
    const auto screen = []() {
        return string((const char *)test_video_framebuffer,
                      sizeof(test_video_framebuffer));
    };

    program_write(t, text);
    const string whole = screen();

    for (bool stop : { false, true }) {
        for (int n = 0; n < (int)ARRAY_SIZE(end_of_unit); n++) {

            int units = 0;

            unit.func = [&]() {
                if (units++ == n)
                    stop ? task.send_sigstop() : task.send_sigkill();
            };

            console_write("\033c");
            units = 0;
            task.forget_signals();

            ASSERT_EQ(program_write(t, text), end_of_unit[n]);
            ASSERT_EQ(cursor_row, MIN(n + 1, 4));
            ASSERT_EQ(cursor_col, col_after_unit[n]);

            unit.func = nullptr;
            task.forget_signals();
            program_write(t, text.substr((size_t)end_of_unit[n]));
            ASSERT_EQ(screen(), whole);
        }
    }
}

/*
 * A signal or a stop can come before the first unit, while the write waits for
 * another one, for example. That unit is drawn in any case: a write never fails
 * for that, and never returns 0.
 */
TEST_F(console_test_units, a_write_that_begins_draws_one_unit)
{
    for (bool stop : { false, true }) {

        write_mutex_taken mutex;
        signalled_task task;

        const auto send = [&]() {
            stop ? task.send_sigstop() : task.send_sigkill();
        };

        console_write("\033c");
        mutex.first = send;
        EXPECT_EQ(program_write(t, "ab\ncd\n"), 3);
        EXPECT_EQ(vgaentry_get_char(test_video_framebuffer[0][0]), 'a');
        EXPECT_EQ(vgaentry_get_char(test_video_framebuffer[1][0]), ' ');
        EXPECT_EQ(cursor_row, 1);
        EXPECT_EQ(cursor_col, 0);

        /* That's still pending. A short text is all there */
        EXPECT_EQ(program_write(t, "e"), 1);
        EXPECT_EQ(vgaentry_get_char(test_video_framebuffer[1][0]), 'e');
        EXPECT_EQ(cursor_col, 1);
        EXPECT_EQ(program_write(t, ""), 0);
    }
}

/* The current task has nothing to do with any other text */
TEST_F(console_test_units, only_a_programs_write_ends_early)
{
    const string text = "ab\ncd\nef";
    const u8 color = DEFAULT_COLOR16;
    signalled_task task;
    struct io_cursor c;

    const auto check = [&](const char *what) {
        EXPECT_EQ(vgaentry_get_char(test_video_framebuffer[0][0]), 'a') << what;
        EXPECT_EQ(vgaentry_get_char(test_video_framebuffer[2][1]), 'f') << what;
        console_write("\033c");
    };

    task.send_sigkill();

    force_enable_preemption();
    tty_write_kmsg(t, text.data(), text.size(), color);
    disable_preemption();
    check("a message of the kernel");

    force_enable_preemption();
    term_write(text.data(), text.size(), color);
    disable_preemption();
    check("the text of the kernel, with no tty");

    /* It's one unit: there is no place where to end */
    io_cursor_kernel(&c, (void *)text.data(), text.size());
    EXPECT_EQ(tty_write_int(t, nullptr, &c), (ssize_t)text.size());
    check("a caller that cannot sleep");
}

/* =============================================================== */
/* The controlling terminal                                        */
/* =============================================================== */

/* The current process, as long as this object exists: a leader with `t` */
class session_leader {

    struct task *const prev = get_curr_task();
    struct task ti;

public:

    struct process pi;

    session_leader(int pid, struct tty *t) {

        memset((void *)&ti, 0, sizeof(ti));
        memset((void *)&pi, 0, sizeof(pi));

        pi.pid = pid;
        pi.pgid = pid;
        pi.sid = pid;
        pi.proc_tty = t;
        t->fg_pgid = pid;

        ti.tid = pid;
        ti.pi = &pi;
        set_curr_task(&ti);
    }

    ~session_leader() {
        set_curr_task(prev);
    }
};

/*
 * Another task runs, once, when the current one is about to begin a section
 * with a preempt_lock: that's the last moment when it can. A section begins
 * with the first lock that the task acquires, and `sections_to_skip` is how
 * many of them come before the one that matters.
 */
class task_before_a_section : public KernelSingleton {
public:

    function<void()> other;
    int sections_to_skip = 0;

    void debug_preempt_lock_acquired(struct preempt_lock *l) override {

        if (other && !debug_is_any_preempt_lock_held()) {

            if (sections_to_skip > 0)
                sections_to_skip--;
            else
                exchange(other, nullptr)();
        }

        KernelSingleton::debug_preempt_lock_acquired(l);
    }
};

/*
 * The leader of a session makes a request about its terminal, but another
 * session steals it right before the section that does it. It's too late: the
 * request fails, and the terminal remains of the new session.
 *
 * A request that changes the terminal has one more section before that one,
 * for its job control: `sections_before`.
 */
static void
check_request_on_stolen_terminal(struct tty *t,
                                 ulong request,
                                 void *argp,
                                 int sections_before = 0)
{
    const int new_pgid = 20;
    session_leader leader(10, t);
    task_before_a_section task;

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    task.sections_to_skip = sections_before;

    /* What TIOCSCTTY does to the two, with 1 as argument */
    task.other = [&]() {
        leader.pi.proc_tty = nullptr;
        t->fg_pgid = new_pgid;
    };

    EXPECT_EQ(tty_ioctl_int(t, nullptr, request, argp), -ENOTTY);
    EXPECT_FALSE(task.other);
    EXPECT_EQ(t->fg_pgid, new_pgid);
}

TEST_F(console_test, tiocnotty_of_a_terminal_just_stolen)
{
    check_request_on_stolen_terminal(t, TIOCNOTTY, nullptr);
}

/* "User" memory for the argument of a request: see console_ubuf */
static int user_pgid;

TEST_F(console_test, tiocspgrp_of_a_terminal_just_stolen)
{
    if ((ulong)&user_pgid + sizeof(user_pgid) > BASE_VA)
        GTEST_SKIP() << "static data above BASE_VA on this host";

    user_pgid = 10;
    check_request_on_stolen_terminal(t, TIOCSPGRP, &user_pgid, 1);
}

TEST_F(console_test, tiocgpgrp_of_a_terminal_just_stolen)
{
    if ((ulong)&user_pgid + sizeof(user_pgid) > BASE_VA)
        GTEST_SKIP() << "static data above BASE_VA on this host";

    user_pgid = -1;
    check_request_on_stolen_terminal(t, TIOCGPGRP, &user_pgid);
    EXPECT_EQ(user_pgid, -1);
}

/*
 * The leader of a session asks for the terminal that it has already, but
 * another session steals it right before the section. So, it takes it again.
 */
TEST_F(console_test, tiocsctty_of_own_terminal_just_stolen)
{
    const int new_pgid = 20;
    session_leader leader(10, t);
    task_before_a_section task;

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    /* What TIOCSCTTY does to the two, with 1 as argument */
    task.other = [&]() {
        leader.pi.proc_tty = nullptr;
        t->fg_pgid = new_pgid;
    };

    EXPECT_EQ(tty_ioctl_int(t, nullptr, TIOCSCTTY, (void *)1), 0);
    EXPECT_FALSE(task.other) << "it did not look at that in a section";
    EXPECT_EQ(leader.pi.proc_tty, t);
    EXPECT_EQ(t->fg_pgid, leader.pi.pgid);
}

/*
 * The leader of a session with no terminal asks for a free one, but right
 * before the section it gets another one: as another thread of it would do.
 * That's the only one that it can have.
 */
TEST_F(console_test, tiocsctty_with_another_terminal_just_taken)
{
    static struct tty other_tty;
    session_leader leader(10, t);
    task_before_a_section task;

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    leader.pi.proc_tty = nullptr;
    t->fg_pgid = 0;
    task.other = [&]() { leader.pi.proc_tty = &other_tty; };

    EXPECT_EQ(tty_ioctl_int(t, nullptr, TIOCSCTTY, nullptr), -EPERM);
    EXPECT_FALSE(task.other);
    EXPECT_EQ(leader.pi.proc_tty, &other_tty);
    EXPECT_EQ(t->fg_pgid, 0);
}

/*
 * A process in the background is about to read from its terminal, but another
 * session steals the terminal right before that. It's not its terminal any
 * more: there is no job control for it, and nobody is told to stop.
 */
TEST_F(console_test, background_read_of_a_terminal_just_stolen)
{
    const int new_pgid = 20;
    session_leader leader(10, t);
    task_before_a_section task;

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    /* Another group of the session is in the foreground */
    t->fg_pgid = 11;

    /* What TIOCSCTTY does to the two, with 1 as argument */
    task.other = [&]() {
        leader.pi.proc_tty = nullptr;
        t->fg_pgid = new_pgid;
    };

    EXPECT_EQ(tty_wait_for_foreground(t, SIGTTIN), 0);
    EXPECT_FALSE(task.other);
    EXPECT_FALSE(leader.pi.proc_tty);
    EXPECT_EQ(t->fg_pgid, new_pgid);
}

/* =============================================================== */
/* The creation of a tty without enough memory                     */
/* =============================================================== */

/* The allocation number `fail_at` fails. Knows which blocks are in use */
class failing_alloc : public KernelSingleton {
public:

    int fail_at;
    int count = 0;
    set<void *> blocks;

    explicit failing_alloc(int n) : fail_at(n) { }

    void *general_kmalloc(size_t *size, u32 flags) override {

        if (count++ == fail_at)
            return nullptr;

        void *const ptr = malloc(*size);
        blocks.insert(ptr);
        return ptr;
    }

    void general_kfree(void *ptr, size_t *size, u32 flags) override {

        if (!ptr)
            return;

        EXPECT_EQ(blocks.erase(ptr), 1u);
        free(ptr);
    }

    /* The file in /dev is an allocation as well, and here there is no devfs */
    int create_dev_file(const char *, u16, u16, void **) override {
        return count++ == fail_at ? -ENOMEM : 0;
    }
};

class console_test_no_memory : public console_test {
public:

    static constexpr int tty_major = 4;

    void SetUp() override {
        console_test::SetUp();
        process_term_read_info(&first_term_i);
    }

    /* Returns how many allocations there are */
    static int fail_each_allocation(u16 minor, u16 port) {

        for (int n = 0; n < 100; n++) {

            failing_alloc mem(n);
            const int rc = internal_init_tty(tty_major, minor, port);

            if (!rc) {
                tty_full_destroy(ttys[minor]);
                ttys[minor] = nullptr;
                EXPECT_TRUE(mem.blocks.empty()) << "after a regular destroy";
                return n;
            }

            EXPECT_EQ(rc, -ENOMEM) << "allocation: " << n;
            EXPECT_EQ(ttys[minor], nullptr) << "allocation: " << n;
            EXPECT_TRUE(mem.blocks.empty()) << "allocation: " << n;
        }

        return -1;
    }
};

TEST_F(console_test_no_memory, for_a_tty_with_its_own_terminal)
{
    /* The tty, its input (2), the console's data, the terminal (2), the file */
    EXPECT_EQ(fail_each_allocation(2, 0), 7);

    /* The tty, its input (2), the terminal, the file */
    EXPECT_EQ(fail_each_allocation(65, COM2), 5);
}

/* That terminal is there since the boot, with the messages of the kernel */
TEST_F(console_test_no_memory, for_the_tty_of_the_first_terminal)
{
    struct io_cursor c;
    const u8 color = DEFAULT_COLOR16;

    console_write("before");
    EXPECT_EQ(fail_each_allocation(1, 0), 5);

    /* It has no tty now, so it's just plain text */
    io_cursor_kernel(&c, (void *)"\033[31m", 5);
    __curr_term_intf->write(__curr_term, &c, &color, false);

    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][5]), 'e');
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][6]), '\033');
    ASSERT_EQ(vgaentry_get_char(test_video_framebuffer[0][10]), 'm');
    ASSERT_EQ(cursor_col, 11);
}

TEST_F(console_test_no_memory, for_the_alternate_screen)
{
    console_write("main");

    {
        failing_alloc mem(0);

        console_write("\033[?1049h");
        EXPECT_EQ(mem.count, 1);
        EXPECT_TRUE(mem.blocks.empty());
        console_write("+");
        console_write("\033[?1049l");
    }

    check_screen_vs_expected(R"(
      +--------------------+
      |main+$              |
      |                    |
      |                    |
      |                    |
      |                    |
      +--------------------+
   )");
}

/* All the sizes that init_vterm() accepts, with the default history */
TEST_F(console_test_big_screen, any_geometry)
{
    const auto letter = [](int line) {
        return string(1, (char)('a' + line % 26));
    };

    const auto check = [&]() {

        const int lines = rows + 30;
        int oldest;

        ASSERT_EQ(t->tparams.rows, rows);
        ASSERT_EQ(t->tparams.cols, cols);

        for (int i = 0; i < lines; i++)
            console_write((i ? "\r\n" + letter(i) : letter(i)).c_str());

        for (int i = 0; i < rows; i++)
            ASSERT_EQ(row_text(i), letter(lines - rows + i)) << "row: " << i;

        /* In the history, all the rows are different ones, up to the oldest */
        t->tintf->scroll_up(t->tstate, 100000);
        oldest = row_text(0)[0] - 'a';

        for (int i = 0; i < rows; i++)
            ASSERT_EQ(row_text(i), letter(oldest + i)) << "old row: " << i;

        /* Each operation on the cells, at the two ends of the screen */
        for (const char *pos : {"\033[H", "\033[4095;4095H"}) {
            for (const char *op : {"\t", "x\t", "x\ty\t", "xy", "\b", "\033M",
                                   "\033D", "\033[@", "\033[P", "\033[X",
                                   "\033[J", "\033[1J", "\033[K", "\033[1K",
                                   "\033[L", "\033[M", "\033[S", "\033[T",
                                   "\033H\033[g\033[3g\t", "\033[4hx\033[4l",
                                   "\033[?7lxyz\033[?7h", "\033[1;2r",
                                   "\033[?1049hx\t\033[?1049l"})
            {
                console_write(pos);
                console_write(op);

                for (u8 key : {'a', '\t', '\x01', '\x7f', '\t', '\x15'})
                    feed_key(key);

                ASSERT_LT(cursor_row, rows);
                ASSERT_LT(cursor_col, cols);
            }
        }

        ASSERT_TRUE(kmalloc_with_guards.are_guard_zones_intact());
    };

    const struct {
        int rows;
        int cols;
    } sizes[] = {
        {1, 1}, {1, 2}, {2, 1}, {2, 2}, {1, 80}, {25, 1}, {1000, 1},

        /* Around the greatest number of rows for 32 KB and 80 columns */
        {203, 80}, {204, 80}, {205, 80}, {206, 80}, {410, 80}, {1000, 80},

        {330, 100}, {520, 128}, {1100, 129}, {1, 4095}, {4095, 1}, {1200, 1000},
    };

    for (const auto &s : sizes) {

        TearDown();
        rows = s.rows;
        cols = s.cols;
        SetUp();
        check();

        if (HasFatalFailure())
            FAIL() << "with a screen of " << rows << "x" << cols;
    }
}

/* No rows or no columns, or more than what the actions can carry */
TEST_F(console_test_big_screen, a_geometry_that_is_refused)
{
    const struct {
        int rows;
        int cols;
    } sizes[] = { {0, 80}, {25, 0}, {0, 0}, {4096, 80}, {25, 4096} };

    for (const auto &s : sizes) {

        term *const t2 = t->tintf->alloc();

        ASSERT_EQ(t->tintf->video_term_init(t2,
                                            &big_screen_vi,
                                            (u16)s.rows,
                                            (u16)s.cols,
                                            -1),
                  -EINVAL) << s.rows << "x" << s.cols;

        t->tintf->free(t2);
    }
}

/* =============================================================== */
/* The echo of the typed bytes, and what it takes to undo it        */
/* =============================================================== */

/* What the user sees. The foreground of an empty cell cannot be seen */
struct screen_state {

    vector<vector<u16>> cells;
    int row;
    int col;

    static u16 visible(u16 entry) {

        const u8 bg = get_color_bg(vgaentry_get_color(entry));
        return vgaentry_get_char(entry) == ' '
                   ? make_vgaentry(' ', make_color(DEFAULT_FG_COLOR, bg))
                   : entry;
    }

    void add_row(vector<u16> entries) {

        for (u16 &entry : entries)
            entry = visible(entry);

        cells.push_back(entries);
    }

    bool operator==(const screen_state &other) const {
        return cells == other.cells && row == other.row && col == other.col;
    }

    screen_state without_last_col() const {

        screen_state res = *this;

        for (auto &cells_row : res.cells)
            cells_row.pop_back();

        return res;
    }

    /* The same text, after it has scrolled up by `n` rows */
    screen_state scrolled(int n, u16 blank = make_vgaentry(' ', 7)) const {

        const vector<u16> empty(cells[0].size(), visible(blank));
        screen_state res = *this;

        for (int i = 0; i < n; i++) {
            res.cells.erase(res.cells.begin());
            res.cells.push_back(empty);
            res.row--;
        }

        return res;
    }
};

static ostream &operator<<(ostream &os, const screen_state &s)
{
    for (const auto &row : s.cells) {

        int last_color = -1;

        os << "\n|";

        for (u16 entry : row)
            os << (char)vgaentry_get_char(entry);

        os << "| colors:" << hex;

        for (size_t i = 0; i < row.size(); i++) {
            if (vgaentry_get_color(row[i]) != last_color) {
                last_color = vgaentry_get_color(row[i]);
                os << " " << dec << i << ":" << hex << last_color;
            }
        }

        os << dec;
    }

    return os << "\ncursor at row " << s.row << ", col " << s.col;
}

class console_test_echo : public console_test_counts {
public:

    static screen_state state() {

        screen_state s;

        for (const auto &fb_row : test_video_framebuffer)
            s.add_row(vector<u16>(begin(fb_row), end(fb_row)));

        s.row = cursor_row;
        s.col = cursor_col;
        return s;
    }

    u16 echo(const string &s) {
        return t->tintf->echo(t->tstate, s.data(), s.size(), &t->curr_color);
    }

    void undo(u16 val) {
        t->tintf->undo_echo(t->tstate, &val, 1);
    }
};

/* Each one goes back to what there was before it, with nothing in between */
TEST_F(console_test_echo, each_echo_can_be_undone)
{
    const string full(TEST_TERM_COLS, 'x');
    const string x19 = full.substr(1);
    const string x18 = full.substr(2);
    const string no_wrap = "\033[?7l";

    const struct {
        string text;                /* what a program writes */
        vector<string> echoes;
    } cases[] = {

        { "",                       { "a", "b", "^C", "d"                } },
        { "$ ",                     { "a", "\t", "b", "\t", "\t", "c"    } },

        /* On the next row */
        { x18,                      { "a", "b", "c", "d"                 } },
        { x18,                      { "a", "^B", "c"                     } },
        { x19,                      { "^A", "^B"                         } },
        { full,                     { "a", "b"                           } },
        { full,                     { "^A"                               } },
        { x18 + full,               { "a", "b", "c"                      } },
        { "",                       { full.substr(0, 1), "\t", "\t", "^A",
                                      "a", "b", "c", "d"                 } },

        /* Tabs with no cells, and with other tab stops */
        { x19,                      { "\t", "\t", "a", "\t", "b", "\t"   } },
        { full,                     { "\t", "a", "\t"                    } },
        { "\033[3g",                { "\t", "a", "\t", "b", "\t"         } },
        { "\033[3g\033[1;6H\033H\r", { "\t", "\t", "a"                   } },

        /* Without the autowrap, there are characters with no cells */
        { no_wrap + x18,            { "a", "b", "c", "d", "^E", "\t"     } },
        { no_wrap + x19,            { "^A", "b"                          } },
        { no_wrap + full,           { "a", "^B", "\t", "c"               } },
        { no_wrap + x18,            { "\t", "a", "\t", "b", "\t", "^C"   } },

        /* What moves the cursor. It does nothing in the first column */
        { "",                       { "\b", "\b", "\r", "a", "\b", "\b"  } },
        { "$ ",                     { "\b", "\b", "\b", "\r"             } },
        { "$ ",                     { "a", "b", "\r"                     } },
        { full,                     { "\b", "\b"                         } },
        { full,                     { "\b", "\t"                         } },
        { full,                     { "\r", "\r"                         } },
        { x18,                      { "a", "b", "\b", "\t"               } },
        { no_wrap + full,           { "a", "\b"                          } },
        { full + "$ ",              { "\b", "\b", "\b"                   } },
        { "$ ",                     { "\v", "a", "\f", "b"               } },
        { full,                     { "\v", "\v"                         } },

        /* What does nothing at all */
        { "$ ",                     { "\x01", "\a", "\x7f", "\x1f", "a"  } },

        /* The colors of the cells, that are not the ones of the text */
        { "\033[44m\033[K\033[41m", { "a", "\t", "^B"                    } },
        { "\033[44m\033[2J\033[41m" + x19, { "a", "b", "^C"              } },
        { "\033[44m\033[2J\033[m" + full, { "a"                          } },
        { "\033[7;1m",              { "a", "^B"                          } },
    };

    for (const char *screen : { "\033[?1049l", "\033[?1049h" }) {
        for (const auto &c : cases) {

            vector<screen_state> states;
            vector<u16> vals;
            const bool over = c.text.find(no_wrap) == 0;
            const bool over_program = c.text == no_wrap + full;

            console_write("\033c");
            console_write(screen);
            console_write(c.text.c_str());

            for (const string &s : c.echoes) {
                states.push_back(state());
                vals.push_back(echo(s));
            }

            for (; !vals.empty(); vals.pop_back(), states.pop_back()) {

                screen_state now, expected = states.back();
                undo(vals.back());
                now = state();

                /*
                 * What was written over the last cell does not give it back,
                 * and that one can be of the program, when the row is full.
                 */
                if (over_program || (over && vals.size() > 1)) {
                    now = now.without_last_col();
                    expected = expected.without_last_col();
                }

                ASSERT_EQ(now, expected)
                    << "text: '" << c.text << "', echo number "
                    << vals.size() << " of " << c.echoes.size();
            }

            if (over_program)
                continue;

            /* Not just where it looks like, but also if the row is full */
            const screen_state before = state();
            console_write("Y");
            const screen_state after = state();

            console_write("\033c");
            console_write(screen);
            console_write(c.text.c_str());
            ASSERT_EQ(state(), before) << "text: '" << c.text << "'";
            console_write("Y");
            ASSERT_EQ(state(), after) << "text: '" << c.text << "'";
        }
    }
}

/* On the last row, the screen scrolls: the text goes back to where it is now */
TEST_F(console_test_echo, an_echo_that_scrolls_can_be_undone)
{
    const string x18(TEST_TERM_COLS - 2, 'x');
    const vector<string> cases[] = {
        { "a", "b", "c", "d"  },
        { "a", "^B", "c"      },
        { "\v", "a"           },
        { "a", "b", "\v", "c" },
        { "a", "b", "\t", "c", "\r", "\t" },
    };

    for (const auto &echoes : cases) {

        vector<u16> vals;

        console_write("\033c" "first\r\nsecond\r\nthird\r\nfourth\r\n");
        console_write(x18.c_str());

        const screen_state before = state();

        for (const string &s : echoes)
            vals.push_back(echo(s));

        ASSERT_NE(state().cells[0], before.cells[0]);
        reverse(vals.begin(), vals.end());
        t->tintf->undo_echo(t->tstate, vals.data(), vals.size());
        ASSERT_EQ(state(), before.scrolled(1));
    }
}

/*
 * The value comes back from outside of the terminal: any of them is harmless,
 * wherever the cursor is.
 */
TEST_F(console_test_echo, any_value_can_be_given_back)
{
    const string texts[] = {
        "", "\033[3;1H", "\033[3;9H", "\033[5;20H",
        string(TEST_TERM_COLS, 'x'),
        "\033[5;1H" + string(TEST_TERM_COLS, 'x'),
        "\033[?7l" + string(TEST_TERM_COLS, 'x'),
    };

    for (const string &text : texts) {

        console_write("\033c");
        console_write(text.c_str());

        for (u32 val = 0; val <= 0xffff; val++) {

            console_write("\0337");
            undo((u16)val);
            ASSERT_LT(cursor_row, TEST_TERM_ROWS) << hex << val;
            ASSERT_LT(cursor_col, TEST_TERM_COLS) << hex << val;
            console_write("Z\0338");
        }

        ASSERT_TRUE(kmalloc_with_guards.are_guard_zones_intact());
    }
}

/* =============================================================== */
/* The editing of a line: any line, on any screen                   */
/* =============================================================== */

/*
 * Where the cursor has to be while a line is typed. It's written after what the
 * keys do, and not after the code of the terminal. `row` counts from the first
 * row of the screen as it was at the beginning: so, it can be more than the
 * rows of the screen. `col` is `cols` when the row is full.
 */
struct typed_pos {

    int row;
    int col;
    int max_row;            /* the last row that was ever reached */

    bool is_before(const typed_pos &p) const {
        return row < p.row || (row == p.row && col < p.col);
    }

    void go_down() {
        row++;
        max_row = max(max_row, row);
    }
};

/*
 * A prompt, a line typed after it with some editing, and then all of it erased,
 * by KILL, by ERASE or by WERASE: the screen, the cursor and the input are the
 * ones that there were after the prompt.
 */
class console_test_typed_line : public console_test_big_screen {
public:

    /* No ESC, as what it begins is a sequence, and no special characters */
    static constexpr const char *text_keys = "abcdefghijkl      \x01\x02\x05";
    static constexpr const char *move_keys = "\t\t\t\t\b\b\b\r\v\f\a\x06";
    static constexpr const char *edit_keys = "\x7f\x7f\x7f\x7f\x17";

    mt19937 rng;
    vector<bool> stops;
    bool wrap = true;
    string log;                     /* to do it again by hand */

    int rnd(int n) {
        return (int)(rng() % (unsigned)n);
    }

    char pick(const char *s) {
        return s[rnd((int)strlen(s))];
    }

    void write(const string &s) {
        log += "write: '" + s + "'\n";
        console_write(s.c_str());
    }

    void set_screen(int r, int c) {
        TearDown();
        rows = r;
        cols = c;
        SetUp();
    }

    static screen_state big_state() {

        screen_state s;

        for (const auto &fb_row : big_fb)
            s.add_row(fb_row);

        s.row = cursor_row;
        s.col = cursor_col;
        return s;
    }

    void set_lflag(tcflag_t flag, bool on) {
        if (on)
            t->c_term.c_lflag |= flag;
        else
            t->c_term.c_lflag &= ~flag;
    }

    bool has_lflag(tcflag_t flag) {
        return !!(t->c_term.c_lflag & flag);
    }

    void put_cell(typed_pos &p) {

        if (p.col == cols) {

            if (wrap) {
                p.go_down();
                p.col = 0;
            } else {
                p.col--;
            }
        }

        p.col++;
    }

    /* What the echo of a key does to the cursor */
    void move(typed_pos &p, char key) {

        if (!has_lflag(ECHO))
            return;

        if (key == '\t') {

            if (p.col < cols - 1)
                do { p.col++; } while (p.col < cols - 1 && !stops[p.col]);

        } else if (key >= ' ') {

            put_cell(p);

        } else if (has_lflag(ECHOCTL)) {

            put_cell(p);
            put_cell(p);

        } else if (key == '\b') {

            p.col = max(min(p.col, cols - 1) - 1, 0);

        } else if (key == '\r') {

            p.col = 0;

        } else if (key == '\v' || key == '\f') {

            p.go_down();
            p.col = min(p.col, cols - 1);
        }
    }

    int scrolled_rows(const typed_pos &p) {
        return max(p.max_row - (rows - 1), 0);
    }

    void check_cursor(const typed_pos &p) {
        ASSERT_EQ(cursor_row, p.row - scrolled_rows(p)) << log;
        ASSERT_EQ(cursor_col, min(p.col, cols - 1)) << log;
    }

    /* The modes, the tab stops, some text and the prompt */
    typed_pos begin_line() {

        const int size = min(rnd(rnd(3) ? min(cols, 30) + 1 : 2 * cols + 1),
                             rows * cols);
        const string prompt((size_t)size, 'P');
        const int max_top = rows - 1 - max(size - 1, 0) / cols;
        const int top = rnd(3) ? max_top : rnd(max_top + 1);
        typed_pos p = { top, 0, top };

        log = "";
        reset_tty();
        t->c_term.c_iflag &= ~(tcflag_t)ICRNL;
        stops.assign((size_t)cols, false);

        for (int i = 0; i < cols; i += 8)
            stops[(size_t)i] = true;

        if (!rnd(3)) {

            write("\033[3g");
            stops.assign((size_t)cols, false);

            for (int i = rnd(6); i > 0; i--) {
                const int col = rnd(cols);
                write("\033[1;" + to_string(col + 1) + "H\033H");
                stops[(size_t)col] = true;
            }
        }

        if (!rnd(3))
            write("\033[?1049h");

        write("\033[H");

        for (int i = 0; i < top; i++)
            write(string(1, (char)('A' + i % 26)) + "\r\n");

        if (!rnd(3))
            write("\033[44m\033[K\033[31m");

        wrap = true;

        for (size_t i = 0; i < prompt.size(); i++)
            put_cell(p);

        write(prompt);

        /* On a full row, the first character would go over the prompt's one */
        if (p.col < cols && !rnd(3)) {
            write("\033[?7l");
            wrap = false;
        }

        return p;
    }

    void type_line(vector<typed_pos> &before, typed_pos &p) {

        const typed_pos start = p;

        for (int i = rnd(4) ? rnd(40) : rnd(3 * cols + 40); i > 0; i--) {

            if (!rnd(10))
                set_lflag(ECHOCTL, rnd(2));

            set_lflag(ECHO, !!rnd(12));

            if (!rnd(7)) {

                set_lflag(ECHO, true); /* or the screen would be left behind */
                press(pick(edit_keys));

                /* Back to where the first of the erased bytes began */
                if (before.size() > t->input_ringbuf.elems) {
                    const int max_row = p.max_row;
                    p = before[t->input_ringbuf.elems];
                    p.max_row = max_row;
                    before.resize(t->input_ringbuf.elems);
                }

            } else {

                const char key = pick(rnd(3) ? text_keys : move_keys);
                typed_pos next = p;

                move(next, key);

                /* The beginning of the line must be still on the screen */
                if (start.row - scrolled_rows(next) < 0)
                    continue;

                /* What the prompt has written does not come back */
                if (p.is_before(start) && (key >= ' ' || has_lflag(ECHOCTL)))
                    if (key != '\t')
                        continue;

                before.push_back(p);
                p = next;
                press(key);
            }

            ASSERT_NO_FATAL_FAILURE(check_cursor(p));
        }
    }

    void press(char key) {

        char buf[32];

        snprintf(buf, sizeof(buf), "%02x%s ", (u8)key,
                 !has_lflag(ECHO) ? "(-ECHO)" :
                 !has_lflag(ECHOCTL) ? "(-ECHOCTL)" : "");

        log += buf;
        feed_key((u8)key);
    }

    void erase_line() {

        const char key = "\x15\x7f\x17"[rnd(3)];

        set_lflag(ECHO, true);
        press(key);

        while (key != '\x15' && t->input_ringbuf.elems > 0)
            press(key);

        ASSERT_EQ(t->input_ringbuf.elems, 0u) << log;
    }

    void check_any_line() {

        vector<typed_pos> before;
        typed_pos p = begin_line();
        const typed_pos start = p;
        const screen_state expected = big_state();
        const u16 blank = make_vgaentry(' ', t->curr_color);

        ASSERT_NO_FATAL_FAILURE(check_cursor(p));
        ASSERT_NO_FATAL_FAILURE(type_line(before, p));
        ASSERT_NO_FATAL_FAILURE(erase_line());

        const int n = scrolled_rows(p);
        ASSERT_EQ(big_state(), expected.scrolled(n, blank)) << log;

        /* If the row was full, it's full again */
        console_write("Y");
        p = start;
        put_cell(p);
        ASSERT_EQ(vgaentry_get_char(big_state().cells
            [(size_t)(p.row - max(p.max_row - (rows - 1), n))]
            [(size_t)p.col - 1]), 'Y') << log;
    }
};

TEST_F(console_test_typed_line, any_line_can_be_erased)
{
    const struct {
        int rows;
        int cols;
        int lines;
    } screens[] = {
        { 40, 1, 300 }, { 30, 2, 300 }, { 12, 7, 300 }, { 1, 20, 300 },
        { 5, 20, 1500 }, { 25, 80, 700 }, { 6, 300, 200 },
    };

    rng.seed(1);

    for (const auto &s : screens) {

        set_screen(s.rows, s.cols);

        for (int i = 0; i < s.lines; i++) {

            check_any_line();

            if (HasFatalFailure()) {
                FAIL() << "with a screen of " << rows << "x" << cols
                       << ", line number " << i;
            }
        }

        ASSERT_TRUE(kmalloc_with_guards.are_guard_zones_intact());
    }
}

/*
 * Without the autowrap, what is typed after the last column goes over the last
 * cell. The erase of those characters has no cell to clear: the last one that
 * was written there stays, until the turn of the one that had the cell.
 */
TEST_F(console_test_editing, erase_without_the_autowrap)
{
    const string prompt(15, 'p');
    const struct {
        string key;
        string line;            /* what the user sees after the prompt */
        string text;            /* what the program would get */
        int col;
    } steps[] = {
        { "abcde", "abcde", "abcde",    19 },
        { "f",     "abcdf", "abcdef",   19 },
        { "gh",    "abcdh", "abcdefgh", 19 },
        { "\x7f",  "abcdh", "abcdefg",  19 },
        { "\x7f",  "abcdh", "abcdef",   19 },
        { "\x7f",  "abcdh", "abcde",    19 },
        { "\x7f",  "abcd",  "abcd",     19 },
        { "\x7f",  "abc",   "abc",      18 },
        { "xyz",   "abcxz", "abcxyz",   19 },
        { "\x15",  "",      "",         15 },
    };

    console_write(("\033[?7l" + prompt).c_str());

    for (const auto &s : steps) {
        type(s.key);
        ASSERT_EQ(text_at(0), prompt + s.line) << "key: " << s.key;
        ASSERT_EQ(input(), s.text) << "key: " << s.key;
        ASSERT_EQ(cursor_row, 0);
        ASSERT_EQ(cursor_col, s.col) << "key: " << s.key;
    }
}

/*
 * Without ECHOCTL, a backspace that is not the ERASE character is echoed as it
 * is, and moves the cursor. Its erase moves it back to where it was.
 */
TEST_F(console_test_editing, erase_of_a_backspace)
{
    const struct {
        string prompt;
        string typed;
        vector<int> cols;       /* after each ERASE */
    } cases[] = {

        { "prompt> ",      "ab\b",       { 10, 9, 8 }           },
        { "prompt> ",      "ab\b\b\b",   { 8, 9, 10, 9, 8 }     },

        /* In the first column it does not move */
        { "",              "\b",         { 0 }                  },
        { "",              "a\b\bb\b",   { 1, 0, 0, 1, 0 }      },

        /* After a full row, it moves by two */
        { string(18, 'p'), "ab\b",       { 19, 19, 18 }         },
        { string(18, 'p'), "ab\b\b",     { 18, 19, 19, 18 }     },
    };

    set_lflags(ECHOCTL, false);

    for (const auto &c : cases) {

        console_write(("\r\033[2K" + c.prompt).c_str());
        type(c.typed);

        for (int col : c.cols) {
            type("\x7f");
            ASSERT_EQ(cursor_col, col) << c.prompt << c.typed;
        }

        ASSERT_EQ(text_at(0), c.prompt == "prompt> " ? "prompt>" : c.prompt);
        ASSERT_EQ(input(), "");
    }
}

/*
 * The erase of a long line takes more than one draw unit. After each of them,
 * what is left of the line is what is left of it on the screen: nobody can see
 * them differ. Here, a unit is of 40 characters at most, as each of them could
 * have two cells.
 */
TEST_F(console_test_editing, a_long_line_and_its_echo_go_away_together)
{
    const struct {
        string line;
        string key;
        string left;
        vector<size_t> units;       /* what is on the screen after each one */
    } cases[] = {
        { string(95, 'a'), kill, "", { 55, 15, 0 } },
        { "a " + string(80, 'a'), werase, "a ", { 42, 2 } },
        { "a " + string(41, 'a') + "  ", werase, "a ", { 43, 3, 2 } },
        { "aaa", erase, "aa", { 2 } },
    };

    for (const auto &c : cases) {
        for (bool can_sleep : { false, true }) {

            after_each_unit unit;
            vector<size_t> units;
            size_t on_screen = c.line.size();

            reset_tty();
            type(c.line);

            unit.func = [&]() {
                EXPECT_EQ(input().size(), on_screen);
                on_screen = (size_t)(cursor_row * TEST_TERM_COLS + cursor_col);
                units.push_back(on_screen);
            };

            if (can_sleep)
                force_enable_preemption();

            type(c.key);

            if (can_sleep)
                disable_preemption();

            unit.func = nullptr;
            EXPECT_EQ(units, c.units) << c.line;
            EXPECT_EQ(input(), c.left);
            check(c.left == "a " ? "a" : c.left, (int)c.left.size(), c.left);
        }
    }
}

/*
 * A key is one step, for any caller. While its echo is drawn, the byte is not
 * in the input yet, and nobody else can run up to when it is there.
 */
TEST_F(console_test_editing, a_key_is_one_step)
{
    for (bool can_sleep : { false, true }) {
        for (bool canon : { false, true }) {

            after_each_unit echo;
            int echoes = 0;

            reset_tty();
            set_lflags(ICANON, canon);
            type("a");

            const int outer_count = can_sleep ? 0 : get_preempt_disable_count();

            echo.func = [&]() {
                /* One is the draw unit, and one is the key */
                EXPECT_EQ(get_preempt_disable_count(), outer_count + 2);
                EXPECT_EQ(input(), "a");
                echoes++;
            };

            if (can_sleep)
                force_enable_preemption();

            type("b");

            if (can_sleep)
                disable_preemption();

            echo.func = nullptr;
            EXPECT_EQ(echoes, 1);
            EXPECT_EQ(input(), "ab");
        }
    }
}

/*
 * With ECHOCTL off, what the user types goes to the terminal as it is, also an
 * escape sequence. The terminal replies to a query from inside the echo of its
 * last byte, which is not in the input yet.
 */
TEST_F(console_test_editing, a_query_that_is_typed)
{
    const string query = "\033[6n";
    const string reply = "\033[1;1R";
    string line = "\033[6" + reply + "n";

    set_lflags(ECHOCTL, false);
    type(query);
    check("", 0, line);

    /* The reply is a part of the line, as any byte that nobody has typed */
    for (; !line.empty(); line.pop_back()) {
        ASSERT_EQ(input(), line);
        type(erase);
    }

    check("", 0, "");

    /* There is room for the reply only: the last byte does not fit anymore */
    line = string(TTY_INPUT_BS - 1 - 3 - reply.size(), 'x');
    type(line);
    console_write("\033[H\033[J");
    type(query);
    line += "\033[6" + reply;
    ASSERT_EQ(line.size(), (size_t)TTY_INPUT_BS - 1);
    check("", 0, line);
    type(kill);
    ASSERT_EQ(input(), "");

    /* There is room for a part of the reply: it's all dropped */
    line = string(TTY_INPUT_BS - 1 - query.size(), 'x');
    type(line);
    console_write("\033[H\033[J");
    type(query);
    check("", 0, line + query);
}

/* Only the line can be erased: not what was typed when there was no line */
TEST_F(console_test_editing, erase_does_not_reach_what_comes_before_the_line)
{
    console_write("> ");
    set_lflags(ICANON, false);
    type("ab");
    set_lflags(ICANON, true);
    check("> ab", 4, "ab");
    type(erase + werase + kill);
    check("> ab", 4, "ab");

    type("cd\te");
    type(erase + erase);
    check("> abcd", 6, "abcd");
    type(kill + erase);
    check("> ab", 4, "ab");
}

/*
 * When a character of the line becomes one that ends a line, nothing happens to
 * the line: an erase still reaches all of it.
 */
TEST_F(console_test_editing, another_eol_in_the_middle_of_the_line)
{
    type("ab\x01x\t\x01" "c");
    check("ab^Ax   ^Ac", 11, "ab\x01x\t\x01" "c");

    set_cc(VEOL, 'x');
    type(erase + erase + erase);
    check("ab^Ax", 5, "ab\x01x");
    type(erase + erase);
    check("ab", 2, "ab");
    type(kill);
    check("", 0, "");
}

/*
 * What happens when the program writes on the terminal while a line is typed.
 * Nobody can do it right in all of the cases: the user sees something that is
 * not the line anymore. A tab goes back by the width it had, the characters
 * clear as many cells as they had, and nothing goes out of the row of the
 * cursor when it's not where the line has been.
 */
TEST_F(console_test_editing, a_program_writes_while_a_line_is_typed)
{
    const struct {
        const char *what;
        string typed;
        string written;
        string then_typed;
        vector<string> rows;
        int row;
        int col;
    } cases[] = {

        { "over a tab, and the cursor is back there",
          "ab\t",   "\033[s\r12345678\033[u",    "\x7f",
          { "12345678" }, 0, 4 },

        { "over a tab, and then the line is erased",
          "ab\t",   "\033[s\r12345678\033[u",    "\x15",
          { "12  5678" }, 0, 2 },

        { "the rows move, and the cursor does not",
          "ab\t",   "\033[S",                    "\x15",
          { "" }, 0, 2 },

        { "the rows move down, below the cursor",
          "ab\t",   "\033[T",                    "\x7f",
          { "", "> ab" }, 0, 4 },

        { "the screen is cleared",
          "ab\t",   "\033[2J",                   "\x15",
          { "" }, 0, 2 },

        { "the screen is cleared, and the cursor is at its beginning",
          "ab\tc",  "\033[H\033[2J",             "\x15",
          { "" }, 0, 0 },

        { "a whole line, and the rest of ours is below it",
          "ab",     "\r\nmessage\r\n",           "c\t\x15",
          { "> ab", "message" }, 2, 0 },

        { "some characters after ours",
          "ab\t",   "XYZ",                       "\x15",
          { "> ab    XYZ" }, 0, 5 },

        { "the alternate screen, and back",
          "a\tb",   "\033[?1049hABC\033[?1049l", "\x15",
          { ">" }, 0, 2 },

        { "the alternate screen, and we are still there",
          "a\tb",   "\033[?1049h",               "\x15",
          { "" }, 0, 2 },

        { "the alternate screen, with the line erased there",
          "ab",     "\033[?1049h",               "\x15\033[?1049l",
          { "> ab" }, 0, 4 },
    };

    for (const auto &c : cases) {

        string keys = c.then_typed;
        const size_t esc = keys.find('\033');

        reset_tty();
        console_write("> ");
        type(c.typed);
        console_write(c.written.c_str());
        type(keys.substr(0, esc));

        if (esc != string::npos)
            console_write(keys.substr(esc).c_str());

        for (int i = 0; i < TEST_TERM_ROWS; i++) {
            const string row = i < (int)c.rows.size() ? c.rows[i] : "";
            EXPECT_EQ(text_at(i), row) << c.what << ", row: " << i;
        }

        EXPECT_EQ(cursor_row, c.row) << c.what;
        EXPECT_EQ(cursor_col, c.col) << c.what;
        console_write("\033[?1049l");
    }
}

/*
 * Anything at all: what a program writes, what the user types, what printk()
 * says, and values for undo_echo() that the terminal has never made. Nothing is
 * drawn out of the screen, and nothing is written out of a buffer: the first
 * thing is checked by the functions that draw, and the second by the kmalloc()
 * of this fixture.
 */
TEST_F(console_test_typed_line, anything_at_all)
{
    static const char *const seqs[] = {
        "\r", "\n", "\b", "\t", "\v", "\033M", "\033D", "\033E", "\0337",
        "\0338", "\033H", "\033[g", "\033[3g", "\033[?7l", "\033[?7h",
        "\033[4h", "\033[4l", "\033[?47h", "\033[?47l", "\033[?1049h",
        "\033[?1049l", "\033[r", "\033[2;3r", "\033[H", "\033[99;999H",
        "\033[5C", "\033[J", "\033[1J", "\033[2J", "\033[3J", "\033[K",
        "\033[1K", "\033[3X", "\033[2@", "\033[2P", "\033[L", "\033[M",
        "\033[S", "\033[T", "\033[44m", "\033[1;7m", "\033[m", "\033[6n",
        "\033(0", "\033(B", "\033[s", "\033[u", "text", "a longer text ",
    };
    static const tcflag_t lflags[] = {
        ICANON, ECHO, ECHOE, ECHOK, ECHOKE, ECHOCTL, IEXTEN,
    };
    const struct {
        int rows;
        int cols;
    } screens[] = {
        { 1, 1 }, { 1, 20 }, { 3, 1 }, { 2, 2 }, { 5, 20 }, { 25, 80 },
        { 4, 300 },
    };

    rng.seed(1);

    for (const auto &s : screens) {

        set_screen(s.rows, s.cols);

        for (int i = 0; i < 20000; i++) {

            const int what = rnd(100);

            if (what < 40) {

                console_write(seqs[rnd((int)ARRAY_SIZE(seqs))]);

            } else if (what < 80) {

                feed_key((u8)(rnd(3) ? pick(rnd(2) ? text_keys : move_keys) :
                              rnd(4) ? pick("\x7f\x17\x15") : rnd(256)));

            } else if (what < 92) {

                u16 echoes[100];
                const int n = 1 + rnd(rnd(4) ? 5 : 100);

                for (int j = 0; j < n; j++)
                    echoes[j] = (u16)rng();

                for (size_t j = 0; j < (size_t)n; ) {

                    const size_t left = (size_t)n - j;
                    const size_t done =
                        t->tintf->undo_echo(t->tstate, echoes + j, left);

                    ASSERT_GE(done, 1u);
                    ASSERT_LE(done, left);
                    j += done;
                }

            } else if (what < 95) {

                const tcflag_t f = lflags[rnd((int)ARRAY_SIZE(lflags))];
                set_lflags(f, !(t->c_term.c_lflag & f));

            } else if (what < 97) {

                console_write_raw("printk\ttext\n");

            } else if (what < 99) {

                tty_inbuf_reset(t);

            } else if (!rnd(5)) {

                console_write("\033c");
            }

            ASSERT_FALSE(HasFatalFailure()) << rows << "x" << cols << ": " << i;
            ASSERT_LT(cursor_row, rows);
            ASSERT_LT(cursor_col, cols);
        }

        ASSERT_TRUE(kmalloc_with_guards.are_guard_zones_intact());
    }
}
