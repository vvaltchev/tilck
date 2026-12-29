# Job control

The plan for job control in Tilck, as on Linux. Started on 2026-12-24 at the
owner's request, after a round on defects left several of its edges open
(D-190 to D-193, D-195 to D-197 of `storage-stack-review.html`).

**Status:** the five parts are done, BusyBox is rebuilt with job control in
`ash` (locally: the config file is not committed), and job control typed in
the shell is tested end to end: see "End to end". The two defects that
those tests found are fixed. Left: the rows of the review.
Linux was measured for all the parts: the tables are in
`job-control-linux-reference.md`. The measurements changed the plan in
several places, and found that part 2 had to begin with how the kernel knows
that a signal handler is running. "What was done" has the commits, and
"Found on the way" the defects that are not part of job control.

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

#### 2.1 A running handler is known by the signal mask alone: done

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
  space. There the signal to deliver is chosen with the temporary mask, and
  then the old mask is put back at once: the frame of the handler saves it
  as any other frame does.
- **`rt_sigreturn()` is a system call like the others:** the signals that
  are pending when a handler returns are delivered on its way out, each with
  a frame of its own.
- A dying task has a flag of its own: it was the count at -1.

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
stack pointers, the arithmetic flags. The segment registers of i386 stay as
the process has them when the handler returns. Before, the whole saved
structure was copied back. Measured with forged frames:

- i386: IOPL in the flags let the process run `cli` and `sti`; a bad segment
  selector, or the VM flag, was a kernel panic; a flag of the kernel's own
  word gave the process an FPU with no save area;
- riscv64: the privilege bit of the status register made the CPU return in
  supervisor mode to an address chosen by the process;
- with no forged frame at all: a program whose first FPU instruction was in
  a handler hit an ASSERT of the kernel at the next one.

**A fault whose signal is blocked or ignored kills the process,** as on
Linux: the instruction would fault again for ever. Before, the handler ran
even with the signal blocked (two tests wanted that, and failed on Linux),
and an ignored fault never ended. As a handler runs with every signal
blocked, any fault inside a handler kills.

#### 2.2 The action of a signal is read at delivery: done

Before, the sender read the action. A signal that was pending when its
action changed was then treated wrongly on the way back to user space, which
knew two cases only: a handler, or else kill. Measured: a pending signal set
to `SIG_IGN` was called as a handler at address 1; one that went back to a
default of "ignore" or "stop" killed the process.

One function, `get_sig_action()`, says what a signal does to a process at
that moment; the sender, the delivery, `sigaction()` and `execve()` ask it.

- **The sender** adds a blocked signal to the pending set, whatever its
  action. An unblocked one keeps today's path.
- **The way back to user space** takes the pending signals that are not
  blocked, the lowest number first, and reads the action of each: ignored
  (dropped), stop, terminate, handler.
- **`sigaction()`** discards a pending signal when its new action ignores
  it. `SIG_DFL` is such an action for `SIGCHLD`, `SIGURG` and `SIGCONT`.
- **`execve()`** puts the handlers back to the default and takes, before it
  switches to the new program, the pending signals that are ignored now or
  that stop the process: a handled `SIGTSTP` that came during the call is a
  stop from then on.

**The rule for the waits:** a pending signal ends a wait only if it is going
to run a handler or to kill. A signal that is not blocked and that is
ignored, or stops the process, is never pending while the preemption is
enabled: the sender drops it or stops the process, and a system call that
unblocks it or changes its action takes it before the preemption is enabled
again. `pending_signals()` asserts it.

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

#### 2.3 The other rules of the stop signals: done

**`SIGCONT` and the stop signals cancel each other.** `SIGCONT` discards the
pending stop signals of the target, also when `SIGCONT` itself is blocked,
ignored or handled. A stop signal discards a pending `SIGCONT`. It is an
effect of the send. A signal with a handler can so be discarded after it
woke its target up and before the target ran: a sleep with a timeout then
goes on for the time that is left, as on Linux.

**`SIGKILL` wins over a stop (D-195).** Any signal that arrives while
`SIGKILL` is pending does nothing. Invariant: a task with `SIGKILL` pending
is never STOPPED and has no `stop_pending`; asserted where a signal stops a
task and where a task stops itself. The shutdown is the one exception: it
stops every task.

