/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/mod_fb.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/color_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/term.h>
#include <tilck/kernel/term_aux.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/timer.h>
#include <tilck/kernel/datetime.h>
#include <tilck/kernel/tty.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/cmdline.h>

#include <tilck/mods/fb_console.h>
#include <tilck/mods/acpi.h>

#include "fb_int.h"

extern char _binary_font8x16_psf_start;
extern char _binary_font16x32_psf_start;

static bool use_optimized;
static u32 fb_term_rows;
static u32 fb_term_cols;
static u32 fb_offset_y;

static bool cursor_enabled;
static bool banner_refresh_disabled;
static u16 cursor_row;
static u16 cursor_col;
static u32 *under_cursor_buf;
static volatile bool cursor_visible = true;
static bool had_output;      /* some output since the last blink */
static const u32 blink_half_period = (KRN_TIMER_HZ * 45)/100;
static u32 cursor_color;

/*
 * Battery charge per mille. Valid values in range [0, 1000].
 *
 * Special values:
 *
 *    -1    No initialized
 *    -2    Read failed with an unrecoverable error
 *
 * See: fb_banner_update_battery_pm()
 */
static int batt_charge_pm = -1;

/* The text of the banner, and of its right side: see fb_alloc_banner_bufs() */
static char *banner_lbuf;
static char *banner_rbuf;

static struct video_interface framebuffer_vi;

/*
 * Copies the pixels of the cursor's cell, as they are without the cursor. They
 * go back there when the cursor blinks, moves or gets disabled: so, whatever
 * draws in that cell must save them again, or it will show the old ones.
 */
static void fb_save_under_cursor_buf(void)
{
    if (!under_cursor_buf)
        return;

    if (cursor_row >= fb_term_rows || cursor_col >= fb_term_cols)
        return;

    const u32 ix = cursor_col * font_w;
    const u32 iy = fb_offset_y + cursor_row * font_h;
    fb_copy_from_screen(ix, iy, font_w, font_h, under_cursor_buf);
}

static void fb_restore_under_cursor_buf(void)
{
    if (!under_cursor_buf)
        return;

    if (cursor_row >= fb_term_rows || cursor_col >= fb_term_cols)
        return;

    const u32 ix = cursor_col * font_w;
    const u32 iy = fb_offset_y + cursor_row * font_h;
    fb_copy_to_screen(ix, iy, font_w, font_h, under_cursor_buf);
}

/*
 * While there is output, the cursor does not blink: see fb_blink_thread(). This
 * is called for each character, so it must not cost more than this.
 */
static void fb_note_output(void)
{
    cursor_visible = true;
    had_output = true;
}

/* video_interface */

static void fb_set_char_at_failsafe(u16 row, u16 col, u16 entry)
{
    fb_draw_char_failsafe(col * font_w,
                          fb_offset_y + row * font_h,
                          entry);

    if (row == cursor_row && col == cursor_col)
        fb_save_under_cursor_buf();

    fb_note_output();
}

static void fb_set_char_at_optimized(u16 row, u16 col, u16 entry)
{
    fb_draw_char_optimized(col * font_w,
                           fb_offset_y + row * font_h,
                           entry);

    if (row == cursor_row && col == cursor_col)
        fb_save_under_cursor_buf();

    fb_note_output();
}

static void fb_clear_row(u16 row_num, u8 color)
{
    const u32 iy = fb_offset_y + row_num * font_h;
    fb_raw_color_lines(iy, font_h, vga_rgb_colors[get_color_bg(color)]);

    if (cursor_row == row_num)
        fb_save_under_cursor_buf();
}

