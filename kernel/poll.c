/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_userlim.h>
#include <tilck/common/basic_defs.h>

#include <tilck/kernel/syscalls.h>
#include <tilck/kernel/user.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/fs/vfs.h>
#include <tilck/kernel/pwait.h>
#include <tilck/kernel/timer.h>

/*
 * The files that poll() watches. The call has a reference to the handle of each
 * descriptor until it ends: what it waits on goes away with the file.
 */
struct poll_ctx {
    struct pollfd *fds;
    nfds_t nfds;
    fs_handle handles[KRN_MAX_HANDLES];   /* NULL, for the ones not open */
};

static fs_handle
poll_get_handle(struct poll_ctx *c, nfds_t i)
{
    const int fd = c->fds[i].fd;
    return IN_RANGE(fd, 0, KRN_MAX_HANDLES) ? c->handles[fd] : NULL;
}

static int
poll_count_conds(struct poll_ctx *c)
{
    struct pollfd *const fds = c->fds;
    int cnt = 0;

    for (nfds_t i = 0; i < c->nfds; i++) {

        fs_handle h;

        fds[i].revents = 0;
        h = poll_get_handle(c, i);

        if (!h)
            continue; /* not a file: see poll_count_ready_fds() */

        if (fds[i].events & (POLLIN | POLLRDNORM | POLLRDBAND | POLLPRI)) {

            fds[i].events |= POLLIN; /* treat all IN events as POLLIN */

            if (vfs_get_rready_cond(h))
                cnt++;
        }

        if (fds[i].events & (POLLOUT | POLLWRNORM | POLLWRBAND)) {

            fds[i].events |= POLLOUT; /* treat all OUT events as POLLOUT */

            if (vfs_get_wready_cond(h))
                cnt++;
        }

        if (fds[i].events & POLL_MSG) {
            /* TODO (future): add support for POLL_MSG */
        }

        if (vfs_get_except_cond(h))
            cnt++; /* poll() automatically listens for exception events */
    }

    return cnt;
}

static void
poll_set_conds(struct poll_ctx *ctx, struct multi_obj_waiter *w, int cond_cnt)
{
    struct pollfd *const fds = ctx->fds;
    int idx = 0;

    for (nfds_t i = 0; i < ctx->nfds; i++) {

        fs_handle h = poll_get_handle(ctx, i);

        if (!h)
            continue; /* not a file: see poll_count_ready_fds() */

        if (fds[i].events & POLLIN) {

            struct kcond *c = vfs_get_rready_cond(h);

            if (c != NULL) {
                ASSERT(idx < cond_cnt);
                mobj_waiter_set(w, idx++, WOBJ_KCOND, c, &c->wait_list);
            }
        }

        if (fds[i].events & POLLOUT) {

            struct kcond *c = vfs_get_wready_cond(h);

            if (c != NULL) {
                ASSERT(idx < cond_cnt);
                mobj_waiter_set(w, idx++, WOBJ_KCOND, c, &c->wait_list);
            }
        }

        if (true) {

            /*
             * poll() always waits for exceptions: "if (true)" has been used
             * just for symmetry with the other cases
             */

            struct kcond *c = vfs_get_except_cond(h);

            if (c != NULL) {
                ASSERT(idx < cond_cnt);
                mobj_waiter_set(w, idx++, WOBJ_KCOND, c, &c->wait_list);
            }
        }

    }
}

/*
 * Every condition of each fd, all of them at once, as on Linux: an fd can be
 * readable or writable and have an error or a hang-up too, which are reported
 * without being asked for (a pipe with no reader left reports POLLERR, also
 * to whoever waits for POLLOUT). Returns the count of fds with any condition.
 *
 * An fd that is not open is one of them (POLLNVAL). So, when there is something
 * to wait for, all of them are open, or negative: these are just ignored.
 */
static int
poll_count_ready_fds(struct poll_ctx *c)
{
    struct pollfd *const fds = c->fds;
    int rc;
    int cnt = 0;

    for (nfds_t i = 0; i < c->nfds; i++) {

        fs_handle h = poll_get_handle(c, i);

        if (fds[i].fd < 0)
            continue;

        if (!h) {
            fds[i].revents = POLLNVAL; /* invalid file descriptor */
            cnt++;
            continue;
        }

        /*
         * The errors come first: POLLHUP without POLLIN says that nothing is
         * left to read. Looked for last, it could be the hang-up of a writer
         * that wrote something since the check for POLLIN.
         */
        if ((rc = vfs_except_ready(h)))
            fds[i].revents |= rc > 0 ? rc : POLLERR;

        if ((fds[i].events & POLLIN) && vfs_read_ready(h))
            fds[i].revents |= POLLIN;

        if ((fds[i].events & POLLOUT) && vfs_write_ready(h))
            fds[i].revents |= POLLOUT;

        if (fds[i].revents)
            cnt++;
    }

    return cnt;
}

