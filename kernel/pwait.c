/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>

#include <tilck/kernel/pwait.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/signal.h>
#include <tilck/kernel/datetime.h>
#include <tilck/kernel/timer.h>
#include <tilck/kernel/user.h>
#include <tilck/kernel/errno.h>

/*
 * A time limit longer than this, 136 years, is as good as no limit. Up to here,
 * the nanoseconds fit in the 64 bits that timespec_to_ticks() uses.
 */
#define PWAIT_MAX_SECS               UINT32_MAX

static int pwait_read_limit(struct pwait *w)
{
    struct k_timespec32 ts32;
    struct k_user_timespec64 ts64;

    if (w->fmt == pwait_time32) {

        if (copy_from_user(&ts32, w->u_limit, sizeof(ts32)))
            return -EFAULT;

        w->limit = (struct k_timespec64) {
            .tv_sec = ts32.tv_sec,
            .tv_nsec = ts32.tv_nsec,
        };

    } else {

        if (copy_from_user(&ts64, w->u_limit, sizeof(ts64)))
            return -EFAULT;

        w->limit = (struct k_timespec64) {
            .tv_sec = ts64.tv_sec,
            .tv_nsec = (long)ts64.tv_nsec, /* see struct k_user_timespec64 */
        };
    }

    if (w->limit.tv_sec < 0 || !IN_RANGE(w->limit.tv_nsec, 0, BILLION))
        return -EINVAL;

    if (w->limit.tv_sec <= PWAIT_MAX_SECS)
        w->ticks = timespec_to_ticks(&w->limit);

    return 0;
}

/*
 * Replace the time limit of the program with the time that is left. If that is
 * not possible, the program does not get to know it, as on Linux: at this point
 * the wait is over, and what it returns matters more.
 */
static void pwait_write_time_left(struct pwait *w)
{
    struct k_timespec64 left;
    struct k_timespec64 elapsed;
    struct k_timespec32 ts32;
    struct k_user_timespec64 ts64;

    ticks_to_timespec(get_ticks() - w->start, &elapsed);
    left.tv_sec = w->limit.tv_sec - elapsed.tv_sec;
    left.tv_nsec = w->limit.tv_nsec - elapsed.tv_nsec;

    if (left.tv_nsec < 0) {
        left.tv_sec--;
        left.tv_nsec += BILLION;
    }

    if (left.tv_sec < 0)
        left = (struct k_timespec64) { 0 };

    if (w->fmt == pwait_time32) {

        ts32 = to_k_timespec32(left);
        copy_to_user(w->u_limit, &ts32, sizeof(ts32));

    } else {

        ts64 = (struct k_user_timespec64) {
            .tv_sec = left.tv_sec,
            .tv_nsec = left.tv_nsec,
        };

        copy_to_user(w->u_limit, &ts64, sizeof(ts64));
    }
}

/*
 * Read the time limit and the signal mask, both optional, and begin to use that
 * mask. When this function fails, there is nothing to undo: the system call has
 * just to return the error, without calling pwait_end().
 */
int pwait_begin(struct pwait *w,
                void *u_limit,
                enum pwait_time_fmt fmt,
                const sigset_t *u_mask,
                size_t mask_size)
{
    struct task *curr = get_curr_task();
    ulong mask[K_SIGACTION_MASK_WORDS];
    int rc;

    ASSERT(!is_preemption_enabled()); /* Thanks to SYSFL_NO_PREEMPT */

    *w = (struct pwait) {
        .ticks = WAIT_FOREVER,
        .u_limit = u_limit,
        .fmt = fmt,
    };

    if (u_limit) {
        if ((rc = pwait_read_limit(w)))
            return rc;
    }

    if (u_mask) {

        if (mask_size != sizeof(mask))
            return -EINVAL;

        if (copy_from_user(mask, u_mask, sizeof(mask)))
            return -EFAULT;

        /*
         * A signal that was pending and that the new mask does not block is
         * taken here, if the process ignores it or if it stops the process. Any
         * other one will end the wait: see pending_signals().
         */
        set_temp_sig_mask(mask);
        take_ignored_and_stop_signals(curr);
    }

    enable_preemption();
    w->start = get_ticks();
    return 0;
}

/* The end of a system call that is going to return `rc`: it returns that too */
long pwait_end(struct pwait *w, long rc)
{
    struct task *curr = get_curr_task();

    if (w->u_limit)
        pwait_write_time_left(w);

    disable_preemption(); /* until process_signals(): see pwait.h */

    if (curr->restore_old_mask) {

        /*
         * If a signal has ended the wait, it has to be delivered: the mask of
         * the call remains, and process_signals() replaces it after it has
         * chosen the signal. In any other case, the signals that just that mask
         * lets in must stay pending, as on Linux: from now on, use the old one.
         *
         * That signal could be no longer there: SIGCONT and the stop signals
         * discard each other.
         */
        if (rc != -EINTR || take_ignored_and_stop_signals(curr) < 0)
            drop_temp_sig_mask();
    }

    return rc;
}