static void fb_move_cursor(u16 row, u16 col, int cursor_vga_color)
{
    if (!under_cursor_buf)
        return;

    fb_restore_under_cursor_buf();

    if (row != cursor_row || col != cursor_col)
        cursor_visible = true;

    cursor_row = row;
    cursor_col = col;

    if (cursor_vga_color >= 0)
        cursor_color = vga_rgb_colors[cursor_vga_color];

    if (!cursor_enabled)
        return;

    fb_save_under_cursor_buf();

    if (cursor_visible) {

        if (cursor_row < fb_term_rows && cursor_col < fb_term_cols) {
            fb_draw_cursor_raw(cursor_col * font_w,
                               fb_offset_y + cursor_row * font_h,
                               cursor_color);
        }

        fb_note_output();
    }
}

static void fb_enable_cursor(void)
{
    if (cursor_enabled)
        return;

    /*
     * The cursor was disabled and now we have to re-enable it again. In the
     * meanwhile many thing might happened, like the whole screen scrolled.
     * Therefore, before enabling the cursor, we have to update the
     * under_cursor_buf.
     */

    fb_save_under_cursor_buf();
    cursor_enabled = true;
    fb_move_cursor(cursor_row, cursor_col, -1);
}

static void fb_disable_cursor(void)
{
    if (!cursor_enabled)
        return;

    cursor_enabled = false;
    fb_move_cursor(cursor_row, cursor_col, -1);
}

static void fb_set_row_failsafe(u16 row, u16 *data, bool fpu_allowed)
{
    for (u16 i = 0; i < fb_term_cols; i++)
        fb_set_char_at_failsafe(row, i, data[i]);

    fb_note_output();
}

static void fb_set_row_optimized(u16 row, u16 *data, bool fpu_allowed)
{
    fb_draw_row_optimized(fb_offset_y + row * font_h,
                          data,
                          fb_term_cols,
                          fpu_allowed);

    if (row == cursor_row)
        fb_save_under_cursor_buf();

    fb_note_output();
}

void fb_draw_banner(void);

static void fb_disable_banner_refresh(void)
{
    banner_refresh_disabled = true;
}

static void fb_enable_banner_refresh(void)
{
    banner_refresh_disabled = false;
    fb_draw_banner();
}

static void fb_set_term_size(u16 rows, u16 cols)
{
    fb_term_rows = rows;
    fb_term_cols = cols;
}

// ---------------------------------------------

static struct video_interface framebuffer_vi =
{
    fb_set_char_at_failsafe,
    fb_set_row_failsafe,
    fb_clear_row,
    fb_move_cursor,
    fb_enable_cursor,
    fb_disable_cursor,
    NULL,  /* scroll_one_line_up: used only when running in a VM */
    fb_draw_banner,
    fb_disable_banner_refresh,
    fb_enable_banner_refresh,
    fb_set_term_size,
};


static void fb_blink_thread(void *unused)
{
    while (true) {

        /*
         * The cursor belongs to the terminal on the screen, so it blinks inside
         * a draw unit, as everything else that a terminal draws. Without that,
         * a write or a switch to another terminal could run in the middle of
         * fb_move_cursor() and move the cursor: then we'd draw it again where
         * it was before, and nobody would ever clear the one drawn meanwhile.
         *
         * All the output is drawn in units too, so nothing can set `had_output`
         * in the middle of this one, except fb_move_cursor() just below: but
         * drawing the cursor here is not output.
         */
        term_unit_begin();
        {
            if (cursor_enabled) {
                cursor_visible = had_output || !cursor_visible;
                fb_move_cursor(cursor_row, cursor_col, -1);
                had_output = false;
            }
        }
        term_unit_end();

        kernel_sleep(blink_half_period);
    }
}

static void fb_draw_string_at_raw(u32 x, u32 y, const char *str, u8 color)
{
    if (use_optimized)

        for (; *str; str++, x += font_w)
            fb_draw_char_optimized(x, y, make_vgaentry(*str, color));
    else

        for (; *str; str++, x += font_w)
            fb_draw_char_failsafe(x, y, make_vgaentry(*str, color));
}

static void fb_setup_banner(void)
{
    if (in_panic())
        return;

    fb_offset_y = (20 * font_h) / 10;
}

/*
 * The banner is always drawn in a draw unit, where nobody can allocate memory:
 * see term_aux.h. So, its buffers have to be there before that. Each of them is
 * for a row of text. Without them, there is no banner.
 */