**The order.** Of the signals that become deliverable together, the lowest
number comes first: `SIGTERM` (15) kills before `SIGTSTP` (20) stops.

**No stop for an orphaned group.** `SIGTSTP`, `SIGTTIN` and `SIGTTOU` with
the default action are discarded when the target's group is orphaned.
`SIGSTOP` always stops. Measured: Linux asks the question when the process
takes the signal, not when it is sent. A blocked one stays pending in an
orphaned group, and stops the process if the group is no longer orphaned
when it is unblocked. So the rule is in the one function that stops a task
because of a signal, not in the one that tells the action of a signal.

**`SA_NOCLDSTOP`** is accepted: with it, the parent gets no `SIGCHLD` when a
child stops or continues, only when it dies. `sigaction()` returns the flag;
`fork()` copies it, `execve()` clears it. Measured: Linux keeps the flag for
any signal and any action, so the process has a set of the signals that
have it (8 bytes); only the bit of `SIGCHLD` has an effect.

**Assertions.** A task with `SIGKILL` pending is not stopped. A task that is
switched to in user mode has no deliverable stop pending. Nobody waits with
a deliverable stop pending as its first deliverable signal.

**The alternatives for a blocked stop,** kept for the study of the whole
signal handling: act where the mask changes; or take every stop at delivery,
blocked or not, which is Linux's model and would replace the sender-side
stop of D-81.

### 3. Orphaned groups (D-191): done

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
- **A child that is dead and not waited for still counts.** If the process
  that exits has such a child, and a member of that child's group is
  stopped, the group gets both signals. If the child was waited for,
  nothing is sent.
- It happens at the exit, not when the dead process is waited for.

So one function of `kernel/process.c`, called at exit, looks at two kinds of
group: the one of the process that exits, if its parent was a link for it,
and the one of each of its children, if the process was a link for them. The
check walks the tasks, as `is_proc_group_orphaned()` does. It runs at exit,
never on a hot path.

As built: `hangup_orphaned_groups()` is called when the process is dead
already and its children still have it as parent. It walks the tasks once
and asks the other questions only for a task that is stopped. Usually there
is none, so the cost of an exit is that one walk, whatever the number of
children. A process that is dead is not a link: only the process that is
exiting can see itself as the dead parent of somebody, in that one critical
section.

Two notes:

- **A task that is about to stop counts as stopped** (a stop that waits for
  the end of a system call). Linux counts only the ones that are stopped
  already, and there such a process can then stop for ever in a group that
  has just become orphaned. Not measured on Linux: it is a race there.
- **Not measured:** a process whose parent is init, in init's own session.
  On Tilck init never counts as a link. The shells that init starts lead a
  session of their own, so this takes a program that init runs directly.

### 4. The terminal: done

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

As built:

- **Where the knowledge lives.** Two fields only, both older than this
  work: the controlling terminal of each process, and the foreground group
  of each terminal. Which session owns a terminal is not stored: it is the
  session of the processes that have it, found by a walk of the tasks
  (`kernel/tty/tty_session.c`). The invariant, asserted there: the
  processes that have a terminal are all in one session, and its leader is
  one of them.
- **One helper for the three checks** (a read, a change, a write with
  `TOSTOP`): `tty_wait_for_foreground()`.
- **D-197 needed one new fact from the scheduler:** `was_stopped`, one byte
  in the task, set where a task is stopped and not cleared by `SIGCONT`. A
  reader clears it when it starts and, when it finds it set, checks the
  foreground again before it takes any input. Without it, the line typed at
  the prompt after `bg` went to the job. `SIGCONT` also wakes up a task that
  sleeps on a condition, so a reader checks that at once and not at the next
  timeout of its wait (2026-12-28: `tty-input-design.md`).
- `open()` takes a free terminal unless the file is opened only for writing
  (measured), or with `O_NOCTTY`.
- Not implemented: `TCFLSH`, `TCSBRK`, `TCXONC`.

**New for the users of Tilck:** with a shell that has no job control, as
today's, `cmd &` runs in the shell's own group, which is the foreground one.
It gets `SIGHUP` when the shell exits, as on Linux.

### 5. `wait`: done

Two differences were found:

