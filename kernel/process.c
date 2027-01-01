/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_debug.h>
#include <tilck_gen_headers/mod_debugpanel.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/string_util.h>
#include <tilck/common/unaligned.h>

#include <tilck/kernel/process.h>
#include <tilck/kernel/process_mm.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/list.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/user.h>
#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/fs/vfs.h>
#include <tilck/kernel/paging_hw.h>
#include <tilck/kernel/process_int.h>

#include <sys/prctl.h>        // system header

STATIC_ASSERT(IS_PAGE_ALIGNED(KERNEL_STACK_SIZE));
STATIC_ASSERT(IS_PAGE_ALIGNED(ARGS_COPYBUF_SIZE));

#define ISOLATED_STACK_HI_VMEM_SPACE   (KERNEL_STACK_SIZE + (2 * PAGE_SIZE))

static void *alloc_kernel_isolated_stack(struct process *pi)
{
    void *vaddr_in_block;
    void *block_vaddr;
    void *direct_va;
    ulong direct_pa;
    size_t count;

    ASSERT(pi->pdir != NULL);

    direct_va = kzmalloc(KERNEL_STACK_SIZE);

    if (!direct_va)
        return NULL;

    direct_pa = LIN_VA_TO_PA(direct_va);
    block_vaddr = hi_vmem_reserve(ISOLATED_STACK_HI_VMEM_SPACE);

    if (!block_vaddr) {
        kfree2(direct_va, KERNEL_STACK_SIZE);
        return NULL;
    }

    vaddr_in_block = (void *)((ulong)block_vaddr + PAGE_SIZE);

    count = map_pages(get_kernel_pdir(),
                      vaddr_in_block,
                      direct_pa,
                      KERNEL_STACK_PAGES,
                      PAGING_FL_RW);

    if (count != KERNEL_STACK_PAGES) {
        unmap_pages(get_kernel_pdir(), vaddr_in_block, count, false);
        hi_vmem_release(block_vaddr, ISOLATED_STACK_HI_VMEM_SPACE);
        kfree2(direct_va, KERNEL_STACK_SIZE);
        return NULL;
    }

    return vaddr_in_block;
}

static void
free_kernel_isolated_stack(struct process *pi, void *vaddr_in_block)
{
    void *block_vaddr = (void *)((ulong)vaddr_in_block - PAGE_SIZE);
    ulong direct_pa = get_mapping(get_kernel_pdir(), vaddr_in_block);
    void *direct_va = PA_TO_LIN_VA(direct_pa);

    unmap_pages(get_kernel_pdir(), vaddr_in_block, KERNEL_STACK_PAGES, false);
    hi_vmem_release(block_vaddr, ISOLATED_STACK_HI_VMEM_SPACE);
    kfree2(direct_va, KERNEL_STACK_SIZE);
}


/*
 * The buffers of a task that runs system calls, in one allocation: a page for
 * its misc_buf, then its args_copybuf. A power of two pages, the size of the
 * kmalloc block that holds them.
 */
#define TASK_BUFS_PAGES                   (1 + USER_ARGS_PAGE_COUNT)
#define TASK_BUFS_SIZE                    (TASK_BUFS_PAGES * PAGE_SIZE)

STATIC_ASSERT(
    TASK_BUFS_PAGES ==  2     ||
    TASK_BUFS_PAGES ==  4     ||
    TASK_BUFS_PAGES ==  8     ||
    TASK_BUFS_PAGES == 16     ||
    TASK_BUFS_PAGES == 32     ||
    TASK_BUFS_PAGES == 64
);

static void alloc_kernel_stack(struct task *ti)
{
    if (KRN_STACK_ISOLATION) {
        ti->kernel_stack = alloc_kernel_isolated_stack(ti->pi);
    } else {
        ti->kernel_stack = kzmalloc(KERNEL_STACK_SIZE);
    }
}

static void free_kernel_stack(struct task *ti)
{
    if (KRN_STACK_ISOLATION) {
        free_kernel_isolated_stack(ti->pi, ti->kernel_stack);
    } else {
        kfree2(ti->kernel_stack, KERNEL_STACK_SIZE);
    }
}

