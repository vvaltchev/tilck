/* SPDX-License-Identifier: BSD-2-Clause */
/* style_check: disable function_def_no_style2 */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/irq_lock.h>
#include <tilck/kernel/sync.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/timer.h>

#include <limits.h>           // system header

#include <3rd_party/acpi/acpi.h>
#include <3rd_party/acpi/accommon.h>

ACPI_MODULE_NAME("osl_sync")

/*
 * ---------------------------------------
 * OSL SPINLOCK
 * ---------------------------------------
 *
 * Each spinlock is an irq_lock. What they guard is up to ACPICA: the list of
 * its events (GPEs), the registers of the ACPI hardware, the references to its
 * objects, the requests for the global lock. Its interrupt handler uses all of
 * that, and so do the tasks.
 */

/*
 * For a handle that is NULL. ACPICA enables the event of its global lock before
 * it creates the spinlock that the handler of that event acquires. So, an
 * interrupt in between acquires a spinlock that does not exist yet.
 */
static struct irq_lock acpi_no_handle_lock = STATIC_IRQ_LOCK(LRANK_ACPI_IRQ);

static struct irq_lock *
acpi_osl_handle_to_lock(ACPI_SPINLOCK Handle)
{
    return Handle ? Handle : &acpi_no_handle_lock;
}

ACPI_STATUS
AcpiOsCreateLock(ACPI_SPINLOCK *OutHandle)
{
    struct irq_lock *l;
    ACPI_FUNCTION_TRACE(__FUNC__);

    if (!OutHandle)
        return_ACPI_STATUS(AE_BAD_PARAMETER);

    if (!(l = kalloc_obj(struct irq_lock)))
        return_ACPI_STATUS(AE_NO_MEMORY);

    irq_lock_init(l, LRANK_ACPI_IRQ);
    *OutHandle = l;
    return_ACPI_STATUS(AE_OK);
}

void
AcpiOsDeleteLock(ACPI_SPINLOCK Handle)
{
    struct irq_lock *l = Handle;
    ACPI_FUNCTION_TRACE(__FUNC__);

    /* ACPICA calls this also for a spinlock that it had no need to create */
    if (l) {
        ASSERT(!irq_lock_is_held(l));
        kfree_obj(l, struct irq_lock);
    }

    return_VOID;
}

/*
 * The flags are for who keeps in them how the interrupts were before. An
 * irq_lock remembers that by itself: so, there is nothing to return.
 */
ACPI_CPU_FLAGS
AcpiOsAcquireLock(ACPI_SPINLOCK Handle)
{
    ACPI_FUNCTION_TRACE(__FUNC__);
    irq_lock_acquire(acpi_osl_handle_to_lock(Handle));
    return_VALUE(0);
}

void
AcpiOsReleaseLock(
    ACPI_SPINLOCK           Handle,
    ACPI_CPU_FLAGS          Flags)
{
    ACPI_FUNCTION_TRACE(__FUNC__);
    irq_lock_release(acpi_osl_handle_to_lock(Handle));
    return_VOID;
}


/*
 * ---------------------------------------
 * OSL SEMAPHORE
 * ---------------------------------------
 */


ACPI_STATUS
AcpiOsCreateSemaphore(
    UINT32                  MaxUnits,
    UINT32                  InitialUnits,
    ACPI_SEMAPHORE          *OutHandle)
{
    struct ksem *s;
    ACPI_FUNCTION_TRACE(__FUNC__);

    if (MaxUnits == ACPI_NO_UNIT_LIMIT)
        MaxUnits = INT_MAX;

    if (MaxUnits > INT_MAX || InitialUnits > INT_MAX || !OutHandle)
        return_ACPI_STATUS(AE_BAD_PARAMETER);

    if (!(s = kalloc_obj(struct ksem)))
        return_ACPI_STATUS(AE_NO_MEMORY);

    ksem_init(s, (int)InitialUnits, (int)MaxUnits);
    *OutHandle = s;
    return_ACPI_STATUS(AE_OK);
}

ACPI_STATUS
AcpiOsDeleteSemaphore(ACPI_SEMAPHORE Handle)
{
    struct ksem *s = Handle;
    ACPI_FUNCTION_TRACE(__FUNC__);

    if (!Handle)
        return_ACPI_STATUS(AE_BAD_PARAMETER);

    ksem_destroy(s);
    kfree2(Handle, sizeof(struct ksem));
    return_ACPI_STATUS(AE_OK);
}

ACPI_STATUS
AcpiOsWaitSemaphore(
    ACPI_SEMAPHORE          Handle,
    UINT32                  Units,
    UINT16                  Timeout)
{
    u64 ticks;
    int rc;
    struct ksem *s = Handle;

    ACPI_FUNCTION_TRACE(__FUNC__);

    if (Units > INT_MAX || !Handle)
        return_ACPI_STATUS(AE_BAD_PARAMETER);

    ticks = ms_to_ticks(Timeout);

    if (ticks > INT_MAX)
        return_ACPI_STATUS(AE_BAD_PARAMETER);

    /*
     * ACPICA uses the semaphores also as its mutexes, but it's not said here
     * which ones they are, and one task can release what another one acquired:
     * nobody knows who holds them. What we can check is that who might have to
     * wait here holds nothing that comes after the locks of ACPICA.
     */
    if (ticks > 0)
        lock_rank_check_wait(LRANK_ACPI);

    rc = ksem_wait(s, (int)Units, (int)ticks);

    switch (rc) {

        case 0:
            return_ACPI_STATUS(AE_OK);

        case -EINVAL:
            return_ACPI_STATUS(AE_BAD_PARAMETER);

        case -ETIME:
            return_ACPI_STATUS(AE_TIME);

        default:
            return_ACPI_STATUS(AE_ERROR);
    }
}

ACPI_STATUS
AcpiOsSignalSemaphore(
    ACPI_SEMAPHORE          Handle,
    UINT32                  Units)
{
    struct ksem *s = Handle;
    int rc;

    ACPI_FUNCTION_TRACE(__FUNC__);

    if (Units > INT_MAX || !Handle)
        return_ACPI_STATUS(AE_BAD_PARAMETER);

    rc = ksem_signal(s, (int)Units);

    switch (rc) {

        case 0:
            return_ACPI_STATUS(AE_OK);

        case -EINVAL:
            return_ACPI_STATUS(AE_BAD_PARAMETER);

        case -EDQUOT:
            return_ACPI_STATUS(AE_LIMIT);

        default:
            return_ACPI_STATUS(AE_ERROR);
    }
}