static int
poll_wait_on_cond(struct poll_ctx *c, u64 ticks, int cond_cnt)
{
    const bool time_limit = ticks != WAIT_FOREVER;
    struct multi_obj_waiter *waiter = NULL;
    int ready_fds_cnt = 0;
    struct task *curr = get_curr_task();
    u64 start_ticks = 0;

    if (!(waiter = allocate_mobj_waiter(cond_cnt)))
        return -ENOMEM;

    poll_set_conds(c, waiter, cond_cnt);

    if (time_limit)
        start_ticks = get_ticks();

    while (true) {

        /*
         * Check readiness with preemption enabled: the *_ready
         * callbacks (e.g. pipe_read_ready) may take mutexes that
         * can block.
         */
        ready_fds_cnt = poll_count_ready_fds(c);
        if (ready_fds_cnt > 0)
            break;

        /*
         * Preempt-disabled section: detect missed signals, arm the
         * timer, and enter sleep. No blocking calls past this point.
         *
         * A kcond may have fired during the readiness check while we
         * were in RUNNING state: the signal was recorded in
         * waiter->signaled_list but could not wake us (we were
         * already running). Re-arm fired elements and re-check.
         */
        disable_preemption();

        if (mobj_waiter_rearm_signaled(waiter)) {
            enable_preemption();
            continue;
        }

        /*
         * Not with a signal pending: if it came before this point, who sent
         * it could not wake us up, and nobody would do it later. The check is
         * in the same critical section as the sleep: see kcond_wait_sig().
         */
        if (pending_signals()) {
            enable_preemption();
            break;
        }

        /*
         * Arm the wakeup timer inside the preempt-disabled section
         * so irq_resched cannot consume timer_ready between the
         * arming and enter_sleep_wait_state(). The timer is armed
         * fresh before every sleep and cancelled on kcond wake-up,
         * so it is never alive during the preemption-enabled
         * readiness check above.
         */
        if (time_limit) {

            const u64 elapsed = get_ticks() - start_ticks;

            if (elapsed >= ticks) {
                enable_preemption();
                break;
            }

            task_set_wakeup_timer(curr, ticks - elapsed);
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

        /*
         * Kcond signal woke us. Cancel the timer and re-arm the
         * fired element so the next readiness check finds us
         * registered on all kcond wait_lists.
         */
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

    return ready_fds_cnt;
}

/* Returns the number of the ready files, or an error */
static int poll_wait_ready(struct poll_ctx *c, u64 ticks)
{
    int ready_fds_cnt;
    int cond_cnt = 0;

    ready_fds_cnt = poll_count_ready_fds(c);

    if (ready_fds_cnt > 0)
        return ready_fds_cnt;

    if (ticks > 0)
        cond_cnt = poll_count_conds(c);

    if (cond_cnt > 0)
        return poll_wait_on_cond(c, ticks, cond_cnt);

    if (ticks > 0)
        kernel_sleep_sig(ticks);

    if (pending_signals())
        return -EINTR;

    return poll_count_ready_fds(c);
}

/* Wait up to `ticks`: it can be 0 or WAIT_FOREVER */
static int do_poll(struct pollfd *user_fds, nfds_t nfds, u64 ticks)
{
    int rc, ready_fds_cnt;
    struct task *curr = get_curr_task();
    struct pollfd *fds = curr->args_copybuf;
    struct poll_ctx ctx = {
        .fds = fds,
        .nfds = nfds,
        .handles = { 0 },
    };

    if (nfds > ARGS_COPYBUF_SIZE / sizeof(struct pollfd))
        return -EINVAL; /* too many: from now on, their size cannot wrap */

    if (copy_from_user(fds, user_fds, sizeof(struct pollfd) * nfds))
        return -EFAULT;

    for (u32 i = 0; i < nfds; i++) {

        const int fd = fds[i].fd;
        fds[i].revents = 0;

        if (IN_RANGE(fd, 0, KRN_MAX_HANDLES) && !ctx.handles[fd])
            ctx.handles[fd] = get_fs_handle(fd);
    }

    ready_fds_cnt = poll_wait_ready(&ctx, ticks);
    put_fs_handles(ctx.handles);

    if (ready_fds_cnt < 0)
        return ready_fds_cnt;

    rc = copy_to_user(user_fds, fds, sizeof(struct pollfd) * nfds);
    if (rc)
        return rc;

    return ready_fds_cnt;
}

int sys_poll(struct pollfd *user_fds, nfds_t nfds, int timeout)
{
    u64 ticks = WAIT_FOREVER;

    if (timeout >= 0)
        ticks = timeout ? MAX(ms_to_ticks((u64)timeout), 1u) : 0;

    return do_poll(user_fds, nfds, ticks);
}

static long
do_ppoll(struct pollfd *user_fds,
         nfds_t nfds,
         void *u_limit,
         enum pwait_time_fmt fmt,
         const sigset_t *u_mask,
         size_t mask_size)
{
    struct pwait w;
    int rc;

    if ((rc = pwait_begin(&w, u_limit, fmt, u_mask, mask_size)))
        return rc;

    return pwait_end(&w, do_poll(user_fds, nfds, w.ticks));
}

long sys_ppoll(struct pollfd *user_fds,
               unsigned int nfds,
               struct k_user_timespec64 *u_limit,
               const sigset_t *u_mask,
               size_t mask_size)
{
    return do_ppoll(user_fds, nfds, u_limit, pwait_time64, u_mask, mask_size);
}

long sys_ppoll_time32(struct pollfd *user_fds,
                      unsigned int nfds,
                      struct k_timespec32 *u_limit,
                      const sigset_t *u_mask,
                      size_t mask_size)
{
    return do_ppoll(user_fds, nfds, u_limit, pwait_time32, u_mask, mask_size);
}