/*
 * How many bytes are left on the kernel stack in use? That's the stack of the
 * current task or, during the boot and in the last steps of a task that exits,
 * the initial one. The stack pointer alone is not enough to know that, because
 * a stack is not aligned to its size: an isolated one begins one page after the
 * beginning of its block, and the initial one is just aligned to a page.
 */
ulong get_rem_stack(void)
{
    const ulong sp = get_stack_ptr();
    const ulong init_stack = (ulong)kernel_initial_stack;
    struct task *const curr = get_curr_task();

    /* In the first steps of the boot there is no task yet: printk() is used */
    const ulong task_stack = curr ? (ulong)curr->kernel_stack : 0;

    if (task_stack && IN_RANGE(sp, task_stack, task_stack + KERNEL_STACK_SIZE))
        return sp - task_stack;

    ASSERT(IN_RANGE(sp, init_stack, init_stack + KERNEL_STACK_SIZE));
    return sp - init_stack;
}

static bool do_common_task_allocs(struct task *ti, bool alloc_bufs)
{
    alloc_kernel_stack(ti);

    if (!ti->kernel_stack)
        return false;

    if (alloc_bufs) {

        ti->misc_buf = kmalloc(TASK_BUFS_SIZE);

        if (!ti->misc_buf) {
            free_kernel_stack(ti);
            return false;
        }

        ti->args_copybuf = (void *)((ulong)ti->misc_buf + PAGE_SIZE);
    }
    return true;
}

void process_free_mappings_info(struct process *pi)
{
    if (pi->mi) {
        free_mappings_info(pi->mi);
        pi->mi = NULL;
    }
}

void free_common_task_allocs(struct task *ti)
{
    struct process *pi = ti->pi;
    process_free_mappings_info(pi);

    free_kernel_stack(ti);
    kfree2(ti->misc_buf, TASK_BUFS_SIZE);

    ti->misc_buf = NULL;
    ti->args_copybuf = NULL;
    ti->kernel_stack = NULL;
}

void free_mem_for_zombie_task(struct task *ti)
{
    ASSERT_TASK_STATE(atomic_load(&ti->state), TASK_STATE_ZOMBIE);

#if DEBUG_CHECKS
    if (ti == get_curr_task()) {
        volatile ulong stack_var = 123;
        if (!IN_RANGE((ulong)&stack_var & PAGE_MASK,init_st_begin,init_st_end))
            panic("free_mem_for_zombie_task() called w/o switch "
                  "to initial stack");
    }
#endif

    free_common_task_allocs(ti);

    if (ti->pi->automatic_reaping || is_kernel_thread(ti)) {
        /*
         * The SIGCHLD signal has been EXPLICITLY ignored by the parent or this
         * is a kernel thread and we don't do any reaping.
         */
        remove_task(ti);
    }
}

void init_task_lists(struct task *ti)
{
    bintree_node_init(&ti->tree_by_tid_node);
    bintree_node_init(&ti->runnable_tree_node);
    list_node_init(&ti->siblings_node);

    list_init(&ti->tasks_waiting_list);
    list_init(&ti->on_exit);
    bzero(&ti->wobj, sizeof(struct wait_obj));

    /*
     * A new task has no temporary allocations. The child of a fork() starts as
     * a copy of its parent: the ones of the parent, if any, are not its own.
     */
    ti->kallocs_tree_root = NULL;

    ktimer_init(&ti->primary_timer,
                task_primary_timer_fire,
                NULL,
                KTIMER_MODE_IRQ);
}

void init_process_lists(struct process *pi)
{
    list_init(&pi->children);
    kmutex_init(&pi->fslock, KMUTEX_FL_RECURSIVE, LRANK_FD_TABLE);
    preempt_lock_init(&pi->signals_lock, LRANK_SIGNALS);
}

