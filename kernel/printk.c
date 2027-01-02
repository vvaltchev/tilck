/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/mod_console.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/string_util.h>
#include <tilck/common/printk.h>
#include <tilck/common/color_defs.h>
#include <tilck/common/atomics.h>

#include <tilck/kernel/sched.h>
#include <tilck/kernel/interrupts.h>
#include <tilck/kernel/term.h>
#include <tilck/kernel/tty.h>
#include <tilck/kernel/datetime.h>

#include <tilck/mods/tracing.h>

#define PRINTK_BUF_SZ                         224
#define PRINTK_PREFIXBUF_SZ                   32

#ifdef BITS32
    #define PRINTK_SAFE_STACK_SPACE         1536
#else
    #define PRINTK_SAFE_STACK_SPACE         2048   /* TODO: check this */
#endif



#define PRINTK_COLOR                          COLOR_GREEN
#define PRINTK_RINGBUF_FLUSH_COLOR            COLOR_CYAN
#define PRINTK_NOSPACE_IN_RBUF_FLUSH_COLOR    COLOR_MAGENTA
#define PRINTK_PANIC_COLOR                    COLOR_RED

struct ringbuf_stat {

    union {

        struct {
            u32 read_pos              : 14;
            u32 write_pos             : 14;
            u32 full                  :  1;
            u32 first_printk          :  1;
            u32 newline               :  1;
            u32 unused0               :  1;
        };

        atomic_u32_t raw;
        u32 __raw;
    };
};

#if KRN_TINY_KERNEL
    static char printk_rbuf[2 * KB];
#else
    static char printk_rbuf[8 * KB];
#endif

static struct ringbuf_stat printk_rbuf_stat =
{
    .newline = 1
};

/*
 * NOTE: the ring buf cannot be larger than 16K elems because of the size of the
 * read_pos and write_pos bit-fields.
 */
STATIC_ASSERT(sizeof(printk_rbuf) <= 16 * KB);

/*
 * Guards the terminals while something is drawn on them, and the drawing bit
 * (`first_printk`), from before it is set to after it is cleared. It is held
 * by a printk() and by the draw units of the terminals: see term_aux.h. When a
 * printk() comes in the middle of another drawing, from an interrupt handler or
 * from code called while drawing, it acquires the lock again.
 */
struct preempt_lock drawing_lock = STATIC_PREEMPT_LOCK(LRANK_DRAWING);

static ALWAYS_INLINE u32
printk_calc_used(const struct ringbuf_stat *cs)
{
    u32 used = (cs->write_pos - cs->read_pos) % sizeof(printk_rbuf);

    if (!used)
        used = cs->full ? sizeof(printk_rbuf) : 0;

    return used;
}

static void
printk_write_early_ringbuf_to_trace_printk(void)
{
    char buf[sizeof(((struct printk_event_data *)0)->buf)];
    u32 rpos, buf_pos, used, to_read;
    char val;

    ASSERT(!are_interrupts_enabled());
    used = printk_calc_used((struct ringbuf_stat *)&printk_rbuf_stat);
    rpos = printk_rbuf_stat.read_pos;

    while (used) {

        /* Determine how many bytes we can read */
        to_read = MIN(used, (u32)sizeof(buf) - 1);

        /* Read the first char and check if it's the printk prefix */
        val = printk_rbuf[rpos % sizeof(printk_rbuf)];

        if (val == '[') {

            /*
             * Yes, it looks like the printk prefix '[    0.000] '. So, check if
             * the char ']' is exactly where we expect it to be and skip the
             * whole prefix.
             */
            if (printk_rbuf[(rpos + 10) % sizeof(printk_rbuf)] == ']') {
                ASSERT(printk_rbuf[(rpos + 11) % sizeof(printk_rbuf)] == ' ');
                rpos += 12;
            }
        }

        /* OK, now we can read the actual message on that line */
        for (buf_pos = 0; buf_pos < to_read && val != '\n';) {
            val = printk_rbuf[rpos++ % sizeof(printk_rbuf)];
            buf[buf_pos++] = val;
        }

        /* Account all the chars that we put into our buffer */
        used -= buf_pos;
        buf[buf_pos] = 0;

        if (val != '\n' && buf_pos == sizeof(buf) - 1) {
            /*
             * The trace buffer line is full but we didn't hit a newline
             * delimiter: this means that we're dealing with a too long line
             * that must be truncated.
             */
            char trunc[] = TRACE_PRINTK_TRUNC_STR;
            memcpy(buf + sizeof(buf) - sizeof(trunc), trunc, sizeof(trunc));

            /*
             * Now skip the rest of the text line from the ring buffer, so that
             * we don't see it as a different trace event on the next iteration.
             */
            while (used > 0) {
                if (printk_rbuf[rpos++ % sizeof(printk_rbuf)] == '\n') {
                    used--;
                    break;
                }
                used--;
            }
        }
        trace_printk_raw(1, buf, buf_pos + 1);
    }
}

