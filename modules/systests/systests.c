/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/elf_utils.h>
#include <tilck/kernel/syscalls.h>
#include <tilck/kernel/modules.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/kmalloc_debug.h>

#define TEST_VAR_VALUE 3

long test_on_exit_cb_counter = TEST_VAR_VALUE;

static void
on_exit_test_callback(struct task *ti)
{
    test_on_exit_cb_counter += 1;
}

void register_test_on_exit_callback(void)
{
    register_on_task_exit_cb(&on_exit_test_callback);
}

void unregister_test_on_exit_callback(void)
{
    unregister_on_task_exit_cb(&on_exit_test_callback);
    test_on_exit_cb_counter = TEST_VAR_VALUE;
}

long test_kmalloc_used_mem;

void update_test_kmalloc_used_mem(void)
{
    test_kmalloc_used_mem = (long)debug_kmalloc_get_used_mem();
}

/*
 * Makes the next allocation of a kernel stack fail, or of something else that
 * large. So, the page faults of a program cannot take the failure meant for its
 * next fork() or vfork().
 */
void test_fail_next_kernel_stack(void)
{
    debug_kmalloc_inject_fail(0, KERNEL_STACK_SIZE);
}

/* Makes the next allocation of a page fail, or of something larger */
void test_fail_next_page(void)
{
    debug_kmalloc_inject_fail(0, PAGE_SIZE);
}

/*
 * The same for the allocations that a system call makes one after the other. At
 * the first call of test_fail_one_page_later(), the next one will fail. At the
 * second call, the one after that, and so on. The other function starts again.
 */
static u32 test_pages_before_failure;

void test_fail_from_next_page(void)
{
    test_pages_before_failure = 0;
}

void test_fail_one_page_later(void)
{
    debug_kmalloc_inject_fail(test_pages_before_failure++, PAGE_SIZE);
}

/*
 * Makes the next allocation of a buffer for the FPU registers fail, or of
 * something larger.
 */
void test_fail_next_fpu_regs(void)
{
    debug_kmalloc_inject_fail(0, get_fpu_regs_size());
}

static int
tilck_call_fn_0(const char *fn_name)
{
    const ulong fn_addr = find_addr_of_symbol(fn_name);

    if (!fn_addr) {
        printk("systests: function '%s' not found\n", fn_name);
        return -ENOENT;
    }

    ((void (*)(void))fn_addr)();
    return 0;
}

static int
tilck_get_var_long(const char *var_name, long *buf)
{
    const ulong var_addr = find_addr_of_symbol(var_name);

    if (!var_addr) {
        printk("systests: variable '%s' not found\n", var_name);
        return -ENOENT;
    }

    *buf = *((long*)var_addr);
    return 0;
}


static int
tilck_busy_wait(ulong n)
{
    for (ulong i = 0; i < n; i++)
        asmVolatile("nop"); // Avoid optimization
    return 0;
}


static void
systests_init(void)
{
    register_tilck_cmd(TILCK_CMD_BUSY_WAIT, &tilck_busy_wait);
    register_tilck_cmd(TILCK_CMD_CALL_FUNC_0, &tilck_call_fn_0);
    register_tilck_cmd(TILCK_CMD_GET_VAR_LONG, &tilck_get_var_long);
    printk("Module systests initialized\n");
}

static struct module systests_module = {
    .name = "systests",
    .priority = MOD_systests_prio,
    .init = &systests_init,
};

REGISTER_MODULE(&systests_module);
