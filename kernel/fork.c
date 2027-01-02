/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>

#include <tilck/kernel/process.h>
#include <tilck/kernel/process_int.h>
#include <tilck/kernel/process_mm.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/signal.h>
#include <tilck/kernel/test/fork.h>

/*
 * The new process got the table of the descriptors, and their flags, with the
 * copy of its parent's struct process. So, it has the same open files: here,
 * each of its descriptors gets a reference of its own. That cannot fail.
 */
STATIC void fork_retain_all_handles(struct process *pi)
{
    for (u32 i = 0; i < KRN_MAX_HANDLES; i++) {
        if (pi->handles[i])
            vfs_retain_handle(pi->handles[i]);
    }
}

/*
 * Returns child's pid. The child has the registers of its parent, except for
 * the user stack pointer when `child_sp` is not 0.
 *
 * First the address space of the child, if it needs one: its copy can take
 * long, and the preemption is enabled meanwhile. Then all the rest, in a single
 * step: the child is made from what the parent is at that point, and only then
 * the others can see it. See fork_signals_begin() for the signals of a group.
 *
 * From when the preemption is enabled again, `child` cannot be used anymore: it
 * can run and end before us and, if we ignore SIGCHLD, nobody waits for it. Its
 * struct task goes away with its last task switch.
 */
int do_fork(regs_t *user_regs, bool vfork, ulong child_sp)
{
    struct task *const curr = get_curr_task();
    struct process *const curr_pi = curr->pi;
    struct mappings_info *new_mi = NULL;
    struct task *child;
    int pid, rc;

    ASSERT_TASK_STATE(atomic_load(&curr->state), TASK_STATE_RUNNING);

    /*
     * Nobody can change our descriptors, from the copy of their table until the
     * child has its references, nor our address space, until the child has its
     * copy. The locks come first, as we might have to wait for another thread,
     * that is in the middle of a change.
     */
    kmutex_lock(&curr_pi->fslock);
    kmutex_lock(&curr_pi->mi->layout_lock);

    if (!vfork) {
        fork_signals_begin(curr_pi);
        new_mi = duplicate_address_space(curr_pi->mi);
    }

    disable_preemption();

    if (!vfork && !new_mi) {
        rc = -ENOMEM;
        goto fail;
    }

    /*
     * Somebody is ending us, or is about to stop everybody: no child. It's as
     * if that had come before the fork().
     */
    if (is_sigkill_pending(curr) || in_kernel_shutdown()) {
        rc = -EINTR;
        goto fail;
    }

    if ((pid = create_new_pid()) < 0) {
        rc = -EAGAIN;
        goto fail;
    }

    child = allocate_new_process(curr, pid, vfork ? curr_pi->mi : new_mi);

    if (!child) {
        rc = -ENOMEM;
        goto fail;
    }

    /* Child's kernel stack must be set */
    ASSERT(child->kernel_stack != NULL);

    atomic_store(&child->state, TASK_STATE_RUNNABLE);
    child->running_in_kernel = 0;
    task_info_reset_kernel_stack(child);

    ASSERT(curr == get_curr_task());
    ASSERT(curr->state_regs != NULL);

    child->state_regs--; // make room for a regs_t struct in child's stack
    *child->state_regs = *user_regs; // copy parent's regs_t
    set_return_register(child->state_regs, 0);

    if (child_sp)
        regs_set_usersp(child->state_regs, child_sp);

    // Make the parent to get child's pid as return value.
    set_return_register(user_regs, (ulong) child->tid);

    /* We cannot fail anymore. A vfork() must not sleep with the locks held */
    fork_retain_all_handles(child->pi);
    kmutex_unlock(&curr_pi->mi->layout_lock);
    kmutex_unlock(&curr_pi->fslock);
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

        fork_signals_end(curr_pi, child);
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
         * process.c cleared vfork_stopped and ended our sleep. There, it's the
         * child itself that checks that it has left our address space.
         */
        ASSERT(!curr->vfork_stopped);
    }

    return pid;

fail:

    if (!vfork)
        fork_signals_end(curr_pi, NULL);

    enable_preemption();
    kmutex_unlock(&curr_pi->mi->layout_lock);
    kmutex_unlock(&curr_pi->fslock);

    if (new_mi)
        destroy_address_space(new_mi);

    return rc;
}
