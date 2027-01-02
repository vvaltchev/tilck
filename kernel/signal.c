/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/string_util.h>
#include <tilck/common/utils.h>

#include <tilck/kernel/process.h>
#include <tilck/kernel/signal.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/user.h>
#include <tilck/kernel/syscalls.h>
#include <tilck/kernel/sys_types.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/interrupts.h>
#include <tilck/kernel/process_int.h>

#include <tilck/mods/tracing.h>

/* What a signal does to a process: see get_sig_action() */
enum sig_action {
    sig_action_terminate = 0,          /* the default, where nothing is said */
    sig_action_ignore,
    sig_action_stop,
    sig_action_continue,
    sig_action_handler,
};

static const enum sig_action default_sig_actions[_NSIG] =
{
    [SIGHUP] = sig_action_terminate,
    [SIGINT] = sig_action_terminate,
    [SIGQUIT] = sig_action_terminate,
    [SIGILL] = sig_action_terminate,
    [SIGABRT] = sig_action_terminate,
    [SIGFPE] = sig_action_terminate,
    [SIGKILL] = sig_action_terminate,
    [SIGSEGV] = sig_action_terminate,
    [SIGPIPE] = sig_action_terminate,
    [SIGALRM] = sig_action_terminate,
    [SIGTERM] = sig_action_terminate,
    [SIGUSR1] = sig_action_terminate,
    [SIGUSR2] = sig_action_terminate,

    [SIGCHLD] = sig_action_ignore,
    [SIGCONT] = sig_action_continue,
    [SIGSTOP] = sig_action_stop,
    [SIGTSTP] = sig_action_stop,
    [SIGTTIN] = sig_action_stop,
    [SIGTTOU] = sig_action_stop,

    [SIGBUS] = sig_action_terminate,
    [SIGPOLL] = sig_action_terminate,
    [SIGPROF] = sig_action_terminate,
    [SIGSYS] = sig_action_terminate,
    [SIGTRAP] = sig_action_terminate,

    [SIGURG] = sig_action_ignore,

    [SIGVTALRM] = sig_action_terminate,
    [SIGXCPU] = sig_action_terminate,
    [SIGXFSZ] = sig_action_terminate,
    [SIGWINCH] = sig_action_ignore,
};

static void __add_sig(ulong *set, int signum)
{
    int slot, index;

    ASSERT(signum > 0);
    signum--;

    slot = signum / NBITS;
    index = signum % NBITS;

    if (slot >= K_SIGACTION_MASK_WORDS)
        return; /* just silently ignore signals that we don't support */

    set[slot] |= (1ul << index);
}

static void add_pending_sig(struct task *ti, int signum)
{
    __add_sig(ti->sa_pending, signum);
}

static void __del_sig(ulong *set, int signum)
{
    int slot, index;

    ASSERT(signum > 0);
    signum--;

    slot = signum / NBITS;
    index = signum % NBITS;

    if (slot >= K_SIGACTION_MASK_WORDS)
        return; /* just silently ignore signals that we don't support */

    set[slot] &= ~(1ul << index);
}

static void del_pending_sig(struct task *ti, int signum)
{
    __del_sig(ti->sa_pending, signum);
}

static bool __is_sig_set(ulong *set, int signum)
{
    int slot, index;

    ASSERT(signum > 0);
    signum--;

    slot = signum / NBITS;
    index = signum % NBITS;

    if (slot >= K_SIGACTION_MASK_WORDS)
        return false; /* just silently ignore signals that we don't support */

    return !!(set[slot] & (1ul << index));
}

static bool is_pending_sig(struct task *ti, int signum)
{
    return __is_sig_set(ti->sa_pending, signum);
}

static bool is_sig_masked(struct task *ti, int signum)
{
    return __is_sig_set(ti->sa_mask, signum);
}

/*
 * Is `ti` about to die because of SIGKILL? If so, no other signal can change
 * that. Invariant: such a task is not stopped, see is_task_stopped(), or it
 * would not die until SIGCONT. The only exception is the shutdown, that stops
 * everybody.
 */
bool is_sigkill_pending(void *__ti)
{
    return is_pending_sig(__ti, SIGKILL);
}

/*
 * Has `ti` installed SIGCHLD with SA_NOCLDSTOP? If so, it gets that signal only
 * when a child dies, and not when it stops or continues.
 */
bool is_nocldstop_set(void *__ti)
{
    struct task *ti = __ti;
    return __is_sig_set(ti->pi->sa_nocldstop, SIGCHLD);
}

