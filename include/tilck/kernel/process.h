/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck_gen_headers/config_userlim.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/atomics.h>

#include <tilck/kernel/sched.h>
#include <tilck/kernel/list.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/bintree.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/worker_thread.h>
#include <tilck/kernel/signal.h>
#include <tilck/kernel/hal_types.h>
#include <tilck/kernel/elf_loader.h>
#include <tilck/kernel/fs/vfs_base.h>
#include <tilck/kernel/sys_types.h>

struct kernel_alloc {

    struct bintree_node node;
    void *vaddr;
    size_t size;
};

struct mappings_info;   /* defined in process_mm.h */

struct process {

    REF_COUNTED_OBJECT;

    int pid;                         /* process id (tgid in the Linux kernel) */
    int pgid;                        /* process group ID (same as in Linux)   */
    int sid;                         /* process session ID (as in Linux)      */
    int parent_pid;
    pdir_t *pdir;
    struct mappings_info *mi;

    struct list children;

    void *proc_tty;

    /*
     * The terminal that this process has put in medium raw mode, or NULL. If a
     * signal kills the process, the terminal is put back in order: it's not
     * always proc_tty, which the process can lose or change after that. It's
     * not inherited by the children.
     *
     * NOTE: it's only the last one, for a process that sets the mode on more
     * than one terminal: the others stay in raw mode.
     */
    void *mediumraw_tty;

    /*
     * The terminal that this process has put in graphics mode, or NULL. When
     * the process terminates, in any way, that terminal is put back in text
     * mode: see terminate_process(). As above, it's not always proc_tty, it's
     * only the last one, and the children do not inherit it.
     */
    void *graphics_tty;

    bool did_call_execve;
    bool automatic_reaping;       /* the parent explicitly ignored SIGCHLD */
    bool vforked;                 /* after vfork(), before execve() */
    bool forking;                 /* see fork_signals_begin() */

    int *set_child_tid;                    /* NOTE: this is an user pointer */

    struct kmutex fslock;                  /* protects the handles and `cwd` */

    /*
     * It guards the signals of the process: the handlers and, in its task, what
     * is pending, the mask and the stop. And the ones that are recorded during
     * a fork(), with `forking`: see fork_signals_begin().
     *
     * NOTE: for the moment, only who sends a signal to one process acquires it,
     * and who records one for a fork(). The rest of the code that changes them
     * has just the preemption disabled: sigaction(), sigprocmask(),
     * process_signals(), execve(), the exit and the signals sent to a whole
     * group.
     */
    struct preempt_lock signals_lock;
    ulong fork_signals[K_SIGACTION_MASK_WORDS];   /* see fork_signals_begin() */

    mode_t umask;

    struct vfs_path cwd;                   /* CWD as a struct vfs_path */
    char *debug_cmdline;                   /* debug field used by debugpanel */

    /*
     * The table of the descriptors. Each slot has a handle, or NULL if the
     * descriptor is not open, and the flags of the descriptor: FD_CLOEXEC or 0,
     * and 0 if it's not open. All the rest of its state is in the handle.
     *
     * Only fill_handle_slot() and empty_handle_slot() change a slot: see there.
     *
     * NOTE: it's not an array of structs because of the padding that they would
     * have. On i386, a struct task_and_process would not fit in 1 KB anymore.
     */
    fs_handle handles[KRN_MAX_HANDLES];
    u8 fd_flags[KRN_MAX_HANDLES];

    /*
     * The purpose of having this opaque `arch_fields` member here is to avoid
     * including hal.h in this header. The general idea is that, while it is OK
     * to have architecture-specific fields in this struct, all the non-arch
     * code should be able to work with this structure without needing to
     * understand the arch-specific fields. It's all about trying to isolate as
     * much as possible non-arch code from arch-specific code.
     *
     * NOTE: a simpler solution here might be just using a void * pointer and
     * having those fields stored elsewhere in the kernel heap. That will
     * certainly work, but it will require an additional kmalloc/kfree call for
     * each task creation/destruction _and_ it will increase the likelihood of
     * a cache miss when trying to access those fields as they won't be in a
     * memory location contiguous with the current struct.
     *
     * Therefore, this approach, at the price of some complexity, achieves
     * separation of arch from non-arch code without introducing any runtime
     * cost for that.
     */
    char pi_arch[ARCH_PROC_MEMBERS_SIZE] ALIGNED_AT(ARCH_PROC_MEMBERS_ALIGN);

