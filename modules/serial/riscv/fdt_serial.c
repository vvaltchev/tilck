/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/boot.h>
#include <tilck/common/string_util.h>
#include <tilck/common/printk.h>
#include <tilck/common/utils.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/modules.h>
#include <tilck/kernel/errno.h>
#include <tilck/mods/serial.h>
#include <tilck/mods/irqchip.h>
#include <3rd_party/fdt_helper.h>
#include <libfdt.h>
#include "fdt_serial.h"

#define X86_PC_COM1 0x3f8
#define X86_PC_COM2 0x2f8
#define X86_PC_COM3 0x3e8
#define X86_PC_COM4 0x2e8

#define X86_PC_COM2_COM4_IRQ       3
#define X86_PC_COM1_COM3_IRQ       4

int console_irq;
static struct list drv_list = STATIC_LIST_INIT(drv_list);
static struct list serials = STATIC_LIST_INIT(serials);
static struct fdt_serial_dev *x86port2uart[4];
static int serials_count;
static bool init_done = false;

/*
 * It guards the ports: `serials`, `x86port2uart`, `serials_count` and, for the
 * first one, `console_irq`. Who registers a port changes all of them in one
 * step, as two drivers can do that at the same time. Who uses a port, also in
 * an interrupt handler, needs no lock because it reads just one pointer of the
 * table: a port is ready before it goes there, and then it stays forever.
 */
static struct preempt_lock serials_lock = STATIC_PREEMPT_LOCK(LRANK_LEAF);

static struct fdt_serial_dev *get_fdt_serial_by_port(u16 port)
{
    struct fdt_serial_dev *uart_find = NULL;

    switch (port) {

        case X86_PC_COM1:
            uart_find = x86port2uart[0];
            break;

        case X86_PC_COM2:
            uart_find = x86port2uart[1];
            break;

        case X86_PC_COM3:
            uart_find = x86port2uart[2];
            break;

        case X86_PC_COM4:
            uart_find = x86port2uart[3];
            break;

        default:
            return x86port2uart[0];
    }

    return uart_find;
}

void init_serial_port(u16 port)
{
    /* do nothing */
}

/*
 * Here, the UART cannot tell that: its interrupt has been turned off by now, in
 * fdt_serial_generic_irq_handler(). So, it has one if there are bytes to read,
 * and if nobody had turned its interrupt off before that.
 */
bool serial_irq_pending(u16 port)
{
    struct fdt_serial_dev *const uart = get_fdt_serial_by_port(port);
    return uart && !uart->irq_off && serial_read_ready(port);
}

void serial_set_irq(u16 port, bool enabled)
{
    struct fdt_serial_dev *const uart = get_fdt_serial_by_port(port);

    if (uart) {
        uart->irq_off = !enabled;
        uart->ops->set_i(uart->priv, enabled);
    }
}

bool serial_read_ready(u16 port)
{
    struct fdt_serial_dev *uart;

    uart = get_fdt_serial_by_port(port);
    return uart ? uart->ops->rx_rdy(uart->priv) : false;
}

void serial_wait_for_read(u16 port)
{
    /* do nothing */
}

bool serial_write_ready(u16 port)
{
    /* do nothing */
    return 0;
}

void serial_wait_for_write(u16 port)
{
    /* do nothing */
}

char serial_read(u16 port)
{
    struct fdt_serial_dev *uart;

    uart = get_fdt_serial_by_port(port);
    return uart ? uart->ops->rx_c(uart->priv) : 0;
}

void serial_write(u16 port, char c)
{
    struct fdt_serial_dev *uart;

    if (!init_done) {
        sbi_console_putchar(c);
        return;
    }

    uart = get_fdt_serial_by_port(port);
    if (uart)
        uart->ops->tx_c(uart->priv, c);
}

enum irq_action fdt_serial_generic_irq_handler(void *ctx)
{
    struct fdt_serial_dev *serial = ctx;
    enum irq_action hret = IRQ_NOT_HANDLED;

    serial->ops->clr_i(serial->priv);
    hret = generic_irq_handler(serial->x86_irq);
    return hret;
}

int fdt_serial_register(void *priv,
                        struct fdt_serial_ops *ops,
                        int irq, irq_handler_t handler)
{
    struct fdt_serial_dev *serial;
    int rc = 0;

    serial = kzmalloc(sizeof(*serial));
    if (!serial)
        return -ENOMEM;

    serial->priv = priv;
    serial->ops = ops;
    serial->irq_node.handler = handler;
    serial->irq_node.context = serial;
    list_node_init(&serial->irq_node.node);
    list_node_init(&serial->node);

    preempt_lock_acquire(&serials_lock);
    {
        if (serials_count == 0) {
            serial->x86_port = X86_PC_COM1;
            serial->x86_irq = X86_PC_COM1_COM3_IRQ;
            console_irq = irq;
        } else if (serials_count == 1) {
            serial->x86_port = X86_PC_COM2;
            serial->x86_irq = X86_PC_COM2_COM4_IRQ;
        } else if (serials_count == 2) {
            serial->x86_port = X86_PC_COM3;
            serial->x86_irq = X86_PC_COM1_COM3_IRQ;
        } else if (serials_count == 3) {
            serial->x86_port = X86_PC_COM4;
            serial->x86_irq = X86_PC_COM2_COM4_IRQ;
        } else {
            rc = -ENODEV;
        }

        if (!rc) {
            x86port2uart[serials_count++] = serial;
            list_add_tail(&serials, &serial->node);
        }
    }
    preempt_lock_release(&serials_lock);

    if (rc) {
        kfree2(serial, sizeof(*serial));
        return rc;
    }

    /* From here on its interrupts can come: all that they need is ready */
    irq_install_handler(irq, &serial->irq_node);
    init_done = true;
    return 0;
}

void fdt_serial_drv_register(struct fdt_serial *drv)
{
    list_add_tail(&drv_list, &drv->node);
}

static void init_fdt_serial(void)
{
    int node;
    bool enabled;
    const struct fdt_match *matched;
    struct fdt_serial *drv;

    void *fdt = fdt_get_address();

    for (node = fdt_next_node(fdt, -1, NULL);
         node >= 0;
         node = fdt_next_node(fdt, node, NULL)) {

        list_for_each_ro(drv, &drv_list, node) {
            enabled = fdt_node_is_enabled(fdt, node);
            matched = fdt_match_node(fdt, node, drv->id_table);

            if (enabled && matched) {
                drv->init(fdt, node, matched);
                break;
            }
        }
    }
}

static struct module fdt_serial_module = {

    .name = "fdt_serial",
    .priority = MOD_serial_prio + 1,
    .init = &init_fdt_serial,
};

REGISTER_MODULE(&fdt_serial_module);