struct task *
allocate_new_process(struct task *parent, int pid, pdir_t *new_pdir)
{
    struct task_and_process *tp;
    struct process *pi, *parent_pi = parent->pi;
    struct task *ti = NULL;
    bool common_allocs = false;
    bool arch_fields = false;

    if (UNLIKELY(!(tp = kalloc_obj(struct task_and_process))))
        goto oom_case;

    ti = &tp->main_task_obj;
    pi = &tp->process_obj;

    /* The first process (init) has as parent == kernel_process */
    ASSERT(parent != NULL);

    memcpy(ti, parent, sizeof(struct task));
    memcpy(pi, parent_pi, sizeof(struct process));

    /*
     * The pointers just copied are to objects of the parent. The ones that the
     * error path below follows start over: from now on, each of them is either
     * NULL or it points to something that belongs to the new process.
     */
    ti->pi = pi;
    pi->mi = NULL;
    pi->elf = NULL;
    pi->cwd.fs = NULL;

    if (MOD_debugpanel) {

        if (UNLIKELY(!(pi->debug_cmdline = kzmalloc(PROCESS_CMDLINE_BUF_SIZE))))
            goto oom_case;

        if (parent_pi->debug_cmdline) {
            memcpy(pi->debug_cmdline,
                   parent_pi->debug_cmdline,
                   PROCESS_CMDLINE_BUF_SIZE);
        }
    }

    pi->parent_pid = parent_pi->pid;
    pi->pdir = new_pdir;
    atomic_store(&pi->ref_count, 1);
    pi->pid = pid;
    pi->did_call_execve = false;
    pi->mediumraw_tty = NULL;     /* that's the parent's doing, not ours */
    pi->graphics_tty = NULL;      /* the same */
    pi->automatic_reaping = false;
    pi->vforked = false;

    if (new_pdir != parent_pi->pdir) {

        if (parent_pi->mi) {
            if (UNLIKELY(!(pi->mi = duplicate_mappings_info(pi,parent_pi->mi))))
                goto oom_case;
        }

        if (parent_pi->elf) {
            retain_subsys_flock(parent_pi->elf);
            pi->elf = parent_pi->elf;
        }

    } else {
        pi->vforked = true;
    }

    ti->tid = pid;
    ti->is_main_thread = true;
    ti->timer_ready = false;
    ti->wstatus = 0;
    ti->stop_pending = false; /* a stop sent to the parent is the parent's */
    lock_rank_reset_task(ti); /* the parent holds its locks, not the child */

    /*
     * From fork(2):
     *    The child's set of pending signals is initially empty.
     *
     * From sigpending(2):
     *    A child created via fork(2) initially has an empty pending signal
     *    set; the pending signal set is preserved across an execve(2).
     */
    drop_all_pending_signals(ti);

    /* Reset sched ticks in the new process */
    bzero(&ti->ticks, sizeof(ti->ticks));

    /* Copy parent's `cwd` while retaining the `fs` and the inode obj */
    process_set_cwd2_nolock_raw(pi, &parent_pi->cwd);

    if (UNLIKELY(!(common_allocs = do_common_task_allocs(ti, true))))
        goto oom_case;

    if (UNLIKELY(!(arch_fields = arch_specific_new_task_setup(ti, parent))))
        goto oom_case;

    arch_specific_new_proc_setup(pi, parent_pi); // NOTE: cannot fail
    init_task_lists(ti);
    init_process_lists(pi);
    list_add_tail(&parent_pi->children, &ti->siblings_node);

    if (pi->vforked) {

        /*
         * Until it calls execve() or exits, a vforked process uses these two
         * objects of its parent, without owning them: we can point to them only
         * now that we cannot fail anymore.
         */
        pi->mi = parent_pi->mi;
        pi->elf = parent_pi->elf;
    }

    pi->proc_tty = parent_pi->proc_tty;
    fork_vruntime_handoff(ti);
    return ti;

oom_case:

    if (ti) {

        if (arch_fields)
            arch_specific_free_task(ti);

        if (common_allocs)
            free_common_task_allocs(ti);

        if (pi->cwd.fs) {
            vfs_release_inode_at(&pi->cwd);
            release_obj(pi->cwd.fs);
        }

        process_free_mappings_info(pi);

        if (pi->elf)
            release_subsys_flock(pi->elf);

        if (MOD_debugpanel && pi->debug_cmdline)
            kfree2(pi->debug_cmdline, PROCESS_CMDLINE_BUF_SIZE);

        kfree_obj((void *)ti, struct task_and_process);
    }

    return NULL;
}

struct task *allocate_new_thread(struct process *pi, int tid, bool alloc_bufs)
{
    struct task *process_task;
    struct task *ti;

    ASSERT(pi != NULL);
    process_task = get_process_task(pi);

    if (!(ti = kzalloc_obj(struct task)))
        return NULL;

    ti->pi = pi;

