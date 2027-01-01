/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_debug.h>

#if KERNEL_SELFTESTS

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/string_util.h>

#include <tilck/kernel/hal.h>
#include <tilck/kernel/irq.h>
#include <tilck/kernel/irq_lock.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/kmalloc_debug.h>
#include <tilck/kernel/self_tests.h>
#include <tilck/mods/acpi.h>

#include <3rd_party/acpi/acpi.h>
#include <3rd_party/acpi/accommon.h>

#define SE_SMALL_SIZE               64  /* in a task, from ACPICA's heap */
#define SE_BIG_SIZE                500  /* in a task, from kmalloc() */
#define SE_HEAP_SIZE        (128 * KB)  /* ACPI_HEAP_SIZE in osl_malloc.c */
#define SE_HEAP_MBS                 32  /* ACPI_HEAP_MBS in osl_malloc.c */

/* No device has this interrupt: it comes just when the test raises it */
#define SE_IRQ  X86_PC_MATH_COPROC_IRQ

struct se_block {
    struct se_block *next;
};

static struct irq_lock se_irq_lock = STATIC_IRQ_LOCK(LRANK_ACPI_IRQ);
static struct se_block *se_fill_blocks;
static void *se_task_blocks[3];

/* What se_no_kmalloc_steps() has seen: the task checks it after */
static struct {

    int allocs;                 /* how many of the two sizes it got */
    int allocs_when_full;       /* the same, with the heap full */
    size_t free_mem;            /* how much was free in the heap */
    size_t free_mem_again;      /* the same, after having freed all of it */

} se_seen;

/* Allocate and free a block of each size. Returns how many it got */
static int
se_alloc_both_sizes(void)
{
    void *const small = AcpiOsAllocate(SE_SMALL_SIZE);
    void *const big = AcpiOsAllocate(SE_BIG_SIZE);

    AcpiOsFree(small);
    AcpiOsFree(big);
    return !!small + !!big;
}

/* Allocate until not even the smallest block fits. Returns the total size */
static size_t
se_fill_heap(void)
{
    struct se_block *b;
    size_t tot = 0;

    for (size_t sz = SE_HEAP_SIZE / 2; sz >= SE_HEAP_MBS; sz /= 2) {

        while (tot < SE_HEAP_SIZE && (b = AcpiOsAllocate(sz))) {
            b->next = se_fill_blocks;
            se_fill_blocks = b;
            tot += sz;
        }
    }

    return tot;
}

static void
se_free_fill_blocks(void)
{
    struct se_block *b;

    while ((b = se_fill_blocks)) {
        se_fill_blocks = b->next;
        AcpiOsFree(b);
    }
}

/* It runs where kmalloc() cannot be used, and leaves ACPICA's heap full */
static void
se_no_kmalloc_steps(void)
{
    for (int i = 0; i < ARRAY_SIZE(se_task_blocks); i++)
        AcpiOsFree(se_task_blocks[i]);

    se_seen.allocs = se_alloc_both_sizes();
    se_seen.free_mem = se_fill_heap();
    se_free_fill_blocks();
    se_seen.free_mem_again = se_fill_heap();
    se_seen.allocs_when_full = se_alloc_both_sizes();
}

static enum irq_action
se_irq_handler(void *unused)
{
    ASSERT(in_irq());
    se_no_kmalloc_steps();
    return IRQ_HANDLED;
}

DEFINE_IRQ_HANDLER_NODE(se_irq_node, &se_irq_handler, NULL);

/*
 * The instruction raises the interrupt at once, and the handler runs as for a
 * device. The callback of a ktimer would not do, as it runs with timers_lock
 * held: in the order of the locks, that one comes after the lock of the heap.
 */
static void
se_in_an_interrupt_handler(void)
{
    irq_install_handler(SE_IRQ, &se_irq_node);
    asmVolatile("int %0" : : "i" (32 + SE_IRQ));
    irq_uninstall_handler(SE_IRQ, &se_irq_node);
}

static void
se_with_an_irq_lock_held(void)
{
    irq_lock_acquire(&se_irq_lock);
    {
        se_no_kmalloc_steps();
    }
    irq_lock_release(&se_irq_lock);
}

/*
 * Runs the steps in one of the two contexts. They free also `count` blocks that
 * come from kmalloc(), allocated here: a worker thread has to give them back.
 */
static void
se_acpi_malloc(void (*run_steps)(void), int count)
{
    const size_t used_mem = debug_kmalloc_get_used_mem();

    bzero(&se_seen, sizeof(se_seen));
    bzero(se_task_blocks, sizeof(se_task_blocks));

    for (int i = 0; i < count; i++) {
        se_task_blocks[i] = AcpiOsAllocate(SE_BIG_SIZE);
        VERIFY(se_task_blocks[i] != NULL);
    }

    VERIFY(debug_kmalloc_get_used_mem() >= used_mem + count * SE_BIG_SIZE);
    run_steps();

    printk("free in the heap of ACPICA: %zu bytes\n", se_seen.free_mem);
    VERIFY(se_seen.allocs == 2);
    VERIFY(se_seen.free_mem > 0);
    VERIFY(se_seen.free_mem_again == se_seen.free_mem);
    VERIFY(se_seen.allocs_when_full == 0);

    /* The heap is still full, but in a task there is kmalloc() too */
    VERIFY(se_alloc_both_sizes() == 2);
    se_free_fill_blocks();

    AcpiOsWaitEventsComplete();
    VERIFY(debug_kmalloc_get_used_mem() == used_mem);
}

/*
 * ACPICA can allocate and free memory where kmalloc() and kfree() cannot be
 * used: in an interrupt handler, and in a task that holds an irq_lock. There,
 * all comes from a heap of its own: see osl_malloc.c.
 */
void selftest_acpi_malloc(void)
{
    if (get_acpi_init_status() < ais_fully_initialized) {
        printk("ACPI is not initialized: skipping the test\n");
        se_regular_end();
        return;
    }

    se_acpi_malloc(&se_in_an_interrupt_handler, 1);
    se_acpi_malloc(&se_in_an_interrupt_handler, 3);
    se_acpi_malloc(&se_with_an_irq_lock_held, 1);
    se_acpi_malloc(&se_with_an_irq_lock_held, 3);
    se_regular_end();
}

REGISTER_SELF_TEST(acpi_malloc, se_short, &selftest_acpi_malloc)

#endif // #if KERNEL_SELFTESTS