/*
 * The tty the kernel's messages go to, once the ttys exist: the current one,
 * or the calling process's one when KRN_PRINTK_ON_CURR_TTY is off.
 */
struct tty *printk_get_tty(void)
{
    if (KRN_PRINTK_ON_CURR_TTY || !get_curr_process_tty())
        return get_curr_tty();

    return get_curr_process_tty();
}

/*
 * Draws printk()'s text raw: no escape sequence is interpreted, the tty's
 * parser and colors are not touched, and a scrolled-back view does not move.
 */
static void
printk_direct_flush(const char *buf, size_t size, u8 color)
{
    if (!size)
        return;

    if (UNLIKELY(!get_curr_tty()))
        term_write_raw(buf, size, color);    /* no ttys yet */
    else if (UNLIKELY(in_kernel_shutdown()))
        tty_write_raw_on_all_ttys(buf, size, color);
    else
        tty_write_raw(printk_get_tty(), buf, size, color);
}

static void
__printk_flush_ringbuf(char *tmpbuf, u32 buf_size)
{
    struct ringbuf_stat cs, ns;
    u32 used, to_read = 0;

    ASSERT(!is_preemption_enabled());

    if (MOD_tracing_actual) {
        static bool printk_flush_ringbuf_done_once;
        if (UNLIKELY(!printk_flush_ringbuf_done_once)) {
            printk_flush_ringbuf_done_once = true;
            if (trace_printk_is_enabled() && !in_panic()) {
                init_trace_printk();
                printk_write_early_ringbuf_to_trace_printk();
            }
        }
    }

    while (true) {

        do {
            cs = printk_rbuf_stat;
            ns = printk_rbuf_stat;
            used = printk_calc_used(&cs);

            /* We can read at most 'buf_size' bytes at a time */
            to_read = UNSAFE_MIN(buf_size, used);

            /* And copy them to our minibuf */
            for (u32 i = 0; i < to_read; i++)
                tmpbuf[i] = printk_rbuf[(cs.read_pos+i) % sizeof(printk_rbuf)];

            /* Increase read_pos and decrease used */
            ns.read_pos = (ns.read_pos + to_read) % sizeof(printk_rbuf);

            if (!to_read)
                ns.first_printk = 0;

            /* Repeat that until we were able to do that atomically */

        } while (!atomic_cas_weak(&printk_rbuf_stat.raw,
                                      &cs.__raw,
                                      ns.__raw));

        /* Note: we checked that `first_printk` in `cs` was unset! */
        if (!to_read)
            break;

        printk_direct_flush(tmpbuf, to_read, PRINTK_RINGBUF_FLUSH_COLOR);
    }
}

/*
 * The drawing bit (`first_printk`) is set while code on this stack draws on a
 * terminal: a printk() call, or a unit of the term layer. A printk() called
 * while it is set, from an interrupt handler or from code called while
 * drawing, appends its text to the ring instead of drawing it, and whoever
 * set the bit draws the ring before clearing it.
 *
 * The bit is held only with the preemption disabled, so on one CPU nothing
 * but an interrupt handler or code called while drawing can find it set: a
 * printk() is never deferred behind another task's drawing.
 *
 * Sets the bit and tells whether it was already set. Unlike printk() itself,
 * it leaves the `newline` state alone: what a unit draws is not a message.
 */
bool printk_begin_drawing(void)
{
    struct ringbuf_stat cs, ns;

    ASSERT(!is_preemption_enabled());

    do {
        cs = printk_rbuf_stat;
        ns = printk_rbuf_stat;
        ns.first_printk = 1;
    } while (!atomic_cas_weak(&printk_rbuf_stat.raw,
                                  &cs.__raw,
                                  ns.__raw));

    return cs.first_printk;
}

/*
 * Draws what the nested printk() calls left in the ring, then clears the
 * drawing bit in the same atomic step that finds the ring empty.
 */
void printk_end_drawing(void)
{
    char minibuf[80];
    __printk_flush_ringbuf(minibuf, sizeof(minibuf));
}

bool printk_peek_ringbuf(u32 pos, char *c)
{
    const struct ringbuf_stat cs = printk_rbuf_stat;

    if (pos >= printk_calc_used(&cs))
        return false;

    *c = printk_rbuf[(cs.read_pos + pos) % sizeof(printk_rbuf)];
    return true;
}

void printk_flush_ringbuf(void)
{
    preempt_lock_acquire(&drawing_lock);
    {
        if (!printk_begin_drawing())
            printk_end_drawing();
    }
    preempt_lock_release(&drawing_lock);
}

