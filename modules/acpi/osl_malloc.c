/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/utils.h>

#include <tilck/kernel/list.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/interrupts.h>
#include <tilck/kernel/irq_lock.h>
#include <tilck/kernel/errno.h>

#include <3rd_party/acpi/acpi.h>
#include <3rd_party/acpi/accommon.h>

ACPI_MODULE_NAME("osl_malloc")

#define ACPI_HEAP_SIZE                 (128 * KB)
#define ACPI_HEAP_MBS                          32
#define ACPI_HEAP_MAX_OBJ_SIZE                128

/* ACPICA's own heap, for its small objects, and where it is */
static struct kmalloc_heap *acpi_heap;
static ulong acpi_heap_va;
static ulong acpi_heap_last_obj_addr;

/*
 * Guards `acpi_heap`. ACPICA allocates and frees its objects also in its
 * interrupt handler, which can interrupt a task that is doing the same. What
 * does not come from this heap comes from kmalloc(), which has its own lock and
 * cannot be called with this one held.
 */
static struct irq_lock acpi_heap_lock = STATIC_IRQ_LOCK(LRANK_ACPI_HEAP);

static void *
acpi_osl_do_alloc(size_t sz)
{
    void *vaddr = NULL;

    if (sz <= ACPI_HEAP_MAX_OBJ_SIZE) {

        irq_lock_acquire(&acpi_heap_lock);
        {
            vaddr = per_heap_kmalloc(acpi_heap, &sz, 0);
        }
        irq_lock_release(&acpi_heap_lock);
    }

    if (!vaddr)
        vaddr = kmalloc(sz);

    return vaddr;
}

static void
acpi_osl_do_free(void *ptr)
{
    ulong va = (ulong)ptr;
    size_t sz = 0;

    if (!IN_RANGE_INC(va, acpi_heap_va, acpi_heap_last_obj_addr)) {
        kfree(ptr);
        return;
    }

    irq_lock_acquire(&acpi_heap_lock);
    {
        per_heap_kfree(acpi_heap, ptr, &sz, 0);
    }
    irq_lock_release(&acpi_heap_lock);
}

void *
AcpiOsAllocate(ACPI_SIZE Size)
{
    void *vaddr;
    const size_t sz = (size_t)Size;

    ACPI_FUNCTION_TRACE(__FUNC__);

    if (Size >= 512 * MB) {

        /*
         * Don't allow that, ever. Note some kind of check is mandatory, even if
         * the machine has more than 512 MB of contiguous free memory, just
         * because ACPI_SIZE is 64-bit wide, while kmalloc()'s size parameter
         * is a pointer-size integer. In general, ACPICA shouldn't even consider
         * allocating so large chunks of memory, no matter what. ACPI_SIZE is
         * 64-bit wide just because it's used for other purposes as well (memory
         * regions, even on 32-bit systems, can indeed be larger than
         * 2^32 bytes).
         */
        return_PTR(NULL);
    }

    // if (in_irq()) {
    //    printk("ACPI: AcpiOsAllocate(%zu) called in IRQ context\n", sz);
    // }

    vaddr = acpi_osl_do_alloc(sz);
    return_PTR(vaddr);
}

void
AcpiOsFree(void *Memory)
{
    ACPI_FUNCTION_TRACE(__FUNC__);
    acpi_osl_do_free(Memory);
    return_VOID;
}

ACPI_STATUS
osl_init_malloc(void)
{
    acpi_heap_va = (ulong)kmalloc(ACPI_HEAP_SIZE);

    if (!acpi_heap_va)
        return AE_NO_MEMORY;

    acpi_heap = kmalloc_create_regular_heap(acpi_heap_va,
                                            ACPI_HEAP_SIZE,
                                            ACPI_HEAP_MBS);

    if (!acpi_heap) {
        kfree2((void *)acpi_heap_va, ACPI_HEAP_SIZE);
        acpi_heap_va = 0;
        return AE_NO_MEMORY;
    }

    acpi_heap_last_obj_addr = acpi_heap_va + ACPI_HEAP_SIZE - ACPI_HEAP_MBS;
    return AE_OK;
}