- `waitpid()` returns EINTR when the change of the child is there already
  and `SIGCHLD` has a handler. Linux returns the child, and the handler runs
  after.
- options that `wait4()` does not know are ignored. Linux says EINVAL.

As built: the check of the signals after the wake-up is gone. The loop
looks at the children first and at the signals after them, right before it
sleeps, all in one section with the preemption disabled. So a change of a
child is reported even with a signal pending, and EINTR is only for when
there is nothing to report. Left out, as each needs a special case:
`__WCLONE` alone has no effect (Linux: ECHILD), and a pid of INT_MIN gives
ECHILD (Linux: ESRCH).

### What is not needed

A mechanism to restart system calls. A task stops inside its wait and
checks again when it is continued, so a `read()` stopped by Ctrl+Z goes on
by itself after `fg`.

### Different from Linux, on purpose

- **While a handler runs, every signal is blocked** (2.1). On Linux a
  handler with an empty `sa_mask` can be stopped by Ctrl+Z; on Tilck the
  stop waits for the handler to return. `SIGSTOP` and `SIGKILL` act at once
  on both. For the same reason:
  - a fault inside a handler kills the process, also when the fault's
    signal has a handler that Linux would run;
  - a program started with `execve()` from inside a handler starts with
    every signal blocked. Nothing in the tree does it.
- **A handler that changes the segment registers** (i386) changes them for
  the interrupted code too. On Linux they come back with the other
  registers.
- **`select()` with a timeout, stopped and continued:** Linux does not count
  the time of the stop, Tilck does, as Linux itself does for `poll()`.
- **`tcsetpgrp()` with the pid of a process that leads no group:** EPERM, as
  POSIX says.
- **A stop signal that arrives while a process is in `exit()`** stops it
  there until `SIGCONT`, as if it had come just before the call. On Linux a
  process that is exiting takes no signal. On Tilck the sender has told the
  parent already that the child stopped.
- **A wait that a signal ended, when the signal is discarded on the way
  out:** the program sees EINTR and no handler runs. It takes a process that
  is stopped while it is in the wait, a stop signal with a handler that
  ends the wait, and `SIGCONT` before the process is back in user mode.
  Linux starts the system call again; Tilck has no restart.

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

Prepared on 2026-12-25, nothing rebuilt yet:

- **One option is enough:** `CONFIG_ASH_JOB_CONTROL=y`; it depends only on
  `ash` itself. Optional: `CONFIG_FEATURE_VI_USE_SIGNALS`, without which
  Ctrl+Z does nothing in BusyBox's `vi`.
- **The package manager does not see a change of the config file:** the
  file is not among the inputs that the recipe declares, so `--rebuild` and
  `--check-for-updates` say that everything is up to date. The rebuild has
  to be forced, one install at a time. The recipe of u-boot has the same
  gap. Only CMake notices: it stops on a local machine and warns in CI.
- **The toolchain is shared by the worktrees:** after the rebuild, each one
  that builds needs the new config file.
- **By reading `ash`, the kernel misses nothing.** No `ash` with job
  control has run yet.
- **`tty_respawn`, an interactive test, will have to change:** it relies on
  the shell being left in the background and exiting; with job control the
  shell takes the terminal back.
- **How a typed test skips:** the build reads `CONFIG_ASH_JOB_CONTROL` from
  the configuration of the installed BusyBox, and a test says what it needs
  (`REQUIRES = ["job_control"]`): the runners skip it without booting a VM
  (`fc9417b08`). At first each test typed `type fg`.

What `ash` 1.36.1 asks of the kernel is a table of the reference file. In
short: it opens `/dev/tty`, waits until it is in the foreground, makes its
own group, takes the terminal, and ignores `SIGTSTP` and `SIGTTOU` (not
`SIGTTIN`). For each job it forks, and both the parent and the child call
`setpgid()` for the child and, for a foreground job, `tcsetpgrp()`. It waits
with `waitpid(-1, WUNTRACED [| WNOHANG])` and `sigsuspend()`, with a handler
for `SIGCHLD`. `fg` is `tcsetpgrp()` and `SIGCONT` to the group; `bg` is
`SIGCONT` alone. It leaves its handler of `SIGINT` with `longjmp()`, after
unblocking every signal.

## End to end

Done on 2026-12-25, with the BusyBox of the toolchain rebuilt with
`CONFIG_ASH_JOB_CONTROL=y`.

