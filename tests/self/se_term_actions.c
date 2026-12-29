/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * Regression tests for the terminal's draw units (term_aux.h), which replaced
 * the action queue that had two defects (D-27 and D-28 in
 * docs/plans/io-cursor-plan.md):
 *
 *   D-27: a write that found the queue busy returned at once, leaving behind
 *         an action that pointed to the caller's buffer: the caller then
 *         reused the buffer and the terminal drew the new bytes.
 *
 *   D-28: a writer with the preemption disabled ran its action without the
 *         lock, inside the action of a lock holder that had been preempted.
 *
 * The tests drive a private video term through video_term_intf, the entry
 * points a tty uses. Its video interface checks, for every character drawn,
 * that it is drawn inside a unit: with the preemption disabled and with
 * printk()'s drawing bit set. When it finds the drawing preemptible, which is
 * the window both defects need, it opens that window on purpose by sleeping,
 * as a timer preemption would at random.
 */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/string_util.h>
#include <tilck/common/color_defs.h>

#include <tilck/kernel/sched.h>
#include <tilck/kernel/sync.h>
#include <tilck/kernel/term.h>
#include <tilck/kernel/timer.h>
#include <tilck/kernel/self_tests.h>

#define TA_ROWS                  25
#define TA_COLS                  80
#define TA_LOG_SIZE            8192
#define TA_WAIT_TICKS          (KRN_TIMER_HZ)    /* bound for every wait */
#define TA_UNIT_MAX              80              /* the video term's unit */

static const struct term_interface *ta_intf;
static term *ta_term;

static char ta_log[TA_LOG_SIZE + 1];   /* every character drawn, in order */
static u32 ta_log_len;
static int ta_depth;                    /* set_char_at() calls in progress */
static int ta_max_depth;
static u32 ta_preemptible_draws;        /* drawn with the preemption on */
static u32 ta_draws_outside_units;      /* drawn without the drawing bit */
static u32 ta_window_pauses;            /* windows opened on purpose */

/* Called for every character drawn, inside the drawing, if set */
static void (*ta_draw_hook)(char c);

static void
ta_wait_for(volatile bool *flag)
{
    for (int i = 0; i < TA_WAIT_TICKS && !*flag; i++)
        kernel_sleep(1);
}

static void
ta_check_drawing_context(void)
{
    if (is_preemption_enabled())
        ta_preemptible_draws++;

    disable_preemption();
    {
        /* Inside a unit the bit is already set: setting it changes nothing */
        if (!printk_begin_drawing()) {
            ta_draws_outside_units++;
            printk_end_drawing();
        }
    }
    enable_preemption();
}

static void
ta_vi_set_char_at(u16 row, u16 col, u16 entry)
{
    const char c = (char)vgaentry_get_char(entry);
    const bool preemptible = is_preemption_enabled();

    ta_check_drawing_context();

    disable_preemption();
    {
        ta_depth++;
        ta_max_depth = MAX(ta_max_depth, ta_depth);

        if (ta_log_len < TA_LOG_SIZE)
            ta_log[ta_log_len++] = (c >= ' ' && c < 0x7f) ? c : '.';
    }
    enable_preemption();

    if (ta_draw_hook)
        ta_draw_hook(c);

    if (preemptible && ta_window_pauses < 64) {

        /*
         * The drawing can be preempted here: open the window a timer
         * preemption would open at random, so that the defects it allows
         * show up every time and not once in a while.
         */
        ta_window_pauses++;
        kernel_sleep(1);
    }

    disable_preemption();
    {
        ta_depth--;
    }
    enable_preemption();
}

static void
ta_vi_set_row(u16 row, u16 *data, bool fpu_allowed)
{
    /* Redraws of whole rows are not character writes: ignore them */
}

static void
ta_vi_clear_row(u16 row_num, u8 color)
{
    /* nothing to record */
}

static void
ta_vi_move_cursor(u16 row, u16 col, int color)
{
    /* nothing to record */
}

static void
ta_vi_cursor_nop(void)
{
    /* nothing to record */
}

static const struct video_interface ta_vi =
{
    .set_char_at = ta_vi_set_char_at,
    .set_row = ta_vi_set_row,
    .clear_row = ta_vi_clear_row,
    .move_cursor = ta_vi_move_cursor,
    .enable_cursor = ta_vi_cursor_nop,
    .disable_cursor = ta_vi_cursor_nop,
};

