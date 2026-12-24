/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_debug.h>

#if KERNEL_SELFTESTS

#include <tilck/common/basic_defs.h>
#include <tilck/common/atomics.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/self_tests.h>
#include <tilck/kernel/timer.h>
#include <tilck/mods/acpi.h>

#include <3rd_party/acpi/acpi.h>
#include <3rd_party/acpi/accommon.h>

static atomic_int_t se_jobs_done;

static void se_slow_job(void *unused)
{
    kernel_sleep(KRN_TIMER_HZ / 20);
    atomic_fetch_add(&se_jobs_done, 1);
}

/*
 * AcpiOsWaitEventsComplete() returns when the jobs enqueued before it with
 * AcpiOsExecute(), for any kind of event, have completed.
 */
void selftest_acpi_wait_events(void)
{
    static const ACPI_EXECUTE_TYPE types[] = {
        OSL_NOTIFY_HANDLER,
        OSL_GPE_HANDLER,
        OSL_GLOBAL_LOCK_HANDLER,
        OSL_EC_POLL_HANDLER,
        OSL_EC_BURST_HANDLER,
    };

    if (get_acpi_init_status() < ais_fully_initialized) {
        printk("ACPI is not initialized: skipping the test\n");
        se_regular_end();
        return;
    }

    atomic_store(&se_jobs_done, 0);

    for (int i = 0; i < ARRAY_SIZE(types); i++)
        VERIFY(AcpiOsExecute(types[i], &se_slow_job, NULL) == AE_OK);

    AcpiOsWaitEventsComplete();
    printk("jobs done: %d\n", atomic_load(&se_jobs_done));
    VERIFY(atomic_load(&se_jobs_done) == ARRAY_SIZE(types));
    se_regular_end();
}

REGISTER_SELF_TEST(acpi_wait_events, se_short, &selftest_acpi_wait_events)

#endif // #if KERNEL_SELFTESTS