- **The reference is the same BusyBox binary, run on Linux** in the sandbox
  on a pseudo terminal. The test files themselves were run there too, with a
  harness that replaces only the keyboard and the screen: all pass, except
  the one for vim, whose binary is not there.
- **Twelve interactive tests, typed in the shell on the console.** Each
  compares the whole transcript of the screen with what Linux gives:
  `jc_job` (one job), `jc_pipe`, `jc_many` (three jobs, `%1`, `%+`, `%-`,
  `wait`), `jc_keys` (Ctrl+C and Ctrl+\), `jc_bgtty` (readers and writers
  in the background, `stty tostop`), `jc_errors`, `jc_nested` (a shell in
  the shell), `jc_progs` (programs that handle or ignore the stop), `jc_vi`,
  `jc_vim`, `jc_shell_exit` (a shell that exits with jobs), and
  `tty_respawn`, made right for both kinds of shell.
- **They skip when the shell has no job control,** which is the case of CI
  until its containers are rebuilt.
- **Stability:** each passed 20 runs of 20 on the interactive build and 5 of
  5 on a release build with CI's flags.
- **A trap:** `sleep` is a builtin of `ash` in our configuration, so a
  foreground `sleep` is not a job and Ctrl+Z does nothing to it. The same
  BusyBox does the same on Linux. `jc_errors` has that case.

What they found:

- **A job stopped in the background, then killed, still did what it was
  stopped for after `fg`:** `echo out &` under `stty tostop`, `kill %1`,
  `fg` printed `out` and then died; with `stty -echo &` a dead job turned
  off the echo of the terminal. After the stop, the job looked only at
  whether it was in the foreground. Fixed: `f9b0ef091`; a
  signal that came during the stop is taken first. Tests `jc_killed_write`
  and `jc_killed_stty`.
- **`read x` typed in the shell never ended.** `ash` calls `poll()` and then
  reads one byte; the first read moved the whole line into the buffer of the
  file handle, where `poll()` did not look. Any program that uses `poll()`
  and small reads on a terminal had it. Fixed: `784fb1580`, with the next
  one. Test `sh_read`.
- **One fragile test, fixed after that:** `tracing` wanted on one screen of
  30 rows all the system calls that the shell makes for a command, and it
  failed when the test of `read` ran right before it. Now it asks the tracer
  for one system call at a time and finds the shell by its pid
  (`336bb83e7`); the tests run in any order.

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
   Done.
5. Parts 3, 4 and 5, one commit or more each, with their tests. Done.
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
- **2026-12-25, step 2.1: `669b5a447` and `75efdf4c1`.**
  - The first: `rt_sigreturn()` takes from the user stack only the registers
    of user mode. Tests `sigframe1` (728 forged frames) and `sigframe2` (the
    FPU in a handler); each was a kernel panic before.
  - The second: no record of a running handler in the kernel; the frame
    holds the mask; `rt_sigreturn()` callable at any time; the rule for
    faults. Tests `sigh_jump`, `sigh_kill`, `sigh_mask`, `sigh_nest`,
    `sigh_fork`, `sigh_hold`, `sigh_fault`, `sigh_stack`, `sigreturn`.
    `sigsegv4` and `sigsegv5` no longer block the signal of their fault.
  - Two more fixes in the code that was rewritten: `sigprocmask()` could
    leave `SIGKILL` blocked when only half of its set was readable; on i386
    the two words that a handler finds on its stack were written with no
    check, so a missing page there was a kernel panic.
  - The way back to user space with no signal pending does less than before
    (about 31 instructions against 53 on a release build).
  - The typed check: Ctrl+C at the prompt, then `sleep 1 & wait` ends.
  - The architect's own probe: four processes get signals for five seconds
    (about 120,000 on i386, 30,000 on riscv64), with handlers that nest,
    leave with `siglongjmp()` and end `sigsuspend()`, while the interrupted
    code checks its registers. No failure in 12 runs, on builds where kernel
    code is preempted: i386 debug and release, riscv64.