static bool
ta_term_create(void)
{
    ta_intf = video_term_intf;

    if (!ta_intf) {
        printk("term_units: no video term in this kernel: skipping\n");
        return false;
    }

    ta_term = ta_intf->alloc();
    VERIFY(ta_term != NULL);
    VERIFY(ta_intf->video_term_init(ta_term, &ta_vi, TA_ROWS, TA_COLS, 0) == 0);

    /* A term other than the first starts paused: draw through ta_vi */
    ta_intf->restart_output(ta_term);

    bzero(ta_log, sizeof(ta_log));
    ta_log_len = 0;
    ta_depth = 0;
    ta_max_depth = 0;
    ta_preemptible_draws = 0;
    ta_draws_outside_units = 0;
    ta_window_pauses = 0;
    ta_draw_hook = NULL;
    return true;
}

static void
ta_term_destroy(void)
{
    ta_intf->dispose(ta_term);
    ta_intf->free(ta_term);
    ta_term = NULL;
}

static void
ta_write(const char *buf, size_t len)
{
    const u8 color = DEFAULT_COLOR16;
    struct io_cursor c;

    io_cursor_kernel(&c, (void *)buf, len);
    ta_intf->write(ta_term, &c, &color, false);
}

/* Whether the drawing bit is clear, as it must be between two units */
static bool
ta_no_unit_in_progress(void)
{
    bool was_set;

    disable_preemption();
    {
        was_set = printk_begin_drawing();

        if (!was_set)
            printk_end_drawing();
    }
    enable_preemption();
    return !was_set;
}

static bool
ta_check_drawing_invariants(const char *test)
{
    printk("%s: drawn with the preemption enabled: %u, outside a unit: %u, "
           "max set_char_at() nesting: %d\n",
           test, ta_preemptible_draws, ta_draws_outside_units, ta_max_depth);

    return !ta_preemptible_draws    &&
           !ta_draws_outside_units  &&
           ta_max_depth == 1;
}

/* -------------------------------------------------- */
/*     term_unit_writes (D-27): every write is drawn   */
/* -------------------------------------------------- */

#define TA_WRITES_PER_THREAD     12
#define TA_WRITE_LEN            170     /* three units: 80 + 80 + 10 */
#define TA_P_WRITES               8

#define TA_WRITERS                3

struct ta_writer {

    char name;                      /* 'A', 'B', ...: a write's first byte */
    char buf[TA_WRITE_LEN];         /* reused for every write */
    u32 end_at_return[TA_WRITES_PER_THREAD];
    volatile bool done;
};

static struct ta_writer ta_writers[TA_WRITERS];

/* The text of a writer's write #i: its name, then a letter for that write */
static void
ta_fill(struct ta_writer *w, int i)
{
    w->buf[0] = w->name;
    memset(w->buf + 1, 'a' + ((w->name - 'A') * 7 + i) % 26, TA_WRITE_LEN - 1);
}

static void
ta_writer_thread(void *arg)
{
    struct ta_writer *const w = arg;

    for (int i = 0; i < TA_WRITES_PER_THREAD; i++) {

        ta_fill(w, i);
        ta_write(w->buf, TA_WRITE_LEN);
        w->end_at_return[i] = ta_log_len;

        /*
         * The bytes of this write must all be drawn by now: change them at
         * once, as a task reusing its buffer for its next write() would.
         */
        memset(w->buf, '#', TA_WRITE_LEN);
    }

    w->done = true;
}

/*
 * Checks the log: each write's 170 bytes must be there, contiguous and
 * unchanged, before the write returned; a 'P' (a write with the preemption
 * disabled, from another task) may only appear between two units.
 */
static bool
ta_check_writes_log(void)
{
    u32 pos = 0, p_found = 0;
    int next[TA_WRITERS] = {0};

    while (pos < ta_log_len) {

        struct ta_writer *w;
        u32 drawn = 0;
        int wi, i;

        if (ta_log[pos] == 'P') {
            pos++;
            p_found++;
            continue;
        }

        wi = ta_log[pos] - 'A';

        if (wi < 0 || wi >= TA_WRITERS || next[wi] >= TA_WRITES_PER_THREAD) {
            printk("term_unit_writes: unexpected '%c' at %u\n",
                   ta_log[pos], pos);
            return false;
        }

        w = &ta_writers[wi];
        i = next[wi]++;
        ta_fill(w, i);

        while (drawn < TA_WRITE_LEN && pos < ta_log_len) {

            if (ta_log[pos] == 'P') {

                if (drawn % TA_UNIT_MAX) {
                    printk("term_unit_writes: P inside a unit of %c#%d, "
                           "after %u bytes\n", w->name, i, drawn);
                    return false;
                }

                pos++;
                p_found++;
                continue;
            }

            if (ta_log[pos] != w->buf[drawn]) {
                printk("term_unit_writes: %c#%d byte %u: drawn '%c', "
                       "written '%c'\n", w->name, i, drawn,
                       ta_log[pos], w->buf[drawn]);
                return false;
            }

            pos++;
            drawn++;
        }

        if (drawn != TA_WRITE_LEN || pos > w->end_at_return[i]) {
            printk("term_unit_writes: %c#%d not fully drawn when its write "
                   "returned\n", w->name, i);
            return false;
        }
    }

    for (int wi = 0; wi < TA_WRITERS; wi++) {
        if (next[wi] != TA_WRITES_PER_THREAD) {
            printk("term_unit_writes: writes missing from the log\n");
            return false;
        }
    }

    if (p_found != TA_P_WRITES) {
        printk("term_unit_writes: %u P drawn, %u written\n",
               p_found, TA_P_WRITES);
        return false;
    }

    return true;
}

