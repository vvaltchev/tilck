# Job control

The plan for job control in Tilck, as on Linux. Started on 2026-12-24 at the
owner's request, after a round on defects left several of its edges open
(D-190 to D-193, D-195 to D-197 of `storage-stack-review.html`).

**Status:** started; nothing implemented yet. This file is updated as the
work goes: the section "What Linux does" gets the measured values, and "What
was done" the commits.

## The goal

BusyBox `ash`, built with job control, works on Tilck as on Linux:

- `cmd &`, Ctrl+Z, `jobs`, `fg`, `bg`, `kill %1`;
- a pipeline is one job;
- a background job that reads the terminal stops, and one that writes stops
  if the terminal says so (`stty tostop`);
- a shell that exits with stopped jobs does not leave them stopped for ever.

The owner's rule: where there is no architectural reason to differ, Tilck
behaves as Linux does. So every behaviour here is measured on Linux first
(a small C program, on this host), and the tests carry the measured values.

## The terms

- **Process group:** a set of processes with one id, the pid of the process
  that created it. A shell puts each job (a command or a whole pipeline) in
  a group of its own.
- **Session:** a set of groups. A login shell is the leader of one.
- **Controlling terminal:** the terminal of a session. It has one
  **foreground group**: the only one that may read it. The others are in the
  background.
- **Stop signals:** `SIGSTOP`, `SIGTSTP` (Ctrl+Z), `SIGTTIN` (a background
  read), `SIGTTOU` (a background write or change of the terminal). Their
  default action stops the process until `SIGCONT`.
- **Orphaned group:** a group in which no process has its parent in another
  group of the same session. Nobody is left to continue its processes if
  they stop, so the kernel does not let them stay stopped.

## What exists already

- Groups, sessions, the controlling terminal and its foreground group
  (`struct process`: `pgid`, `sid`, `proc_tty`; `struct tty`: `fg_pgid`).
- Ctrl+C and Ctrl+\ signal the foreground group.
- The stop of a task as in the classic UNIX kernels (D-81): the sender
  stops a task that runs in user mode at once, and marks one that is in the
  kernel (`stop_pending`); that one stops on its way back to user space, or
  inside a wait that a signal can end (`stop_curr_task_in_wait()`), where it
  owns no lock, and checks again what it waited for when it is continued.
- `SIGTTIN` for a background reader, and the test for an orphaned group
  (D-164).
- `waitpid()` with `WUNTRACED`, `WCONTINUED`, a group (`-pgid`) and 0;
  `SIGCHLD` to the parent when a child stops, continues or dies.
- `init` gives every shell a session of its own, the terminal and the
  foreground (D-172).

## What is missing, and the design of each part

### 1. `setpgid()`, `getsid()`

Today any process of the caller's session can be moved, a session leader
can change group, and a group that does not exist is accepted.

Linux's rules, to be confirmed by the measurements:

- the target is the caller or one of its children, otherwise ESRCH;
- a child that has called `execve()` cannot be moved: EACCES;
- a session leader cannot change group: EPERM;
- the child must be in the caller's session: EPERM;
- the new group is the target's own pid (a new group), or a group that
  exists in the same session: otherwise EPERM;
- `getsid(pid)` answers for `pid`, or ESRCH.

A change of group can leave a group orphaned: see part 3.

### 2. The stop signals

All in `kernel/signal.c`. This part is reviewed line by line.

**A blocked stop signal stays pending (D-190).** Today the sender stops the
target whatever its mask says. Decided by the owner on 2026-12-24, as the
simplest option for now:

- `SIGTSTP`, `SIGTTIN` or `SIGTTOU` sent to a task that blocks it goes into
  the pending set, like any other signal (`SIGSTOP` cannot be blocked).
- The check that already runs on the way back to user space finds it once
  it is unblocked. If its action is then the default one, the task stops
  there, instead of a handler being prepared. If a handler was installed
  in between, the handler runs: the action is read at delivery, as on
  Linux.
- An unblocked stop signal keeps today's path: the sender stops the target.
- Cost: nothing when no signal is pending.