static void fb_alloc_banner_bufs(void)
{
    if (!fb_offset_y)
        return; /* no banner */

    banner_lbuf = kmalloc(fb_term_cols + 1);
    banner_rbuf = kmalloc(fb_term_cols + 1);
}

static void fb_banner_update_battery_pm(void)
{
    ulong charge;
    int rc;

    if (batt_charge_pm == -2)
        return; /* Read already failed with an unrecoverable error */

    if (get_acpi_init_status() != ais_fully_initialized)
        return; /* Do nothing */

    /* Do the actual read */
    rc = acpi_get_all_batteries_charge_per_mille(&charge);

    if (!rc)
        batt_charge_pm = (int)charge;
    else if (rc != -ENOMEM)
        batt_charge_pm = -2; /* Unrecoverable error (anything but -ENOMEM) */
}

static u32 fb_banner_left_side(char *buf, size_t buf_sz)
{
    int rc;
    int ttynum = 1;

    if (get_curr_tty())
        ttynum = get_curr_tty_num();

    if (ttynum > 0) {
        rc = snprintk(buf, buf_sz, "Tilck [%s] [tty %d]",
                      BUILDTYPE_STR, ttynum);
    } else {
        rc = snprintk(buf, buf_sz, "Tilck [%s]", BUILDTYPE_STR);
    }

    ASSERT(rc >= 0);
    return MIN((u32)rc, buf_sz);
}

static u32 fb_banner_right_side(char *buf, size_t buf_sz)
{
    struct datetime d;
    int rc;

    timestamp_to_datetime(get_timestamp(), &d);

    if (batt_charge_pm >= 0) {

        rc = snprintk(buf, buf_sz,
                      "[Battery: %d.%d%%] [%02i %s %i %02i:%02i]",
                      batt_charge_pm / 10,
                      batt_charge_pm % 10,
                      d.day, months3[d.month - 1],
                      d.year, d.hour, d.min);

    } else {

        rc = snprintk(buf, buf_sz,
                      "[%02i %s %i %02i:%02i]",
                      d.day, months3[d.month - 1],
                      d.year, d.hour, d.min);
    }

    ASSERT(rc >= 0);
    return MIN((u32)rc, buf_sz);
}

void fb_draw_banner(void)
{
    char *const lbuf = banner_lbuf;
    char *const rbuf = banner_rbuf;
    u32 llen, rlen, padding = 0;

    if (!lbuf || !rbuf)
        return;

    ASSERT(fb_offset_y >= font_h);

    /*
     * Prepare banner's content.
     *
     * It's worth remarking that we're passing to our aux funcs fb_term_cols + 1
     * as length which is the real buffer's length, not `fb_term_cols`. That's
     * because snprintk() will always zero-terminate the buffer and it cannot do
     * that in the corner case where all the columns have been used, without
     * dropping one column. I.e. with a buffer of 80 chars, we can have at most
     * 79 chars of data + 1 for the NUL terminator. Therefore, our buffers are
     * +1 char bigger.
     */
    llen = fb_banner_left_side(lbuf, fb_term_cols + 1);
    rlen = fb_banner_right_side(rbuf, fb_term_cols + 1 - llen);

    if (llen + rlen < fb_term_cols) {

        /* Calculate the padding */
        padding = fb_term_cols - llen - rlen;

        /* Insert the padding after the content in the left buffer */
        memset(lbuf + llen, ' ', padding);
    }

    /* Copy the whole right buffer in the left buffer, after the padding */
    memcpy(lbuf + llen + padding, rbuf, rlen);

    /* Make sure that, if we used the whole buffer, it is NUL-terminated */
    lbuf[fb_term_cols] = 0;

    /* Clear the banner area */
    fb_raw_color_lines(0, fb_offset_y, 0 /* black */);

    /* Draw the horizontal banner separation line */
    fb_raw_color_lines(fb_offset_y - 4, 1, vga_rgb_colors[COLOR_BRIGHT_WHITE]);

    /* Draw the actual banner's text */
    fb_draw_string_at_raw(0, font_h/2, lbuf, COLOR_BRIGHT_YELLOW);

    /* Clear the remaining screen area below the banner and the text */
    const u32 top_lines_used = fb_offset_y + font_h * fb_term_rows;
    fb_raw_color_lines(top_lines_used,
                       fb_get_height() - top_lines_used,
                       vga_rgb_colors[COLOR_BLACK]);
}