    if (!do_common_task_allocs(ti, alloc_bufs)) {
        /* It has already freed what it allocated */
        kfree_obj(ti, struct task);
        return NULL;
    }

    ti->tid = tid;
    ti->is_main_thread = false;

    init_task_lists(ti);
    arch_specific_new_task_setup(ti, process_task);
    fork_vruntime_handoff(ti);
    return ti;
}

static void free_process_int(struct process *pi)
{
    ASSERT(get_ref_count(pi) > 0);

    if (LIKELY(pi->cwd.fs != NULL)) {

        /*
         * When we change the current directory or when we fork a process, we
         * set a new value for the struct vfs_path pi->cwd which has its inode
         * retained as well as its owning fs. Here we have to release those
         * ref-counts.
         */

        vfs_release_inode_at(&pi->cwd);
        release_obj(pi->cwd.fs);
    }

    if (release_obj(pi) == 0) {

        if (MOD_debugpanel)
            kfree2(pi->debug_cmdline, PROCESS_CMDLINE_BUF_SIZE);

        arch_specific_free_proc(pi);
        kfree_obj((void *)get_process_task(pi), struct task_and_process);
    }
}

void free_task(struct task *ti)
{
    ASSERT_TASK_STATE(atomic_load(&ti->state), TASK_STATE_ZOMBIE);
    arch_specific_free_task(ti);

    ASSERT(!ti->kernel_stack);
    ASSERT(!ti->misc_buf);
    ASSERT(!ti->args_copybuf);

    list_remove(&ti->siblings_node);

    if (is_main_thread(ti))
        free_process_int(ti->pi);
    else
        kfree_obj(ti, struct task);
}

/*
 * Memory that the kernel needs for the current task until the end of a system
 * call, and that has to be freed also when the task ends in the middle of it:
 * terminate_process() frees what is left in ti->kallocs_tree_root.
 *
 * No lock protects that tree, because nothing is shared. A task allocates and
 * frees for itself only, and it is the task itself that ends in
 * terminate_process(): no other task has a pointer to the tree or to one of
 * its objects, and a task that is not running does not change its tree. The
 * child of a fork() starts with an empty tree: see init_task_lists(). The
 * two functions below never leave in the tree an object that is half made, nor
 * one whose memory is free: an object gets in as the last step, and gets out
 * as the first one. An interrupt handler runs over a task that might be in the
 * middle of one of them: it must not call them.
 */
void *task_temp_kernel_alloc(size_t size)
{
    struct task *curr = get_curr_task();
    struct kernel_alloc *alloc;
    void *ptr;

    ASSERT(!in_irq());

    if (!(ptr = kmalloc(size)))
        return NULL;

    if (!(alloc = kzalloc_obj(struct kernel_alloc))) {
        kfree2(ptr, size);
        return NULL;
    }

    bintree_node_init(&alloc->node);
    alloc->vaddr = ptr;
    alloc->size = size;

    bintree_insert_ptr(&curr->kallocs_tree_root,
                       alloc,
                       struct kernel_alloc,
                       node,
                       vaddr);

    return ptr;
}

void task_temp_kernel_free(void *ptr)
{
    struct task *curr = get_curr_task();
    struct kernel_alloc *alloc;

    ASSERT(!in_irq());

    if (!ptr)
        return;

    alloc = bintree_find_ptr(curr->kallocs_tree_root,
                             ptr,
                             struct kernel_alloc,
                             node,
                             vaddr);

    ASSERT(alloc != NULL);

    bintree_remove_ptr(&curr->kallocs_tree_root,
                       alloc,
                       struct kernel_alloc,
                       node,
                       vaddr);

    kfree2(alloc->vaddr, alloc->size);
    kfree_obj(alloc, struct kernel_alloc);
}

void set_kernel_process_pdir(pdir_t *pdir)
{
    kernel_process_pi->pdir = pdir;
}


/*
 * ***************************************************************
 *
 * SYSCALLS
 *
 * ***************************************************************
 */

mode_t sys_umask(mode_t mask)
{
    struct process *pi = get_curr_proc();
    mode_t old = pi->umask;

    pi->umask = mask & 0777;
    return old;
}

int sys_getpid(void)
{
    return get_curr_proc()->pid;
}

int sys_gettid(void)
{
    return get_curr_task()->tid;
}

