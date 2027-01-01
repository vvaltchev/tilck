/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <tilck/common/basic_defs.h>
#include <tilck/common/atomics.h>
#include <tilck/kernel/hal_types.h>
#include <tilck/kernel/list.h>
#include <tilck/kernel/bintree.h>
#include <tilck/kernel/sync.h>
#include <tilck/kernel/timer.h>
#include <tilck/kernel/worker_thread.h>
#include <tilck/kernel/signal.h>

#include <tilck_gen_headers/config_sched.h>

#define IN_SYSCALL_FLAG (1u << 31)

enum task_state {
    TASK_STATE_INVALID   = 0,
    TASK_STATE_RUNNABLE  = 1,
    TASK_STATE_RUNNING   = 2,
    TASK_STATE_SLEEPING  = 3,
    TASK_STATE_ZOMBIE    = 4,

    /*
     * STOPPED is a real scheduler state: the task is not in the
     * runnable tree and won't be picked until SIGCONT brings it
     * back to RUNNABLE. See stop_task_by_signal() in
     * kernel/signal.c. A task becomes STOPPED only where it owns no
     * lock of the kernel: see `stop_pending` below.
     */
    TASK_STATE_STOPPED   = 5,
};

enum wakeup_reason {
    task_died,
    task_stopped,
    task_continued,
};

struct misc_buf {
    char path_buf[MAX_PATH];
    char unused[1024 - MAX_PATH];
    char execve_ctx[1024];
    char resolve_ctx[2048];
};

struct sched_ticks {

    /*
     * EEVDF per-quantum pair (subticks). slice_used is the consumed
     * counter, incremented per tick by sched_account_ticks(). slice
     * is the budget, frozen for the quantum at sched_start_quantum().
     * Quantum ends when slice_used >= slice.
     *
     * Equal slice for every task today (SCHED_LATENCY / N clamped at
     * MIN_GRAN); general EEVDF allows per-task slice_i. See
     * docs/scheduler.md.
     *
     * The timer's handler adds to slice_used, and who starts a quantum
     * just sets each of the two with one store: so, without a lock.
     */
    u32 slice_used;
    u32 slice;

    /* The CPU time. It's guarded by sched_lock: see task_get_cpu_ticks() */
    u64 total;           /* total life-time ticks */
    u64 total_kernel;    /* total life-time ticks spent in kernel */

    /*
     * A brutal approx. of Linux's vruntime. atomic because the
     * writer (sched_account_ticks) runs in timer-IRQ context while
     * the reader (sched_do_select_runnable_task) runs with
     * preemption disabled but interrupts NOT masked -- a torn 64-
     * bit load on i386 would otherwise be observable. The atomic
     * wrapper provides indivisibility + the volatile cast.
     */
    atomic_u64_t vruntime;

    /*
     * EEVDF virtual deadline: vruntime + slice. Recomputed on every
     * RUNNABLE-entry (fork, wake, preemption) and at quantum start.
     * Atomic for the same IRQ/reader race as vruntime above.
     *
     * Equal-weight collapse: in general EEVDF deadline = vruntime +
     * slice/weight; with w=1 everywhere it reduces to the form
     * above. See docs/scheduler.md.
     */
    atomic_u64_t deadline;
};

STATIC_ASSERT(sizeof(enum sig_state) == 1);

struct task {

    union {

        int tid;             /* User/kernel task ID (pid in the Linux kernel) */

        /*
         * For the moment, `tid` has everywhere `int` as type, while the field
         * is used as key with the bintree_*_int functions which use
         * pointer-sized integers. Therefore, in case sizeof(long) >
         * sizeof(int), we need some padding.
         */

        ulong padding_0;
    };

    struct process *pi;

    u32 running_in_kernel;