/*
 * What does `signum` do to `ti`, if it takes it now? The answer can change
 * while the signal is pending: who sends it can rely on that only if it's not
 * blocked, and the delivery has to ask again.
 */
static enum sig_action get_sig_action(struct task *ti, int signum)
{
    const __sighandler_t h = ti->pi->sa_handlers[signum - 1];

    if (h == SIG_IGN)
        return sig_action_ignore;

    if (h != SIG_DFL)
        return sig_action_handler;

    /*
     * From kill(2):
     *    The only signals that can be sent to process ID 1, the init process,
     *    are those for which init has explicitly installed signal handlers.
     *    This is done to assure the system is not brought down accidentally.
     */
    if (ti->tid == 1)
        return sig_action_ignore;

    return default_sig_actions[signum];
}

/*
 * Does the action need the way back to user mode? The others are completely
 * done by the kernel: a process that waits goes on waiting after them.
 */
static inline bool is_action_in_user_mode(enum sig_action action)
{
    return action == sig_action_handler || action == sig_action_terminate;
}

/* Replace the mask of `ti`: nobody can block SIGKILL and SIGSTOP */
static void set_sig_mask(struct task *ti, const ulong *mask)
{
    memcpy(ti->sa_mask, mask, sizeof(ti->sa_mask));
    __del_sig(ti->sa_mask, SIGKILL);
    __del_sig(ti->sa_mask, SIGSTOP);
}

/*
 * For a system call that waits with a signal mask of its own: use `mask` until
 * the end of the call. The old mask is put back by process_signals(), after it
 * has chosen with this one the signal to deliver, or by drop_temp_sig_mask().
 *
 * As any system call that unblocks signals, the caller has to take the ones it
 * finds pending, before the preemption is enabled: see pending_signals().
 */
void set_temp_sig_mask(const ulong *mask)
{
    struct task *const curr = get_curr_task();

    ASSERT(!is_preemption_enabled());
    ASSERT(!curr->restore_old_mask);

    memcpy(curr->sa_old_mask, curr->sa_mask, sizeof(curr->sa_old_mask));
    curr->restore_old_mask = true;
    set_sig_mask(curr, mask);
}

/*
 * Put back the old mask before the end of the system call. That one can let in
 * other signals: the preemption has to stay disabled until process_signals(),
 * which takes them.
 */
void drop_temp_sig_mask(void)
{
    struct task *const curr = get_curr_task();

    ASSERT(!is_preemption_enabled());
    ASSERT(curr->restore_old_mask);

    set_sig_mask(curr, curr->sa_old_mask);
    curr->restore_old_mask = false;
}

static void block_all_signals(struct task *ti)
{
    memset(ti->sa_mask, 0xff, sizeof(ti->sa_mask));
    __del_sig(ti->sa_mask, SIGKILL);
    __del_sig(ti->sa_mask, SIGSTOP);
}

/* The pending signal, not blocked, with the lowest number, or -1 */
static int get_first_pending_sig(struct task *ti)
{
    for (u32 i = 0; i < K_SIGACTION_MASK_WORDS; i++) {

        const ulong val = ti->sa_pending[i] & ~ti->sa_mask[i];

        if (val != 0)
            return (int)(i * NBITS + get_first_set_bit_index_l(val) + 1);
    }

    return -1;
}

void drop_all_pending_signals(void *__curr)
{
    struct task *ti = __curr;

    ASSERT(!is_preemption_enabled());

    for (u32 i = 0; i < K_SIGACTION_MASK_WORDS; i++)
        ti->sa_pending[i] = 0;
}

void reset_all_custom_signal_handlers(void *__curr)
{
    struct task *ti = __curr;
    struct process *pi = ti->pi;

    ASSERT(!is_preemption_enabled());

    for (int i = 1; i < _NSIG; i++) {

        if (get_sig_action(ti, i) == sig_action_handler)
            pi->sa_handlers[i-1] = SIG_DFL;
    }

    /* The flags are lost in any case, even if the signal is ignored */
    bzero(pi->sa_nocldstop, sizeof(pi->sa_nocldstop));
}

/*
 * Stop `ti`, and tell its parent, because of a stop signal with the default
 * action. Called when the signal is sent or, if it was blocked, when `ti` takes
 * it. The current task goes on until it calls stop_curr_task().
 *
 * In an orphaned process group, only SIGSTOP does that: for the other ones, the
 * ones of the terminal, there's no shell that would send SIGCONT later. This
 * rule is here and not in get_sig_action(), because as long as such a signal
 * is blocked, it stays pending: the group can change in the meanwhile.
 */