int kthread_join(int tid, bool ignore_signals)
{
    struct task *ti;
    int rc = 0;
    struct task *curr = get_curr_task();

    ASSERT(is_preemption_enabled());
    preempt_lock_acquire(&tasks_lock);

    while ((ti = get_task(tid))) {

        if (pending_signals()) {

            wait_obj_reset(&curr->wobj);

            if (!ignore_signals) {
                rc = -EINTR;
                break;
            }
        }

        prepare_to_wait_on(WOBJ_TASK,
                           TO_PTR(ti->tid),
                           NO_EXTRA,
                           &ti->tasks_waiting_list);

        /* The thread can end only after we sleep: to end, it needs the CPU */
        preempt_lock_sleep(&tasks_lock);
    }

    preempt_lock_release(&tasks_lock);
    return rc;
}

int kthread_join_all(const int *tids, size_t n, bool ignore_signals)
{
    int rc = 0;

    for (size_t i = 0; i < n; i++) {

        rc = kthread_join(tids[i], ignore_signals);

        if (rc)
            break;
    }

    return rc;
}

void
unblock_parent_of_vforked_child(struct process *pi)
{
    struct task *parent;

    ASSERT(!is_preemption_enabled());
    ASSERT(pi->vforked);
    parent = get_task(pi->parent_pid);

    ASSERT(parent != NULL);
    ASSERT(atomic_load(&parent->state) == TASK_STATE_SLEEPING);
    ASSERT(parent->vfork_stopped);

    parent->vfork_stopped = false;
    task_end_sleep(parent);
}

void
vforked_child_transfer_dispose_mi(struct process *pi)
{
    struct task *const parent = get_task(pi->parent_pid);
    struct user_mapping *um;

    ASSERT(pi->vforked);
    ASSERT(parent != NULL);
    ASSERT(parent->pi->mi == pi->mi);

    /*
     * A vforked child shares its parent's address space (the same pdir) and the
     * very same mappings_info object: pi->mi was copied by-pointer from the
     * parent in allocate_new_process(). Now that `mi` is allocated
     * unconditionally, the parent always owns one, so there is nothing to hand
     * back: we just detach our (shared) reference and leave the object owned by
     * the parent. This makes process_free_mappings_info() a no-op for us.
     *
     * The mappings that we created stay in that address space, so from now on
     * they are of our parent. The ones of files have their own reference to the
     * open file, so they don't need our descriptors.
     */

    list_for_each_ro(um, &pi->mi->mappings, pi_node) {
        if (um->pi == pi)
            um->pi = parent->pi;
    }

    pi->mi = NULL;
}

int sys_getppid(void)
{
    return get_curr_proc()->parent_pid;
}

/* create new session */
int sys_setsid(void)
{
    int rc = -EPERM;
    struct process *pi = get_curr_proc();

    preempt_lock_acquire(&tasks_lock);

    if (!sched_count_proc_in_group(pi->pid)) {
        pi->pgid = pi->pid;
        pi->sid = pi->pid;
        pi->proc_tty = NULL;
        rc = pi->sid;
    }

    preempt_lock_release(&tasks_lock);
    return rc;
}

int sys_getsid(int pid)
{
    struct process *pi;
    int ret = -ESRCH;

    if (!pid)
        return get_curr_proc()->sid;

    preempt_lock_acquire(&tasks_lock);
    {
        if ((pi = get_process(pid)))
            ret = pi->sid;
    }
    preempt_lock_release(&tasks_lock);
    return ret;
}

/*
 * Is `parent`, the parent of `pi`, in another group of the same session? If so,
 * it's a link: somebody who can care about the group of `pi`, as a shell does
 * with its jobs. As on Linux, init does not count.
 */
static bool
is_proc_group_link(struct process *parent, struct process *pi)
{
    return parent->pid != 1       &&
           parent->sid == pi->sid &&
           parent->pgid != pi->pgid;
}

struct proc_group_visit_ctx {

    int pgid;
    bool has_link;
};