    /*
     * A stop signal came while the task was in the kernel: running, preempted
     * or sleeping there. The task does not become STOPPED where it is, as it
     * could own a lock, or be the next one to get it, and all the tasks that
     * need that lock would wait for SIGCONT. It stops itself, in one of the
     * three kinds of places where it owns none:
     *
     *  - just before it returns to user space: stop_curr_task();
     *
     *  - before it begins to exit, as it will not return to user space: the
     *    same function, called by terminate_process();
     *
     *  - in a wait that a signal can end and that gives the task something
     *    that others could take, like the data of a pipe or the input of a
     *    terminal: stop_curr_task_in_wait(). A stopped task takes none of it.
     *
     * Until then the task goes on in the kernel, or sleeps there, and counts
     * as stopped for everybody else: see is_task_stopped(). That is how the
     * classic UNIX kernels do it: no system call is interrupted with nothing
     * done, and none is restarted. A long write on a terminal, that can take
     * seconds, returns early with what it has drawn: see tty_write_int().
     *
     * Invariant: stop_pending => the task is in the kernel, and it's not dying.
     * Therefore, every way out of the kernel has to check it: the ones back to
     * user space, and the exit.
     */
    bool stop_pending;

    /*
     * Set by task_stop(). If SIGCONT comes before the task runs, this is the
     * only trace of the stop: it's for a wait that has to check something again
     * after a stop, as in tty_read_int(). Who needs it, clears it before.
     */
    bool was_stopped;

    /*
     * What waitpid() has to report about this task: its exit status, if it's
     * a ZOMBIE. Otherwise, the last time it was stopped or continued, or 0 if
     * there is nothing (more) to report: waitpid() clears it. Set only when
     * the task gets stopped or continued for real, not by a stop signal sent
     * to a task already stopped, nor by a SIGCONT sent to one that is not.
     * It has 16 bits, as what a program gets from waitpid(): see EXITCODE().
     */
    u16 wstatus;

    /*
     * It changes with sched_lock held, except when a worker thread is
     * woken up (see wth_wakeup()), and it's read also without the lock:
     * so, the load/store must be indivisible. Stored as int (enum
     * task_state's underlying type); the wrapper API handles atomicity
     * + the no-fold-no-hoist volatile cast in one place.
     * See docs/atomics.md.
     */
    atomic_int_t state;

    regs_t *state_regs;
    regs_t *fault_resume_regs;
    u32 faults_resume_mask;
    int fault_resume_reason;          /* user-access fault errno */
    void *user_access_fixup;          /* armed user-copy fixup PC */
    void *worker_thread;              /* only for worker threads */

    struct bintree_node tree_by_tid_node;
    struct bintree_node runnable_tree_node;
    struct list_node siblings_node;   /* nodes in parent's pi's children list */

    struct list tasks_waiting_list;   /* tasks waiting this task to end */

    void *kernel_stack;
    struct sched_ticks ticks;         /* scheduler counters */

    void *args_copybuf;
    struct misc_buf *misc_buf;        /* scratch for execve(), path lookup */

    struct wait_obj wobj;

    /*
     * Primary ktimer embedded in the task. Used by task_set_wakeup_timer()
     * & friends to wake the task from sleep — KTIMER_MODE_IRQ, callback is
     * task_primary_timer_fire() in kernel/timer.c. Tasks may also own
     * additional, heap-allocated ktimers for other purposes (POSIX timers,
     * deferred work, ...).
     *
     * Invariant: it's armed only during a wait with a timeout. The wait that
     * arms it also cancels it when it ends, whatever ended it.
     */
    struct ktimer primary_timer;

    /*
     * List of callbacks to call on exit. Only the task itself touches it, with
     * no lock: see register_on_task_exit_cb().
     */
    struct list on_exit;

    /*
     * Temp kernel allocations for user requests. Only the task itself touches
     * the tree, with no lock: see task_temp_kernel_alloc().
     */
    struct kernel_alloc *kallocs_tree_root;

    bool is_main_thread;                      /* value of `tid == pi->pid` */

    /* This task is sleeping because of its vfork-ed child: see do_fork() */
    bool vfork_stopped;

    /* Trace the syscalls of this task (requires debugpanel) */
    bool traced;

    /* The task was sleeping on a timer and has just been woken up */
    bool timer_ready;

