/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_userlim.h>
#include <tilck/common/basic_defs.h>
#include <tilck/common/utils.h>

#include <tilck/kernel/syscalls.h>
#include <tilck/kernel/user.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/fs/vfs.h>
#include <tilck/kernel/pwait.h>
#include <tilck/kernel/timer.h>

struct select_ctx {
    int nfds;
    fd_set *sets[3];
    fd_set *rsets[3];
    fd_set *u_sets[3];
    int cond_cnt;
    u64 ticks;               /* what to wait: it can be 0 or WAIT_FOREVER */

    /*
     * The handle of each descriptor in the sets, and NULL for all the others.
     * The call has a reference to each of them until it ends: what it waits on
     * goes away with the file.
     */
    fs_handle handles[KRN_MAX_HANDLES];
};

/*
 * What select() says of a file, as on Linux: an error (POLLERR) makes it ready
 * for a read and for a write, a hang-up (POLLHUP) for a read. The operation
 * then fails, or finds the end of the file, without waiting. This is also for
 * the operation that a file does not have, like the read on the write end of a
 * pipe. The third set is not for the errors, but for the exceptional data
 * (POLLPRI), which no file of Tilck has.
 */
static int select_read_ready(fs_handle h)
{
    return vfs_read_ready(h) || (vfs_except_ready(h) & (POLLERR | POLLHUP));
}

static int select_write_ready(fs_handle h)
{
    return vfs_write_ready(h) || (vfs_except_ready(h) & POLLERR);
}

static int select_except_ready(fs_handle h)
{
    return false;
}

static const func_rwe_ready grf[3] = {
    &select_read_ready,
    &select_write_ready,
    &select_except_ready,
};

struct select_wait {
    int set;
    func_get_rwe_cond get_cond;
};

/*
 * What to wait on, for the files of each set. Nothing makes a file ready in the
 * third one, but without any condition select() would return at once.
 */
static const struct select_wait select_waits[] = {
    { 0, &vfs_get_rready_cond },
    { 0, &vfs_get_except_cond },
    { 1, &vfs_get_wready_cond },
    { 1, &vfs_get_except_cond },
    { 2, &vfs_get_except_cond },
};

/*
 * Fails with -EBADF if a descriptor in the sets is not open, whatever the state
 * of the other ones is. In any case, the caller has to give back the handles.
 */
static int
select_get_handles(struct select_ctx *c)
{
    for (int i = 0; i < 3; i++) {

        if (!c->sets[i])
            continue;

        for (int fd = 0; fd < c->nfds; fd++) {

            if (!FD_ISSET(fd, c->sets[i]) || c->handles[fd])
                continue;

            if (!(c->handles[fd] = get_fs_handle(fd)))
                return -EBADF;
        }
    }

    return 0;
}

static void
select_count_cond_per_set(struct select_ctx *c,
                          fd_set *set,
                          func_get_rwe_cond gcfunc)
{
    if (!set)
        return;

    for (int i = 0; i < c->nfds; i++) {

        if (!FD_ISSET(i, set))
            continue;

        if (gcfunc(c->handles[i]))
            c->cond_cnt++;
    }
}

static void
select_set_kcond(struct select_ctx *ctx,
                 struct multi_obj_waiter *w,
                 int *idx,
                 fd_set *set,
                 func_get_rwe_cond get_cond)
{
    struct kcond *c;

    if (!set)
        return;

    for (int i = 0; i < ctx->nfds; i++) {

        if (!FD_ISSET(i, set))
            continue;

        c = get_cond(ctx->handles[i]);

        if (c) {
            ASSERT((*idx) < w->count);
            mobj_waiter_set(w, (*idx)++, WOBJ_KCOND, c, &c->wait_list);
        }
    }
}

static int
select_eval_ready_set(struct select_ctx *c,
                      fd_set *set,
                      fd_set *out,
                      func_rwe_ready is_ready)
{
    int tot = 0;

    if (!set)
        return tot;

    FD_ZERO(out);

    for (int i = 0; i < c->nfds; i++) {

        if (!FD_ISSET(i, set))
            continue;

        if (is_ready(c->handles[i])) {
            FD_SET(i, out);
            tot++;
        }
    }

    return tot;
}

/*
 * Sample the readiness of every watched fd EXACTLY ONCE, recording the
 * outcome in c->rsets[]. The input sets in c->sets[] are never touched,
 * so the caller can evaluate again after a sleep.
 *
 * Sampling once is what makes the result trustworthy. The *_ready
 * callbacks can block (pipe_read_ready() takes the pipe's mutex), so
 * two consecutive passes over the same fds are not atomic with respect
 * to other tasks and may legitimately disagree.
 */