One place needs more than that: `sigsuspend()`. It unblocks signals only
while it waits, so a pending stop signal becomes deliverable inside it. On
Linux the process stops and, after `SIGCONT`, goes on waiting, because no
handler ran. So the wait of `pause()` and `sigsuspend()` takes the pending
stops itself, and only a signal with a handler (or a fatal one) ends it.
One function of `signal.c` does "stop for the pending stop signals that are
deliverable now", used by the delivery point and by that wait.

The alternatives, kept for the study of the whole signal handling
(`TODO.md`): act where the mask changes (`sigprocmask()`, `sigsuspend()`,
the return from a handler); or take every stop at delivery, blocked or not,
which is Linux's model and would replace the sender-side stop of D-81.

**`SIGCONT` and the stop signals cancel each other.** When `SIGCONT` is
sent, the pending stop signals of the target are discarded, also when
`SIGCONT` itself is blocked or ignored. When a stop signal is sent, a
pending `SIGCONT` is discarded.

**`SIGKILL` wins over a stop (D-195).** A stop signal that arrives while
`SIGKILL` is pending must not stop the task: it has to run in order to die.
Invariant: a task with `SIGKILL` pending is never STOPPED and has no
`stop_pending`; asserted where a task is stopped.

**No stop for an orphaned group.** `SIGTSTP`, `SIGTTIN` and `SIGTTOU` with
the default action are discarded when the target's group is orphaned.
`SIGSTOP` always stops.

**`SA_NOCLDSTOP`.** `sigaction()` refuses it with EINVAL today. It is
accepted: with it, the parent gets no `SIGCHLD` when a child stops or
continues, only when it dies.

### 3. Orphaned groups (D-191)

When a group becomes orphaned and one of its processes is stopped, every
process of the group gets `SIGHUP` and then `SIGCONT`: the first tells it
that its session is gone (and ends it, by default), the second lets it run
to act on the first.

A group can become orphaned in three ways, and one function of
`kernel/process.c` is called from the three:

- a process exits: its own group, and the group of each of its children,
  may have lost the last link to the rest of the session;
- `setpgid()` moves a process;
- `setsid()` takes a process out of its session.

The check walks the tasks, as `is_proc_group_orphaned()` does today. It runs
at exit and in two rare system calls, never on a hot path.

### 4. The terminal

All in `kernel/tty/`.

- **Ctrl+Z** sends `SIGTSTP` to the foreground group. Today it prints "SUSP
  not supported yet".
- **A change of the terminal from the background (D-192).** `tcsetpgrp()`,
  `tcsetattr()` and the other calls that change the terminal, made by a
  process of a background group, send `SIGTTOU` to its group. If the caller
  blocks or ignores `SIGTTOU`, the call goes on (that is how a shell gives
  the terminal to a job); if its group is orphaned, EIO. One helper of the
  tty code owns the rule, next to the one for reads.
- **A write from the background** is allowed, unless the terminal has
  `TOSTOP` set: then `SIGTTOU`, with the same exceptions.
- **`TIOCSCTTY` (D-193).** Decided by the owner on 2026-12-24: `init` keeps
  the first terminal as its own controlling terminal. So the shell that
  `init` starts there takes a terminal that belongs to another session. On
  Linux that is `TIOCSCTTY` with the argument 1, which root may use; without
  it the call fails with EPERM. Tilck gets the same rule, and `init` passes
  1. A call on the caller's own terminal succeeds.
- **`TIOCGSID`**, missing today.
- **A session leader that gives up the terminal (`TIOCNOTTY`) or exits:**
  the foreground group gets `SIGHUP` and `SIGCONT`, and every process of the
  session loses the terminal. A TODO in the code today.
- **`TCGETS`** copies the settings with the preemption enabled (D-196).
- **The check on the foreground after a stop (D-197):** a reader that was
  stopped and continued while waiting for input checks again whether it is
  in the foreground.

### 5. `wait`

The status of a stopped child (`WUNTRACED`) and of a continued one
(`WCONTINUED`), each reported once; what `WNOHANG` returns in each state;
`SIGCHLD` and its `SA_NOCLDSTOP`. Checked against Linux case by case and
fixed where it differs.