    /* The task is in terminate_process(): it gets no more signals */
    bool dying;

    /*
     * A system call like sigsuspend() has replaced sa_mask, and sa_old_mask is
     * what the task has to find there when it goes back to user space.
     * Invariant: true only from the first moment to the second one, in the same
     * system call. See set_temp_sig_mask() and process_signals().
     */
    bool restore_old_mask;

    /*
     * The references that the current system call has: see get_fs_handle().
     * Only debug builds count them, but the field takes no room.
     */
    u16 held_handles;

#if DEBUG_CHECKS
    /*
     * The ranks of the locks that the task holds, or waits for, among the ones
     * that can wait. Only the task itself changes them: see lock_rank.c.
     */
    u16 held_ranks[LRANK_TASK_SLOTS];
#endif

    /* Kernel thread name, NULL for user tasks */
    const char *kthread_name;

    /* Pending signals bitset */
    ulong sa_pending[K_SIGACTION_MASK_WORDS];

    /*
     * Blocked signals mask. SIGKILL and SIGSTOP are never there. All the other
     * signals are blocked while a handler runs: the mask to put back after that
     * is on the user stack, with the registers. That's all the kernel knows of
     * a running handler: see struct sig_frame.
     */
    ulong sa_mask[K_SIGACTION_MASK_WORDS];

    /* Meaningful only with restore_old_mask: see there */
    ulong sa_old_mask[K_SIGACTION_MASK_WORDS];

    /* See the comment above struct process' pi_arch */
    char ti_arch[ARCH_TASK_MEMBERS_SIZE] ALIGNED_AT(ARCH_TASK_MEMBERS_ALIGN);
};

extern struct task *kernel_process;
extern struct process *kernel_process_pi;
extern struct task *idle_task;

extern struct task *runnable_tree_root;
extern const char *const task_state_str[6];

/* It guards the state of the tasks and the tree above: see kernel/sched.c */
struct irq_lock;
extern struct irq_lock sched_lock;

#define KTH_ALLOC_BUFS                       (1 << 0)
#define KTH_WORKER_THREAD                    (1 << 1)

#define KERNEL_TID_START                        10000
#define KERNEL_MAX_TID                           1024 /* + KERNEL_TID_START */

STATIC_ASSERT(MAX_PID < KERNEL_TID_START);

void init_sched(void);
struct task *get_task(int tid);
struct process *get_process(int pid);
void task_change_state(struct task *ti, enum task_state new_state);
void task_change_state_idempotent(struct task *ti, enum task_state new_state);
void task_stop(struct task *ti);
void stop_curr_task(void);
void stop_curr_task_in_wait(void);
void task_continue(struct task *ti);
bool task_runs_before_curr(struct task *ti);
void sched_judge_resched_for(struct task *next);
void task_end_sleep(struct task *ti);
bool is_task_stopped(struct task *ti);
void wake_vruntime_handoff(struct task *ti);
void fork_vruntime_handoff(struct task *ti);
void sched_start_quantum(struct task *ti);
bool save_regs_and_schedule(bool skip_disable_preempt);

static ALWAYS_INLINE void sched_set_need_resched(void)
{
    extern atomic_int_t __need_resched; /* see docs/atomics.md */
    atomic_store(&__need_resched, 1);
}

static ALWAYS_INLINE void sched_clear_need_resched(void)
{
    extern atomic_int_t __need_resched; /* see docs/atomics.md */
    atomic_store(&__need_resched, 0);
}

static ALWAYS_INLINE bool need_reschedule(void)
{
    extern atomic_int_t __need_resched; /* see docs/atomics.md */
    return (bool) atomic_load(&__need_resched);
}

static ALWAYS_INLINE void disable_preemption(void)
{
    extern atomic_int_t __disable_preempt; /* see docs/atomics.md */
    atomic_fetch_add(&__disable_preempt, 1);
}

static ALWAYS_INLINE void enable_preemption_nosched(void)
{
    extern atomic_int_t __disable_preempt; /* see docs/atomics.md */
    atomic_fetch_sub(&__disable_preempt, 1);
}