static void printk_append_to_ringbuf(const char *buf, size_t size)
{
    static const char err_msg[] = "{_DROPPED_}\n";
    struct ringbuf_stat cs, ns;
    u32 used;

    if (!size)
        return;

    do {
        cs = printk_rbuf_stat;
        ns = printk_rbuf_stat;
        used = printk_calc_used(&cs);

        if (used + size >= sizeof(printk_rbuf)) {

            /*
             * Corner case: the ring buffer is full. Draw at once, even in the
             * middle of someone else's drawing: delivery wins.
             */

            if (term_is_initialized()) {
                printk_direct_flush(buf, size,
                                    PRINTK_NOSPACE_IN_RBUF_FLUSH_COLOR);
                return;
            }

            if (buf != err_msg && used < sizeof(printk_rbuf) - 1) {
                size = MIN(sizeof(printk_rbuf) - used - 1, sizeof(err_msg));
                printk_append_to_ringbuf(err_msg, size);
            }

            return;
        }

        ns.write_pos = (ns.write_pos + size) % sizeof(printk_rbuf);

        if (ns.write_pos == ns.read_pos)
            ns.full = 1;

    } while (!atomic_cas_weak(&printk_rbuf_stat.raw,
                                  &cs.__raw,
                                  ns.__raw));

    // Now we have some allocated space in the ringbuf

    for (u32 i = 0; i < size; i++)
        printk_rbuf[(cs.write_pos + i) % sizeof(printk_rbuf)] = buf[i];
}

/*
 * Sets atomically first_printk=1 and returns the old ringbuf_stat.
 */
static struct ringbuf_stat
try_set_first_printk_on_stack(bool newline)
{
    struct ringbuf_stat cs, ns;

    ASSERT(!is_preemption_enabled());

    do {
        cs = printk_rbuf_stat;
        ns = printk_rbuf_stat;
        ns.first_printk = 1;
        ns.newline = newline;
    } while (!atomic_cas_weak(&printk_rbuf_stat.raw,
                                  &cs.__raw,
                                  ns.__raw));

    return cs;
}

static void
restore_first_printk_value(void)
{
    struct ringbuf_stat cs, ns;

    ASSERT(!is_preemption_enabled());

    do {
        cs = printk_rbuf_stat;
        ns = printk_rbuf_stat;
        ns.first_printk = 0;
    } while (!atomic_cas_weak(&printk_rbuf_stat.raw,
                                  &cs.__raw,
                                  ns.__raw));
}

STATIC int
vsnprintk_with_truc_suffix(char *buf, u32 bufsz, const char *fmt, va_list args)
{
    static const char truncated_str[] = "[...]";

    int written = vsnprintk(buf, bufsz, fmt, args);

    if (written == (int)bufsz) {

        /*
         * Corner case: the buffer is completely full and the final \0 has been
         * included in 'written'.
         */

        memcpy(buf + bufsz - sizeof(truncated_str),
               truncated_str,
               sizeof(truncated_str));

        written--;
    }

    return written;
}

/*
 * Consumes the control sequence at the beginning of `*fmt`, if any, and tells
 * whether the message wants the "[ t.ttt] " prefix at the start of its line.
 */
static bool
printk_wants_prefix(const char **fmt, u32 flags)
{
    bool prefix = true;

    if ((*fmt)[0] == PRINTK_CTRL_CHAR) {

        char cmd = (*fmt)[1];
        *fmt += 4;

        if (NO_PREFIX[0]) {

            /* NO_PREFIX is not empty, so we're not in unit tests */

            if (cmd == NO_PREFIX[1])
                prefix = false;
        }
    }

    if (flags & PRINTK_FL_NO_PREFIX)
        prefix = false;

    return prefix;
}

static int
printk_make_prefix(char *prefixbuf, bool low_stack)
{
    const u64 systime = get_sys_time();

    return snprintk(
        prefixbuf, PRINTK_PREFIXBUF_SZ, "[%5u.%03u] %s",
        (u32)(systime / TS_SCALE),
        (u32)((systime % TS_SCALE) / (TS_SCALE / 1000)),
        low_stack ? "[LOWSS] " : ""
    );
}

