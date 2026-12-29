/* SPDX-License-Identifier: BSD-2-Clause */

#include "vfs_int.h"

/*
 * The lock of an open file, for the calls that use its position. A file with no
 * position has nothing to protect: see FS_HANDLE_BASE_FIELDS.
 */
static void vfs_lock_pos(struct fs_handle_base *hb)
{
    if (hb->fops->seek)
        kmutex_lock(&hb->lock);
}

static void vfs_unlock_pos(struct fs_handle_base *hb)
{
    if (hb->fops->seek)
        kmutex_unlock(&hb->lock);
}

void vfs_fs_exlock(struct mnt_fs *fs)
{
    NO_TEST_ASSERT(is_preemption_enabled());
    ASSERT(fs != NULL);
    ASSERT(fs->fsops->fs_exlock);

    fs->fsops->fs_exlock(fs);
}

void vfs_fs_exunlock(struct mnt_fs *fs)
{
    NO_TEST_ASSERT(is_preemption_enabled());
    ASSERT(fs != NULL);
    ASSERT(fs->fsops->fs_exunlock);

    fs->fsops->fs_exunlock(fs);
}

void vfs_fs_shlock(struct mnt_fs *fs)
{
    NO_TEST_ASSERT(is_preemption_enabled());
    ASSERT(fs != NULL);
    ASSERT(fs->fsops->fs_shlock);

    fs->fsops->fs_shlock(fs);
}

void vfs_fs_shunlock(struct mnt_fs *fs)
{
    NO_TEST_ASSERT(is_preemption_enabled());
    ASSERT(fs != NULL);
    ASSERT(fs->fsops->fs_shunlock);

    fs->fsops->fs_shunlock(fs);
}