static int proc_group_find_link(void *obj, void *arg)
{
    struct proc_group_visit_ctx *const ctx = arg;
    struct task *const ti = obj;
    struct process *const pi = ti->pi;
    struct process *parent;

    if (pi->pgid != ctx->pgid || atomic_load(&ti->state) == TASK_STATE_ZOMBIE)
        return 0;

    if (!(parent = get_process(pi->parent_pid)))
        return 0;

    if (atomic_load(&get_process_task(parent)->state) == TASK_STATE_ZOMBIE) {

        /*
         * A dead process cares about nobody. Only the process that is exiting
         * can see itself as the dead parent of somebody, and just until its
         * children get init as new parent. See hangup_orphaned_groups().
         */
        ASSERT(parent == get_curr_proc());
        return 0;
    }

    ctx->has_link = is_proc_group_link(parent, pi);
    return ctx->has_link; /* stop at the first link */
}

/*
 * Is the process group orphaned? That is, there's nobody who could care about
 * its processes if they get stopped: none of them has a parent that is a link.
 */
bool is_proc_group_orphaned(int pgid)
{
    struct proc_group_visit_ctx ctx = { .pgid = pgid, .has_link = false };

    preempt_lock_acquire(&tasks_lock);
    {
        iterate_over_tasks(&proc_group_find_link, &ctx);
    }
    preempt_lock_release(&tasks_lock);
    return !ctx.has_link;
}

/*
 * Did the group `pgid` have a link that goes away with the exit of `pi`? That
 * link was either the parent of `pi`, or `pi` itself for one of its children.
 * As on Linux, a dead child that nobody has waited for counts too.
 */
static bool did_exit_remove_link(struct process *pi, int pgid)
{
    struct process *const parent = get_process(pi->parent_pid);
    struct task *pos;

    if (pi->pgid == pgid && parent && is_proc_group_link(parent, pi))
        return true;

    list_for_each_ro(pos, &pi->children, siblings_node) {
        if (pos->pi->pgid == pgid && is_proc_group_link(pi, pos->pi))
            return true;
    }

    return false;
}

static int hangup_group_of_stopped_task(void *obj, void *arg)
{
    struct task *const ti = obj;
    struct process *const exiting = arg;
    const int pgid = ti->pi->pgid;

    if (!is_task_stopped(ti))
        return 0;

    ASSERT(!is_task_dying(ti));

    if (did_exit_remove_link(exiting, pgid) && is_proc_group_orphaned(pgid)) {

        /* After that, nobody is stopped in this group: we do it just once */
        send_signal_to_group(pgid, SIGHUP);
        send_signal_to_group(pgid, SIGCONT);
    }

    return 0;
}

/*
 * The current process is exiting: did that leave any process group orphaned,
 * with a stopped process in it? If so, nobody is left who would continue that
 * process. Therefore, as POSIX says, all the processes of the group get SIGHUP,
 * which tells them that they have been left alone and kills them by default,
 * and then SIGCONT, that makes them run and act on that.
 *
 * Called when the process is dead already, so that it's not a link any more,
 * but its children still have it as parent. Usually, no task is stopped and
 * all of this is just one walk of the tasks, no matter how many children the
 * process has.
 */
void hangup_orphaned_groups(void)
{
    ASSERT(in_currently_dying_task());
    iterate_over_tasks(&hangup_group_of_stopped_task, get_curr_proc());
}

/*
 * Can the current process change the process group of `pi`, which is itself or
 * one of its children? Return 0 or the error that setpgid() has to fail with.
 */
static int setpgid_check_target(struct process *pi)
{
    struct process *const curr_pi = get_curr_proc();

    if (pi != curr_pi) {

        if (pi->parent_pid != curr_pi->pid)
            return -ESRCH; /* not a child of ours */

        if (pi->sid != curr_pi->sid)
            return -EPERM;

        if (pi->did_call_execve)
            return -EACCES; /* it's not our program any more */
    }

    if (pi->pid == pi->sid)
        return -EPERM; /* the leader of a session cannot leave its group */

    return 0;
}

int sys_setpgid(int pid, int pgid)
{
    struct process *pi;
    int rc = -ESRCH;

    if (!pid)
        pid = get_curr_pid();

    if (!pgid)
        pgid = pid;

    if (pgid < 0)
        return -EINVAL;

    preempt_lock_acquire(&tasks_lock);
    {
        if ((pi = get_process(pid)))
            rc = setpgid_check_target(pi);

        /*
         * A process can always become the leader of its own group. Any other
         * group must exist, in the same session. All the processes of a group
         * are in one session, so it's enough to look at one of them.
         */
        if (!rc && pgid != pid && sched_get_session_of_group(pgid) != pi->sid)
            rc = -EPERM;

        if (!rc)
            pi->pgid = pgid;
    }
    preempt_lock_release(&tasks_lock);
    return rc;
}

