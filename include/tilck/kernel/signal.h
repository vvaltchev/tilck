/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once

#include <tilck/common/basic_defs.h>

#include <signal.h>                   // system header
#include <asm-generic/signal-defs.h>  // system header

#define SIG_FL_PROCESS     (1 << 0)
#define SIG_FL_FAULT       (1 << 1)

struct task;
struct process;

enum sig_state {

    sig_none = 0,
    sig_in_syscall = 2,
    sig_in_usermode = 3,
    sig_in_fault = 5,

} PACKED;

int send_signal_to_group(int pgid, int sig);
int send_signal_to_session(int sid, int sig);
int send_signal2(int pid, int tid, int signum, int flags);
bool process_signals(void *curr, enum sig_state new_sig_state, void *regs);
bool has_signals_to_take(void *ti);
int take_ignored_and_stop_signals(void *curr);
bool curr_task_takes_signal(int signum);
void set_temp_sig_mask(const ulong *mask);
void drop_temp_sig_mask(void);
bool is_sigkill_pending(void *ti);
bool is_nocldstop_set(void *ti);
void drop_all_pending_signals(void *curr);
void reset_all_custom_signal_handlers(void *curr);

/*
 * A fork() copies the address space of `pi` while the others run, and nobody
 * can see the child until the end. A signal that is sent in the meanwhile to
 * all the processes of a group is for the child too: with a Ctrl+C, it must not
 * survive its parent. So, from fork_signals_begin() on, who sends a signal to
 * several processes calls fork_signals_add() for each one of them, and also for
 * the ones that it's going to skip, as init. Then, fork_signals_end() sends the
 * signals to the child, which is in the table of the tasks. NULL means no
 * child.
 *
 * A signal that is sent just to the parent is not for the child.
 *
 * NOTE: with more threads, the fork() of one of them waits for the one of
 * another, at the locks that do_fork() acquires first. By then, a signal to the
 * group would not be recorded for it: that will need a count, and to begin
 * before the locks.
 */
void fork_signals_begin(struct process *pi);
void fork_signals_add(struct process *pi, int signum);
void fork_signals_end(struct process *pi, struct task *child);

static inline int send_signal(int tid, int signum, int flags)
{
    return send_signal2(tid, tid, signum, flags);
}

#define K_SIGACTION_MASK_WORDS                              (_NSIG / NBITS)