static void stop_task_by_signal(struct task *ti, int signum)
{
    ASSERT(!is_kernel_thread(ti));
    ASSERT(!is_sigkill_pending(ti));

    if (signum != SIGSTOP && is_proc_group_orphaned(ti->pi->pgid))
        return;

    trace_signal_delivered(ti->tid, signum);

    if (is_task_stopped(ti))
        return; /* nothing changes */

    ti->wstatus = (u16)STOPCODE(signum);
    wake_up_tasks_waiting_on(ti, task_stopped);
    task_stop(ti);
}

/*
 * Take the pending signals of `ti` that need no way back to user space, because
 * nothing of them is seen there: the ones that it ignores now, that are just
 * dropped, and the ones that stop it. When this function returns, the task has
 * been continued already, if it had to stop.
 *
 * Return the first signal that is left, SIGKILL before any other: it runs a
 * handler or kills the process. Return -1 if there is none.
 *
 * Invariant: a task that is in user mode has no stop to take here. Only the
 * task itself can unblock a pending stop signal, or make a signal stop it. That
 * takes a system call, which calls this function on its way out, at the latest.
 */
int take_ignored_and_stop_signals(void *__ti)
{
    struct task *ti = __ti;
    enum sig_action action;
    int sig;

    ASSERT(!is_preemption_enabled());

    while (!is_sigkill_pending(ti)) {

        if ((sig = get_first_pending_sig(ti)) < 0)
            return -1;

        action = get_sig_action(ti, sig);

        if (is_action_in_user_mode(action))
            return sig;

        del_pending_sig(ti, sig);

        if (action == sig_action_stop) {
            ASSERT(ti == get_curr_task() && running_in_kernel(ti));
            stop_task_by_signal(ti, sig);
            stop_curr_task();
        }
    }

    return SIGKILL;
}

/*
 * The process cannot go on, and `signum` has to kill it: from now on, it's not
 * blocked, nor ignored, nor handled. Return the signal to use: init ignores all
 * the signals that it does not handle, but SIGKILL.
 */
static int make_signal_deadly(struct task *ti, int signum)
{
    if (ti->tid == 1)
        return SIGKILL;

    ti->pi->sa_handlers[signum - 1] = SIG_DFL;
    __del_sig(ti->sa_mask, signum);
    ASSERT(get_sig_action(ti, signum) == sig_action_terminate);
    return signum;
}

static NORETURN void kill_curr_task(int signum)
{
    enable_preemption();
    terminate_process(0, signum);
    NOT_REACHED();
}

/*
 * Try to deliver a pending signal to `ti`, the current task, which is on its
 * way back to user mode with the registers `regs`.
 *
 * Called from three code paths, identified by `sig_state`:
 *
 *   - sig_in_syscall: from do_syscall / do_special_syscall after the
 *     syscall body has run (eax/a0 already holds the syscall return
 *     value, which setup_sig_handler() will preserve in the saved
 *     sigframe so sigreturn restores it correctly).
 *
 *   - sig_in_usermode: from usermode_take_signals, right after the switch
 *     to a task that wasn't running in the kernel.
 *
 *   - sig_in_fault: from fault_entry on a fault that comes from user
 *     mode (so we deliver any HW-fault signal directly).
 *
 * If a custom handler is installed, setup_sig_handler() saves the
 * current `regs`, signal mask and FPU registers to a sigframe on the user
 * stack and rewrites `regs` to redirect user-mode resumption into the handler.
 * From then on, all the signals are blocked, as if each handler had
 * been installed with a full sa_mask, until something changes the mask:
 * rt_sigreturn, or the handler itself with sigprocmask(). There is no
 * other trace of a running handler: a process can also leave it with
 * longjmp(). The other pending signals are delivered on the way out of
 * rt_sigreturn, as of any other syscall. Returns true.
 * For default-action-terminate (or SIGKILL), kill_curr_task() runs
 * terminate_process(), which is NORETURN.
 *
 * History note: an older sig_pre_syscall hook used to fire from the
 * syscall dispatcher BEFORE the body ran, intending "signal arrived
 * between userspace and kernel — return -EINTR before doing the work".
 * It produced two distinct bugs (i386: body ran with the right args
 * and the right side effect, but userspace saw -EINTR via sigreturn,
 * causing silent duplicate operations when userspace retried; riscv64:
 * setup_sig_handler() overwrote a0 with the signum so the body's
 * fptr(a0=signum, ...) silently turned close(5) into close(SIGCHLD=17),
 * and the intended close never happened — easy to reproduce as a hung
 * pipe). Both shared the same root cause: a syscall body running with
 * regs the signal-delivery code had already clobbered. The fix was to
 * drop pre-syscall delivery entirely (matching Linux semantics): the
 * body always runs to completion, then signals are delivered at
 * sig_in_syscall with the real return value preserved.
 */
