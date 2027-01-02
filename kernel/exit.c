/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/mod_tracing.h>

#include <tilck_gen_headers/config_debug.h>
#include <tilck/common/basic_defs.h>

#include <tilck/kernel/process.h>
#include <tilck/kernel/process_int.h>
#include <tilck/kernel/tty.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/paging_hw.h>
#include <tilck/kernel/process_mm.h>
#include <tilck/kernel/debug_utils.h>

#include <tilck/mods/tracing.h>

static void
task_free_all_kernel_allocs(struct task *ti)
{
    while (ti->kallocs_tree_root != NULL) {

        /* Save a pointer to the alloc object on the stack */
        struct kernel_alloc *alloc = ti->kallocs_tree_root;

        /* Free the allocated chunk */
        kfree2(alloc->vaddr, alloc->size);

        /* Remove the kernel_alloc elem from the tree */
        bintree_remove_ptr(&ti->kallocs_tree_root,
                           alloc,
                           struct kernel_alloc,
                           node,
                           vaddr);

        /* Free the kernel_alloc object itself */
        kfree_obj(alloc, struct kernel_alloc);
    }
}

static void init_terminated(struct task *ti, int exit_code, int term_sig)
{
    if (DEBUG_QEMU_EXIT_ON_INIT_EXIT)
        debug_qemu_turn_off_machine();

    if (!term_sig)
        panic("Init exited with code: %d\n", exit_code);
    else
        panic("Init terminated by signal %s[%d]\n",
              get_signal_name(term_sig), term_sig);
}

static struct process *get_child_reaper(struct process *pi)
{
    struct task *child_reaper = get_task(1); /* init */

    /* TODO: support prctl(PR_SET_CHILD_SUBREAPER) */
    ASSERT(!is_preemption_enabled());

    VERIFY(child_reaper != NULL);
    return child_reaper->pi;
}

static void
handle_children_of_dying_process(struct task *ti)
{
    struct task *pos, *temp;
    struct process *pi = ti->pi;
    struct process *child_reaper = get_child_reaper(pi);

    list_for_each(pos, temp, &pi->children, siblings_node) {

        list_remove(&pos->siblings_node);
        list_add_tail(&child_reaper->children, &pos->siblings_node);

        pos->pi->parent_pid = child_reaper->pid;

        if (pi->sa_handlers[SIGCHLD - 1] == SIG_IGN)
            pos->pi->automatic_reaping = true;

        if (atomic_load(&pos->state) == TASK_STATE_ZOMBIE) {

            /*
             * Corner case: the dying task had already dead children which it
             * did not wait for. Their exit code couldn't be retrieved by the
             * nearest reaper (init) because their parent was still alive when
             * they died. But now, they also have to be waited by the nearest
             * reaper, along with their parent.
             */

            wake_up_tasks_waiting_on(pos, task_died);
        }
    }
}

/*
 * The callbacks that a task wants at its exit: the list is ti->on_exit.
 *
 * No lock protects it, because nothing is shared. The three functions below
 * are the only code that knows this type, and each of them works on the list
 * of the current task: a task adds a callback to its own list, removes one from
 * it and, in terminate_process(), calls them all, with the preemption enabled
 * and with its files closed already. No pointer to the list or to one of its
 * objects gets out of here, so no other task can reach them, and a task that is
 * not running does not change its list. An interrupt handler runs over a task
 * that might be in the middle of one of these functions: it must not call them.
 */
struct on_task_exit_cb {
    struct list_node node;
    void (*cb)(struct task *);
};

int
register_on_task_exit_cb(void (*cb)(struct task *))
{
    struct task *ti = get_curr_task();
    struct on_task_exit_cb *obj;

    ASSERT(!in_irq());
    ASSERT(!is_kernel_thread(ti)); /* its callbacks would never be called */

    if (!(obj = kalloc_obj(struct on_task_exit_cb)))
        return -ENOMEM;

    list_node_init(&obj->node);
    obj->cb = cb;

    list_add_tail(&ti->on_exit, &obj->node);
    return 0;
}

int
unregister_on_task_exit_cb(void (*cb)(struct task *))
{
    struct task *ti = get_curr_task();
    struct on_task_exit_cb *pos, *tmp;

    ASSERT(!in_irq());

    list_for_each(pos, tmp, &ti->on_exit, node) {
        if (pos->cb == cb) {
            list_remove(&pos->node);
            return 0;
        }
    }

    return -ENOENT;
}

static void
call_on_task_exit_callbacks(void)
{
    struct task *ti = get_curr_task();
    struct on_task_exit_cb *pos, *tmp;

    list_for_each(pos, tmp, &ti->on_exit, node) {
        pos->cb(ti);
        kfree_obj(pos, struct on_task_exit_cb);
    }
}

/*
 * Note: we HAVE TO make this function NO_INLINE otherwise clang in release
 * builds generates code that is incompatible with asm hacks changing both
 * the stack pointer and the frame pointer. It is worth mentioning that even
 * copying the whole stack to a new place is still not enough for clang.
 * Therefore, the simplest and reliable thing we can do is just to make the
 * following function be non-inlineable and take no arguments.
 */
NORETURN static NO_INLINE void
switch_stack_and_reschedule(void)
{
    /* WARNING: DO NOT USE ANY STACK VARIABLES HERE */
    ASSERT_CURR_TASK_STATE(TASK_STATE_ZOMBIE);

    /* WARNING: the following call discards the whole stack! */
    switch_to_initial_kernel_stack();

    /* Run the scheduler */
    do_schedule();

    /* Reassure the compiler that we won't return */
    NOT_REACHED();
}


