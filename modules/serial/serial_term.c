/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>

#include <tilck/kernel/term.h>
#include <tilck/kernel/term_aux.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/sync.h>

#include <tilck/mods/serial.h>

/*
 * The longest unit of a write. A write is drawn with the preemption disabled
 * one unit at a time, and at 115200 baud a character takes about 87 us: 64
 * of them take about 5.6 ms.
 */
#define STERM_UNIT_MAX                                   64

STATIC_ASSERT(STERM_UNIT_MAX <= TERM_UNIT_MAX_LEN);

/* The bytes to send for the erase of a character's echo, at most */
#define STERM_ERASE_MAX            (3 * TERM_ECHO_MAX_CELLS)

struct sterm {

    bool initialized;
    u16 serial_port_fwd;
    struct kmutex write_lock;  /* held by a write for all its units */
};

static struct sterm first_instance;

static enum term_type sterm_get_type(void)
{
    return term_type_serial;
}

static bool
sterm_is_initialized(term *_t)
{
    struct sterm *const t = _t;
    return t->initialized;
}

static void
sterm_get_params(term *_t, struct term_params *out)
{
    *out = (struct term_params) {
        .rows = 25,
        .cols = 80,
        .type = term_type_serial,
        .vi = NULL,
    };
}

static void
sterm_draw(term *_t, const char *buf, size_t len, u8 *color, bool last)
{
    struct sterm *const t = _t;

    for (u32 i = 0; i < len; i++) {

        if (buf[i] == '\n')
            serial_write(t->serial_port_fwd, '\r');

        serial_write(t->serial_port_fwd, buf[i]);
    }
}

static size_t
sterm_write(term *_t, struct io_cursor *c, u8 color)
{
    struct sterm *const t = _t;

    return term_write_in_units(t,
                               &t->write_lock,
                               STERM_UNIT_MAX,
                               &sterm_draw,
                               c,
                               color);
}

/*
 * There is nothing like an erase on a serial line: go back, write a space over
 * the character, and go back again. A tab counts as one cell.
 */
static void
sterm_draw_erased_echo(term *_t, const u8 *echoed, size_t count, bool last)
{
    struct sterm *const t = _t;

    for (size_t i = 0; i < count; i++) {

        const u32 cells = echoed[i] == TERM_ECHO_TAB ? 1 : echoed[i];

        for (u32 j = 0; j < cells; j++) {
            serial_write(t->serial_port_fwd, '\b');
            serial_write(t->serial_port_fwd, ' ');
            serial_write(t->serial_port_fwd, '\b');
        }
    }
}

static void
sterm_erase_echo(term *_t, const u8 *echoed, size_t count)
{
    struct sterm *const t = _t;

    term_erase_echo_in_units(t,
                             &t->write_lock,
                             STERM_UNIT_MAX / STERM_ERASE_MAX,
                             &sterm_draw_erased_echo,
                             echoed,
                             count);
}

/*
 * printk()'s entry: no unit of its own, as printk() holds the drawing bit
 * with the preemption disabled. Under panic, the caller holds nothing.
 * The serial term has no filter: its text is always raw.
 */
static void
sterm_write_raw(term *t, const char *buf, size_t len, u8 color)
{
    ASSERT(in_panic() || !is_preemption_enabled());
    sterm_draw(t, buf, len, &color, true);
}

static term *sterm_get_first_inst(void)
{
    return &first_instance;
}

static term *
alloc_sterm_struct(void)
{
    return kzalloc_obj(struct sterm);
}

static void
free_sterm_struct(term *_t)
{
    struct sterm *const t = _t;
    ASSERT(t != &first_instance);
    kfree_obj(t, struct sterm);
}

static void
dispose_sterm(term *_t)
{
    struct sterm *const t = _t;
    kmutex_destroy(&t->write_lock);
}

static int
sterm_init(term *_t, u16 serial_port_fwd)
{
    struct sterm *const t = _t;

    t->serial_port_fwd = serial_port_fwd;

    kmutex_init(&t->write_lock, 0);

    t->initialized = true;
    return 0;
}

static void sterm_ignored(void)
{
    /* do nothing */
}

static const struct term_interface intf = {

    .get_type = sterm_get_type,
    .is_initialized = sterm_is_initialized,
    .get_params = sterm_get_params,

    .write = sterm_write,
    .write_raw = sterm_write_raw,
    .erase_echo = sterm_erase_echo,
    .scroll_up = (void*)sterm_ignored,
    .scroll_down = (void*)sterm_ignored,
    .pause_output = (void*)sterm_ignored,
    .restart_output = (void*)sterm_ignored,
    .set_filter = (void*)sterm_ignored,

    .get_first_term = sterm_get_first_inst,
    .video_term_init = NULL,
    .serial_term_init = sterm_init,
    .alloc = alloc_sterm_struct,
    .free = free_sterm_struct,
    .dispose = dispose_sterm,
};

__attribute__((constructor))
static void register_term(void)
{
    register_term_intf(&intf);
}