bool process_signals(void *__ti, enum sig_state sig_state, void *regs)
{
    int sig;
    struct task *ti = __ti;

    ASSERT(!is_preemption_enabled());
    ASSERT(ti == get_curr_task());
    ASSERT(regs_in_usermode(regs));

    /*
     * The way back to user space: a task with a stop pending stops here, before
     * any other signal is looked at. The other signals wait for SIGCONT, but
     * SIGKILL, which ends the stop. A task that has just been switched to in
     * user mode has none pending: a stop made it STOPPED at once, as it was not
     * in the kernel. See task_stop().
     */
    ASSERT(!ti->stop_pending || sig_state != sig_in_usermode);

    if (UNLIKELY(ti->stop_pending))
        stop_curr_task();

    ASSERT(!is_sig_masked(ti, SIGKILL));
    sig = get_first_pending_sig(ti);

    if (UNLIKELY(sig > 0))
        sig = take_ignored_and_stop_signals(ti);

    if (UNLIKELY(ti->restore_old_mask)) {

        /*
         * The way out of sigsuspend(), or of another call that has a mask: see
         * set_temp_sig_mask(). That was there to choose the signal above. From
         * now on, the mask is the one that the task had before, no matter what
         * we do: a new sigframe gets that one.
         */
        ASSERT(sig_state == sig_in_syscall);
        set_sig_mask(ti, ti->sa_old_mask);
        ti->restore_old_mask = false;
    }

    if (sig < 0)
        return false;

    trace_signal_delivered(ti->tid, sig);

    if (get_sig_action(ti, sig) == sig_action_handler) {

        const __sighandler_t handler = ti->pi->sa_handlers[sig - 1];

        trace_printk(10, "Setup signal handler %p for TID %d for signal %s[%d]",
                     handler, ti->tid, get_signal_name(sig), sig);

        del_pending_sig(ti, sig);

        if (setup_sig_handler(regs, ti->sa_mask, (ulong)handler, sig) < 0) {

            /*
             * We got a FAULT while trying to setup the user stack. As on Linux,
             * SIGSEGV kills the process, even if it has a handler: there would
             * be no room for that one either. No message for that: a user
             * program can do it at will.
             */
            kill_curr_task(make_signal_deadly(ti, SIGSEGV));
        }

        /*
         * The handler can use the FPU as it likes: the registers of the code
         * that it interrupts are on the stack. It starts with the initial state
         * there, as a function expects, and not with what that code was doing:
         * for example, another rounding mode.
         */
        reset_curr_task_fpu();
        block_all_signals(ti);

    } else {

        /* SIGKILL, or a signal with the default action that is to terminate */
        kill_curr_task(sig);
    }

    return true;
}

static void signal_wakeup_task(struct task *ti, int signum)
{
    /*
     * SIGKILL is the only signal, other than SIGCONT, that makes a stopped
     * task run again: it has to run in order to die. Any other signal stays
     * pending until SIGCONT comes: see also below.
     */
    if (signum == SIGKILL)
        task_continue(ti);

    if (ti->vfork_stopped) {

        /*
         * The task is vfork_stopped: we cannot make it runnable, nor kill it
         * right now. Just registering the signal as pending is enough. As soon
         * as the process wakes up, the killing signal will be delivered.
         * Supporting the killing a of vforked process (while its child is still
         * alive and has not called execve()) is just too tricky.
         *
         * TODO: consider supporting killing of vforked process.
         */
        return;
    }

    if (atomic_load(&ti->state) == TASK_STATE_SLEEPING) {

        /*
         * We must NOT wake up tasks waiting on a mutex or on a semaphore:
         * supporting spurious wake-ups there, is just a waste of resources.
         * On the contrary, if a task is waiting on a condition or sleeping
         * in kernel_sleep(), we HAVE to wake it up. If a stop is pending, the
         * task stops in its wait or on its way back to user space, whichever
         * comes first: it handles the signal after SIGCONT.
         */

        if (ti->wobj.type != WOBJ_KMUTEX && ti->wobj.type != WOBJ_SEM)
            wake_up(ti);
    }
}

