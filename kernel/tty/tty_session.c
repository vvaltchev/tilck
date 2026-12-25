/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * The controlling terminal: how a session gets a terminal.
 *
 * What is written down is in two places only: `proc_tty`, in each process, is
 * its controlling terminal, and `fg_pgid`, in the terminal, is the process
 * group in the foreground. Which session owns a terminal is not written
 * anywhere: it's the session of the processes that have it. Nobody asks that
 * often enough to need more than a walk of the tasks.
 *
 * Invariant: all the processes that have a terminal are in one session. That's
 * because only the leader of a session can take a terminal, a child gets the
 * one of its parent, and when another session takes it, everybody loses it. A
 * terminal that nobody has is free.
 */

#include <tilck/common/basic_defs.h>

#include <tilck/kernel/process.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/errno.h>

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
 */
int tty_take(struct tty *t, bool steal)
{
    struct process *const pi = get_curr_proc();
    int rc = 0;

    if (pi->sid != pi->pid)
        return -EPERM; /* not a session leader */

    if (pi->proc_tty)
        return pi->proc_tty == t ? 0 : -EPERM; /* just one for each session */

    disable_preemption();
    {
        if (!tty_get_session(t) || steal) {
            tty_release(t);
            pi->proc_tty = t;
            t->fg_pgid = pi->pgid;
        } else {
            rc = -EPERM;
        }
    }
    enable_preemption();
    return rc;
}