/*
 * The banner has the number of the terminal on the screen, so no switch to
 * another one must come while we draw it: that's in a draw unit. But the charge
 * of the battery comes from ACPI, which can sleep, so nobody can read it in a
 * unit: only this function does that, before.
 */
static void fb_refresh_banner(void)
{
    if (!banner_refresh_disabled)
        fb_banner_update_battery_pm();

    term_unit_begin();
    {
        if (!banner_refresh_disabled)
            fb_draw_banner();
    }
    term_unit_end();
}

static void fb_update_banner(void *unused)
{
    while (true) {

        fb_refresh_banner();

        kernel_sleep(30 * KRN_TIMER_HZ);
    }
}

static u32 fb_console_on_acpi_full_init_func(void *ctx)
{
    fb_refresh_banner();
    return 0;
}

static struct acpi_reg_callback_node fb_console_on_acpi_full_init_node = {
    .node = STATIC_LIST_NODE_INIT(fb_console_on_acpi_full_init_node.node),
    .cb = &fb_console_on_acpi_full_init_func,
    .ctx = NULL
};

static void fb_scroll_one_line_up(void)
{
    bool enabled = cursor_enabled;

    if (enabled)
        fb_disable_cursor();

    fb_lines_shift_up(fb_offset_y + font_h,  /* source: row 1 (+ following) */
                      fb_offset_y,           /* destination: row 0 */
                      fb_get_height() - fb_offset_y - font_h);

    if (enabled)
        fb_enable_cursor();
}

static void async_pre_render_scanlines(void *unused)
{
    if (!fb_pre_render_char_scanlines()) {
        printk("fb_console: WARNING: fb_pre_render_char_scanlines failed.\n");
        return;
    }

    /*
     * These are the functions that draw, and nobody draws in the middle of a
     * draw unit but the unit itself. Not even a printk() in an interrupt
     * handler: its text is drawn at the end of the unit, by the new functions.
     */
    term_unit_begin();
    {
        use_optimized = true;
        framebuffer_vi.set_char_at = fb_set_char_at_optimized;
        framebuffer_vi.set_row = fb_set_row_optimized;
    }
    term_unit_end();
}