static void continue_stopped_task(struct task *ti)
{
    if (!is_task_stopped(ti))
        return; /* nothing changes */

    ti->wstatus = CONTINUED;
    wake_up_tasks_waiting_on(ti, task_continued);
    task_continue(ti);

    /*
     * The stop did nothing to the sleep of the task, if it was in one. Now, if
     * it sleeps on a condition, it has to look again at what it waits for: that
     * can depend on more than what signals the condition, as for the reader of
     * a terminal, that could be in the background now. Any signal can wake it
     * up, see signal_wakeup_task(), so it does that after each wake-up.
     *
     * The other sleeps go on, as nothing of what they wait for depends on the
     * stop: a child, for waitpid(), a file, for poll() and select(), the time.
     * And who waits for a mutex, or for a semaphore, must sleep until it's its
     * turn.
     */
    if (atomic_load(&ti->state) == TASK_STATE_SLEEPING) {

        if (ti->wobj.type == WOBJ_KCOND)
            wake_up(ti);
    }
}

/*
 * SIGCONT and the stop signals cancel each other: the last one that is sent
 * decides. That's an effect of the send, no matter if the signal is blocked,
 * ignored or handled. Therefore, a stop signal and SIGCONT are never pending
 * at the same time.
 *
 * NOTE: SIGSTOP is never pending for a task, as it stops it at once. It can be
 * in the set of a fork().
 */
static void discard_opposite_signals(ulong *set, int signum)
{
    switch (signum) {

        case SIGCONT:
            __del_sig(set, SIGSTOP);
            __del_sig(set, SIGTSTP);
            __del_sig(set, SIGTTIN);
            __del_sig(set, SIGTTOU);
            break;

        case SIGSTOP:
        case SIGTSTP:
        case SIGTTIN:
        case SIGTTOU:
            __del_sig(set, SIGCONT);
            break;
    }
}

static void do_send_signal(struct task *ti, int signum, int fl)
{
    enum sig_action action;

    ASSERT(IN_RANGE(signum, 0, _NSIG));

    if (signum == 0) {

        /*
         * Do nothing, but don't treat it as an error.
         *
         * From kill(2):
         *    If sig is 0, then no signal is sent, but error checking is still
         *    performed; this can be used to check for the existence of a
         *    process ID or process group ID.
         */
        return;
    }

    if (signum >= _NSIG)
        return; /* ignore unknown and unsupported signal */

    if (is_task_dying(ti) || is_sigkill_pending(ti))
        return; /* no signals allowed */

    discard_opposite_signals(ti->sa_pending, signum);

    /* SIGCONT has this effect also when it's ignored, masked or handled */
    if (signum == SIGCONT)
        continue_stopped_task(ti);

    action = get_sig_action(ti, signum);

    if (fl & SIG_FL_FAULT) {

        ASSERT(ti == get_curr_task());

        if (action == sig_action_ignore || is_sig_masked(ti, signum)) {

            /*
             * The signal of a hardware fault cannot be ignored, nor wait: the
             * same instruction would fault again, forever. As on Linux, in this
             * case it kills the process, even if there is a handler.
             */
            if (ti->tid == 1) {
                printk("Fault in init: %s[%d]\n",
                       get_signal_name(signum), signum);
            }

            add_pending_sig(ti, make_signal_deadly(ti, signum));
            return;
        }
    }

    if (is_sig_masked(ti, signum)) {

        /* What it does will be decided when the task takes it */
        add_pending_sig(ti, signum);
        return;
    }

    switch (action) {

        case sig_action_terminate:
        case sig_action_handler:
            add_pending_sig(ti, signum);
            signal_wakeup_task(ti, signum);
            break;

        case sig_action_stop:
            stop_task_by_signal(ti, signum);
            break;

        case sig_action_continue:
            trace_signal_delivered(ti->tid, signum); /* done, see above */
            break;

        case sig_action_ignore:

            if (ti->tid == 1 && signum != SIGCHLD) {
                printk(
                    "WARNING: ignoring signal %s[%d] sent to init (pid 1)\n",
                    get_signal_name(signum), signum
                );
            }

            break;
    }
}