/*
 * The current process leaves its address space, because it's ending. From now
 * on it has the page directory of the kernel, as the kernel threads: it can
 * sleep and be preempted as before, but there is no user memory to access.
 *
 * Returns the address space, that the caller has to free, or NULL if it belongs
 * to somebody else: a vforked child is in the one of its parent.
 */
static struct mappings_info *
leave_address_space(void)
{
    struct process *const pi = get_curr_proc();
    struct mappings_info *mi = NULL;

    /* One step for the scheduler: a switch to this task loads `pi->pdir` */
    disable_preemption();
    {
        if (pi->vforked)
            vforked_child_transfer_dispose_mi(pi);
        else
            mi = pi->mi;

        pi->mi = NULL;
        pi->pdir = get_kernel_pdir();
        set_curr_pdir(pi->pdir);
    }
    enable_preemption();
    return mi;
}

/* The terminals that the current process, which is ending, leaves to others */
static void
restore_terminal_modes(struct process *pi, int term_sig)
{
    /*
     * A terminal in graphics mode shows no text, not even the echo, and nobody
     * can switch to another one with ALT + Fn. So, it's in that mode as long as
     * the process that wanted that is alive: no matter how that ends, or how it
     * was drawing on the screen.
     *
     * NOTE: that's a special Tilck-only behavior. On Linux, the terminal stays
     * in graphics mode, and who sits in front of the machine needs the Magic
     * SysRq keys or a remote connection to use it again.
     */
    if (pi->graphics_tty)
        tty_restore_kd_text_mode(pi->graphics_tty);

    if (term_sig) {

        /*
         * The process has been killed. It makes sense to perform some
         * additional actions, in order to preserve the system in a
         * healthy state.
         */

        if (pi->mediumraw_tty)
            tty_set_medium_raw_mode(pi->mediumraw_tty, false);
    }
}

/*
 * NOTE: this code ASSUMES that user processes have a _single_ thread:
 *
 *    process = task = thread
 *
 * TODO: re-design this function when thread support is introduced.
 *
 * NOTE: the kernel "process" has multiple threads (kthreads), but they cannot
 * be signalled nor killed.
 */
void terminate_process(int exit_code, int term_sig)
{
    struct task *const ti = get_curr_task();
    struct process *const pi = ti->pi;
    struct task *parent;
    const bool vforked = pi->vforked;
    DEBUG_ONLY(
        enum task_state state = (enum task_state)atomic_load(&ti->state)
    );

    ASSERT(state != TASK_STATE_ZOMBIE);
    ASSERT(!is_kernel_thread(ti));
    ASSERT(is_preemption_enabled());

    /* This can be a system call that doesn't return */
    ASSERT(!ti->held_handles);
    ASSERT(!lock_rank_is_any_held());

    if (term_sig)
        trace_task_killed(term_sig);

    disable_preemption();

    /*
     * If a stop signal came before this point, the parent has been told that we
     * are stopped. Therefore, stop before going on: it's as if the signal had
     * come just before the exit. One that comes after this critical section
     * finds a dying task, and it does nothing.
     */
    if (UNLIKELY(ti->stop_pending))
        stop_curr_task();

    if (ti->wobj.type != WOBJ_NONE) {

        /*
         * If the task has been waiting on something, we have to reset its wobj
         * and remove its pointer from the target object's wait_list.
         */

        wait_obj_reset(&ti->wobj);
    }

    /*
     * Sleep-based wake-up timers work without the wait_obj mechanism: we have
     * to cancel any potential wake-up timer as well.
     */
    task_cancel_wakeup_timer(ti);

    /* Here we can either be RUNNABLE (if ti->wobj was set) or RUNNING */
    ASSERT(state == TASK_STATE_RUNNING || state == TASK_STATE_RUNNABLE);

    /* Drop the any pending signals and prevent new from being enqueued */
    drop_all_pending_signals(ti);
    ASSERT(!is_task_stopped(ti));
    ti->dying = true;

    /*
     * What belongs to this process alone goes away here, with the preemption
     * enabled: the memory can be a lot, and to close a file can take a while.
     * For everybody else the process is still alive. Nobody waits for any of
     * this, and no signal can interrupt it, as we are dying.
     *
     * The memory goes first, as others might need it. The mappings of files
     * have their own references to them: they don't need our handles.
     */
    enable_preemption();
    {
        struct mappings_info *const mi = leave_address_space();

        if (mi)
            destroy_address_space(mi);

        close_all_handles(pi);
        call_on_task_exit_callbacks();
        task_free_all_kernel_allocs(ti);
        restore_terminal_modes(pi, term_sig);
    }
    disable_preemption();

    /* OK, from now on the preemption won't be enabled until the end */
    task_change_state(ti, TASK_STATE_ZOMBIE);
    ti->wstatus = (u16)EXITCODE(exit_code, term_sig);
    parent = get_task(pi->parent_pid);

    if (LIKELY(ti->tid != 1)) {

        /* If it's the leader of a session, the terminal is free after this */
        tty_on_process_exit();

        /* This looks at the children: they must still have us as parent */
        hangup_orphaned_groups();

        /*
         * What if the dying task has any children? We have to set their parent
         * to init (pid 1) or to the nearest child subreaper, once that is
         * supported.
         */

        handle_children_of_dying_process(ti);

    } else {

        /* The dying task is PID 1, init */
        init_terminated(ti, exit_code, term_sig);
    }

    /* Wake-up all the tasks waiting on this specific task to exit */
    wake_up_tasks_waiting_on(ti, task_died);

    if (vforked) {
        unblock_parent_of_vforked_child(pi);
    }

    if (parent) {
        if (parent->pi->sa_handlers[SIGCHLD - 1] == SIG_IGN)
            pi->automatic_reaping = true;
    }

    switch_stack_and_reschedule();
}