void enable_preemption(void);

/*
 * WARNING: this function is dangerous and should NEVER be used it for anything
 * other than special self-test code paths. See selftest_kmutex_ord_med().
 */
static ALWAYS_INLINE void force_enable_preemption(void)
{
    extern atomic_int_t __disable_preempt; /* see docs/atomics.md */
    atomic_store(&__disable_preempt, 0);
}

static ALWAYS_INLINE int get_preempt_disable_count(void)
{
    extern atomic_int_t __disable_preempt; /* see docs/atomics.md */
    return atomic_load(&__disable_preempt);
}

static ALWAYS_INLINE bool is_preemption_enabled(void)
{
    return !get_preempt_disable_count();
}

/*
 * A lock made of the preemption counter. To acquire it disables the preemption
 * and to release it enables it again: so it never waits, and while it's held
 * no other task runs, whichever instance that is. What an instance adds is a
 * name for what is guarded, and a count of its own:
 *
 *    - Just who holds it can release it, and to release an instance does not
 *      release another one.
 *
 *    - Who holds it can acquire it again.
 *
 *    - It has a place in the order of all the locks: see lock_rank.h.
 *
 *    - Nobody sleeps, or is switched to another task, while holding one: see
 *      switch_to_task(). Who has to sleep gives it up: preempt_lock_sleep().
 *
 * As the counter, it is no guard against an interrupt handler. The count
 * changes only with the preemption disabled, so it needs no atomic operation:
 * a handler that acquires the same instance leaves the count as it found it.
 */
struct preempt_lock {
    u16 count;                 /* How many times it is acquired now */
    u16 rank;                  /* Its place among the locks: see lock_rank.h */
};

#define STATIC_PREEMPT_LOCK(r)                                        \
    {                                                                 \
        .count = 0,                                                   \
        .rank = (r),                                                  \
    }

/* For preempt_lock_release_ex(): do as enable_preemption_nosched() */
#define PREEMPT_LOCK_NOSCHED                               (1 << 0)

void debug_preempt_lock_acquired(struct preempt_lock *l);
void debug_preempt_lock_released(struct preempt_lock *l);
bool debug_is_any_preempt_lock_held(void);

static ALWAYS_INLINE void
preempt_lock_init(struct preempt_lock *l, enum lock_rank rank)
{
    l->count = 0;
    l->rank = (u16)rank;
}

static ALWAYS_INLINE void
preempt_lock_acquire(struct preempt_lock *l)
{
    disable_preemption();
    l->count++;

    if (DEBUG_CHECKS)
        debug_preempt_lock_acquired(l);
}

static ALWAYS_INLINE void
preempt_lock_release_ex(struct preempt_lock *l, u32 flags)
{
    ASSERT(l->count > 0);
    l->count--;

    if (DEBUG_CHECKS)
        debug_preempt_lock_released(l);

    if (flags & PREEMPT_LOCK_NOSCHED)
        enable_preemption_nosched();
    else
        enable_preemption();
}

static ALWAYS_INLINE void
preempt_lock_release(struct preempt_lock *l)
{
    preempt_lock_release_ex(l, 0);
}

/* For the ASSERTs of the functions that need the lock from their caller */
static ALWAYS_INLINE bool
preempt_lock_is_held(struct preempt_lock *l)
{
    return l->count > 0;
}

static ALWAYS_INLINE bool running_in_kernel(struct task *t)
{
    return !!t->running_in_kernel;
}

static ALWAYS_INLINE bool in_syscall(struct task *t) {
    return t->running_in_kernel & IN_SYSCALL_FLAG;
}

static ALWAYS_INLINE bool is_kernel_thread(struct task *ti)
{
    return ti->pi == kernel_process_pi;
}

static ALWAYS_INLINE bool is_main_thread(struct task *ti)
{
    return ti->is_main_thread;
}

static ALWAYS_INLINE bool is_worker_thread(struct task *ti)
{
    return ti->worker_thread != NULL;
}

