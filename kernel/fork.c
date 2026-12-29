/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_mm.h>
#include <tilck/common/basic_defs.h>

#include <tilck/kernel/process.h>
#include <tilck/kernel/process_int.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/paging_hw.h>
#include <tilck/kernel/process_mm.h>
#include <tilck/kernel/fs/flock.h>
#include <tilck/kernel/test/fork.h>

STATIC int fork_dup_all_handles(struct process *pi)
{
    ASSERT(!is_preemption_enabled());

    for (u32 i = 0; i < KRN_MAX_HANDLES; i++) {

        int rc;
        fs_handle dup_h = NULL;
        fs_handle h = pi->handles[i];
        struct fs_handle_base *dup_hb;
        struct user_mapping *um;

        if (!h)
            continue;

        rc = vfs_dup(h, &dup_h);

        if (rc < 0 || !dup_h) {

            enable_preemption();
            {
                for (u32 j = 0; j < i; j++) {
                    if (pi->handles[j])
                        vfs_close(pi->handles[j]);
                }
            }
            disable_preemption();
            return -ENOMEM;
        }

        dup_hb = dup_h;

        /* Update file handle's process pointer to the new process */
        dup_hb->pi = pi;

        /*
         * Replace the older (parent's) handle with the new one. Only that, as
         * the slot is in use: the new process got the flags of its descriptors
         * with the copy of its parent's struct process, and a fork() keeps
         * them. There is no `fslock` to hold, as nobody else knows of it yet.
         */
        pi->handles[i] = dup_h;

        /*
         * The mappings of a file use a handle of their own process. The ones
         * that a vforked process has are its parent's: they stay with the
         * parent's handles, as they outlive the ones created here.
         */
        if (pi->vforked || !pi->mi)
            continue;

        list_for_each_ro(um, &pi->mi->mappings, pi_node) {
            if (um->h == h)
                um->h = dup_h;
        }
    }

    return 0;
}

/*
 * Returns child's pid. The child has the registers of its parent, except for
 * the user stack pointer when `child_sp` is not 0.
 */
int do_fork(regs_t *user_regs, bool vfork, ulong child_sp)
{
    int pid;
    int rc = -EAGAIN;
    struct task *child = NULL;
    pdir_t *new_pdir = NULL;
    struct task *curr = get_curr_task();
    struct process *curr_pi = curr->pi;

    disable_preemption();

    ASSERT(curr != NULL);
    ASSERT_TASK_STATE(atomic_load(&curr->state), TASK_STATE_RUNNING);

    if ((pid = create_new_pid()) < 0)
        goto out; /* NOTE: rc is already set to -EAGAIN */

    if (vfork) {

        if (!(child = allocate_new_process(curr, pid, curr_pi->pdir)))
            goto oom_case;

    } else {

        if (FORK_NO_COW)
            new_pdir = pdir_deep_clone(curr_pi->pdir);
        else
            new_pdir = pdir_clone(curr_pi->pdir);

        if (!new_pdir)
            goto oom_case;

        if (!(child = allocate_new_process(curr, pid, new_pdir)))
            goto oom_case;
    }

    /* Child's kernel stack must be set */
    ASSERT(child->kernel_stack != NULL);

    atomic_store(&child->state, TASK_STATE_RUNNABLE);
    child->running_in_kernel = 0;
    task_info_reset_kernel_stack(child);

    ASSERT(curr != NULL);
    ASSERT(curr == get_curr_task());
    ASSERT(curr->state_regs != NULL);

    child->state_regs--; // make room for a regs_t struct in child's stack
    *child->state_regs = *user_regs; // copy parent's regs_t
    set_return_register(child->state_regs, 0);

    if (child_sp)
        regs_set_usersp(child->state_regs, child_sp);

    // Make the parent to get child's pid as return value.
    set_return_register(user_regs, (ulong) child->tid);

    if (fork_dup_all_handles(child->pi) < 0)
        goto oom_case;

    add_task(child);

    if (vfork) {

        /*
         * Put the parent to sleep until the child execs or dies: see
         * unblock_parent_of_vforked_child(). vfork_stopped tells this
         * sleep from the others: no signal ends it, not even a killing
         * one — see signal_wakeup_task(). A stop signal is handled as
         * during any other sleep: see task_stop().
         */
        curr->vfork_stopped = true;
        task_change_state(curr, TASK_STATE_SLEEPING);

    } else {

        /*
         * X86-specific note:
         * Force the CR3 reflush using the current (parent's) pdir.
         * Without doing that, COW on parent's pages doesn't work immediately.
         * That is better than invalidating all the pages affected, one by one.
         */

        set_curr_pdir(curr_pi->pdir);
    }

    enable_preemption();

    if (vfork) {

        /*
         * Call the scheduler to wait until the child dies or calls execve().
         * NOTE: we won't be woken up by a signal here, see signal.c.
         */
        schedule();

        /*
         * If we're past schedule() then the vfork-completion code in
         * process.c cleared vfork_stopped and ended our sleep.
         */
        ASSERT(!curr->vfork_stopped);

        /* Check that the child died or called execve() */
        ASSERT(
            (child->pi->did_call_execve && !child->pi->vforked) ||
            atomic_load(&child->state) == TASK_STATE_ZOMBIE
        );
    }

    return child->tid;


oom_case:

    rc = -ENOMEM;

    if (child) {

        /*
         * The new process never ran: undo what allocate_new_process() did. A
         * vforked process only borrows the mappings info and the lock on the
         * executable of its parent.
         */
        if (vfork)
            vforked_child_transfer_dispose_mi(child->pi);
        else if (child->pi->elf)
            release_subsys_flock(child->pi->elf);

        atomic_store(&child->state, TASK_STATE_ZOMBIE);
        free_common_task_allocs(child);
        free_task(child);
    }

    /* NULL for a vfork(): freeing the process does not destroy its pdir */
    if (new_pdir)
        pdir_destroy(new_pdir);

out:
    enable_preemption();
    return rc;
}
