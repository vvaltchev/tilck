/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * get_rem_stack() tells how much space is left on the kernel stack in use.
 * Compare it with what is really there, while a thread uses its own stack, a
 * piece after the other. The thread prints at each step: printk() refuses to
 * do that, with a panic, if get_rem_stack() says that there is no space.
 */

#include <tilck_gen_headers/config_debug.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/hal.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/self_tests.h>

#define REM_STACK_STEP                       1024
#define REM_STACK_MIN                    (4 * KB)  /* for printk() and IRQs */
#define REM_STACK_TOLERANCE                   512  /* a few small frames */

static u32 rem_stack_steps;

/*
 * Where does the stack of the current task begin? Don't trust the kernel for
 * that, when there's a better way to know it: the page before an isolated stack
 * is not mapped.
 */
static ulong rem_stack_find_begin(void)
{
    ulong page = get_stack_ptr() & PAGE_MASK;

    if (!KRN_STACK_ISOLATION)
        return (ulong)get_curr_task()->kernel_stack;

    while (is_mapped(get_kernel_pdir(), TO_PTR(page - PAGE_SIZE)))
        page -= PAGE_SIZE;

    return page;
}

static NO_INLINE void rem_stack_step(ulong begin)
{
    volatile char space[REM_STACK_STEP];
    const ulong expected = (ulong)space - begin;
    const ulong rem = get_rem_stack();

    space[0] = 0;
    rem_stack_steps++;

    printk("rem_stack: %lu bytes left, get_rem_stack(): %lu\n", expected, rem);

    VERIFY(rem <= expected);
    VERIFY(expected - rem < REM_STACK_TOLERANCE);

    if (expected >= REM_STACK_STEP + REM_STACK_MIN)
        rem_stack_step(begin);

    space[REM_STACK_STEP - 1] = 0;           /* `space` is alive until here */
}

static void rem_stack_thread(void *unused)
{
    rem_stack_step(rem_stack_find_begin());
}

void selftest_rem_stack(void)
{
    int tid;
    rem_stack_steps = 0;

    if ((tid = kthread_create(&rem_stack_thread, 0, NULL)) < 0)
        panic("Unable to create the rem_stack thread");

    kthread_join(tid, true);

    /* The default stack is 16 KB: more than two pages have been used */
    VERIFY(rem_stack_steps * REM_STACK_STEP > 2 * PAGE_SIZE);
    se_regular_end();
}

REGISTER_SELF_TEST(rem_stack, se_short, &selftest_rem_stack)
