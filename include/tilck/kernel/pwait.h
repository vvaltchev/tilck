/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * What ppoll() and pselect6() have in common: the wait has a time limit, that
 * the kernel replaces with the time left, and a signal mask, that is the one of
 * the process until the end of the call.
 *
 * A system call that uses these functions needs the flag SYSFL_NO_PREEMPT. It
 * runs with the preemption enabled from pwait_begin() to pwait_end(), but not
 * after that. This way, nothing can happen to the pending signals between
 * pwait_end() and process_signals(), which delivers them.
 */

#pragma once

#include <tilck/common/basic_defs.h>
#include <tilck/kernel/sys_types.h>

/* The format of the time limit in the memory of the user */
enum pwait_time_fmt {
    pwait_time32,                    /* struct k_timespec32 */
    pwait_time64,                    /* struct k_user_timespec64 */
};

struct pwait {

    u64 ticks;                       /* what to wait: it can be WAIT_FOREVER */
    u64 start;                       /* when the wait began, in ticks */
    struct k_timespec64 limit;       /* meaningful only with `u_limit` */

    void *u_limit;                   /* NULL if there is no time limit */
    enum pwait_time_fmt fmt;
};

int pwait_begin(struct pwait *w,
                void *u_limit,
                enum pwait_time_fmt fmt,
                const sigset_t *u_mask,
                size_t mask_size);

long pwait_end(struct pwait *w, long rc);