    /* large members */

    /*
     * The current working directory. It always ends with a '/', also when the
     * path given by the user doesn't: that's why there is one char more.
     */
    char str_cwd[MAX_PATH + 1];

    void *sa_handlers[_NSIG - 1];

    /*
     * The signals installed with SA_NOCLDSTOP. Any signal can have the flag,
     * but it has an effect only for SIGCHLD: see is_nocldstop_set().
     */
    ulong sa_nocldstop[K_SIGACTION_MASK_WORDS];
};

/*
 * Simple struct used for allocating/freeing the first task of an userspace
 * process. It combines both the struct task and the struct process in one
 * single allocation.
 */
struct task_and_process {
    struct task main_task_obj;
    struct process process_obj;
};

STATIC_ASSERT(sizeof(struct misc_buf) <= PAGE_SIZE);
STATIC_ASSERT((sizeof(struct task) & ~POINTER_ALIGN_MASK) == 0);
STATIC_ASSERT((sizeof(struct process) & ~POINTER_ALIGN_MASK) == 0);
STATIC_ASSERT(OFFSET_OF(struct task_and_process, main_task_obj) == 0);

static ALWAYS_INLINE struct task *
get_process_task(struct process *pi)
{
    /*
     * allocate_new_process() allocates `struct task` and `struct process` in
     * one chunk placing struct process immediately after struct task.
     *
     * Cast goes through `void *` to silence clang's -Wcast-align:
     * struct task can have stronger alignment than struct process
     * (on i386, struct task contains atomic_u64_t -> 8-aligned,
     * struct process is 4-aligned). The chunk layout above
     * guarantees `pi` is suitably aligned for `struct task` -- the
     * compiler can't see that invariant.
     */
    return (struct task *)(void *)pi - 1;
}

static ALWAYS_INLINE bool
task_is_parent(struct task *parent, struct task *child)
{
    return child->pi->parent_pid == parent->pi->pid;
}

int do_fork(regs_t *user_regs, bool vfork, ulong child_sp);
void unblock_parent_of_vforked_child(struct process *pi);
void vforked_child_transfer_dispose_mi(struct process *pi);

int first_execve(const char *abs_path, const char *const *argv);

int setup_process(struct elf_program_info *pinfo,
                  struct task *task_to_use,
                  const char *const *argv,
                  const char *const *env,
                  struct task **ti_ref,
                  regs_t *user_regs);

void finalize_usermode_task_setup(struct task *ti, regs_t *user_regs);

/*
 * A new process, in the address space `mi`. If that's the one of the parent, as
 * for vfork(), the process just uses it. Otherwise `mi` is its own, but if this
 * fails and returns NULL, it's for the caller to free.
 */
struct task *
allocate_new_process(struct task *parent, int pid, struct mappings_info *mi);

struct task *
allocate_new_thread(struct process *pi, int tid, bool alloc_bufs);

void free_task(struct task *ti);
void free_mem_for_zombie_task(struct task *ti);
bool arch_specific_new_task_setup(struct task *ti, struct task *parent);
void arch_specific_free_task(struct task *ti);
void arch_specific_new_proc_setup(struct process *pi, struct process *parent);
void arch_specific_free_proc(struct process *pi);
bool setup_task_fpu(struct task *ti, struct task *parent);
void free_task_fpu(struct task *ti);
void wake_up_tasks_waiting_on(struct task *ti, enum wakeup_reason r);
void init_process_lists(struct process *pi);

bool is_proc_group_orphaned(int pgid);
void hangup_orphaned_groups(void);
void process_set_cwd2_nolock(struct vfs_path *tp);
void process_set_cwd2_nolock_raw(struct process *pi, struct vfs_path *tp);
void terminate_process(int exit_code, int term_sig);
void close_all_handles(struct process *pi);
void close_cloexec_handles(struct process *pi);
int setup_sig_handler(regs_t *r,
                      const ulong *mask,
                      ulong user_func,
                      int signum);