static void
__tilck_vprintk(char *prefixbuf,
                char *buf,
                u32 bufsz,
                u32 flags,
                const char *fmt,
                va_list args)
{
    struct ringbuf_stat old;
    bool has_newline = false;
    int written, prefix_sz = 0;
    const bool panic = in_panic();
    const bool prefix = printk_wants_prefix(&fmt, flags) && !panic;

    written = vsnprintk_with_truc_suffix(buf, bufsz, fmt, args);

    for (int i = 0; i < written; i++) {
        if (buf[i] == '\n') {
            has_newline = true;
            break;
        }
    }

    /*
     * The drawing bit is held only with the preemption disabled, from before
     * it is set to after it is cleared: a task switched away while holding it
     * would leave it set for another task, whose printk() would then be
     * deferred and whose draw unit would find it set.
     */
    preempt_lock_acquire(&drawing_lock);
    old = try_set_first_printk_on_stack(has_newline);

    if (prefix && old.newline)
        prefix_sz = printk_make_prefix(prefixbuf, bufsz < PRINTK_BUF_SZ);

    if (!term_is_initialized()) {

        printk_append_to_ringbuf(prefixbuf, (size_t) prefix_sz);
        printk_append_to_ringbuf(buf, (size_t) written);

        if (!old.first_printk)
            restore_first_printk_value();

        preempt_lock_release(&drawing_lock);
        return;
    }

    if (panic) {

        u8 color = in_panic_debugger() ? DEFAULT_FG_COLOR : PRINTK_PANIC_COLOR;
        printk_direct_flush(buf, (size_t) written, color);

        if (!old.first_printk)
            restore_first_printk_value();

        preempt_lock_release(&drawing_lock);
        return;
    }

    trace_printk_raw(1, buf, (size_t) written);

    if (!old.first_printk) {

        /*
         * OK, we were the first. Now, flush our buffer directly and loop
         * flushing anything that, in the meanwhile, printk() calls from
         * IRQs generated.
         */

        printk_direct_flush(prefixbuf, (size_t) prefix_sz, PRINTK_COLOR);
        printk_direct_flush(buf, (size_t) written, PRINTK_COLOR);
        __printk_flush_ringbuf(buf, bufsz);

        /*
         * No need to call restore_first_printk_value():
         * printk_flush_ringbuf clears the `first_printk` bit for us.
         */

    } else {

        /*
         * Someone on this stack is drawing: a printk() or a draw unit of
         * the term layer, which we interrupted (from an IRQ handler) or
         * which called us. We can only append our data to the ringbuf:
         * whoever set the drawing bit will flush it, in
         * printk_end_drawing() or in the [case above].
         */

        printk_append_to_ringbuf(prefixbuf, (size_t) prefix_sz);
        printk_append_to_ringbuf(buf, (size_t) written);
    }

    preempt_lock_release(&drawing_lock);
}

static void
__regular_tilck_vprintk(u32 flags, const char *fmt, va_list args)
{
    char prefixbuf[PRINTK_PREFIXBUF_SZ];
    char buf[PRINTK_BUF_SZ];

    __tilck_vprintk(prefixbuf, buf, sizeof(buf), flags, fmt, args);
}

static void
__low_ssp_tilck_vprintk(u32 flags, const char *fmt, va_list args)
{
    char prefixbuf[PRINTK_PREFIXBUF_SZ];
    char buf[64];

    __tilck_vprintk(prefixbuf, buf, sizeof(buf), flags, fmt, args);
}

void
tilck_vprintk(u32 flags, const char *fmt, va_list args)
{
    static char p_prefixbuf[PRINTK_PREFIXBUF_SZ];
    static char p_buf[PRINTK_BUF_SZ];

    if (in_panic())
        __tilck_vprintk(p_prefixbuf, p_buf, sizeof(p_buf), flags, fmt, args);
    else if (get_rem_stack() < PRINTK_SAFE_STACK_SPACE)
        panic("No stack space for vprintk(\"%s\")", fmt);
    else if (get_rem_stack() < PRINTK_SAFE_STACK_SPACE + 512)
        __low_ssp_tilck_vprintk(flags, fmt, args);
    else
        __regular_tilck_vprintk(flags, fmt, args);
}

void printk(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vprintk(fmt, args);
    va_end(args);
}

/*
 * A kernel message written through the tty, as a program writes: the tty
 * interprets its escape sequences, which change the tty's state as a
 * program's would. Only for tasks that can sleep, once the ttys exist:
 * tty_write_kmsg() asserts that.
 *
 * During the shutdown it writes on one tty, unlike printk(): it is a tty
 * writer like a program, not the last-resort channel.
 */
void tty_printk(const char *fmt, ...)
{
    char buf[PRINTK_PREFIXBUF_SZ + PRINTK_BUF_SZ];
    int prefix_sz = 0, written;
    va_list args;

    if (printk_wants_prefix(&fmt, PRINTK_FL_DEFAULT))
        prefix_sz = printk_make_prefix(buf, false);

    va_start(args, fmt);
    written =
        vsnprintk_with_truc_suffix(buf + prefix_sz, PRINTK_BUF_SZ, fmt, args);
    va_end(args);

    trace_printk_raw(1, buf + prefix_sz, (size_t) written);

    tty_write_kmsg(printk_get_tty(),
                   buf,
                   (size_t)(prefix_sz + written),
                   PRINTK_COLOR);
}
