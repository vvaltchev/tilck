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

#include "osl.h"
#include <3rd_party/acpi/acpi.h>
#include <3rd_party/acpi/accommon.h>

ACPI_MODULE_NAME("osl_malloc")

#define ACPI_HEAP_SIZE                 (128 * KB)
#define ACPI_HEAP_MBS                          32
#define ACPI_HEAP_MAX_OBJ_SIZE                128

/*
 * Where the memory of ACPICA comes from
 *
 * ACPICA does not say in which context it calls us. Most of the times, it's in
 * a task. But, it also frees memory with one of its spinlocks held, and the
 * handlers that we install run in its interrupt handler. There, kmalloc() and
 * kfree() cannot be used: see can_use_kmalloc(). So, ACPICA has a heap of its
 * own, guarded by an irq_lock, that works there too:
 *
 *    - In a task, the small objects come from there and the others, or the ones
 *      that find it full, come from kmalloc().
 *
 *    - Elsewhere, all comes from there. When it's full, the allocation fails,
 *      and ACPICA has to handle that as any other lack of memory.
 *
 * To free an object, its address says where it came from. One that came from
 * kmalloc() and is freed where kfree() cannot be used waits in a list for a
 * worker thread.
 */
static struct kmalloc_heap *acpi_heap;
static ulong acpi_heap_va;
static ulong acpi_heap_last_obj_addr;

/* In the first bytes of a block of kmalloc() that waits for its kfree() */
struct acpi_deferred_free {
    struct acpi_deferred_free *next;
};

static struct acpi_deferred_free *acpi_deferred_frees;

/* Guards `acpi_heap` and `acpi_deferred_frees` */
static struct irq_lock acpi_heap_lock = STATIC_IRQ_LOCK(LRANK_ACPI_HEAP);

/*
 * The spinlocks of ACPICA are irq_locks: who holds one cannot acquire the lock
 * of the allocator. To have the interrupts disabled with no lock held, as while
 * the system boots, is not a problem instead.
 */
static bool
can_use_kmalloc(void)
{
    return !in_irq() && !is_any_irq_lock_held();
}

static void
acpi_osl_run_deferred_frees(void *unused)
{
    struct acpi_deferred_free *pos, *next;

    irq_lock_acquire(&acpi_heap_lock);
    {
        pos = acpi_deferred_frees;
        acpi_deferred_frees = NULL;
    }
    irq_lock_release(&acpi_heap_lock);

    for (; pos; pos = next) {
        next = pos->next;
        kfree(pos);
    }
}

/*
 * The job takes the whole list, so just the first block of a list needs one.
 * Therefore, no more than one of these jobs is in the queue at any time.
 */
static void
acpi_osl_defer_free(void *ptr)
{
    struct acpi_deferred_free *const node = ptr;
    bool was_empty;

    irq_lock_acquire(&acpi_heap_lock);
    {
        was_empty = !acpi_deferred_frees;
        node->next = acpi_deferred_frees;
        acpi_deferred_frees = node;
    }
    irq_lock_release(&acpi_heap_lock);

    if (was_empty)
        osl_run_in_worker(&acpi_osl_run_deferred_frees, NULL);
}

static void *
acpi_osl_do_alloc(size_t sz)
{
    const bool kmalloc_ok = can_use_kmalloc();
    void *vaddr = NULL;

    if (sz <= ACPI_HEAP_MAX_OBJ_SIZE || !kmalloc_ok) {

        irq_lock_acquire(&acpi_heap_lock);
        {
            vaddr = per_heap_kmalloc(acpi_heap, &sz, 0);
        }
        irq_lock_release(&acpi_heap_lock);
    }

    if (!vaddr && kmalloc_ok)
        vaddr = kmalloc(sz);

    return vaddr;
}

static void
acpi_osl_do_free(void *ptr)
{
    const ulong va = (ulong)ptr;
    size_t sz = 0;

    if (!ptr)
        return;

    if (IN_RANGE_INC(va, acpi_heap_va, acpi_heap_last_obj_addr)) {

        irq_lock_acquire(&acpi_heap_lock);
        {
            per_heap_kfree(acpi_heap, ptr, &sz, 0);
        }
        irq_lock_release(&acpi_heap_lock);

    } else if (can_use_kmalloc()) {

        kfree(ptr);

    } else {

        acpi_osl_defer_free(ptr);
    }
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
