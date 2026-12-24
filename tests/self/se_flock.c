/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/self_tests.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/timer.h>
#include <tilck/kernel/fs/vfs.h>
#include <tilck/kernel/fs/flock.h>

#define FLOCK_THREADS                             4
#define FLOCK_TICKS              (2 * KRN_TIMER_HZ)

/* Not a real inode: for the locks, an inode is just an address */
static int flock_inode;

/* The tasks that have the lock now, and the lock object that they got */
static int flock_holders;
static struct locked_file *flock_held;

static void flock_thread(void *unused)
{
    const u64 end = get_ticks() + FLOCK_TICKS;
    struct mnt_fs *const fs = mp_get_root();
    struct locked_file *lf;

    while (get_ticks() < end && !se_is_stop_requested()) {

        VERIFY(!acquire_subsys_flock(fs, &flock_inode, SUBSYS_PROCMGNT, &lf));

        disable_preemption();
        {
            if (!flock_holders++)
                flock_held = lf;

            VERIFY(lf == flock_held);
        }
        enable_preemption();

        disable_preemption();
        {
            flock_holders--;
        }
        enable_preemption();
        release_subsys_flock(lf);
    }
}

/*
 * Several tasks take and release the lock of the same file for the same
 * subsystem, as when they run the same program, and get preempted at any point.
 * Those that have it at the same time must have the same lock object, and none
 * may be left in the end: another subsystem can take the lock.
 */
void selftest_flock(void)
{
    struct mnt_fs *const fs = mp_get_root();
    int tids[FLOCK_THREADS];
    struct locked_file *lf;

    for (int i = 0; i < FLOCK_THREADS; i++) {
        tids[i] = kthread_create(&flock_thread, 0, NULL);
        VERIFY(tids[i] > 0);
    }

    kthread_join_all(tids, ARRAY_SIZE(tids), true);

    VERIFY(!acquire_subsys_flock(fs, &flock_inode, SUBSYS_VFS, &lf));
    release_subsys_flock(lf);

    if (se_is_stop_requested())
        se_interrupted_end();
    else
        se_regular_end();
}

REGISTER_SELF_TEST(flock, se_med, &selftest_flock)
