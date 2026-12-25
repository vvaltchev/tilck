# Job control

The plan for job control in Tilck, as on Linux. Started on 2026-12-24 at the
owner's request, after a round on defects left several of its edges open
(D-190 to D-193, D-195 to D-197 of `storage-stack-review.html`).

**Status:** part 1 of 5 is done. Linux was measured for all the parts: the
tables are in `job-control-linux-reference.md`. The measurements changed the
plan in several places, and found that part 2 has to begin with how the
kernel knows that a signal handler is running. "What was done" has the
commits.

## The goal

BusyBox `ash`, built with job control, works on Tilck as on Linux:

- `cmd &`, Ctrl+Z, `jobs`, `fg`, `bg`, `kill %1`;
- a pipeline is one job;
- a background job that reads the terminal stops, and one that writes stops
  if the terminal says so (`stty tostop`);
- a shell that exits with stopped jobs does not leave them stopped for ever.

The owner's rule: where there is no architectural reason to differ, Tilck
behaves as Linux does. So every behaviour here was measured on Linux first,
and the tests carry the measured values.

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
  group of the same session. Such a parent is a **link**. With no link,
  nobody is left to continue the processes of the group if they stop, so the
  kernel does not let them stay stopped.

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

## The parts

### 1. `setpgid()`, `getsid()`: done

The rules, in the order of the checks:

- the group is negative: EINVAL;
- the target is not the caller nor one of its children, a dead one that
  nobody waited for included: ESRCH;
- a child in another session: EPERM;
- a child that has called `execve()`: EACCES;
- the leader of a session: EPERM;
- the group is neither the target's own pid nor a group that exists in the
  same session: EPERM. A group exists as long as it has a process, even just
  a zombie.

`getsid(pid)` answers for `pid`, or ESRCH. `setsid()` was right already.

A child is marked as "has called `execve()`" before its close-on-exec
handles are closed: a parent that waits for the end of such a pipe must find
the mark.

### 2. The signals

All in `kernel/signal.c` and the two files that build the frame of a handler
(`kernel/arch/i386/process32.c`, `kernel/arch/riscv/process_riscv.c`). This
part is reviewed line by line. It is three steps, each a commit or more.

#### 2.1 A running handler is known by the signal mask alone

**The problem.** The kernel counts the handlers in progress
(`nested_sig_handlers`), and only `rt_sigreturn()` lowers the count. While
it is not zero, no handler starts, `sigsuspend()` fails with EPERM and a
wait is not interrupted, not even by `SIGKILL`. A program can leave a handler
without `rt_sigreturn()`, with `longjmp()`: the count never goes down, and
the process handles no signal ever again. `ash` leaves its handler of Ctrl+C
that way. Measured with today's shell: one Ctrl+C at the prompt, and then
`sleep 1 & wait` never ends. With job control the shell needs its handler of
`SIGCHLD` for every job in the background, so this comes first.

**The design.** The kernel keeps no record of a handler in progress. What
blocks the signals while a handler runs is the task's signal mask, and what
ends that is whoever puts the old mask back:

- **Delivery** saves, on the user stack, the registers and the mask to put
  back; then it blocks every signal and enters the handler.
- **`rt_sigreturn()`** takes the registers and the mask back from that frame.
- **A program that leaves with `longjmp()`** puts the mask back itself
  (`siglongjmp()`, or `sigprocmask()` as `ash` does), as on any UNIX.
- **`sigsuspend()`** keeps the mask to put back until its way back to user
  space: it goes into the frame of the handler that ends the wait.
- A dying task gets its own flag: today it is the count at -1.

What follows by itself: `SIGKILL` is never in the mask, so it ends a process
inside a handler; `sigprocmask()` and `sigsuspend()` work inside a handler;
`get_first_pending_sig()` and `pending_signals()` become "pending and not
blocked", with no special case.

**All the signals stay blocked while a handler runs,** as today: every
handler behaves as if it had a full `sa_mask`. The mask of each handler
would need 512 bytes more per process on i386, where a task and its process
must fit in 1024. It belongs to the study of the whole signal handling
(`TODO.md`).

**The frame is user memory.** `rt_sigreturn()` can be called by any program,
at any time, with any bytes on the stack. It takes from the frame only what
user code can set by itself: the general registers, the instruction and
stack pointers, the arithmetic flags. Today the whole saved structure is
copied back, with fields that only the kernel may write (on i386 the address
where the kernel resumes and the privilege bits of the flags, on riscv64 the
status register). To be confirmed by a test, and fixed in this step.

#### 2.2 The action of a signal is read at delivery

Today the sender reads the action. A signal that is pending when its action
changes is then treated wrongly on the way back to user space, which knows
two cases only: a handler, or else kill. Measured: a pending signal set to
`SIG_IGN` is called as a handler at address 1; one that went back to a
default of "ignore" or "stop" kills the process.

- **The sender** adds a blocked signal to the pending set, whatever its
  action. An unblocked one keeps today's path.
