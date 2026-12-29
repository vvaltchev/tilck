/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>

#include <tilck/kernel/modules.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/irq.h>
#include <tilck/kernel/worker_thread.h>
#include <tilck/kernel/cmdline.h>
#include <tilck/kernel/tty.h>
#include <tilck/kernel/sched.h>

#include <tilck/mods/serial.h>

/* NOTE: hw-specific stuff in generic code. TODO: fix that. */

struct serial_device {

    const char *name;
    u16 ioport;
    struct tty *tty;
    struct worker_thread *wth;
};

struct serial_device legacy_serial_ports[] =
{
    {
        .name = "COM1",
        .ioport = COM1,
    },
    {
        .name = "COM2",
        .ioport = COM2,
    },
    {
        .name = "COM3",
        .ioport = COM3,
    },
    {
        .name = "COM4",
        .ioport = COM4,
    },
};

/*
 * The interrupt of a port is off from when it comes until here, where a job has
 * read all the bytes. When it's on again, the bytes that have come after the
 * last look raise it.
 *
 * If the tty does not want a byte, that one and the next ones stay in the port,
 * and the interrupt stays off, until the tty calls serial_resume(). This does
 * not wait: it's one thread for all the ports.
 */
static void ser_bh_handler(void *ctx)
{
    struct serial_device *const dev = ctx;
    const u16 p = dev->ioport;
    char c;

    while (serial_read_ready(p)) {

        if (!tty_wants_input(dev->tty))
            return;

        c = serial_read(p);
        tty_send_keyevent(dev->tty, make_key_event(0, c, true));
    }

    serial_set_irq(p, true);
}

/* With its interrupt on, the bytes that are still in the port raise it */
static void serial_resume(void *ctx)
{
    struct serial_device *const dev = ctx;
    serial_set_irq(dev->ioport, true);
}

static void serial_handle_irq(struct serial_device *dev)
{
    serial_set_irq(dev->ioport, false);

    if (UNLIKELY(!dev->tty))
        return; /* nobody is there for its bytes: the interrupt stays off */

    if (UNLIKELY(in_panic())) {

        /* Special panic-only trick: see the comment in
         * keyboard_irq_handler() */
        ulong val;
        disable_interrupts(&val);
        {
            ser_bh_handler(dev);
        }
        enable_interrupts(&val);
        return;
    }

    /* It cannot fail: the queue has room for the jobs of all the ports */
    VERIFY(wth_enqueue_on(dev->wth, &ser_bh_handler, dev));
}

/*
 * Two ports have the same IRQ, and `ctx` is an array with both of them. On a
 * PC, the interrupt controller sees when the line of the IRQ goes up. While one
 * port keeps it up, an interrupt of the other one changes nothing there, and
 * nobody will tell us about it later. So, this looks at both ports until none
 * of them has an interrupt pending: then, the line is down.
 */
static enum irq_action serial_con_irq_handler(void *ctx)
{
    struct serial_device *const *const ports = ctx;
    enum irq_action ret = IRQ_NOT_HANDLED;
    bool found;

    do {

        found = false;

        for (int i = 0; i < 2; i++) {

            if (serial_irq_pending(ports[i]->ioport)) {
                serial_handle_irq(ports[i]);
                found = true;
                ret = IRQ_HANDLED;
            }
        }

    } while (found);

    return ret;
}

void early_init_serial_ports(void)
{
    init_serial_port(COM1);
    init_serial_port(COM2);
    init_serial_port(COM3);
    init_serial_port(COM4);
}

static struct serial_device *com1_com3[2] =
{
    &legacy_serial_ports[0],
    &legacy_serial_ports[2],
};

static struct serial_device *com2_com4[2] =
{
    &legacy_serial_ports[1],
    &legacy_serial_ports[3],
};

DEFINE_IRQ_HANDLER_NODE(com1_com3_irq, serial_con_irq_handler, com1_com3);
DEFINE_IRQ_HANDLER_NODE(com2_com4_irq, serial_con_irq_handler, com2_com4);

static void init_serial_comm(void)
{
    struct worker_thread *wth;

    disable_preemption();
    {
        wth = wth_create_thread("serial", 1, WTH_SERIAL_QUEUE_SIZE);

        if (!wth)
            panic("Serial: Unable to create a worker thread for IRQs");
    }
    enable_preemption();

    for (int i = 0; i < ARRAY_SIZE(legacy_serial_ports); i++) {

        struct serial_device *dev = &legacy_serial_ports[i];

        dev->tty = get_serial_tty((int)i);
        dev->wth = wth;

        if (dev->tty) /* there might have been no memory for it */
            tty_set_input_source(dev->tty, &serial_resume, dev);
    }

    irq_install_handler(X86_PC_COM1_COM3_IRQ, &com1_com3_irq);
    irq_install_handler(X86_PC_COM2_COM4_IRQ, &com2_com4_irq);
}

static struct module serial_module = {

    .name = "serial",
    .priority = MOD_serial_prio,
    .init = &init_serial_comm,
};

REGISTER_MODULE(&serial_module);