int sys_getpgid(int pid)
{
    struct process *pi;
    int ret = -ESRCH;

    if (!pid)
        return get_curr_proc()->pgid;

    preempt_lock_acquire(&tasks_lock);
    {
        if ((pi = get_process(pid)))
            ret = pi->pgid;
    }
    preempt_lock_release(&tasks_lock);
    return ret;
}

int sys_getpgrp(void)
{
    return get_curr_proc()->pgid;
}

int sys_prctl(int option, ulong a2, ulong a3, ulong a4, ulong a5)
{
    // TODO: actually implement sys_prctl()

    switch (option) {

        case PR_SET_NAME:
            // printk("[TID: %d] PR_SET_NAME '%s'\n", get_curr_tid(), (void
            // *)a2); TODO: support PR_SET_NAME in prctl().
            return -EINVAL;

        case PR_GET_NAME:
            // TODO: support PR_GET_NAME in prctl().
            return -EINVAL;

        default:
            printk(
                "[TID: %d] Unknown prctl() option: %d\n",
                get_curr_tid(), option
            );
            return -EINVAL;
    }
}


int
setup_first_process(pdir_t *pdir, struct task **ti_ref)
{
    struct task *ti;
    struct process *pi;

    VERIFY(create_new_pid() == 1);

    if (!(ti = allocate_new_process(kernel_process, 1, pdir)))
        return -ENOMEM;

    pi = ti->pi;
    pi->pgid = 1;
    pi->sid = 1;
    pi->umask = 0022;
    atomic_store(&ti->state, TASK_STATE_RUNNING);
    add_task(ti);
    memcpy(pi->str_cwd, "/", 2);
    *ti_ref = ti;
    return 0;
}

void
finalize_usermode_task_setup(struct task *ti, regs_t *user_regs)
{
    ASSERT(!is_preemption_enabled());

    ASSERT_TASK_STATE(atomic_load(&ti->state), TASK_STATE_RUNNING);
    task_change_state(ti, TASK_STATE_RUNNABLE);

    ti->running_in_kernel = 0;
    ASSERT(ti->kernel_stack != NULL);

    task_info_reset_kernel_stack(ti);
    ti->state_regs--;             // make room for a regs_t struct in the stack
    *ti->state_regs = *user_regs; // copy the regs_t struct we prepared before
}

int setup_process(struct elf_program_info *pinfo,
                  struct task *ti,
                  const char *const *argv,
                  const char *const *env,
                  struct task **ti_ref,
                  regs_t *r)
{
    pdir_t *old_pdir;
    int rc = 0;
    u32 argv_elems = 0;
    u32 env_elems = 0;
    struct process *pi = NULL;
    struct mappings_info *old_mi = NULL;

    ASSERT(!is_preemption_enabled());

    *ti_ref = NULL;
    setup_usermode_task_regs(r, pinfo->entry, pinfo->stack);

    /* Switch to the new page directory (we're going to write on user's
     * stack) */
    old_pdir = get_curr_pdir();
    set_curr_pdir(pinfo->pdir);

    while (READ_PTR(&argv[argv_elems])) argv_elems++;
    while (READ_PTR(&env[env_elems])) env_elems++;

    if ((rc = push_args_on_user_stack(r, argv, argv_elems, env, env_elems)))
        goto err;

    if (UNLIKELY(!ti)) {

        /* Special case: applies only for `init`, the first process */

        if ((rc = setup_first_process(pinfo->pdir, &ti)))
            goto err;

        ASSERT(ti != NULL);
        pi = ti->pi;

    } else {

        /*
         * Common case: we're creating a new process using the data structures
         * and the PID from a forked child (the `ti` task).
         */

        pi = ti->pi;

        if (pi->vforked) {

            /*
             * In case of vforked processes, we cannot remove any mappings and
             * we need some special management for the mappings info object
             * (pi->mi).
             */
            vforked_child_transfer_dispose_mi(pi);

        } else {

            /* The files must not reach this address space anymore */
            unmap_all_file_mappings(pi);
            old_mi = pi->mi;

            ASSERT(old_pdir == pi->pdir);
            pdir_destroy(pi->pdir);

            if (pi->elf)
                release_subsys_flock(pi->elf);
        }

        pi->pdir = pinfo->pdir;
        old_pdir = NULL;

        /* NOTE: not calling arch_specific_free_task() */
        VERIFY(arch_specific_new_task_setup(ti, NULL));

        arch_specific_free_proc(pi);
        arch_specific_new_proc_setup(pi, NULL);
    }

    /*
     * Commit the base mappings built during the ELF load to the process. The
     * ones of the old program, if they were its own, are for the caller to free
     * with the preemption enabled: that might close some files.
     */
    pi->mi = pinfo->mi;
    pinfo->mi = old_mi;

    /* Now that pi is known, point the base mappings back at it */
    {
        struct user_mapping *um;

        list_for_each_ro(um, &pi->mi->mappings, pi_node)
            um->pi = pi;
    }

    pi->elf = pinfo->lf;
    *ti_ref = ti;
    return 0;

err:
    ASSERT(rc != 0);

    if (old_pdir) {
        set_curr_pdir(old_pdir);
        pdir_destroy(pinfo->pdir);
        free_mappings_info(pinfo->mi);

        if (pinfo->lf)
            release_subsys_flock(pinfo->lf);
    }

    return rc;
}

