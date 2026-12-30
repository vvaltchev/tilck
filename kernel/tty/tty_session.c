/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * The controlling terminal: how a session gets a terminal, and how it loses it.
 *
 * What is written down is in two places only: `proc_tty`, in each process, is
 * its controlling terminal, and `fg_pgid`, in the terminal, is the process
 * group in the foreground. Which session owns a terminal is not written
 * anywhere: it's the session of the processes that have it. Nobody asks that
 * often enough to need more than a walk of the tasks.
 *
 * Invariant: all the processes that have a terminal are in one session, and its
 * leader is one of them. That's because only the leader of a session can take
 * a terminal, a child gets the one of its parent, and when the leader gives it
 * up, exits, or loses it to another session, everybody else loses it too. A
 * terminal that nobody has is free, and its foreground group is 0.
 */

#include <tilck/common/basic_defs.h>

#include <tilck/kernel/process.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/signal.h>
#include <tilck/kernel/errno.h>

#include <fcntl.h>        // system header

#include "tty_int.h"

struct tty_owner_ctx {
    struct tty *t;
    int sid;
};

static int tty_find_owner(void *obj, void *arg)
{
    struct tty_owner_ctx *const ctx = arg;
    struct task *const ti = obj;

    /* The kernel process has the first terminal just to give it to init */
    if (is_kernel_thread(ti) || ti->pi->proc_tty != ctx->t)
        return 0;

    ctx->sid = ti->pi->sid;
    return 1; /* stop here: all the others are in the same session */
}

/* The session that has `t` as controlling terminal, or 0 if it's free */
static int tty_get_session(struct tty *t)
{
    struct tty_owner_ctx ctx = { .t = t, .sid = 0 };

    ASSERT(!is_preemption_enabled());
    iterate_over_tasks(&tty_find_owner, &ctx);

    if (DEBUG_CHECKS && ctx.sid) {
        /* The leader is there, and it has the terminal too */
        ASSERT(get_process(ctx.sid) != NULL);
        ASSERT(get_process(ctx.sid)->proc_tty == t);
    }

    return ctx.sid;
}

static int tty_lose_terminal(void *obj, void *arg)
{
    struct task *const ti = obj;

    if (!is_kernel_thread(ti) && ti->pi->proc_tty == arg)
        ti->pi->proc_tty = NULL;

    return 0;
}

/* Take the terminal away from the session that has it. No signals are sent */
static void tty_release(struct tty *t)
{
    ASSERT(!is_preemption_enabled());
    iterate_over_tasks(&tty_lose_terminal, t);
    t->fg_pgid = 0;
}

/*
 * Make `t` the controlling terminal of the current session, with the group of
 * the current process in the foreground. If another session has it, that's an
 * error, unless `steal` is true.
 *
 * Our session might have a terminal already, but until the section begins
 * another session can steal it: then we have none, as if we never had one. So,
 * that's a question for the section. Whether we are a leader is not: just our
 * own setsid() makes us one, and there's no way back.
 */
int tty_take(struct tty *t, bool steal)
{
    struct process *const pi = get_curr_proc();
    int rc = 0;

    if (pi->sid != pi->pid)
        return -EPERM; /* not a session leader */

    preempt_lock_acquire(&t->tty_lock);
    preempt_lock_acquire(&tasks_lock);
    {
        if (pi->proc_tty) {

            if (pi->proc_tty != t)
                rc = -EPERM; /* just one for each session */

        } else if (!tty_get_session(t) || steal) {

            tty_release(t);
            pi->proc_tty = t;
            t->fg_pgid = pi->pgid;

        } else {

            rc = -EPERM; /* it's of another session */
        }
    }
    preempt_lock_release(&tasks_lock);
    preempt_lock_release(&t->tty_lock);
    return rc;
}

/*
 * A process has opened `t`: that alone makes it the controlling terminal of a
 * session, if it's free and the session has none. As on Linux, not if the file
 * can only be written.
 */
void tty_on_open(struct tty *t, int fl)
{
    if ((fl & O_NOCTTY) || (fl & O_ACCMODE) == O_WRONLY)
        return;

    tty_take(t, false); /* if it's not possible, the file is open anyway */
}

/*
 * The current process gives up `t`, its controlling terminal. If it's the
 * leader, that's the end of the terminal for the whole session, and the group
 * in the foreground is told so.
 *
 * Until the section begins, we can lose the terminal in other ways: another
 * session can steal it, or our leader can exit. In that case it's not ours to
 * give up, as when we never had it, and that's an error.
 */
int tty_give_up(struct tty *t)
{
    struct process *const pi = get_curr_proc();
    int rc = 0;

    preempt_lock_acquire(&t->tty_lock);
    preempt_lock_acquire(&tasks_lock);
    {
        if (pi->proc_tty != t) {

            rc = -ENOTTY;

        } else if (pi->sid == pi->pid) {

            send_signal_to_group(t->fg_pgid, SIGHUP);
            send_signal_to_group(t->fg_pgid, SIGCONT);
            tty_release(t);

        } else {

            pi->proc_tty = NULL; /* just our own tie */
        }
    }
    preempt_lock_release(&tasks_lock);
    preempt_lock_release(&t->tty_lock);
    return rc;
}

/*
 * The current process is exiting. As above, if it's the leader of a session
 * with a terminal, but here a stopped group is not continued: if it needs that,
 * hangup_orphaned_groups() does it.
 */
void tty_on_process_exit(void)
{
    struct process *const pi = get_curr_proc();
    struct tty *const t = pi->proc_tty;

    ASSERT(!is_preemption_enabled());

    if (!t || pi->sid != pi->pid)
        return;

    send_signal_to_group(t->fg_pgid, SIGHUP);
    tty_release(t);
}