### What is not needed

A mechanism to restart system calls. A task stops inside its wait and
checks again when it is continued, so a `read()` stopped by Ctrl+Z goes on
by itself after `fg`.

### Out of scope

Pseudo terminals; `SA_RESTART`; the hang-up of a terminal; stopping the
parent of a `vfork()` in progress (it stays as it is: the signal waits).

## What Linux does

To be filled with the measurements, one table per part. The cases to
measure, at least:

- `setpgid()`: each error above, and the success cases a shell uses (the
  parent and the child both setting the child's group);
- a blocked `SIGTSTP`: pending, then unblocked with the default action, with
  a handler installed in between, and inside `sigsuspend()`;
- `SIGCONT` sent while a stop signal is pending and blocked, and the other
  way round;
- `SIGSTOP` right after `SIGKILL`;
- `SIGTSTP`, `SIGTTIN`, `SIGTTOU` and `SIGSTOP` to a process of an orphaned
  group;
- a group that becomes orphaned with a stopped process, in the three ways;
  with and without a handler for `SIGHUP`; with no stopped process;
- `tcsetpgrp()` and `tcsetattr()` from the background: default, blocked,
  ignored, orphaned;
- a background write with and without `TOSTOP`;
- `TIOCSCTTY` with 0 and 1, on a free terminal, on the caller's own, on one
  of another session;
- a session leader's exit and `TIOCNOTTY`: who gets which signal, who loses
  the terminal;
- the wait statuses.

## BusyBox

- `CONFIG_ASH_JOB_CONTROL=y` in `other/busybox.config`, and BusyBox rebuilt
  in the toolchain (four installs: i386, x86_64, riscv64 for both boards).
- **The config file is not committed with this work.** The owner commits it
  later, together with the rebuild of the toolchain containers that CI
  uses. Until then:
  - a local build stops with an error when the config in the tree differs
    from the installed BusyBox's, so every local checkout that builds
    carries the change, uncommitted;
  - CI is not affected: its containers match the committed file;
  - CI proves the kernel side with the C tests below, and nothing about
    `ash`.

What `ash` uses, read from its source: it opens `/dev/tty`, waits until it
is in the foreground (`tcgetpgrp()`, `SIGTTIN` to itself otherwise), makes
its own group, takes the terminal (`tcsetpgrp()`), and ignores `SIGTSTP`,
`SIGTTIN` and `SIGTTOU`. For each job it forks, and both the parent and the
child call `setpgid()` for the child and, for a foreground job,
`tcsetpgrp()`. It waits with `waitpid(-1, WUNTRACED [| WNOHANG])` and
`sigsuspend()`, with a handler for `SIGCHLD`. `fg` is `tcsetpgrp()` and
`SIGCONT` to the group; `bg` is `SIGCONT` alone.

## Tests

- **Committed, run by CI:** system tests in C that do what a job-control
  shell does. Each passes on Linux, where its expected values were measured,
  and gives the terminal back as it found it.
- **Interactive, with the job-control BusyBox:** tests that type into `ash`:
  Ctrl+Z on `cat`, `jobs`, `fg`, `bg`, a pipeline, `sleep 100 &` with
  `kill %1`, exit with a stopped job. With a shell built without job control
  they say that they skip: CI stays green and proves nothing about `ash`
  until the config is committed.
- The whole suite in both boot modes, on i386 and riscv64, and the other
  interactive tests with the new shell.

## The order of the work

1. This file, the line in `ROADMAP.md`, the entry in `TODO.md`.
2. The C tests, run on Linux: they are the reference.
3. One commit per part, each with its tests: `setpgid()`, the stop signals,
   orphaned groups, the terminal, `wait`.
4. BusyBox rebuilt, the interactive tests, everything run.
5. The documents: the rows closed, the measurements, what is left.

An Opus agent implements, in one worktree, part by part. The architect
reviews every commit before the next part starts, the signal and scheduler
parts line by line and with probes of his own. A change that adds work to
a hot path or needs a new invariant stops for a decision.

## What was done

Nothing yet.