int send_signal2(int pid, int tid, int signum, int flags)
{
    struct task *ti;
    int rc = -ESRCH;

    preempt_lock_acquire(&tasks_lock);

    if (!(ti = get_task(tid)))
        goto err_end;

    if (is_kernel_thread(ti))
        goto err_end; /* cannot send signals to kernel threads */

    /* When `whole_process` is true, tid must be == pid */
    if ((flags & SIG_FL_PROCESS) && ti->pi->pid != tid)
        goto err_end;

    if (ti->pi->pid != pid)
        goto err_end;

    if (signum == 0)
        goto end; /* the user app is just checking permissions */

    if (atomic_load(&ti->state) == TASK_STATE_ZOMBIE)
        goto end; /* do nothing */

    preempt_lock_acquire(&ti->pi->signals_lock);
    {
        /* TODO: update this code when thread support is added */
        do_send_signal(ti, signum, flags);
    }
    preempt_lock_release(&ti->pi->signals_lock);

end:
    rc = 0;

err_end:
    preempt_lock_release(&tasks_lock);
    return rc;
}

void fork_signals_begin(struct process *pi)
{
    preempt_lock_acquire(&pi->signals_lock);
    {
        bzero(pi->fork_signals, sizeof(pi->fork_signals));
        pi->forking = true;
    }
    preempt_lock_release(&pi->signals_lock);
}

void fork_signals_add(struct process *pi, int signum)
{
    if (!signum)
        return; /* see do_send_signal() */

    preempt_lock_acquire(&pi->signals_lock);
    {
        if (pi->forking) {
            discard_opposite_signals(pi->fork_signals, signum);
            __add_sig(pi->fork_signals, signum);
        }
    }
    preempt_lock_release(&pi->signals_lock);
}

void fork_signals_end(struct process *pi, struct task *child)
{
    ulong set[K_SIGACTION_MASK_WORDS];
    ulong any = 0;

    preempt_lock_acquire(&pi->signals_lock);
    {
        for (int i = 0; i < K_SIGACTION_MASK_WORDS; i++)
            any |= (set[i] = pi->fork_signals[i]);

        pi->forking = false;
    }
    preempt_lock_release(&pi->signals_lock);

    if (!child || !any)
        return; /* almost always, there is nothing to send */

    for (int sig = 1; sig < _NSIG; sig++) {
        if (__is_sig_set(set, sig))
            send_signal(child->tid, sig, SIG_FL_PROCESS);
    }
}

/*
 * Does `ti` have a signal to take before it goes back to user mode? It can be
 * any task: this is for the switch to it.
 */
bool has_signals_to_take(void *ti)
{
    return get_first_pending_sig(ti) > 0;
}

/*
 * Has the current task any signal to take? If so, a wait has to end.
 *
 * Invariant: that signal runs a handler or kills the process. One that is not
 * blocked, and that the process ignores or that stops it, is never pending
 * while the preemption is enabled: who sends it drops it, or stops the process.
 * If it was pending already, because it was blocked or it had a handler, the
 * system call that changes that also takes the signal, all with the preemption
 * disabled: see the callers of take_ignored_and_stop_signals().
 */
bool pending_signals(void)
{
    struct task *const curr = get_curr_task();
    const int sig = get_first_pending_sig(curr);

    ASSERT(sig < 0         ||
           sig == SIGKILL  ||
           is_action_in_user_mode(get_sig_action(curr, sig)));

    return sig > 0;
}

/*
 * Would the current task take `signum`, if it were sent to it now? It would
 * not if it blocks the signal or ignores it, also by default.
 */
bool curr_task_takes_signal(int signum)
{
    struct task *const curr = get_curr_task();

    ASSERT(IN_RANGE(signum, 1, _NSIG));
    return !is_sig_masked(curr, signum) &&
           get_sig_action(curr, signum) != sig_action_ignore;
}

/*
 * -------------------------------------
 * SYSCALLS
 * -------------------------------------
 */

/* NOTE: deprecated syscall */
int sys_tkill(int tid, int sig)
{
    if (!IN_RANGE(sig, 0, _NSIG) || tid <= 0)
        return -EINVAL;

    return send_signal(tid, sig, false);
}

int sys_tgkill(int pid /* linux: tgid */, int tid, int sig)
{
    if (pid != tid) {
        printk("sys_tgkill: pid != tid NOT SUPPORTED yet.\n");
        return -EINVAL;
    }

    if (!IN_RANGE(sig, 0, _NSIG) || pid <= 0 || tid <= 0)
        return -EINVAL;

    return send_signal2(pid, tid, sig, false);
}

static int kill_each_task(void *obj, void *arg)
{
    struct task *ti = obj;
    int sig = *(int *)arg;

    fork_signals_add(ti->pi, sig);

    if (ti != get_curr_task() && !is_kernel_thread(ti)) {
        send_signal(ti->tid, sig, false);
    }

    return 0;
}

