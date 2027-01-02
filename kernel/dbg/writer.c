/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * Writes on the screen and on the first serial port, with nobody's help: it
 * has no lock, and it shares nothing with the terminals. So, it doesn't matter
 * what they were doing.
 *
 * On the screen the text begins at the top, and each line is cleared just
 * before it's written: what was there stays visible below. When the screen is
 * full, the text goes on only on the serial port. Nothing scrolls: the first
 * lines are the ones that matter more.
 */

#include <tilck_gen_headers/config_debug.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/string_util.h>

#include <tilck/kernel/dbg.h>

#include "dbg_int.h"

#define TEXT_MODE_ROWS                  25
#define TEXT_MODE_COLS                  80
#define TEXT_MODE_COLOR             0x1f00      /* white on blue */
#define FB_COLOR_TEXT           0x00ffffff      /* white */
#define FB_COLOR_BACKGROUND     0x00000080      /* blue, or red: it depends */

/* The description of the framebuffer, copied at boot: see dbg_checksum() */
static struct dbg_framebuffer fb;
static u32 fb_checksum;

static bool line_started;

#if KERNEL_PANIC_DEBUGGER

/*
 * What has been written, for a terminal. It's just for panic_run_debugger(),
 * and it goes away with it: see show_report_on_terminal().
 */
static char text_copy[4 * KB];
static size_t text_copy_len;

static void save_char(char c)
{
    if (text_copy_len < sizeof(text_copy))
        text_copy[text_copy_len++] = c;
}

size_t dbg_get_written_text(const char **text)
{
    *text = text_copy;
    return text_copy_len;
}

#else

static ALWAYS_INLINE void save_char(char c) { }

#endif

static struct {
    volatile u16 *text;     /* the screen in text mode, or NULL */
    char *fb;               /* the framebuffer, or NULL */
    u32 rows, cols;
    u32 row, col;           /* where the next character goes */
} screen;

void dbg_save_framebuffer(const struct dbg_framebuffer *info)
{
    fb = *info;
    fb_checksum = dbg_checksum(&fb, sizeof(fb));
}

const struct dbg_framebuffer *dbg_get_framebuffer(void)
{
    if (dbg_checksum(&fb, sizeof(fb)) != fb_checksum || !fb.paddr)
        return NULL;

    if (fb.bytes_per_pixel != 3 && fb.bytes_per_pixel != 4)
        return NULL; /* draw_pixel() has just these two */

    return &fb;
}

static void draw_pixel(char *dest, bool on)
{
    const u32 color = on ? FB_COLOR_TEXT : FB_COLOR_BACKGROUND;
    volatile u8 *const d = (void *)dest;

    if (fb.bytes_per_pixel == 4) {
        *(volatile u32 *)(void *)dest = color;
        return;
    }

    /* 24 bits per pixel */
    d[0] = color & 0xff;
    d[1] = (color >> 8) & 0xff;
    d[2] = (color >> 16) & 0xff;
}

static void draw_char_on_fb(u32 row, u32 col, u8 c)
{
    const u32 glyph_pitch = (fb.font_w + 7) / 8;
    const u8 *glyph = fb.glyphs + c * fb.glyph_size;
    char *line = screen.fb;

    line += row * fb.font_h * fb.pitch;
    line += col * fb.font_w * fb.bytes_per_pixel;

    for (u32 y = 0; y < fb.font_h; y++) {

        for (u32 x = 0; x < fb.font_w; x++) {
            draw_pixel(line + x * fb.bytes_per_pixel,
                       glyph[x / 8] & (0x80 >> (x % 8)));
        }

        line += fb.pitch;
        glyph += glyph_pitch;
    }
}

static void draw_char(u32 row, u32 col, u8 c)
{
    if (screen.text)
        screen.text[row * screen.cols + col] = TEXT_MODE_COLOR | c;
    else
        draw_char_on_fb(row, col, c);
}

static void clear_row(u32 row)
{
    for (u32 col = 0; col < screen.cols; col++)
        draw_char(row, col, ' ');
}

static void screen_putc(char c)
{
    if (screen.row == screen.rows)
        return; /* the screen is full, or there is none */

    if (c != '\n')
        draw_char(screen.row, screen.col++, (u8)c);

    if (c == '\n' || screen.col == screen.cols) {

        screen.col = 0;
        screen.row++;

        if (screen.row < screen.rows)
            clear_row(screen.row);
    }
}

void dbg_writer_init(void *fb_vaddr, void *text_vaddr)
{
    bzero(&screen, sizeof(screen));
    arch_dbg_serial_init();

    if (fb_vaddr) {

        screen.fb = fb_vaddr;
        screen.rows = fb.height / fb.font_h;
        screen.cols = fb.width / fb.font_w;

    } else if (text_vaddr) {

        screen.text = text_vaddr;
        screen.rows = TEXT_MODE_ROWS;
        screen.cols = TEXT_MODE_COLS;
    }

    if (screen.rows)
        clear_row(0);

    /* On the serial port, we may be in the middle of a line of the kernel */
    arch_dbg_serial_write('\r');
    arch_dbg_serial_write('\n');
    line_started = false;
}

void dbg_putc(char c)
{
    if (c != '\n' && !isprint(c))
        c = '?';

    if (c == '\n')
        arch_dbg_serial_write('\r');

    arch_dbg_serial_write(c);
    screen_putc(c);
    save_char(c);
    line_started = c != '\n';
}

void dbg_start_line(void)
{
    if (line_started)
        dbg_putc('\n');
}

void dbg_printf(const char *fmt, ...)
{
    char buf[256];
    va_list args;

    va_start(args, fmt);
    vsnprintk(buf, sizeof(buf), fmt, args);
    va_end(args);

    for (const char *p = buf; *p; p++)
        dbg_putc(*p);
}