void selftest_term_unit_writes(void)
{
    int tids[TA_WRITERS];
    bool ok;

    if (!ta_term_create()) {
        se_regular_end();
        return;
    }

    for (int i = 0; i < TA_WRITERS; i++) {

        ta_writers[i] = (struct ta_writer) { .name = (char)('A' + i) };
        tids[i] = kthread_create(&ta_writer_thread, 0, &ta_writers[i]);
        VERIFY(tids[i] > 0);
    }

    /*
     * Meanwhile, writes with the preemption disabled, like the keyboard's
     * echo: they take no mutex and may land only between two units.
     */
    for (int i = 0; i < TA_P_WRITES; i++) {

        disable_preemption();
        {
            ta_write("P", 1);
        }
        enable_preemption();
        kernel_yield();
    }

    for (int i = 0; i < TA_WRITERS; i++)
        kthread_join(tids[i], true);

    ok = ta_check_drawing_invariants("term_unit_writes");
    ok = ta_check_writes_log() && ok;
    ok = ta_no_unit_in_progress() && ok;

    printk("term_unit_writes: %u bytes drawn, windows opened: %u\n",
           ta_log_len, ta_window_pauses);

    ta_term_destroy();

    if (!ok)
        panic("term_unit_writes: a write was not drawn as written");

    se_regular_end();
}

REGISTER_SELF_TEST(term_unit_writes, se_short, &selftest_term_unit_writes)

/* -------------------------------------------------- */
/*    term_unit_nesting (D-28): nothing nests in a unit */
/* -------------------------------------------------- */

#define TA_C_TEXT               "CCCCCCCC"

static volatile bool ta_c_paused;
static bool ta_printk_was_queued;
static int ta_c_drawn;

static void
ta_nesting_hook(char c)
{
    if (c != 'C')
        return;

    if (++ta_c_drawn == 1) {

        /*
         * A printk() from inside a unit, as from an interrupt handler: it
         * must append to its ring and return, leaving the drawing bit set
         * for the unit, which draws the ring before it ends.
         */
        printk("term_unit_nesting: a printk() called inside a unit\n");

        disable_preemption();
        {
            ta_printk_was_queued = printk_begin_drawing();

            if (!ta_printk_was_queued)
                printk_end_drawing();
        }
        enable_preemption();
    }

    if (ta_c_drawn == 4)
        ta_c_paused = true;      /* the window, if the drawing is preemptible */
}

static void
ta_c_thread(void *unused)
{
    ta_write(TA_C_TEXT, sizeof(TA_C_TEXT) - 1);
}

void selftest_term_unit_nesting(void)
{
    static const char c_then_p[] = TA_C_TEXT "PPPP";
    int c_tid;
    bool ok, drained;

    if (!ta_term_create()) {
        se_regular_end();
        return;
    }

    ta_c_paused = false;
    ta_printk_was_queued = false;
    ta_c_drawn = 0;
    ta_draw_hook = &ta_nesting_hook;

    /* C: a write from a task that can sleep */
    c_tid = kthread_create(&ta_c_thread, 0, NULL);
    VERIFY(c_tid > 0);
    ta_wait_for(&ta_c_paused);

    /*
     * P: a write with the preemption disabled, as the keyboard's echo. If C
     * can be preempted in the middle of its drawing, P is drawn inside it.
     */
    disable_preemption();
    {
        ta_write("PPPP", 4);
    }
    enable_preemption();

    kthread_join(c_tid, true);
    drained = ta_no_unit_in_progress();

    printk("term_unit_nesting: drawn: '%s'; the nested printk() was "
           "queued: %s; the ring was drawn after the unit: %s\n",
           ta_log,
           ta_printk_was_queued ? "yes" : "NO",
           drained ? "yes" : "NO");

    ok = ta_check_drawing_invariants("term_unit_nesting");
    ok = ok && ta_printk_was_queued && drained && !strcmp(ta_log, c_then_p);

    ta_term_destroy();

    if (!ok)
        panic("term_unit_nesting: a drawing ran inside another one");

    se_regular_end();
}

REGISTER_SELF_TEST(term_unit_nesting, se_short, &selftest_term_unit_nesting)
