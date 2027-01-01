/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_debug.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/utils.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/irq.h>
#include <tilck/kernel/irq_lock.h>
#include <tilck/kernel/term.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/worker_thread.h>
#include <tilck/kernel/timer.h>

#include <tilck/mods/irqchip.h>

extern struct irq_data irq_datas[MAX_IRQ_NUM];
extern ulong irq_bitmap[MAX_IRQ_NUM / (sizeof(ulong) * 8)];

struct list irq_handlers_lists[MAX_IRQ_NUM];

/*
 * Guards irq_handlers_lists: who handles each interrupt. The tasks add and
 * remove the handlers, and a handler can remove itself, as
 * measure_bogomips_irq_handler() does. The last one that goes away masks the
 * interrupt, with the lock held. To call the handlers, generic_irq_handler()
 * goes through a list without the lock: see there.
 */
static struct irq_lock irq_handlers_lock = STATIC_IRQ_LOCK(LRANK_IRQ_HANDLERS);

void irq_set_mask(int irq)
{
    u32 hwirq;
    struct irq_domain *domain;

    ASSERT(IN_RANGE_INC(irq, 0, MAX_IRQ_NUM - 1));

    irq_lock_acquire(&irq_datas_lock);
    {
        if (irq_datas[irq].present) {
            domain = irq_datas[irq].domain;
            hwirq = irq_datas[irq].hwirq;
            domain->ops->hwirq_set_mask(hwirq, domain->priv);
        }
    }
    irq_lock_release(&irq_datas_lock);
}

void irq_clear_mask(int irq)
{
    u32 hwirq;
    struct irq_domain *domain;

    ASSERT(IN_RANGE_INC(irq, 0, MAX_IRQ_NUM - 1));

    irq_lock_acquire(&irq_datas_lock);
    {
        if (irq_datas[irq].present) {
            domain = irq_datas[irq].domain;
            hwirq = irq_datas[irq].hwirq;
            domain->ops->hwirq_clear_mask(hwirq, domain->priv);
        }
    }
    irq_lock_release(&irq_datas_lock);
}

bool irq_is_masked(int irq)
{
    u32 hwirq;
    struct irq_domain *domain;
    bool ret = false;

    ASSERT(IN_RANGE_INC(irq, 0, MAX_IRQ_NUM - 1));

    irq_lock_acquire(&irq_datas_lock);
    {
        if (irq_datas[irq].present) {
            domain = irq_datas[irq].domain;
            hwirq = irq_datas[irq].hwirq;
            ret = domain->ops->hwirq_is_masked(hwirq, domain->priv);
        }
    }
    irq_lock_release(&irq_datas_lock);
    return ret;
}

/* This installs a custom IRQ handler for the given IRQ */
void irq_install_handler(u8 irq, struct irq_handler_node *n)
{
    ASSERT(!in_irq()); /* see the rule in irq.h */
    irq_lock_acquire(&irq_handlers_lock);
    {
        list_add_tail(&irq_handlers_lists[irq], &n->node);
    }
    irq_lock_release(&irq_handlers_lock);
    irq_clear_mask(irq);
}

/* This clears the handler for a given IRQ */
void irq_uninstall_handler(u8 irq, struct irq_handler_node *n)
{
    irq_lock_acquire(&irq_handlers_lock);
    {
        list_remove(&n->node);

        if (list_is_empty(&irq_handlers_lists[irq]))
            irq_set_mask(irq);
    }
    irq_lock_release(&irq_handlers_lock);
}

int get_irq_num(regs_t *context)
{
    return int_to_irq(context->int_num);
}

int get_int_num(regs_t *context)
{
    return context->int_num;
}

void init_irq_handling(void)
{
    ASSERT(!are_interrupts_enabled());

    /* Make all irq numbers available */
    bzero(irq_bitmap, sizeof(irq_bitmap));

    /*
     * The serial port and timer interrupt numbers in Tilck are fixed numbers,
     * we reserve 0 ~ 15 IRQ numbers.
     *
     * TODO: reconsider the IRQ numbers in Tilck so that they are not fixed.
     */
    irq_bitmap[0] |= 0xffffUL;

    for (int i = 0; i < MAX_IRQ_NUM; i++) {

        list_init(&irq_handlers_lists[i]);
        irq_datas[i].hwirq = 0;
        irq_datas[i].unhandled_count = 0;
        irq_datas[i].domain = 0;
        irq_datas[i].present = false;
    }

    init_fdt_irqchip();
}