static int
select_eval_ready(struct select_ctx *c)
{
    int count = 0;

    for (int i = 0; i < 3; i++)
        count += select_eval_ready_set(c, c->sets[i], c->rsets[i], grf[i]);

    return count;
}

static int
select_read_user_sets(fd_set *sets[3],
                      fd_set *rsets[3],
                      fd_set *u_sets[3])
{
    struct task *curr = get_curr_task();

    for (int i = 0; i < 3; i++) {

        if (!u_sets[i])
            continue;

        sets[i] = ((fd_set *)curr->args_copybuf) + i;
        rsets[i] = ((fd_set *)curr->args_copybuf) + 4 + i;

        if (copy_from_user(sets[i], u_sets[i], sizeof(fd_set)))
            return -EFAULT;
    }

    return 0;
}

static void
select_compute_cond_cnt(struct select_ctx *c)
{
    const struct select_wait *sw;

    for (int i = 0; i < ARRAY_SIZE(select_waits); i++) {
        sw = &select_waits[i];
        select_count_cond_per_set(c, c->sets[sw->set], sw->get_cond);
    }
}

/* Copy the already-sampled result sets back to user */
static int
select_write_user_sets(struct select_ctx *c)
{
    int rc;

    for (int i = 0; i < 3; i++) {

        if (!c->u_sets[i])
            continue;

        rc = copy_to_user(c->u_sets[i], c->rsets[i], sizeof(fd_set));
        if (rc)
            return rc;
    }

    return 0;
}

static int
select_wait_on_cond(struct select_ctx *c)
{
    const bool time_limit = c->ticks != WAIT_FOREVER;
    struct multi_obj_waiter *waiter = NULL;
    const struct select_wait *sw;
    int idx = 0;
    int rc = 0;
    struct task *curr = get_curr_task();
    u64 start_ticks = 0;

    if (!(waiter = allocate_mobj_waiter(c->cond_cnt)))
        return -ENOMEM;

    for (int i = 0; i < ARRAY_SIZE(select_waits); i++) {

        sw = &select_waits[i];
        select_set_kcond(c, waiter, &idx, c->sets[sw->set], sw->get_cond);
    }

    if (time_limit)
        start_ticks = get_ticks();

    while (true) {

        /*
         * Readiness check with preemption enabled — same reasoning
         * as poll_wait_on_cond(): *_ready callbacks may block.
         */
        rc = select_eval_ready(c);

        if (rc > 0)
            break;

        disable_preemption();

        /* Re-arm signals that fired during the readiness check. */
        if (mobj_waiter_rearm_signaled(waiter)) {
            enable_preemption();
            continue;
        }

        /* Not with a signal pending: see poll_wait_on_cond() */
        if (pending_signals()) {
            enable_preemption();
            break;
        }

        /*
         * Arm the timer inside the preempt-disabled section — see
         * poll_wait_on_cond() for the rationale.
         */
        if (time_limit) {

            const u64 elapsed = get_ticks() - start_ticks;

            if (elapsed >= c->ticks) {
                enable_preemption();
                break;
            }

            task_set_wakeup_timer(curr, c->ticks - elapsed);
        }

        prepare_to_wait_on_multi_obj(waiter);
        enter_sleep_wait_state();
        /* enter_sleep_wait_state() leaves preemption enabled */

        if (pending_signals())
            break;

        if (time_limit && curr->wobj.type) {
            wait_obj_reset(&curr->wobj);
            break;
        }

        if (time_limit)
            task_cancel_wakeup_timer(curr);

        disable_preemption();
        mobj_waiter_rearm_signaled(waiter);
        enable_preemption();
    }

    task_cancel_wakeup_timer(curr);
    free_mobj_waiter(waiter);

    if (pending_signals())
        return -EINTR;

    return rc;
}

/* Returns the number of the ready files, or an error, with the result sets */
static int
select_wait_ready(struct select_ctx *c)
{
    int rc = select_eval_ready(c);

    if (rc == 0) {

        select_compute_cond_cnt(c);

        if (c->cond_cnt > 0 && c->ticks > 0) {

            /*
             * The count of condition variables for all the file descriptors is
             * greater than 0. That's typical.
             */

            rc = select_wait_on_cond(c);

        } else {

            /*
             * It is not that difficult cond_cnt to be 0: it's enough the
             * specified files to NOT have r/w/e get kcond functions. Also, all
             * the sets might be NULL (see the comment below).
             */

            if (c->ticks > 0) {

                /*
                 * Corner case: no conditions on which to wait, but timeout is >
                 * 0: this is still a valid case. Many years ago the
                 * following call:
                 *    select(0, NULL, NULL, NULL, &tv)
                 * was even used as a portable implementation of nanosleep().
                 */

                kernel_sleep_sig(c->ticks);
            }

            if (pending_signals())
                return -EINTR;

            rc = select_eval_ready(c);
        }
    }

    return rc;
}

