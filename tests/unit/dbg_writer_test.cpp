/* SPDX-License-Identifier: BSD-2-Clause */

/* The writer of kernel/dbg/, on a fake screen and a fake serial port */

#include <cstring>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace std;
using namespace testing;

extern "C" {

    #include <tilck/kernel/dbg.h>

    static string serial_output;

    void arch_dbg_serial_init(void) {
        serial_output.clear();
    }

    void arch_dbg_serial_write(char c) {
        serial_output += c;
    }
}

#define TEXT_ROWS                      25
#define TEXT_COLS                      80
#define OLD_CELL                   0x0741       /* an 'A', gray on black */
#define OLD_BYTE                     0xab

class dbg_text_writer_test : public Test {

public:

    void SetUp() override {
        fill(begin(cells), end(cells), (u16)OLD_CELL);
        dbg_writer_init(nullptr, cells);
    }

    /* The text of a row, or "old" if nobody has written there */
    string row(int n) {

        string res;

        for (int i = 0; i < TEXT_COLS; i++) {

            const u16 cell = cells[n * TEXT_COLS + i];

            if (cell == OLD_CELL)
                return "old";

            EXPECT_EQ(cell & 0xff00, 0x1f00);
            res += (char)(cell & 0xff);
        }

        return res.substr(0, res.find_last_not_of(' ') + 1);
    }

    /* One row more, to see that nothing is written after the end */
    u16 cells[(TEXT_ROWS + 1) * TEXT_COLS];
};

TEST_F(dbg_text_writer_test, lines)
{
    dbg_printf("first\nsecond %d\n", 123);
    dbg_printf("third: \x1b[1m \xff");

    EXPECT_EQ(row(0), "first");
    EXPECT_EQ(row(1), "second 123");
    EXPECT_EQ(row(2), "third: ?[1m ?");
    EXPECT_EQ(row(3), "old");
    EXPECT_EQ(serial_output, "\r\nfirst\r\nsecond 123\r\nthird: ?[1m ?");
}

TEST_F(dbg_text_writer_test, long_line)
{
    dbg_printf("%s", string(100, 'x').c_str());
    EXPECT_EQ(row(0), string(80, 'x'));
    EXPECT_EQ(row(1), string(20, 'x'));
    EXPECT_EQ(serial_output, "\r\n" + string(100, 'x'));
}

/* The first lines stay there, and the others go only on the serial port */
TEST_F(dbg_text_writer_test, full_screen)
{
    for (int i = 0; i < 100; i++)
        dbg_printf("line %d\n", i);

    EXPECT_EQ(row(0), "line 0");
    EXPECT_EQ(row(24), "line 24");
    EXPECT_EQ(row(25), "old");
    EXPECT_NE(serial_output.find("line 99\r\n"), string::npos);
}

TEST_F(dbg_text_writer_test, start_line)
{
    dbg_start_line();
    dbg_printf("first");
    dbg_start_line();
    dbg_start_line();
    dbg_printf("second");
    EXPECT_EQ(row(0), "first");
    EXPECT_EQ(row(1), "second");
}

TEST(dbg_writer_test, no_screen)
{
    dbg_writer_init(nullptr, nullptr);
    dbg_printf("hello\n");
    EXPECT_EQ(serial_output, "\r\nhello\r\n");
}

/*
 * A screen of 4 x 2 characters of 9 x 2 pixels, with something more on the
 * right and below. The glyph of each character has its code in the first line,
 * with the last pixel on, and nothing in the second one.
 */
class dbg_fb_writer_test : public TestWithParam<u32> {

public:

    void SetUp() override {

        memset(glyphs, 0, sizeof(glyphs));

        for (u32 c = 32; c < 256; c++) {
            glyphs[c][0] = (u8)c;
            glyphs[c][1] = 0x80;
        }

        info.pitch = width * GetParam() + 4;
        info.bytes_per_pixel = GetParam();
        pixels.assign(info.pitch * (height + 1), OLD_BYTE);

        dbg_save_framebuffer(&info);
        ASSERT_TRUE(dbg_get_framebuffer() != nullptr);
        dbg_writer_init(pixels.data(), nullptr);
    }

    void TearDown() override {
        info.bytes_per_pixel = 2;
        dbg_save_framebuffer(&info);
        EXPECT_TRUE(dbg_get_framebuffer() == nullptr);
        info.bytes_per_pixel = 4;
        info.paddr = 0;
        dbg_save_framebuffer(&info);
        EXPECT_TRUE(dbg_get_framebuffer() == nullptr);
    }

    u32 pixel(u32 x, u32 y) {
        u32 val = 0;
        memcpy(&val,
               &pixels[y * info.pitch + x * info.bytes_per_pixel],
               info.bytes_per_pixel);
        return val;
    }

    /* What comes back is the same screen, drawn from the text */
    void check_screen(const vector<string> &rows) {

        const u32 old_pixel =
            OLD_BYTE * (GetParam() == 4 ? 0x1010101u : 0x10101u);

        for (u32 y = 0; y < height; y++) {
            for (u32 x = 0; x < width; x++) {

                const u32 row = y / 2, col = x / 9;
                u32 expected = old_pixel;

                if (row < rows.size() && col < 4) {

                    const string &text = rows[row];
                    const char c = col < text.size() ? text[col] : ' ';
                    const bool on = y % 2 == 0 &&
                        (x % 9 == 8 || (c & (0x80 >> (x % 9))));

                    expected = on ? 0xffffff : 0x80;
                }

                ASSERT_EQ(pixel(x, y), expected) << "x: " << x << ", y: " << y;
            }

            /* What is between a line and the next one is not ours */
            for (u32 i = width * GetParam(); i < info.pitch; i++)
                ASSERT_EQ((u8)pixels[y * info.pitch + i], OLD_BYTE);
        }

        for (u32 i = height * info.pitch; i < pixels.size(); i++)
            ASSERT_EQ((u8)pixels[i], OLD_BYTE);
    }

    static const u32 width = 4 * 9 + 5;
    static const u32 height = 2 * 2 + 1;

    u8 glyphs[256][4];
    vector<char> pixels;

    struct dbg_framebuffer info = {
        /* paddr */ 0xfd000000,
        /* pitch */ 0,
        width,
        height,
        /* bytes_per_pixel */ 0,
        &glyphs[0][0],
        /* glyph_size */ 4,
        /* font_w */ 9,
        /* font_h */ 2,
    };
};

TEST_P(dbg_fb_writer_test, check)
{
    check_screen({""});
    dbg_printf("ab");
    check_screen({"ab"});
    dbg_printf("\nhello\nmore");
    check_screen({"ab", "hell"});
    EXPECT_EQ(serial_output, "\r\nab\r\nhello\r\nmore");
}

INSTANTIATE_TEST_SUITE_P(bytes_per_pixel, dbg_fb_writer_test, Values(3u, 4u));
