/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/self_tests.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/process.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/kmalloc_debug.h>
#include <tilck/kernel/syscalls.h>

static int count_open_fds(void)
{
    struct process *const pi = get_curr_proc();
    int count = 0;

    for (int fd = 0; fd < KRN_MAX_HANDLES; fd++)
        count += pi->handles[fd] != NULL;

    return count;
}

/*
 * Makes each allocation of pipe2() fail in turn, until there are no more. Then,
 * pipe2() fails anyway, after everything else: `fds` is not in the memory of a
 * program. Returns the number of times it failed for the lack of memory.
 */
static u32 pipe2_fail_each_alloc(void)
{
    const size_t used_mem = debug_kmalloc_get_used_mem();
    const int open_fds = count_open_fds();
    u32 count = 0;
    int fds[2];
    int rc;

    while (true) {

        debug_kmalloc_inject_fail(count, 0 /* min_size */);
        rc = sys_pipe2(fds, 0);

        VERIFY(debug_kmalloc_get_used_mem() == used_mem);
        VERIFY(count_open_fds() == open_fds);

        if (rc != -ENOMEM)
            break;

        count++;
    }

    /* The failure is still armed, for the first allocation from now on */
    VERIFY(kmalloc(1) == NULL);
    VERIFY(rc == -EFAULT);
    return count;
}

/*
 * A pipe2() that fails leaves no descriptor open and no memory allocated. When
 * it's because there is no memory, at any point, the error is ENOMEM.
 *
 * With the interrupts disabled, as nothing else must allocate memory: neither
 * take the failure meant for pipe2(), nor change the amount in use.
 */
void selftest_pipe2_oom(void)
{
    u32 count;
    ulong var;

    if (!DEBUG_CHECKS) {
        printk("pipe2_oom: needs DEBUG_CHECKS=1 for kmalloc failures\n");
        se_regular_end();
        return;
    }

    disable_preemption();
    disable_interrupts(&var);
    {
        count = pipe2_fail_each_alloc();
    }
    enable_interrupts(&var);
    enable_preemption();

    /* The pipe, its buffer and the two handles, at least */
    printk("pipe2(): %u failures\n", count);
    VERIFY(count >= 4);
    se_regular_end();
}

REGISTER_SELF_TEST(pipe2_oom, se_short, &selftest_pipe2_oom)
