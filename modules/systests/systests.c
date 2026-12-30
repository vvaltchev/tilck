/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/elf_utils.h>
#include <tilck/kernel/syscalls.h>
#include <tilck/kernel/modules.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/kmalloc_debug.h>
#include <tilck/kernel/fs/devfs.h>
#include <tilck/kernel/fs/vfs.h>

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

/*
 * /dev/test_nodup: a handle of this file cannot be duplicated, as when there is
 * no memory for the new one. A process with one open makes its fork() and
 * vfork() fail at that point, each time and in any build.
 */
static int
test_nodup_on_dup_extra(int minor, void *extra)
{
    return -ENOMEM;
}

static int
test_nodup_create_device_file(int minor,
                              enum vfs_entry_type *type,
                              struct devfs_file_info *nfo)
{
    static const struct file_ops static_ops_test_nodup = { 0 };

    *type = VFS_CHAR_DEV;
    nfo->fops = &static_ops_test_nodup;
    nfo->on_dup_extra = &test_nodup_on_dup_extra;
    return 0;
}

static void
create_test_nodup_device(void)
{
    static struct driver_info di = {
        .name = "test_nodup",
        .create_dev_file = &test_nodup_create_device_file,
    };
    int major, rc;

    major = register_driver(&di, -1);
    rc = create_dev_file("test_nodup", (u16)major, 0, NULL);

    if (rc < 0)
        panic("systests: unable to create /dev/test_nodup (error: %d)", rc);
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
    create_test_nodup_device();
    printk("Module systests initialized\n");
}

static struct module systests_module = {
    .name = "systests",
    .priority = MOD_systests_prio,
    .init = &systests_init,
};

REGISTER_MODULE(&systests_module);