static int
do_select(int user_nfds,
          fd_set *user_rfds,
          fd_set *user_wfds,
          fd_set *user_efds,
          u64 ticks)
{
    struct select_ctx ctx = (struct select_ctx) {

        .nfds = user_nfds,
        .sets = { 0 },
        .rsets = { 0 },
        .u_sets = { user_rfds, user_wfds, user_efds },
        .cond_cnt = 0,
        .ticks = ticks,
        .handles = { 0 },
    };

    int rc;

    if (user_nfds < 0 || user_nfds > KRN_MAX_HANDLES)
        return -EINVAL;

    if ((rc = select_read_user_sets(ctx.sets, ctx.rsets, ctx.u_sets)))
        return rc;

    if (!(rc = select_get_handles(&ctx)))
        rc = select_wait_ready(&ctx);

    put_fs_handles(ctx.handles);

    if (rc < 0)
        return rc;

    {
        const int wrc = select_write_user_sets(&ctx);

        if (wrc)
            return wrc;
    }

    return rc;
}

int sys_select(int user_nfds,
               fd_set *user_rfds,
               fd_set *user_wfds,
               fd_set *user_efds,
               struct k_timeval *user_tv)
{
    u64 ticks = WAIT_FOREVER;
    u64 start, elapsed, left;
    struct k_timeval tv;
    int rc;

    if (user_tv) {

        if (copy_from_user(&tv, user_tv, sizeof(tv)))
            return -EFAULT;

        if (tv.tv_sec < 0 || tv.tv_usec < 0)
            return -EINVAL;

        /* Rounded up, as for pselect6(): only a timeout of zero is no wait */
        ticks = (u64)tv.tv_sec * KRN_TIMER_HZ;
        ticks += div_round_up64((u64)tv.tv_usec, 1000000 / KRN_TIMER_HZ);

        /* NOTE: select() can't sleep for more than UINT32_MAX ticks */
        ticks = MIN(ticks, UINT32_MAX);
    }

    start = get_ticks();
    rc = do_select(user_nfds, user_rfds, user_wfds, user_efds, ticks);
    elapsed = get_ticks() - start;

    if (user_tv && elapsed > 0) {

        left = elapsed < ticks ? ticks - elapsed : 0;

        tv = (struct k_timeval) {
            .tv_sec = (long)(left / KRN_TIMER_HZ),
            .tv_usec = (long)(left % KRN_TIMER_HZ) * (1000000 / KRN_TIMER_HZ),
        };

        /* If that's not possible, ignore it: see pwait_write_time_left() */
        copy_to_user(user_tv, &tv, sizeof(tv));
    }

    return rc;
}

/* The signal mask of pselect6() and its size: see sys_pselect6() */
struct pselect_mask {
    const sigset_t *mask;
    size_t size;
};

static long
do_pselect6(int nfds,
            fd_set *user_rfds,
            fd_set *user_wfds,
            fd_set *user_efds,
            void *u_limit,
            enum pwait_time_fmt fmt,
            const void *u_sig)
{
    struct pselect_mask sig = { 0 };
    struct pwait w;
    int rc;

    if (u_sig && copy_from_user(&sig, u_sig, sizeof(sig)))
        return -EFAULT;

    if ((rc = pwait_begin(&w, u_limit, fmt, sig.mask, sig.size)))
        return rc;

    rc = do_select(nfds, user_rfds, user_wfds, user_efds, w.ticks);
    return pwait_end(&w, rc);
}

/*
 * No system call has more than six arguments. So, the last one of pselect6() is
 * a pointer to both the pointer to the mask and its size. Any of the pointers
 * can be NULL.
 */
long sys_pselect6(int nfds,
                  fd_set *user_rfds,
                  fd_set *user_wfds,
                  fd_set *user_efds,
                  struct k_user_timespec64 *u_limit,
                  const void *u_sig)
{
    return do_pselect6(nfds,
                       user_rfds,
                       user_wfds,
                       user_efds,
                       u_limit,
                       pwait_time64,
                       u_sig);
}

long sys_pselect6_time32(int nfds,
                         fd_set *user_rfds,
                         fd_set *user_wfds,
                         fd_set *user_efds,
                         struct k_timespec32 *u_limit,
                         const void *u_sig)
{
    return do_pselect6(nfds,
                       user_rfds,
                       user_wfds,
                       user_efds,
                       u_limit,
                       pwait_time32,
                       u_sig);
}
