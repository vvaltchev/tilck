/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_debug.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/string_util.h>
#include <tilck/common/syscalls.h>

#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/self_tests.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/process.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/kmalloc_debug.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/process_mm.h>
#include <tilck/kernel/sync.h>
#include <tilck/kernel/io_cursor.h>
#include <tilck/kernel/fs/vfs.h>
#include <tilck/kernel/fs/devfs.h>
#include <tilck/kernel/syscalls.h>

#include <sys/mman.h>      // system header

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

/* The stack of a new task has just zeros: leave there something else */
static void NO_INLINE leave_garbage_on_the_stack(void)
{
    char buf[1024];
    char *volatile ptr = buf;      /* or the compiler would drop the memset() */

    memset(ptr, 0xaa, sizeof(buf));
}

/*
 * The debugger opens its terminal: if that fails, it just ends, whatever there
 * is on the stack. With the preemption disabled, no other task takes the
 * failure of kmalloc() that is meant for it.
 */
void selftest_debugger_oom(void)
{
    int rc;

    if (!DEBUG_CHECKS || !KERNEL_RUNTIME_DEBUGGER) {
        printk("debugger_oom: needs DEBUG_CHECKS=1 and the runtime debugger\n");
        se_regular_end();
        return;
    }

    leave_garbage_on_the_stack();
    disable_preemption();
    {
        debug_kmalloc_inject_fail(0, 0 /* min_size */);
        rc = sys_tilck_cmd(TILCK_CMD_DEBUGGER_TOOL, 0, 0, 0, 0);
    }
    enable_preemption();

    VERIFY(rc == -ENOMEM);
    se_regular_end();
}

REGISTER_SELF_TEST(debugger_oom, se_short, &selftest_debugger_oom)

/*
 * /dev/slowmap: a device for the system tests `slowmap*` and `fork_sig`. It can
 * be mapped, and each page fault of a mapping waits, in the fault function,
 * until another process lets it go on. No file system does that, today.
 *
 *  - A read() of N bytes waits until N more page faults have begun to wait. The
 *    bytes are zeros.
 *
 *  - A write() of N bytes lets N page faults go on, no matter which bytes.
 *
 * The device has SLOWMAP_PAGES pages. Each byte of a page is the number of the
 * page, from 1. A process that uses a page gets a copy of its own. After the
 * last one there is nothing, and a fault there waits before it fails.
 *
 * /dev/slowunmap is the same, but it's not the page faults that wait: it's the
 * munmap() of each mapping, before anything else, and the last close. So, a
 * process that ends with a mapping of it stops two times in the middle of that.
 *
 * With /dev/slowfork, it's the fork() of a process that has it mapped: it waits
 * when the mapping of the child is made, before any page is copied.
 *
 * The waits of all of them are the ones of /dev/slowmap, which controls them.
 *
 * All the waits have a timeout, so that a test that fails does not hang: after
 * that, a read() fails, a page fault finds nothing and the others just go on.
 */
#define SLOWMAP_PAGES                    128
#define SLOWMAP_TIMEOUT    (2 * KRN_TIMER_HZ)

/* The minor numbers of the device files */
enum {
    SLOWMAP_MINOR,
    SLOWUNMAP_MINOR,
    SLOWFORK_MINOR,
};

/* The waits that have begun, and the ones that can go on */
static u32 slowmap_begun;
static u32 slowmap_go;

/* It guards both, and who changes one of them signals the condition */
static struct kmutex slowmap_mutex =
    STATIC_KMUTEX_INIT(slowmap_mutex, 0, LRANK_LEAF_MUTEX);

static struct kcond slowmap_cond = STATIC_KCOND_INIT(slowmap_cond);

static void slowmap_give(u32 *count, u32 n)
{
    ASSERT(kmutex_is_curr_task_holding_lock(&slowmap_mutex));
    *count += n;
    kcond_signal_all(&slowmap_cond);
}

/*
 * Waits until `*count` is at least `n`, and takes `n` from it. A signal wakes
 * up who waits for a condition, but it does not end this wait.
 */
static int slowmap_take(u32 *count, u32 n)
{
    const u64 end_ticks = get_ticks() + SLOWMAP_TIMEOUT;

    ASSERT(kmutex_is_curr_task_holding_lock(&slowmap_mutex));

    while (*count < n) {

        if (get_ticks() >= end_ticks)
            return -ETIMEDOUT;

        kcond_wait(&slowmap_cond, &slowmap_mutex, SLOWMAP_TIMEOUT);
    }

    *count -= n;
    return 0;
}

/* Waits until another process lets this one go on */
static int slowmap_wait_for_go(void)
{
    int rc;

    kmutex_lock(&slowmap_mutex);
    {
        /*
         * The mutex is released only when the task goes to sleep: so, who waits
         * for the beginning of this wait always finds the task asleep.
         */
        slowmap_give(&slowmap_begun, 1);
        rc = slowmap_take(&slowmap_go, 1);
    }
    kmutex_unlock(&slowmap_mutex);
    return rc;
}

static ssize_t
slowmap_read(fs_handle h, struct io_cursor *c, offt *pos)
{
    int rc;

    kmutex_lock(&slowmap_mutex);
    {
        rc = slowmap_take(&slowmap_begun, (u32)c->left);
    }
    kmutex_unlock(&slowmap_mutex);
    return rc ? rc : (ssize_t)io_write_zero(c, c->left);
}