/* Where the kernel stack of a task begins: there, the stack is empty */
ulong task_get_kernel_stack_top(struct task *ti)
{
    const ulong last = (ulong)ti->kernel_stack + KERNEL_STACK_SIZE - 1;
    return last & POINTER_ALIGN_MASK;
}

void task_info_reset_kernel_stack(struct task *ti)
{
    ti->state_regs = TO_PTR(task_get_kernel_stack_top(ti));
}

void kthread_exit(void)
{
    /*
     * WARNING: DO NOT USE ANY STACK VARIABLES HERE.
     *
     * The call to switch_to_initial_kernel_stack() will mess-up your whole
     * stack (but that's what it is supposed to do). In this function, only
     * global variables can be accessed.
     *
     * This function gets called automatically when a kernel thread function
     * returns, but it can be called manually as well at any point.
     */
    ASSERT(!lock_rank_is_any_held());
    disable_preemption();

    wake_up_tasks_waiting_on(get_curr_task(), task_died);
    task_change_state(get_curr_task(), TASK_STATE_ZOMBIE);

    /* WARNING: the following call discards the whole stack! */
    switch_to_initial_kernel_stack();

    /* Run the scheduler */
    do_schedule();

    /* The scheduler will never return to a ZOMBIE task */
    NOT_REACHED();
}

NODISCARD int
kthread_create2(kthread_func_ptr func, const char *name, int fl, void *arg)
{
    struct task *ti;
    int tid, ret = -ENOMEM;
    regs_t r;

    ASSERT(name != NULL);
    kthread_create_init_regs_arch(&r, func);
    preempt_lock_acquire(&tasks_lock);

    tid = create_new_kernel_tid();

    if (tid < 0) {
        ret = -EAGAIN;
        goto end;
    }

    ti = allocate_new_thread(kernel_process->pi, tid, !!(fl & KTH_ALLOC_BUFS));

    if (!ti)
        goto end;

    ASSERT(is_kernel_thread(ti));

    if (*name == '&')
        name++;         /* see the macro kthread_create() */

    ti->kthread_name = name;
    atomic_store(&ti->state, TASK_STATE_RUNNABLE);
    ti->running_in_kernel = IN_SYSCALL_FLAG;
    task_info_reset_kernel_stack(ti);
    kthread_create_setup_initial_stack(ti, &r, arg);

    ret = ti->tid;

    if (fl & KTH_WORKER_THREAD)
        ti->worker_thread = arg;

    /*
     * After the following call to add_task(), given that preemption is enabled,
     * there is NO GUARANTEE that the `tid` returned by this function will still
     * belong to a valid kernel thread. For example, the kernel thread might run
     * and terminate before the caller has the chance to run. Therefore, it is
     * up to the caller to be prepared for that.
     */

    add_task(ti);

end:
    preempt_lock_release(&tasks_lock);
    return ret; /* tid or error */
}