static void fb_use_optimized_funcs_if_possible(void)
{
    if (false) {
        /*
         * The special fb_scroll_one_line_up() function was an attempt to make
         * the fb console before the framebuffer was mapped in WC mode using
         * PAT. Then, it began to be obsolete as the basic full screen redraw
         * was much faster on real hardware because we didn't need to read from
         * the frame buffer, which is pretty slow. However, the function
         * remained used in case of QEMU VMs, simply because it was a bit faster
         * than the full redraw. Now, I just discovered that on WSL, when KVM is
         * used (nested virtualization), this function is insanely slow, while
         * when pure software virtualization is used, it's just fine. I'm not
         * sure if this behavior depends on how the nested virtualization works
         * in general, on how Windows 11 works, on QEMU, on KVM, on hardware
         * that I'm using etc. But, I'm sure that we don't need this function
         * anymore. Even if on QEMU on Linux with single level virtualization,
         * the scroll with full redraw will be a bit slower the difference is
         * negligible, while the effect of using it with nested virtualization
         * at least on some hardware is awfully slow. I'm not aware of any fancy
         * way to detect within the kernel or the bootloader that nested
         * virtualization is used, therefore, I'm disabling it. Not removing the
         * code yet, because at some point I might find a way to detect this
         * precise use-case and skip the function only then. Possible idea: use
         * the SMBIOS data to learn more about the hypervisor used. Maybe
         * somehow QEMU will expose a bit of extra information in addition to
         * its name, but that's a long shot.
         */
        if (in_hypervisor())
            framebuffer_vi.scroll_one_line_up = fb_scroll_one_line_up;
    }

    if (in_panic())
        return;

    if (kopt_fb_no_opt) {
        printk("fb_console: optimized funcs won't be used (kopt_fb_no_opt)\n");
        return;
    }

    if (font_w % 8) {
        printk("fb_console: WARNING: using slower code for font %d x %d\n",
               font_w, font_h);
        printk("fb_console: switch to a font having width = 8, 16, 24, ...\n");
        return;
    }

    if (fb_get_bpp() != 32) {
        printk("fb_console: WARNING: using slower code for bpp = %d\n",
               fb_get_bpp());
        printk("fb_console: switch to a resolution with bpp = 32 "
               "if possible\n");
        return;
    }

    if (kmalloc_get_max_tot_heap_free() < FBCON_OPT_FUNCS_MIN_FREE_HEAP) {
        printk("fb_console: Not using fast funcs in order to save memory\n");
        return;
    }

    if (kthread_create(async_pre_render_scanlines, 0, NULL) < 0)
        printk("fb_console: WARNING: unable to create a kthread for "
               "async_pre_render_scanlines\n");
}

bool fb_is_using_opt_funcs(void)
{
    return use_optimized;
}

static void fb_create_cursor_blinking_thread(void)
{
    if (kthread_create(fb_blink_thread, 0, NULL) < 0)
        printk("WARNING: unable to create the fb_blink_thread\n");
}

bool is_console_on_framebuffer(void)
{
    return fb_term_rows > 0; /* set by init_fb_console() */
}

void init_fb_console(void)
{
    ASSERT(use_framebuffer());
    ASSERT(fb_get_width() > 0);

    cursor_color = vga_rgb_colors[COLOR_BRIGHT_WHITE];

    void *const font = fb_get_width() / 8 <= KRN_FBCON_BIGFONT_THR
                                ? (void *)&_binary_font8x16_psf_start
                                : (void *)&_binary_font16x32_psf_start;

    fb_set_font(font);
    fb_map_in_kernel_space();

    if (KRN_FB_CONSOLE_BANNER)
        fb_setup_banner();

    /* The biggest terminal for this screen: see fb_set_term_size() */
    fb_term_rows = (fb_get_height() - fb_offset_y) / font_h;
    fb_term_cols = fb_get_width() / font_w;

    if (!in_panic()) {

        under_cursor_buf = kalloc_array_obj(u32, font_w * font_h);

        if (!under_cursor_buf)
            printk("WARNING: fb_console: unable to allocate "
                   "under_cursor_buf!\n");
    }

    init_first_video_term(&framebuffer_vi,
                          (u16) fb_term_rows,
                          (u16) fb_term_cols,
                          -1);

    fb_alloc_banner_bufs(); /* now fb_term_cols has its final value */
    printk_flush_ringbuf();

    printk("fb_console: screen resolution: %i x %i x %i bpp\n",
           fb_get_width(), fb_get_height(), fb_get_bpp());
    printk("fb_console: font size: %i x %i, term size: %i x %i\n",
           font_w, font_h, fb_term_cols, fb_term_rows);

    fb_use_optimized_funcs_if_possible();

    if (in_panic())
        return;

    if (KRN_FB_CONSOLE_CURSOR_BLINK)
        fb_create_cursor_blinking_thread();

    if (fb_offset_y) {
        if (kthread_create(fb_update_banner, 0, NULL) > 0) {

            /* Success */
            if (MOD_acpi) {
                acpi_reg_on_full_init_cb(&fb_console_on_acpi_full_init_node);
            }

        } else {

            /* Oops! Something went wrong */
            printk("WARNING: unable to create the fb_update_banner\n");
        }
    }
}