int sys_kill(int pid, int sig)
{
    if (!IN_RANGE(sig, 0, _NSIG))
        return -EINVAL;

    if (pid == 0)
        return send_signal_to_group(get_curr_proc()->pgid, sig);

    if (pid == -1) {

        /*
         * From kill(2):
         *    sig is sent to every process for which the calling process has
         *    permission to send signals, except for process 1 (init)
         */

        preempt_lock_acquire(&tasks_lock);
        {
            iterate_over_tasks(&kill_each_task, &sig);
        }
        preempt_lock_release(&tasks_lock);
        return 0;
    }

    if (pid < -1)
        return send_signal_to_group(-pid, sig);

    /* pid > 0 */
    return send_signal(pid, sig, true);
}

static int
sigaction_int(int signum, const struct k_sigaction *user_act)
{
    struct k_sigaction act;
    struct task *curr = get_curr_task();
    enum sig_action action;

    if (copy_from_user(&act, user_act, sizeof(act)) != 0)
        return -EFAULT;

    if (signum == SIGKILL || signum == SIGSTOP)
        return -EINVAL; /* their action can be read, but not changed */

    if (act.sa_flags & SA_NOCLDWAIT) {
        return -EINVAL; /* not supported */
    }

    if (act.sa_flags & SA_SIGINFO) {
        return -EINVAL; /* not supported */
    }

    if (act.sa_flags & SA_ONSTACK) {
        return -EINVAL; /* not supported */
    }

    if (act.sa_flags & SA_RESETHAND) {
        /* TODO: add support for this simple flag */
    }

    if (act.sa_flags & SA_NODEFER) {

        /*
         * Just ignore this. For the moment, Tilck will block the delivery of
         * signals with custom handlers, if ANY signal handler is running.
         */
    }

    if (act.sa_flags & SA_RESTART) {
        /* For the moment, silently signore this important flag too. */
    }

    if (act.sa_flags & SA_NOCLDSTOP)
        __add_sig(curr->pi->sa_nocldstop, signum);
    else
        __del_sig(curr->pi->sa_nocldstop, signum);

    curr->pi->sa_handlers[signum - 1] = act.handler;
    action = get_sig_action(curr, signum);

    /*
     * As on Linux, an ignored signal is not left pending, not even if it's
     * blocked. For that, SIGCONT with the default action is an ignored signal.
     */
    if (action == sig_action_ignore || action == sig_action_continue)
        del_pending_sig(curr, signum);

    /*
     * The signal could have come during this system call, when it still had a
     * handler. If it stops the process now, do that before the preemption gets
     * enabled: see pending_signals().
     */
    take_ignored_and_stop_signals(curr);
    return 0;
}

int
sys_rt_sigaction(int signum,
                 const struct k_sigaction *user_act,
                 struct k_sigaction *user_oldact,
                 size_t sigsetsize)
{
    struct k_sigaction oldact;
    int rc = 0;
    struct task *curr = get_curr_task();

    if (!IN_RANGE(signum, 1, _NSIG))
        return -EINVAL;

    if (sigsetsize != sizeof(oldact.sa_mask))
        return -EINVAL;

    disable_preemption();
    {
        if (user_oldact != NULL) {

            oldact = (struct k_sigaction) {
                .handler = curr->pi->sa_handlers[signum - 1],
                .sa_flags = 0,
                .restorer = NULL
            };

            if (__is_sig_set(curr->pi->sa_nocldstop, signum))
                oldact.sa_flags |= SA_NOCLDSTOP;

            /*
             * Since we don't support per-signal masks, just made up on-the-fly
             * the "mask" we're using: all signals are masked except for SIGKILL
             * and SIGSTOP.
             */
            memset(&oldact.sa_mask, 0xff, sizeof(oldact.sa_mask));
            __del_sig(oldact.sa_mask, SIGKILL);
            __del_sig(oldact.sa_mask, SIGSTOP);
        }

        if (user_act != NULL) {
            rc = sigaction_int(signum, user_act);
        }
    }
    enable_preemption();

    if (!rc && user_oldact != NULL)
        rc = copy_to_user(user_oldact, &oldact, sizeof(oldact));

    return rc;
}

