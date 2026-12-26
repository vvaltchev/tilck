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
#include <tilck/kernel/fs/vfs.h>
#include <tilck/kernel/fs/devfs.h>

/* The file /dev/tty: its driver can refuse an open, after the handle is made */
static void *get_dev_tty(void)
{
    struct mnt_fs *const fs = get_devfs();
    struct fs_path root, p;

    vfs_get_root_entry(fs, &root);
    vfs_get_entry(fs, root.inode, "tty", 3, &p);
    VERIFY(p.inode != NULL);
    return p.inode;
}

/*
 * Makes each allocation of the open of `devfile` fail in turn, until it
 * succeeds. Returns the number of times it failed.
 */
static u32 devfs_open_fail_each_alloc(void *devfile)
{
    const size_t used_mem = debug_kmalloc_get_used_mem();
    fs_handle h;
    u32 count = 0;
    int rc;

    while (true) {

        debug_kmalloc_inject_fail(count, 0 /* min_size */);

        if (!(rc = devfs_kernel_create_handle_for(devfile, &h)))
            break;

        VERIFY(rc == -ENOMEM);
        VERIFY(debug_kmalloc_get_used_mem() == used_mem);
        count++;
    }

    /* The failure is still armed, for the first allocation from now on */
    VERIFY(kmalloc(1) == NULL);

    devfs_kernel_destory_handle(h);
    VERIFY(debug_kmalloc_get_used_mem() == used_mem);
    return count;
}

/* Opens `devfile` as a process with no controlling terminal does */
static void devfs_open_refused_by_driver(void *devfile)
{
    const size_t used_mem = debug_kmalloc_get_used_mem();
    struct process *const pi = get_curr_proc();
    void *const saved_tty = pi->proc_tty;
    fs_handle h;
    int rc;

    pi->proc_tty = NULL;
    rc = devfs_kernel_create_handle_for(devfile, &h);
    pi->proc_tty = saved_tty;

    VERIFY(rc == -ENXIO);
    VERIFY(debug_kmalloc_get_used_mem() == used_mem);
}

/*
 * An open of a device file that fails, because there is no memory or because
 * its driver refuses it, leaves no memory allocated.
 *
 * With the interrupts disabled, as nothing else must allocate memory: neither
 * take the failure meant for the open, nor change the amount in use.
 */
void selftest_devfs_open_oom(void)
{
    void *const devfile = get_dev_tty();
    u32 count;
    ulong var;

    if (!DEBUG_CHECKS) {
        printk("devfs_open_oom: needs DEBUG_CHECKS=1 for kmalloc failures\n");
        se_regular_end();
        return;
    }

    disable_preemption();
    disable_interrupts(&var);
    {
        count = devfs_open_fail_each_alloc(devfile);
        devfs_open_refused_by_driver(devfile);
    }
    enable_interrupts(&var);
    enable_preemption();

    /* Just the handle */
    printk("open(): %u failures\n", count);
    VERIFY(count == 1);
    se_regular_end();
}

REGISTER_SELF_TEST(devfs_open_oom, se_short, &selftest_devfs_open_oom)