/*
 * Has terminate_process() started for this task? It's true since before the
 * task's handles are closed, while the task becomes a zombie only after that.
 */
static ALWAYS_INLINE bool is_task_dying(struct task *ti)
{
    return ti->dying;
}

/*
 * Default yield function
 *
 * Saves the current state and calls the scheduler. Expects the preemption to be
 * enabled. Returns true if a context switch occurred, false otherwise.
 */
static ALWAYS_INLINE bool kernel_yield(void)
{
    sched_set_need_resched();
    return save_regs_and_schedule(false);
}

/*
 * Special yield function to use when we disabled the preemption just *ONCE*
 * and want to yield without wasting a whole enable/disable preemption cycle.
 *
 * WARNING: this function excepts to be called with __disable_preempt == 1 while
 * it will always return with __disable_preempt == 0. It is asymmetric but
 * that's the same as do_schedule(): we want to call it with preemption disabled
 * in order to safely do stuff before calling it, but we EXPECT that calling it
 * WILL very likely "preempt" us and do a context switch, so we clearly expect
 * preemption to be enabled when it returns.
 */
static ALWAYS_INLINE bool kernel_yield_preempt_disabled(void)
{
    sched_set_need_resched();
    return save_regs_and_schedule(true);
}

/*
 * Just save the state and call the scheduler, without forcing a yield.
 */
static ALWAYS_INLINE bool schedule(void)
{
    return save_regs_and_schedule(false);
}

/*
 * Just save the state and call the scheduler, without forcing a yield.
 * Expects the preemption to be already disabled, just *ONCE*, and returns with
 * the preemption enabled: see kernel_yield_preempt_disabled(). A caller that
 * needs it disabled after that, has to disable it again.
 */
static ALWAYS_INLINE bool schedule_preempt_disabled(void)
{
    return save_regs_and_schedule(true);
}


static ALWAYS_INLINE struct task *get_curr_task(void)
{
    extern struct task *__current;

    /*
     * Access to `__current` DOES NOT need to be atomic (not even relaxed) even
     * on architectures (!= x86) where loading/storing a pointer-size integer
     * requires more than one instruction, for the following reasons:
     *
     *    - While ANY given task is running, `__current` is always set and
     *      valid. That is true even if the task is preempted after reading for
     *      example only half of its value and than its execution resumed back,
     *      because during the task switch the older value of `__current` will
     *      be restored.
     *
     *    - The `__current` variable is set only in three cases:
     *       - during initialization [create_kernel_process()]
     *       - in switch_to_task() [with interrupts disabled]
     *       - in kthread_exit() [with interrupts disabled]
     */
    return __current;
}

/* Hack: it works only if the C file includes process.h, but that's fine. */
#define get_curr_proc() (get_curr_task()->pi)

static ALWAYS_INLINE enum task_state
get_curr_task_state(void)
{
    return (enum task_state) atomic_load(&get_curr_task()->state);
}

#if DEBUG_CHECKS

    #define ASSERT_CURR_TASK_STATE(exp)                               \
        do {                                                          \
            if (get_curr_task_state() != (exp))                       \
                panic("Curr task state (%s) != expected (%s)",        \
                      task_state_str[get_curr_task_state()],          \
                      task_state_str[exp]);                           \
        } while (0)

    #define ASSERT_TASK_STATE(s, exp)                                 \
        do {                                                          \
            if ((s) != (exp))                                         \
                panic("Task state (%s) != expected (%s)",             \
                      task_state_str[s],                              \
                      task_state_str[exp]);                           \
        } while (0)

#else

    #define ASSERT_CURR_TASK_STATE(exp)
    #define ASSERT_TASK_STATE(s, exp)

#endif