int
sys_rt_sigprocmask(int how,
                   sigset_t *user_set,
                   sigset_t *user_oldset,
                   size_t sigsetsize)
{
    int rc;
    struct task *ti = get_curr_task();
    ulong mask[K_SIGACTION_MASK_WORDS];

    ASSERT(!is_preemption_enabled()); /* Thanks to SYSFL_NO_PREEMPT */

    if (sigsetsize != sizeof(mask))
        return -EINVAL;

    /* First of all, read the new set: the old one can go in the same buffer */
    if (user_set) {

        if (copy_from_user(mask, user_set, sizeof(mask)))
            return -EFAULT;

        for (u32 i = 0; i < K_SIGACTION_MASK_WORDS; i++) {

            switch (how) {

                case SIG_BLOCK:
                    mask[i] |= ti->sa_mask[i];
                    break;

                case SIG_UNBLOCK:
                    mask[i] = ti->sa_mask[i] & ~mask[i];
                    break;

                case SIG_SETMASK:
                    break;

                default:
                    return -EINVAL;
            }
        }
    }

    if (user_oldset) {

        rc = copy_to_user(user_oldset, ti->sa_mask, sizeof(ti->sa_mask));

        if (rc)
            return rc;
    }

    if (user_set)
        set_sig_mask(ti, mask);

    return 0;
}

int
sys_rt_sigpending(sigset_t *u_set, size_t sigsetsize)
{
    struct task *ti = get_curr_task();

    ASSERT(!is_preemption_enabled()); /* Thanks to SYSFL_NO_PREEMPT */

    /* As on Linux, a smaller size is fine only here: it gets a part of it */
    if (sigsetsize > sizeof(ti->sa_pending))
        return -EINVAL;

    return copy_to_user(u_set, ti->sa_pending, sigsetsize);
}

int sys_rt_sigsuspend(sigset_t *u_mask, size_t sigsetsize)
{
    ulong mask[K_SIGACTION_MASK_WORDS];

    ASSERT(!is_preemption_enabled()); /* Thanks to SYSFL_NO_PREEMPT */

    if (sigsetsize != sizeof(mask))
        return -EINVAL;

    if (copy_from_user(mask, u_mask, sizeof(mask)))
        return -EFAULT;

    /* From here on, the way out is process_signals(): it restores the mask */
    set_temp_sig_mask(mask);

    /* OK, now go to sleep, behaving like sys_pause() */
    return sys_pause();
}

int sys_pause(void)
{
    struct task *const curr = get_curr_task();

    ASSERT(!is_preemption_enabled()); /* Thanks to SYSFL_NO_PREEMPT */

    /*
     * Note: sys_pause() doesn't really need to run with preemption disabled
     * like sys_rt_sigsuspend() does. It's just more convenient this way because
     * it allows sys_rt_sigsuspend() to call it directly.
     *
     * Only a signal that runs a handler, or that kills, ends this wait. After
     * a stop, the task goes on waiting.
     */

    while (take_ignored_and_stop_signals(curr) < 0) {
        task_change_state(curr, TASK_STATE_SLEEPING);
        schedule_preempt_disabled();
        disable_preemption();
    }

    return -EINTR;
}

/*
 * Called by the code that a signal handler returns to, in the vdso, with the
 * user stack as setup_sig_handler() left it. Any program can do the same at any
 * time, with anything on its stack.
 */
ulong sys_rt_sigreturn(void)
{
    struct task *curr = get_curr_task();
    regs_t *r = curr->state_regs;
    ulong mask[K_SIGACTION_MASK_WORDS];
    ulong user_sp = regs_get_usersp(r);

    ASSERT(!is_preemption_enabled()); /* Thanks to SYSFL_NO_PREEMPT */
    trace_printk(10, "Done running signal handler");

    user_sp +=
        sizeof(ulong)               /* compensate the "push signum"    */
        + SIG_HANDLER_ALIGN_ADJUST; /* compensate the forced alignment */
    regs_set_usersp(r, user_sp);

    if (pop_sig_frame(r, mask) < 0) {

        /* Oops, something really weird happened here */
        enable_preemption();
        terminate_process(0, SIGSEGV);
        NOT_REACHED();
    }

    set_sig_mask(curr, mask);

    /*
     * NOTE: we must return r->eax because syscalls are called by handle_syscall
     * in a generic way like:
     *
     *     r->eax = (ulong) fptr(...)
     *
     * Returning anything else than r->eax would change that register and we
     * don't wanna do that in a special NORETURN function such this. Here we're
     * supposed to restore all the user registers as they were before the signal
     * handler ran. Failing to do that, has an especially visible effect when
     * a signal handler run after preempting running code in userspace: in that
     * case, no syscall was made and no register is expected to ever change,
     * exactly like in context switch.
     */
    return get_return_register(r);
}