- **2026-12-25, step 2.2: `7cbbbb43d`,** after three small fixes:
  `229710bfc` (the check of a user range cannot wrap), `991ac4be2`
  (`sigprocmask()` with one buffer for both sets), `feb188f80` (a handler
  starts with the direction flag clear).
  - `get_sig_action()` and `take_ignored_and_stop_signals()`, as in the
    design above. The sender and the delivery stop a task through one
    function.
  - New tests `sigpend_act`, `sigpend_exec`, `sigpend_wait`, `sigpend_cont`,
    `sigpend_ord`, `sigstop_hand`, `sigstop_self`; for the three fixes
    `bad_range`, `sig_same_buf`, `sigh_flags`, and two unit tests.
  - The way back to user space with no signal pending: 26 instructions.
  - One run of the riscv64 suite failed in `setpgid1`, on a defect that is
    older than this work: the lost signal of "Found on the way". Two more
    runs passed.

- **2026-12-25, step 2.3,** one commit per rule, after three small fixes:
  `b2a51a67a` (the size of the signal sets), `97ba7d0cf` (the signals above
  32 on the 64-bit machines), `a92b25ec4` (`SIGWINCH` ignored by default).
  - `2a6959653`: `SIGKILL` wins over a stop. Test `sigkill_stop`: nine
    places where the process can be, three stop signals; every place failed
    before.
  - `0107b200f`: `SIGCONT` and the stop signals cancel each other. Test
    `sigcont_canc`, 13 cases, 12 failed before.
  - `1d110588d`: no stop for an orphaned group. Test `sig_orphan`.
  - `337a591bf`: `SA_NOCLDSTOP`. Test `nocldstop`.
  - `7d08175d4`, by the architect: a sleep with a timeout goes on when the
    signal that woke the process is discarded before it runs. Without it,
    the rule of `0107b200f` made `nanosleep()`, and `poll()` and `select()`
    without files, return 0 before their time. Test `sigcont_wait`: it
    failed in every run before, with 52 ms slept of 400.
  - For the three fixes: tests `sig_set_size` and `sig_set_all`, and new
    cases in `sigpend_act` and `sigpend_wait`.
  - Every new test passes on Linux too, 20 runs of 20.

- **2026-12-25, part 3: `5f8bcf2de`.** `hangup_orphaned_groups()`, as
  above. New tests `orphan_exit` (the case of D-191, with `SIGHUP` default,
  handled, ignored and blocked), `orphan_grps`, `orphan_none` and
  `orphan_zomb`: all four failed before. They pass on Linux too, in the
  sandbox. Every signal of the test file goes through one function that
  refuses a pid that is not a process.
- **2026-12-25, part 4,** ten commits from `8215b7562` to `f97428fa1`:
  Ctrl+Z and `NOFLSH`; D-192 with `TOSTOP`; the errors of `tcsetpgrp()`;
  D-193 with `TIOCSCTTY`, the end of a session, `open()` and `TIOCGSID`;
  D-196; D-197 (the last one applied by the architect, from the agent's
  proposal).
  - New tests: `tty_sigttou`, `tty_setpgrp`, `tty_steal`, `tty_leader`,
    `tty_open`, `tty_gsid`, a unit test, and the interactive `tty_ctrl_z`.
    They need a console or two serial ports, so none of them runs on
    Linux; what they expect was measured there with pseudo terminals, in
    the sandbox.
  - `tty_sigttin` without its 500 ms wait failed in 5 runs of 5 before the
    fix of D-197, and passes in 20 of 20 after.
  - `init` gives each shell its terminal with `TIOCSCTTY` and the argument
    1, as decided.
- **2026-12-25, part 5:** `47523ea75` (`waitpid()` reports the child even
  if a signal is pending; test `wpid8`, 15 of its 32 cases failed before)
  and `052d59d22` (the options; test `wpid9`). Two more fixes met there:
  `5096925c8`, `waitpid(0)` was never woken up by a child and waited for
  ever without a handler for `SIGCHLD`; `37d3275b6`, the test `wpid7`
  failed when it ran alone since step 2.3, as its group was orphaned then.
- **2026-12-25, the sandbox: `424fc1036`.** A stress program for part 3,
  run directly on the development machine, killed the desktop session: it
  passed the -1 of a failed `fork()` to `kill()`. Since then a test program
  runs on Linux only inside `scripts/dev/claude/sandbox`; the rules are in
  `CLAUDE.md`, "Test programs never run bare on the host". The stress run
  of part 3 was not repeated.