- **The way back to user space** takes the pending signals that are not
  blocked, the lowest number first, and reads the action of each: ignored
  (dropped), stop, terminate, handler.
- **`sigaction()`** discards a pending signal when its new action ignores
  it.

#### 2.3 The stop signals

**A blocked stop signal stays pending (D-190).** Decided by the owner on
2026-12-24, as the simplest option for now: it stops the task at delivery,
once unblocked, if its action is still the default one. An unblocked stop
signal keeps today's path: the sender stops the target.

**`sigsuspend()` and `pause()`.** `sigsuspend()` unblocks signals only while
it waits, so a pending stop signal becomes deliverable inside it. The
process stops and, after `SIGCONT`, goes on waiting, because no handler ran.
So that wait takes the deliverable stops itself, and drops the ignored
signals; only a signal with a handler, or a fatal one, ends it. One function
does it, for that wait and for the way back to user space.

**`SIGCONT` and the stop signals cancel each other.** `SIGCONT` discards the
pending stop signals of the target, also when `SIGCONT` itself is blocked,
ignored or handled. A stop signal discards a pending `SIGCONT`.

**`SIGKILL` wins over a stop (D-195).** A stop signal that arrives while
`SIGKILL` is pending does nothing. Invariant: a task with `SIGKILL` pending
is never STOPPED and has no `stop_pending`; asserted where a task is
stopped.

**The order.** Of the signals that become deliverable together, the lowest
number comes first: `SIGTERM` (15) kills before `SIGTSTP` (20) stops.

**No stop for an orphaned group.** `SIGTSTP`, `SIGTTIN` and `SIGTTOU` with
the default action are discarded when the target's group is orphaned.
`SIGSTOP` always stops.

**`SA_NOCLDSTOP`** is accepted: with it, the parent gets no `SIGCHLD` when a
child stops or continues, only when it dies. `sigaction()` returns the flag;
`fork()` copies it, `execve()` clears it.

**Assertions.** A task with `SIGKILL` pending is not stopped. A task that is
switched to in user mode has no deliverable stop pending. Outside
`sigsuspend()`, nobody waits with a deliverable stop pending.

**The alternatives for a blocked stop,** kept for the study of the whole
signal handling: act where the mask changes; or take every stop at delivery,
blocked or not, which is Linux's model and would replace the sender-side
stop of D-81.

### 3. Orphaned groups (D-191)

When a process exits and that leaves a group orphaned, and a process of the
group is stopped, every process of the group gets `SIGHUP` and then
`SIGCONT`: the first tells it that its session is gone (and ends it, by
default), the second lets it run to act on the first.

Measured, and different from the first plan:

- **Only an exit does it.** `setpgid()` and `setsid()` can leave a group
  orphaned too, and from then on its stop signals are discarded, but they
  send nothing: a stopped process stays stopped.
- **The process that exits must have been a link.** A group that was
  orphaned already gets nothing.
- It happens at the exit, not when the dead process is waited for.

So one function of `kernel/process.c`, called at exit, looks at two kinds of
group: the one of the process that exits, if its parent was a link for it,
and the one of each of its children, if the process was a link for them. The
check walks the tasks, as `is_proc_group_orphaned()` does. It runs at exit,
never on a hot path.

### 4. The terminal

All in `kernel/tty/`.

- **Ctrl+Z** sends `SIGTSTP` to the foreground group, and discards the
  input not read yet, as Ctrl+C does, unless `NOFLSH` is set. Today it
  prints "SUSP not supported yet", and `NOFLSH` is not looked at.
- **A change of the terminal from the background (D-192).** `tcsetpgrp()`,
  `tcsetattr()` in its three forms, and the other calls that change the
  terminal, made by a process of a background group, send `SIGTTOU` to its
  group. If the caller blocks or ignores `SIGTTOU`, the call goes on (that
  is how a shell gives the terminal to a job). If its group is orphaned:
  EIO, and ENOTTY for `tcsetpgrp()`. The signal comes before the check of
  the arguments. One helper of the tty code owns the rule, next to the one
  for reads.
- **A write from the background** is allowed, unless the terminal has
  `TOSTOP` set: then `SIGTTOU`, with the same exceptions, also for a write
  of no bytes.
- **`tcsetpgrp()`:** ESRCH for a group that names no process. For the pid
  of a process that leads no group, Linux says yes and POSIX says EPERM:
  Tilck keeps EPERM.
- **`TIOCSCTTY` (D-193).** On the caller's own terminal: 0, nothing changes.
  On a terminal of another session: EPERM, unless the argument is 1. Then
  the caller's session takes it, and **every process of the old session
  loses it**, with no signal.
  - Decided by the owner on 2026-12-24: `init` keeps the first terminal as
    its controlling terminal, and the shell it starts takes it with the
    argument 1.
  - Measured after that: on Linux the old session loses the terminal. So
    `init` has it until its first shell takes it. `init` does not use it
    after that: its open handles keep working.