static ssize_t
slowmap_write(fs_handle h, struct io_cursor *c, offt *pos)
{
    kmutex_lock(&slowmap_mutex);
    {
        slowmap_give(&slowmap_go, (u32)c->left);
    }
    kmutex_unlock(&slowmap_mutex);
    return (ssize_t)c->left;
}

/* No page is mapped until somebody uses it */
static int
slowmap_mmap(struct user_mapping *um, pdir_t *pdir, int flags)
{
    return 0;
}

static int
slowmap_munmap(struct user_mapping *um, void *vaddrp, size_t len)
{
    /* As generic_fs_munmap(), but the pages are ours: they have to be freed */
    for (size_t off = 0; off < len; off += PAGE_SIZE) {

        preempt_lock_acquire(&um->mi->aspace_lock);
        {
            unmap_page_permissive(um->mi->pdir, vaddrp + off, true);
        }
        preempt_lock_release(&um->mi->aspace_lock);
    }

    return 0;
}

static int
slowmap_handle_fault(struct user_mapping *um, void *vaddrp, bool rw)
{
    void *const va = TO_PTR((ulong)vaddrp & PAGE_MASK);
    const size_t page = (um->off + ((ulong)va - um->vaddr)) >> PAGE_SHIFT;
    pdir_t *const pdir = um->mi->pdir;
    u32 pg_flags = PAGING_FL_US | PAGING_FL_DO_ALLOC;
    ulong paddr;
    int rc;

    if (slowmap_wait_for_go() || page >= SLOWMAP_PAGES)
        return -ENXIO;

    if (um->prot & PROT_WRITE)
        pg_flags |= PAGING_FL_RW;

    preempt_lock_acquire(&um->mi->aspace_lock);
    {
        unmap_page_permissive(pdir, va, true);
        rc = map_page(pdir, va, 0, pg_flags);

        if (!rc) {
            VERIFY(get_mapping2(pdir, va, &paddr) == 0);
            memset(PA_TO_LIN_VA(paddr), (int)page + 1, PAGE_SIZE);
        }
    }
    preempt_lock_release(&um->mi->aspace_lock);
    return rc;
}

static int
slowunmap_munmap(struct user_mapping *um, void *vaddrp, size_t len)
{
    slowmap_wait_for_go();
    return slowmap_munmap(um, vaddrp, len);
}

static void
slowunmap_on_last_close(int minor, void *extra)
{
    slowmap_wait_for_go();
}

static int
slowfork_mmap(struct user_mapping *um, pdir_t *pdir, int flags)
{
    /* That's how a fork() registers a mapping of the child with its file */
    if (flags & VFS_MM_DONT_MMAP)
        slowmap_wait_for_go();

    return 0;
}

static int
slowmap_create_device_file(int minor,
                           enum vfs_entry_type *type,
                           struct devfs_file_info *nfo)
{
    static const struct file_ops static_ops_slowmap = {
        .read = slowmap_read,
        .write = slowmap_write,
        .mmap = slowmap_mmap,
        .munmap = slowmap_munmap,
        .handle_fault = slowmap_handle_fault,
    };

    static const struct file_ops static_ops_slowunmap = {
        .mmap = slowmap_mmap,
        .munmap = slowunmap_munmap,
    };

    static const struct file_ops static_ops_slowfork = {
        .mmap = slowfork_mmap,
        .munmap = slowmap_munmap,
    };

    *type = VFS_CHAR_DEV;

    switch (minor) {

        case SLOWMAP_MINOR:
            nfo->fops = &static_ops_slowmap;
            break;

        case SLOWUNMAP_MINOR:
            nfo->fops = &static_ops_slowunmap;
            nfo->destroy_extra = slowunmap_on_last_close;
            break;

        case SLOWFORK_MINOR:
            nfo->fops = &static_ops_slowfork;
            break;
    }

    nfo->spec_flags = VFS_SPFL_MMAP_SUPPORTED;
    return 0;
}

static void
slowmap_create_device(const char *name, u16 major, u16 minor)
{
    struct mnt_fs *const fs = get_devfs();

    vfs_fs_exlock(fs);
    {
        VERIFY(!create_dev_file(name, major, minor, NULL));
    }
    vfs_fs_exunlock(fs);
}

/*
 * Creates the devices, the first time. Each system test that uses them runs
 * this before, and finds nothing of what a test that failed has left.
 */
void selftest_slowmap_dev(void)
{
    static struct driver_info slowmap_driver = {
        .name = "slowmap",
        .create_dev_file = slowmap_create_device_file,
    };
    u16 major = slowmap_driver.major;

    if (!major) {
        major = register_driver(&slowmap_driver, -1 /* any major number */);
        slowmap_create_device("slowmap", major, SLOWMAP_MINOR);
        slowmap_create_device("slowunmap", major, SLOWUNMAP_MINOR);
        slowmap_create_device("slowfork", major, SLOWFORK_MINOR);
    }

    kmutex_lock(&slowmap_mutex);
    {
        slowmap_begun = slowmap_go = 0;
    }
    kmutex_unlock(&slowmap_mutex);
    se_regular_end();
}

REGISTER_SELF_TEST(slowmap_dev, se_manual, &selftest_slowmap_dev)