## Found on the way

Defects that the work met and that are not part of job control. Reproduced
by a run, unless it says "by reading". To become rows of
`storage-stack-review.html`.

- **`sigprocmask(how, &set, &set)` ignored the new set:** the old one was
  written to user memory before the new one was read. `ash` makes this very
  call in `wait`. Fixed: `991ac4be2`.
- **The check of a user range could wrap** (`user_out_of_range()`: pointer
  plus length): a range that begins in kernel memory and ends past the top
  of the address space passed. Any program could overwrite kernel memory
  from an address of its choice, with one call:
  `rt_sigprocmask(0, NULL, addr, 16 - addr)`. Measured: on i386 the VM
  resets, on riscv64 the kernel hangs. By reading, the program does not
  choose the bytes. Fixed: `229710bfc`.
- **A handler started with the direction flag of the interrupted code**
  (i386). The calling convention wants it clear. Fixed: `feb188f80`.
- **A signal that came just before its target went to sleep did not wake
  it.** The sender wakes only a task that sleeps already. A task that is in
  the kernel and not asleep yet (preempted there, or waiting for a mutex on
  its way to the sleep) went to sleep with the signal pending:
  `nanosleep()` to its end, a `read()` of an empty pipe, a `poll()` or a
  `waitpid()` until something else woke it, `SIGKILL` included. Seen once
  in the riscv64 suite. Fixed by the architect: `b364ddc55`.
  - Every wait that a signal can end checks for a pending signal in the
    same critical section in which it goes to sleep: `kcond_wait_sig()` and
    `kernel_sleep_sig()` for the pipes, the terminal, the tracing events and
    `nanosleep()`; `poll()`, `select()` and `waitpid()` in their own code.
    The waits that do not care about signals are not touched.
  - With a loop of about a millisecond added before the sleeps, on a release
    build where kernel code is preempted: 58 late wake-ups in 10,441 tries
    before, none in 29,692 after. No test is committed: without that loop
    the window is too narrow.
  - Not done: the two waits of the sb16 driver, 100 ms long at most.
- **A kernel message printed deep in a task switch stopped the kernel**
  (riscv64, debug build with UBSAN). When the frame of a handler cannot be
  written, the kernel printed a warning, for a process in user mode from
  inside the task switch, with about 2 KB of kernel stack left: the least
  that `printk()` accepts. One more frame in the path of `nanosleep()` and
  the test `sigh_stack` was a panic. The message is gone: `4c7720010`.
- **The size of the signal sets was not checked:** `rt_sigprocmask()` with a
  large size copied kernel memory to the program (about 5 KB seen). Linux
  wants exactly 8, and up to 8 in `rt_sigpending()`. Fixed: `b2a51a67a`.
- **`SIGWINCH` killed by default.** On Linux its default is to be ignored.
  Fixed: `a92b25ec4`.
- **The signals above 32 were wrong on the 64-bit machines:** the functions
  that work on a set of signals shifted a 32-bit number. On riscv64 those
  signals could never be blocked, and `kill(getpid(), 33)` was a kernel
  panic on a build with UBSAN. Fixed: `97ba7d0cf`.
- **`ppoll()` read the timeout from the program's pointer with no check:**
  a bad pointer was a kernel panic, on i386 too. Fixed: `0d91f2710`. Met
  there and fixed: `poll()` of 2^29 files on i386 made the kernel write
  zeroes over its own memory (`b38705f5c`).
- **`ppoll()` and `pselect6()` were less than partial:** on i386 the ones
  of musl always failed with ENOSYS, and no signal mask was supported.
  Fixed: `7b0a7c6aa` (both formats of the time, its range, the time left,
  the mask by the mechanism of `sigsuspend()`), after `8ad773187`: `poll()`
  and `select()` with no files and no timeout returned at once instead of
  waiting for a signal.
- **A NULL pointer with a length of zero was refused:** `poll(NULL, 0, ms)`
  and `sigpending()` with a size of 0 failed with EFAULT. Fixed:
  `16e66581f`; a copy of no bytes never fails.
- **`readv()` and `writev()` with 2^29 segments** read about 23 KB past a
  buffer of the kernel on i386. Fixed: `39cf05e32`.