- **`open()`** of a free terminal by a session leader that has none makes it
  its controlling terminal, unless `O_NOCTTY` is given.
- **`TIOCGSID`**, missing today.
- **The session leader gives up the terminal (`TIOCNOTTY`):** the
  foreground group gets `SIGHUP` and `SIGCONT`.
- **The session leader exits:** the foreground group gets `SIGHUP` alone. A
  stopped job is continued by the rule of part 3, where it applies.
- In both cases every process of the session loses the terminal, and the
  terminal is free for another session.
- **`TCGETS`** copies the settings with the preemption enabled (D-196).
- **The check on the foreground after a stop (D-197):** a reader that was
  stopped and continued while waiting for input checks again whether it is
  in the foreground.

**New for the users of Tilck:** with a shell that has no job control, as
today's, `cmd &` runs in the shell's own group, which is the foreground one.
It gets `SIGHUP` when the shell exits, as on Linux.

### 5. `wait`

Two differences were found:

- `waitpid()` returns EINTR when the change of the child is there already
  and `SIGCHLD` has a handler. Linux returns the child, and the handler runs
  after.
- options that `wait4()` does not know are ignored. Linux says EINVAL.

### What is not needed

A mechanism to restart system calls. A task stops inside its wait and
checks again when it is continued, so a `read()` stopped by Ctrl+Z goes on
by itself after `fg`.

### Different from Linux, on purpose

- **While a handler runs, every signal is blocked** (2.1). On Linux a
  handler with an empty `sa_mask` can be stopped by Ctrl+Z; on Tilck the
  stop waits for the handler to return. `SIGSTOP` and `SIGKILL` act at once
  on both.
- **`select()` with a timeout, stopped and continued:** Linux does not count
  the time of the stop, Tilck does, as Linux itself does for `poll()`.
- **`tcsetpgrp()` with the pid of a process that leads no group:** EPERM, as
  POSIX says.

### Out of scope

Pseudo terminals; `SA_RESTART`; the mask of each handler (`sa_mask`,
`SA_NODEFER`); the hang-up of a terminal (on Linux the open handles of a
console or of a serial port are dead after the session leader exits);
stopping the parent of a `vfork()` in progress (it stays as it is: the
signal waits).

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

What `ash` 1.36.1 asks of the kernel is a table of the reference file. In
short: it opens `/dev/tty`, waits until it is in the foreground, makes its
own group, takes the terminal, and ignores `SIGTSTP` and `SIGTTOU` (not
`SIGTTIN`). For each job it forks, and both the parent and the child call
`setpgid()` for the child and, for a foreground job, `tcsetpgrp()`. It waits
with `waitpid(-1, WUNTRACED [| WNOHANG])` and `sigsuspend()`, with a handler
for `SIGCHLD`. `fg` is `tcsetpgrp()` and `SIGCONT` to the group; `bg` is
`SIGCONT` alone. It leaves its handler of `SIGINT` with `longjmp()`, after
unblocking every signal.

## Tests

- **Committed, run by CI:** system tests in C that do what a job-control
  shell does. Each passes on Linux, where its expected values were measured,
  and gives the terminal back as it found it.
- **Interactive, with the job-control BusyBox:** tests that type into `ash`:
  Ctrl+Z on `cat`, `jobs`, `fg`, `bg`, a pipeline, `sleep 100 &` with
  `kill %1`, exit with a stopped job, and all of it again after a Ctrl+C at
  the prompt. With a shell built without job control they say that they
  skip: CI stays green and proves nothing about `ash` until the config is
  committed.
- The whole suite in both boot modes, on i386 and riscv64, and the other
  interactive tests with the new shell.

## The order of the work

1. This file, the line in `ROADMAP.md`, the entry in `TODO.md`. Done.
2. Linux measured for all the parts. Done.
3. Part 1. Done.
4. Part 2, in its three steps; the architect reviews each before the next.
5. Parts 3, 4 and 5, one commit or more each, with their tests.
6. BusyBox rebuilt, the interactive tests, everything run.
7. The documents: the rows closed, what is left.

An Opus agent implements, in one worktree, part by part. The architect
reviews every commit before the next part starts, the signal and scheduler
parts line by line and with probes of his own. A change that adds work to
a hot path or needs a new invariant stops for a decision.

## What was done

- **2026-12-24, the measurements.** One program with a case per row of the
  reference, run on Linux as a user and as root (pseudo terminal, console,
  serial port) and on Tilck. It confirmed D-190 to D-193, D-195 and D-197 by
  runs (D-196 was not tried), and found the defects that became steps 2.1
  and 2.2.
- **2026-12-24, part 1: `d1d220f44`.** `setpgid()` and `getsid()` with
  Linux's rules, and the mark of `execve()` moved before the close of the
  close-on-exec handles. New tests `setpgid1`, `setpgid2`, `getsid`; `wpid6`
  no longer joins a group that may not exist yet (it failed on Linux in two
  runs of three). All the 15 cases of part 1 give what Linux gives.