static ALWAYS_INLINE void
enter_sleep_wait_state(void)
{
    ASSERT(!is_preemption_enabled());

    /* Cannot call enter_sleep_wait_state() before setting a wait obj */
    ASSERT(get_curr_task()->wobj.type != WOBJ_NONE);

    if (get_curr_task_state() != TASK_STATE_SLEEPING) {

        /*
         * Corner case: we set a timer, then we called prepare_to_wait_on()
         * which set task's wobj and changed task's state to SLEEPING, but the
         * timer fired before we called this function. Timer_ready MUST BE set.
         *
         * Otherwise, that's simply a logic error: we called this function
         * without calling first prepare_to_wait_on().
         */

        ASSERT(get_curr_task()->timer_ready);
    }

    schedule_preempt_disabled();
}

/*
 * For who looks at what `l` guards, finds nothing for it, and has to sleep
 * until another task changes that. It gives up the lock and sleeps, in one
 * step: no other task can make the change between the look and the sleep, when
 * nobody is there to be woken up. When it returns, the lock is held again, and
 * everything could have changed in the meanwhile: the caller looks again.
 *
 * The caller is ready to sleep: see prepare_to_wait_on(). It has acquired `l`
 * just once, and nothing else of its own keeps the preemption disabled, as the
 * task leaves the CPU here. If it has armed its timer as well, after the sleep
 * it cancels it, and it resets its wait object: see task_cancel_wakeup_timer()
 * and wait_obj_reset(). Who wakes up a task does the second thing, but a timer
 * that ends the sleep does not.
 *
 * It's for a preempt_lock what kcond_wait() is for a mutex.
 */
static ALWAYS_INLINE void
preempt_lock_sleep(struct preempt_lock *l)
{
    ASSERT(l->count == 1);
    l->count = 0;

    if (DEBUG_CHECKS)
        debug_preempt_lock_released(l);

    /* The preemption is still disabled: the scheduler enables it */
    enter_sleep_wait_state();
    preempt_lock_acquire(l);
}

NORETURN void switch_to_task(struct task *ti);

/*
 * Run the scheduler directly without saving the current state.
 * Expects preemption to be disabled.
 */
void do_schedule(void);


bool pending_signals(void);
int get_curr_tid(void);
int get_curr_pid(void);
void save_current_task_state(regs_t *, bool);
void sched_account_ticks(void);
void task_get_cpu_ticks(struct task *ti, u64 *user, u64 *kernel);
int create_new_pid(void);
int create_new_kernel_tid(void);
ulong task_get_kernel_stack_top(struct task *ti);
void task_info_reset_kernel_stack(struct task *ti);
ulong get_rem_stack(void);
void add_task(struct task *ti);
void remove_task(struct task *ti);
void init_task_lists(struct task *ti);

// It is called when each kernel thread returns. May be called explicitly too.
void kthread_exit(void);

int kthread_join(int tid, bool ignore_signals);
int kthread_join_all(const int *tids, size_t n, bool ignore_signals);

void task_set_wakeup_timer(struct task *task, u64 ticks);
void task_cancel_wakeup_timer(struct task *ti);

typedef void (*kthread_func_ptr)(void *arg);

NODISCARD int kthread_create2(kthread_func_ptr func,
                              const char *name,
                              int fl,
                              void *arg);

#define kthread_create(func, fl, arg)  \
    kthread_create2(func, #func, (fl), (arg))

/*
 * It guards the table of all the tasks and their family ties: the parent and
 * the children of each process, its group and its session. See get_task() and
 * iterate_over_tasks().
 */
extern struct preempt_lock tasks_lock;

int iterate_over_tasks(bintree_visit_cb func, void *arg);
int sched_count_proc_in_group(int pgid);
int sched_get_session_of_group(int pgid);

struct process *task_get_pi_opaque(struct task *ti);
void process_set_tty(struct process *pi, void *t);
bool in_currently_dying_task(void);

void set_current_task_in_kernel(void);
void set_current_task_in_user_mode(void);
void *task_temp_kernel_alloc(size_t size);
void task_temp_kernel_free(void *ptr);
int register_on_task_exit_cb(void (*cb)(struct task *));
int unregister_on_task_exit_cb(void (*cb)(struct task *));
void yield_until_last(void);