- **`sigaction()` for `SIGKILL` and `SIGSTOP` fails also when it only
  reads** the old action (Linux: 0), and it never returns `SA_RESTART`,
  `SA_NODEFER` or `SA_RESETHAND`. Open.
- **Note 14 of `docs/syscalls.md` was behind step 2.1.** Rewritten:
  `cc36720b1`.
- **The self-test `fairness` panicked once** in about 20 runs of the suite:
  the timer interrupt nested 32 times. Explained: on x86 a nested tick
  enabled the interrupts before it noticed that it was nested, so ticks
  could nest with no limit; when the host does not run a VM for a while,
  all the ticks of that time come one after the other. With the QEMU
  process stopped for half a second, the same panic; with the assertion
  lifted, the kernel stack overflowed. Fixed: `89b5ed810`; a tick nests
  once at most.
- **The function that tells how much kernel stack is left was wrong on the
  stacks with a guard page** (`get_rem_stack()`): such a stack is not
  aligned to its size. `printk()` relies on it, and refused to print, with
  a panic, when 2 to 4 KB were in use and 12 were free. Fixed:
  `cf13ed661`. Measured after that: at the point where `4c7720010`
  removed a kernel message, about 14 KB of stack are free, not "about 2 KB"
  as that commit says. The message stays removed: a program could cause it
  at will. The stack trace of riscv had the same mistake:
  `0e832ea32`.
- **A stop that arrived while a process was exiting stayed pending for
  ever:** `waitpid()` with `WUNTRACED` reported a stop, and then the child
  exited with no `SIGCONT` (shown with a delay added in the window). Fixed:
  `0dc3c568d`.
- **`sigaction()` could not read the action of `SIGKILL` and `SIGSTOP`.**
  Fixed: `dfeafad77`.
- **Ctrl+C, Ctrl+\ and Ctrl+Z did not discard the rest of a line that was
  read in part:** the rest was in a buffer of the file handle, not in the
  terminal's. Measured on Linux with a pseudo terminal: unread input belongs
  to the terminal; a second handle, a `dup()` or a child gets the rest of a
  line; `poll()` sees every byte that a read would return. Fixed:
  `784fb1580`. The handles have no buffer any more (4 KB less each), and a
  read takes its bytes from the terminal in one section with the preemption
  disabled, 1 KB at most, on the kernel stack. Two hangs of the kernel went
  away with it: a reader that spun for ever after a backspace typed past a
  finished line, or after a line longer than 1024 characters.
- **Open, from that work:** on a serial console a line longer than 1024
  characters blocks the thread that takes the input, and Ctrl+C no longer
  works (older than the fix); the serial terminal always adds `\r`,
  whatever the output flags say; in raw mode a read returns only VMIN bytes
  when more are waiting.
- **The timer of a wait that something else ended stayed armed,** and it
  ended the next wait of the task. Any program could use it: `nanosleep()`
  ended by a signal, then `vfork()`. A debug build panicked; on a release
  one the parent ran while its child was using the same stack. Also seen in
  a kernel selftest: a wait with no timeout that returned "timeout", a lock
  that returned without the mutex. Fixed:
  `81993cc86`. The wait that arms the timer
  cancels it when it ends; the two steps of a cancel are one section with
  the interrupts disabled, which also closes a race that made the next
  sleep of `poll()` and `select()` return at once.
- **`mmap()` of 0xfffff001 bytes** (i386): the rounded length was 0. A
  debug build panicked, a release one returned an address with nothing
  mapped. Fixed: `25fedcf5f`. Met there and fixed: a file offset that wraps
  with the length let a program read kernel memory through a file of sysfs
  (`76a89c381`).
- **A program with a segment at a kernel address** panicked the kernel in
  `execve()`. Measured after that: the file chose the bytes. A segment over
  the kernel's vdso page replaced it, and `execve()` succeeded, on i386 and
  riscv64. Fixed: `332397c80`. Every segment is now checked before it is
  loaded. Met there and fixed:
  - a segment bigger in the file than in memory (`cc67d5986`);
  - segments that overlap (`758c01fcd`): a writable one over a read-only
    one was written into the file itself, or into the kernel's page of
    zeroes, which new memory and `/dev/zero` then showed;
  - no program headers (`a9c0a4a43`);
  - a segment in the area that belongs to `mmap()` (`d9bac9546`): refused,
    which is a limit of Tilck that Linux does not have.
  - Measured on Linux after that (x86_64, in the sandbox, with files made
    by a probe): only the file with no program headers gets ENOEXEC there.
    For a segment bigger in the file than in memory, at a kernel address,
    with a size that wraps, at address 0, or on the page of another one,
    `execve()` goes past the point of no return and the new program is
    killed by `SIGSEGV`. Tilck fails before it gives up the old program,
    with ENOEXEC: the caller goes on. Segments in descending order run on
    Linux; Tilck refuses them, as the ELF format wants them ascending and
    the check for the overlaps relies on that.
- **`sys_tilck_cmd()` did not check a negative command number:** the
  kernel loaded a function pointer from outside its table and called it.
  Tried: a program chose the address that the kernel called, on i386 and
  riscv64. Fixed: `b0a4da6d5`. Met in the sweep and fixed:
  - the numbers with no system call called address 0 (i386: 387 to 392,
    415, 449 to 498; riscv64: 38): `7fc826100`;
  - the three old signal calls of i386 stopped the kernel:
    `b0d3a880d`;
  - a count taken from the program in a command of the debug panel:
    `0e010c558`.
- **`fstatat()` with `AT_EMPTY_PATH` read the program's pointer with no
  check:** a panic on both. Fixed: `d3c5234fb`. Met in the sweep
  and fixed:
  - `getcwd()` read and wrote the buffer of the program directly after
    the copy (`e0e0d8d64`);
  - `utimensat()` set the time of a file from a variable that nobody had
    written: a piece of the kernel stack, read back with `stat()`
    (`80d051451`);
  - the first line of a script was read past its buffer in `execve()`
    (`a1cbdde66`);
  - the buffer for the coverage data was not checked (`28bd4b937`).
- **`munmap()` of a file page past the end of the file panicked on
  riscv64,** when no page table was there. Fixed: `a3e165cff`.
- **`nanosleep()`, in its form with a 32-bit time, copied 12 bytes from
  the program into 8 on the kernel stack:** four bytes chosen by the
  program, shown with a canary. Fixed: `d4e3b23a2`.
- **A user program that set the trap flag with `popf` panicked the kernel**
  (i386): the debug fault had no handler. Fixed: `08f399ee4`; the program
  gets `SIGTRAP`.
- **The NT flag set with `popf`, then `sysenter`: kernel panic** (i386, "Bad
  TSS"). Fixed: `8348a4f19`, where the fault lands, at no cost for the
  system calls.
- **A signal with a handler, delivered on the way out of a system call made
  with `sysenter`, killed the process** (i386). Fixed: `2ee8555f4`. The
  entry saves the real user registers, with as many instructions as before.
  The same commit closes a window before `sysexit` in which an interrupt,
  then a signal, made the kernel run user addresses in kernel mode: with a
  delay added there, 10 panics in 10 runs before and none after.
- **A CPU exception that has no handler stopped the kernel also when it
  came from a user program** (i386): the `bound` instruction and an
  unmasked SSE exception were tried. Fixed as a class: `53550e6c3`.
  From user mode the process gets the signal that Linux sends, from one
  table; from kernel mode it is still a panic. Tested with `bound` and
  `into` only.
- **The FPU registers of a program were not kept.** Three causes, on i386
  and riscv64: a task asleep in a system call was not saved at a switch;
  the child of `fork()` was never saved; a new program found the registers,
  the rounding and the unmasked exceptions of the one before, so it could
  read them, or get a `SIGFPE` that it never asked for. Fixed: `5a198e35a`
  and `e6bc46ee8`. The cost: about 500 cycles more per task switch, for the
  tasks that use the FPU only (measured; the others pay nothing). The owner
  accepted that cost on 2026-12-26.
- **The sixth argument of a system call made with `sysenter` was wrong**
  (i386). Fixed: `271618df7`; it is read from the user stack, only for the
  calls that have six.
- **No room on the stack for the frame of a handler:** the process was
  killed by `SIGKILL`; on Linux by `SIGSEGV`. Fixed: `bb21426ab`.
- **The frame of a handler does not hold the FPU registers** (by reading): a
  handler that uses the FPU changes those of the interrupted code. Open.
