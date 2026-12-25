# Job control: what Linux does, measured

The reference for `job-control.md`: one table per part of the plan. Each row
is a case, what Linux does in it, and what Tilck did before the work started.
A Tilck cell in **bold** differs from Linux: together they are the scope of
the work. Where the plan keeps a difference on purpose, the plan says so.

- **Linux:** 7.3.10, the kernel of the development host, on 2026-12-24.
- **Tilck:** the i386 default build of `e5d57b565`, before part 1. Four cases
  were added late and ran on `d1d220f44` (after part 1, which changes none of
  them): `2.nocld_exec`, `2.kill_handler`, `2.urg_dfl`, `2.hold`.

## How it was measured

One program with one case per row; the last column of each table is the
name of the case. It is a static i386 binary, so the same file ran on Linux
and on Tilck. The program is not in the tree: the system tests committed
with each part carry its cases, and pass on Linux too.

| Run | What |
|---|---|
| user | on the host, uid 1000, a new pseudo terminal per case |
| root | in a QEMU VM with the host's kernel, uid 0, a real pid 1 |
| root, console | the same, on `/dev/tty2` (part 4) |
| root, serial | the same, on `/dev/ttyS1` (part 4) |
| Tilck | terminal `/dev/ttyS1` |
| Tilck, typed | terminal `/dev/ttyS0`, a script types the keys |

**Root and an ordinary user get the same answers in every case but two:**
`TIOCSCTTY` with 1 on a terminal of another session, and `TIOCSCTTY` on a
write-only handle (part 4). Everything else is a rule of job control, not of
privilege.

Names: S is the process that runs the case and leads its session, L a child of
S (the "shell"), J and K children of L (the "job"). "Stops" means that the
parent sees it with `waitpid(WUNTRACED)`.

## Part 1: `setpgid()`, `getsid()`, `setsid()`

Done (`d1d220f44`). The Tilck column is what it was before.

| Case | Linux | Tilck, before | Measured by |
|---|---|---|---|
| itself: `(0, 0)`, `(own pid, own pid)`, the parent's group | 0 | 0 | `1.self` |
| itself, with its pid, after its own `execve()` | 0 | **EACCES** | `1.exec_self` |
| the leader of a session, on itself, any group | EPERM | **0** | `1.leader` |
| a child: `(c, c)`, `(c, 0)`, the parent's group, twice the same | 0 | 0 | `1.child` |
| a child after `execve()`, also to the group it has | EACCES | EACCES | `1.exec` |
| a child whose `execve()` has just closed a close-on-exec pipe | EACCES (20000 of 20000) | **0**, if kernel code is preempted there | a program of its own; the test `setpgid1` |
| a child that leads a session | EPERM | EPERM | `1.child_sid` |
| the same, after `execve()` | EPERM | **EACCES** | `1.child_sid` |
| a child left in the session that the caller has left | EPERM | EPERM | `1.other_sid` |
| the same, after `execve()` | EPERM | **EACCES** | `1.other_sid` |
| a sibling, the parent, a grandchild | ESRCH | **0** | `1.other`, `1.grandchild` |
| process 1 | ESRCH | **EACCES** | `1.other` |
| no such process | ESRCH | ESRCH | `1.inval` |
| a zombie child | 0 | 0 | `1.zombie` |
| a zombie child that had called `execve()` | EACCES | EACCES | `1.zombie` |
| group: no such process | EPERM | **0** | `1.group` |
| group: a process that has no group of its own | EPERM | **0** | `1.group` |
| group: one of another session | EPERM | EPERM | `1.group` |
| group: only a zombie is in it | 0 | 0 | `1.zombie` |
| group: its first process is reaped, another one is in it | 0 | 0 | `1.pipeline` |
| group: its last process is reaped | EPERM | **0** | `1.zombie` |
| `(0, -1)`, `(-1, -1)`, `(no such process, -1)`, `(c after execve(), -1)` | EINVAL | EINVAL | `1.inval`, `1.exec` |
| `(-1, 0)` | EINVAL | **ESRCH** | `1.inval` |
| `(-1, own pid)` | ESRCH | ESRCH | `1.inval` |
| `getsid(pid)`: child, grandchild, zombie, a leader elsewhere | its session | **the caller's** | `1.getsid`, `1.zombie` |
| `getsid(-1)`, `getsid(no such process)` | ESRCH | **the caller's** | `1.getsid` |
| `getpgid(-1)`, `getpgid(no such process)` | ESRCH | ESRCH | `1.getsid` |
| `setsid()`: the leader of a session, the leader of a group | EPERM | EPERM | `1.setsid` |
| `setsid()`: it left the group with its pid, others (or a zombie) are still in it | EPERM | EPERM | `1.setsid` |

The order of the checks: the group is negative (EINVAL); no such process, or
not the caller nor a child of it (ESRCH); a child in another session (EPERM);
a child after `execve()` (EACCES); the leader of a session (EPERM); the group
(EPERM).

## Part 2: the stop signals

TSTP stands for all the three of the keyboard and the terminal, unless said
otherwise. T is the target, a child of S in a group of its own.

### Blocked, and unblocked later

| Case | Linux | Tilck today | Measured by |
|---|---|---|---|
| TSTP, TTIN, TTOU blocked and sent | pending, T goes on | **stops** | `2.blocked` |
| then unblocked, default action | stops before `sigprocmask()` returns | **nothing** | `2.blocked` |
| a handler is installed, then unblocked | the handler runs, no stop | **stopped when sent** | `2.blk_handler` |
| `SIG_IGN` is set while it is pending | it is discarded at once, for good | **not discarded** (as `2.usr1_ign`) | `2.blk_ign` |
| sent when ignored *and* blocked | pending: after `SIG_DFL` and an unblock, stops | **dropped** | `2.ign_blk` |
| sent when handled and blocked, then `SIG_DFL`, unblocked | stops | **killed by TSTP** | `2.handler_dfl` |
| TTOU, TTIN, TSTP all pending, unblocked at once | one stop, by TSTP (the lowest number); CONT discards the others | **stops when sent, by TTOU** | `2.many` |
| pending across `fork()` | the child has none | same | `2.fork_exec` |
| pending across `execve()` | still pending and blocked; stops when unblocked | **stops when sent** | `2.fork_exec` |

### Inside `sigsuspend()` and `pause()`

| Case | Linux | Tilck today | Measured by |
|---|---|---|---|
| TSTP pending, `sigsuspend()` unblocks it | stops; after CONT it goes on waiting; USR1 (handled) ends it, EINTR, the old mask is back | same, but it **stops when sent** | `2.susp` |
| TSTP sent during `sigsuspend()`, not blocked there | stops; USR1 sent while stopped waits for CONT, then EINTR | same | `2.susp_in` |
| the mask of `sigsuspend()` blocks TSTP | not stopped; still pending at the end | **stops** | `2.susp_mask` |
| TSTP pending, CONT has a handler | stops; the handler of CONT ends the wait, EINTR | **stops when sent**, then waits | `2.susp_cont` |
| TSTP during `pause()`, twice | stops; after CONT it goes on waiting | same | `2.pause` |

### `SIGCONT` and the stop signals cancel each other

| Case | Linux | Tilck today | Measured by |
|---|---|---|---|
| TSTP, TTIN, TTOU pending, then CONT (default, ignored, blocked or handled) | the three are discarded | **they stop T when sent** | `2.cont_cancels` |
| CONT is blocked: CONT itself | pending | **dropped** | `2.cont_cancels` |
| CONT pending, then TSTP blocked, ignored or handled | the pending CONT is discarded | cannot be seen: CONT is **never pending** | `2.stop_cancels` |
| T stopped by STOP, then TSTP (default or blocked), then CONT | nothing is left, no second stop | same | `2.stopped` |
| the same, TSTP handled | the handler does not run: CONT discarded TSTP | **the handler runs** | `2.stopped` |
| TSTP blocked and pending, then STOP, then CONT | one stop, by STOP; TSTP is discarded | **stops by TSTP** | `2.pend_stop` |

### The order, handlers, KILL

| Case | Linux | Tilck today | Measured by |
|---|---|---|---|
| TSTP and USR1 (10, handled) unblocked at once | stops, and the handler runs after CONT | same | `2.order` |
| the same, the handler has a full `sa_mask` | the handler runs, then stops | **stops first** | `2.order` |
| TSTP and TERM (15, default) unblocked at once | killed: the lower number comes first | **stops**, killed after CONT | `2.order` |
| TSTP and PROF (27, default) unblocked at once | stops, killed after CONT | same | `2.order` |
| KILL, then STOP or TSTP at once (user mode, `pause()`, `read()`, system calls; 200 times each) | always killed | **always stopped** (10 of 10 each): D-195 | `2.kill` |
| TSTP sent while a handler runs, empty `sa_mask` | stops in the handler | same | `2.in_handler` |
| the same, full `sa_mask` | pending until the handler returns, then stops | **stops in the handler** | `2.in_handler` |
| a handler of TSTP that sets `SIG_DFL`, sends TSTP to itself and unblocks it | stops at the unblock, goes on in the handler after CONT | stops at `kill()`, the rest is the same | `2.vi` |
| a process sends TSTP to itself (`kill(pid)`, `kill(0)`, `raise()`) | stops before the call returns, the call returns 0 after CONT | same | `2.self` |
| TSTP ignored; CONT, handled, to a process that runs | nothing; the handler runs | same | `2.ignored`, `2.cont_running` |
| TSTP, STOP to process 1 (as root) | 0, nothing happens | same | `2.init` |

### An orphaned group

| Case | Linux | Tilck today | Measured by |
|---|---|---|---|
| TSTP, TTIN, TTOU, default action | nothing happens | **stops** | `2.orphan` |
| STOP | stops, CONT continues it | same | `2.orphan` |
| handled | the handlers run | same | `2.orphan_handler` |
| blocked, then unblocked | pending, then discarded | **stops when sent** | `2.orphan_blocked` |
| the leader of a session; a child in its group | nothing happens for TSTP; STOP stops | **stops** | `2.orphan_leader`, `2.orphan_same` |

### `SIGCHLD` and `SA_NOCLDSTOP`

| Case | Linux | Tilck today | Measured by |
|---|---|---|---|
| a handler: a child stops, continues, dies | 1, 1, 1 signals | same | `2.nocldstop` |
| the same with `SA_NOCLDSTOP` | 0, 0, 1 | **EINVAL** | `2.nocldstop` |
| `waitpid()` with `SA_NOCLDSTOP`, or with SIGCHLD ignored | reports the stop and the continue as always | same (ignored) | `2.nocldstop` |
| `sigaction()` returns the flag | yes; inherited by `fork()`, cleared by `execve()` | - | `2.nocldstop`, `2.nocld_exec` |

### A system call in progress, stopped and continued

| Case | Linux | Tilck today | Measured by |
|---|---|---|---|
| `read()`, `write()` of a pipe, `waitpid()`, `poll()` with no timeout | goes on, no EINTR | same | `2.syscall` |
| `nanosleep()`, `poll()` with a timeout, stopped for less than that | ends in time, 0 | same | `2.syscall` |
| the same, continued after the time has passed | ends at once, 0 | same | `2.syscall_long` |
| `select()`, the same | the time of the stop is **not** counted: it ends later | ends at once | `2.syscall_long` |
| any of them, with a handler for CONT (no `SA_RESTART`) | EINTR | same | `2.syscall_handler` |
| data that comes for a stopped reader | it reads it after CONT | same | `2.data` |

`select()` is a detail of how Linux restarts it. Tilck keeps its answer, which
is the one Linux gives for `poll()`.

### Not about the stop signals, but part 2 changes the same code

| Case | Linux | Tilck today | Measured by |
|---|---|---|---|
| USR1 blocked and pending, then USR2 (handled, not blocked) | the handler of USR2 runs | **it does not**, and `pause()` fails with EINTR each time | `2.hold` |
| USR1 blocked and pending, `SIG_IGN`, unblocked | discarded | **the process never runs again and KILL does not end it** | `2.usr1_ign` |
| URG (ignored by default) handled and blocked when sent, `SIG_DFL`, unblocked | discarded | **killed by URG** | `2.urg_dfl` |
| KILL to a process that runs a handler: in user mode, in `pause()`, in `read()` | killed | **not killed** | `2.kill_handler` |
| a handler that ends with `longjmp()`, then another signal | handled | **no signal is ever handled again**, `sigsuspend()` gives EPERM | `2.longjmp` |
| `kill(-g)`: all the members; only zombies left; all reaped | all of them; 0; ESRCH | same | `2.group` |

## Part 3: orphaned groups

L is a child of S in S's session, in a group of its own; J a child of L, in
another group. S is not the parent of J, so L is the only link of J's group.

| Case | Linux | Tilck today | Measured by |
|---|---|---|---|
| J is stopped, L exits; default actions | J is killed by HUP | **stays stopped** | `3.exit` |
| the same, HUP handled, or ignored | J gets HUP and CONT, and runs | **stays stopped** | `3.exit` |
| the same, HUP blocked | J runs, HUP is pending | **stays stopped** | `3.exit` |
| J stopped by TSTP, L killed | the same | **stays stopped** | `3.exit` |
| J is not stopped, L exits | no signal | same | `3.running` |
| J stopped and K running in one group, L exits | both get HUP and CONT | **nothing** | `3.two_members` |
| J and K in two groups, both stopped, L exits | both groups get HUP and CONT | **nothing** | `3.two_groups` |
| K, a child of S, is in J's group: L exits | nothing: K is another link | same | `3.other_link` |
| then K dies | J gets HUP and CONT | **nothing** | `3.other_link` |
| J, stopped, is in the group of L itself; L exits | J gets HUP and CONT | **nothing** | `3.own_group` |
| the same, another child of S is in the group | nothing | same | `3.own_group2` |
| L is in the group of S, J in its own, stopped; L exits | J gets HUP and CONT | **nothing** | `3.l_shares` |
| **the last link leaves the group with `setpgid()`**, J stopped | **no signal: J stays stopped** | same | `3.setpgid_leave` |
| **L, whose parent is init, joins J's group with `setpgid()`**, J stopped | **no signal** | same | `3.setpgid_join2` |
| **L leaves the session with `setsid()`**, J stopped | **no signal** | same | `3.setsid` |
| after each of these, CONT and then TSTP to J | TSTP is discarded: the group is orphaned | **stops** | `3.setpgid_leave`, `3.setsid` |
| L exits after its `setsid()`, J stopped by STOP | nothing: L was not a link any more | same | `3.setsid` |
| L joins J's group and S is the link then; then L dies | nothing; then J gets HUP and CONT | **nothing** | `3.setpgid_join` |
| the group was orphaned already, J stopped by STOP; a member, or the parent in another session, exits | nothing | same | `3.already`, `3.other_sid` |

When it happens: at the exit of L, not when L is waited for (`3.exit`: L is
still a zombie). HUP is sent first: with a full `sa_mask`, the handler of HUP
begins and finds CONT pending (`3.order`). With empty masks the handler of CONT
interrupts the one of HUP before its first instruction, so it is seen first.

## Part 4: the terminal

### From the background

B is a child of L in a group of its own, L's group is in the foreground.

| Call | default | blocked | ignored | handled | orphaned | orphaned, blocked or ignored | Measured by |
|---|---|---|---|---|---|---|---|
| `tcsetpgrp()` | TTOU | 0 | 0 | EINTR | **ENOTTY** | 0 | `4.tcsetpgrp` |
| `TCSETS` | TTOU | 0 | 0 | EINTR | EIO | 0 | `4.tcsets` |
| `write()`, `TOSTOP` | TTOU | 0 | 0 | EINTR | EIO | 0 | `4.write_tostop` |
| `read()` | TTIN | EIO | EIO | EINTR | EIO | EIO | `4.read` |

"TTOU" is: the group of B gets it, B stops; CONT in the background stops it
again; `tcsetpgrp()` to B and CONT: the call goes on and returns 0. A handler
of an orphaned group is not called. **Tilck today: every call but `read()`
works, with no signal** (D-192); `read()` is as on Linux (D-164).

| Case | Linux | Tilck today | Measured by |
|---|---|---|---|
| `TCSETSW`, `TCSETSF` | as `TCSETS` | **0, no signal** | `4.changes` |
| `TCFLSH`, `TCSBRK` (also `tcdrain()`), `TCXONC` | as `TCSETS` | **EINVAL**: not implemented | `4.changes`, `4.changes2` |
| `TIOCSWINSZ`, `KDSETMODE`, `KDSKBMODE` (console) | 0, no signal | 0 (`TIOCSWINSZ`: EINVAL) | `4.changes2` |
| `TCGETS`, `TIOCGWINSZ`, `TIOCGPGRP`, `KDGKBMODE`, `poll()` | 0, no signal | same | `4.queries` |
| `write()` without `TOSTOP` | works | same | `4.write` |
| `write()` of 0 bytes with `TOSTOP`; `read()` of 0 bytes | TTOU; TTIN | **0**; same | `4.zero` |
| a bad group, a bad pointer, default action | the signal comes first, the error after | **the error** | `4.errors` |
| a process with another terminal, or none: `TCSETS`, `write()` | work, no signal | same | `4.no_ctty` |

### `tcsetpgrp()`, `tcgetpgrp()`: the values

| Case | Linux | Tilck today | Measured by |
|---|---|---|---|
| no such process | ESRCH | **EPERM** | `4.pgrp_values` |
| a process that has no group of its own | 0 | **EPERM** | `4.pgrp_values` |
| a group of another session | EPERM | EPERM | `4.pgrp_values` |
| 0 | ESRCH | **EPERM** | `4.pgrp_values` |
| negative; a bad pointer | EINVAL; EFAULT | same | `4.pgrp_values` |
| a group with only a zombie | 0 | same | `4.pgrp_values` |
| `tcgetpgrp()`, the foreground group has ended | the old number | same | `4.pgrp_values` |
| not the caller's terminal: `tcgetpgrp()`, `tcsetpgrp()`, `TIOCGSID`, `TIOCNOTTY` | ENOTTY | same; `TIOCGSID`: **EINVAL**; `TIOCNOTTY`: **EPERM** | `4.no_ctty`, `4.notty_child` |

`tcsetpgrp()` accepts, on Linux, the pid of a process that leads no group: POSIX
says EPERM, as Tilck does. Tilck keeps EPERM for that one: a foreground group
that does not exist is of no use.

### Ctrl+Z, and a reader that waits

| Case | Linux | Tilck today | Measured by |
|---|---|---|---|
| Ctrl+Z | TSTP to the whole foreground group, `^Z` echoed; the background gets nothing | **only the echo** | `4.ctrl_z` |
| `abc` Ctrl+Z `def` Enter, then `read()` | `def`: the input before it is lost | **`abcdef`** | `4.ctrl_z_line` |
| the same with `NOFLSH` | `abcdef` | same | `4.ctrl_z_line` |
| the same without `ISIG` | `abc^Zdef`, the character is data | same | `4.ctrl_z_line` |
| the foreground group is orphaned | nothing happens | same | `4.ctrl_z_orphan` |
| a reader, Ctrl+Z, `fg` | stops, goes on, reads the next line: no EINTR | **does not stop** | `4.reader` |
| a reader, Ctrl+Z, `bg` | stops, then stops again by TTIN | **does not stop** | `4.reader` |
| a reader moved to the background, STOP and CONT at once | stops by TTIN | **goes on waiting**: D-197 | `4.reader` |
| a reader moved to the background, no stop | not checked again: it takes the next line | same | `4.reader` |

### `TIOCSCTTY`, `open()`, `TIOCGSID`

| Case | Linux | Tilck today | Measured by |
|---|---|---|---|
| not the leader of a session | EPERM | same | `4.sctty_free` |
| a free terminal, 0 or 1 | 0, the caller's group is in the foreground | same | `4.sctty_free`, `4.sctty_free1` |
| the caller's own terminal, 0 or 1, also from the background | 0, nothing changes (nor the foreground) | **EPERM** | `4.sctty_own` |
| the same, by a child that is not a leader | EPERM | same | `4.sctty_own` |
| a terminal of another session, 0 | EPERM | **0** | `4.sctty_other` |
| the same with 1, root | 0; **every process of the old session loses the terminal** (`open("/dev/tty")`: ENXIO), no signal | **0, and the old session keeps it** | `4.sctty_steal` |
| the same with 1, an ordinary user | EPERM | - | `4.sctty_steal` |
| the same with 2, root | EPERM: only 1 counts | **0** | `4.sctty_arg2` |
| the caller has another terminal | EPERM | not measured (no second free terminal) | `4.sctty_second` |
| a write-only handle | root: 0; a user: EPERM | 0 | `4.sctty_wronly` |
| a leader with no terminal calls `open(O_RDWR)` on a free one, without `O_NOCTTY` | **it becomes its terminal** | **it does not** | `4.open` |
| the same with `O_WRONLY` | it does not | same | `4.open` |
| `TIOCGSID`, on the caller's own terminal | the session | **EINVAL** | `4.sctty_free` |

### The leader gives up the terminal, or exits

J and K are in the foreground, B in the background, all children of L.

| Case | Linux | Tilck today | Measured by |
|---|---|---|---|
| L calls `TIOCNOTTY` | J and K get **HUP and CONT**, B nothing | **nothing** | `4.notty` |
| L is in the foreground itself | L gets HUP and CONT | **nothing** | `4.notty_fg` |
| J is stopped | it gets HUP and CONT, and runs | **stays stopped** | `4.notty_stopped` |
| a process that is not the leader calls it | only it loses the terminal | same | `4.notty_child` |
| L exits, or is killed | J and K get **HUP only**, B nothing | **nothing** | `4.exit`, `4.exit_kill` |
| the same, J is stopped | J and K get HUP and CONT, by the rule of part 3 | **stays stopped** | `4.exit_stopped` |
| L in the foreground exits, J in L's own group | J gets HUP | **nothing** | `4.exit_same` |
| the same, J is stopped | HUP is pending, J **stays stopped** until CONT | stays stopped, no HUP | `4.exit_same_stopped` |
| L exits, all the actions default | J is killed, a running B survives, a stopped B is killed | **nobody is killed** | `4.exit_default` |
| after any of these: `open("/dev/tty")` by any process of the session | ENXIO | **works** | `4.notty`, `4.exit` |
| `tcgetpgrp()` | ENOTTY | **works** | `4.notty`, `4.exit` |
| the handles that are open, after `TIOCNOTTY` | still work: `write()` 1, `read()` not refused | `read()`: **EIO** in the background | `4.notty` |
| the same, after the exit of L, pseudo terminal | still work | the same | `4.exit` |
| the same, after the exit of L, **console and serial port** | dead: `write()` EIO, `read()` 0, `poll()` POLLHUP | **still work** | `4.exit`, console and serial |
| `TIOCSCTTY(0)` by a new session | 0: the terminal is free | 0 | `4.notty`, `4.exit` |

The last but one is the hang-up of the terminal, out of the scope of the plan.

## Part 5: `wait`

| Case | Linux | Tilck today | Measured by |
|---|---|---|---|
| running; stopped without `WUNTRACED`; continued without `WCONTINUED`: `WNOHANG` | 0 | same | `5.states` |
| stopped, continued | reported once each, 0 after that | same | `5.states` |
| stopped and not reported, then killed | only the death | same | `5.states` |
| no children (left) | ECHILD | same | `5.states` |
| the status: STOP, TSTP, TTIN, TTOU, continued, killed by 9 | 0x137f, 0x147f, 0x157f, 0x167f, 0xffff, 0x9 | same | `5.signals`, `5.states` |
| `waitpid(-g)`, `waitpid(0)` with children in two groups | only the ones of the group; ECHILD if there are none | same | `5.args` |
| a stopped child that changes group before it is waited for | reported for its new group only | same | `5.regroup` |
| two stopped children | one per call, in the order of their creation | same | `5.two` |
| blocked in `waitpid(WUNTRACED)` with a handler of SIGCHLD: the child stops | **returns the child**, the handler runs after | **EINTR** | `5.blocked` |
| the same with `WCONTINUED`, and with no options and a death | returns the child | **EINTR** | `5.blocked` |
| no options, a handler, the child stops | EINTR | same | `5.blocked` |
| no options, no handler, the child stops and then dies | returns at the death | same | `5.blocked` |
| no options, a handler with `SA_NOCLDSTOP`, a stop and then a death | returns at the death, one SIGCHLD | **EINVAL** from `sigaction()` | `5.blocked` |
| the loop of `ash`: `WNOHANG`, then `sigsuspend()` | every change is reported | same | `5.shell` |
| options that `wait4()` does not know | EINVAL | **ignored** | `5.options` |

## What `ash` 1.36.1 asks of the kernel, by reading its source

The last column is what the tables above say, or what the kernel's code says;
`ash` with job control was not run.

| Function | Calls | On Tilck |
|---|---|---|
| `setjobctl(1)` | `open("/dev/tty")`, `fcntl(F_DUPFD_CLOEXEC, 10)`, `tcgetpgrp()`; in the background, `killpg(0, SIGTTIN)` in a loop; TSTP and TTOU ignored; `setpgid(0, own pid)`, `tcsetpgrp()` | works. The loop never ends in an orphaned group in the background, on Linux too: `init` must give the foreground first, and does |
| `forkchild()` | `setpgid(0, first pid of the job)`, for `fg` `tcsetpgrp()` with TTOU still ignored, then TSTP and TTOU to the default | needs part 1 (done) and 4 |
| `forkparent()` | `setpgid(child, first pid)`; the result is ignored | EACCES if the child has called `execve()` already: done |
| `dowait()` | `waitpid(-1, WUNTRACED)`, or with `WNOHANG` if the handler of SIGCHLD ran; for `wait`, all blocked and `sigsuspend()` | works, but see part 2 of the plan, on handlers left with `longjmp()` |
| `restartjob()` | `tcsetpgrp(job)`, `killpg(job, SIGCONT)` | needs part 4 for the shell's own `tcsetpgrp()` after the job |
| `waitforjob()` | after the job, `tcsetpgrp(shell)` from the background, TTOU ignored; `raise(SIGINT)` if the job was killed by SIGINT | see part 2 of the plan, on handlers left with `longjmp()` |
| `setjobctl(0)`, at exit | `tcsetpgrp(initial group)`, `setpgid(0, initial group)`; the results are ignored | works |
| `vi`: Ctrl+Z | in the handler of TSTP: TTOU ignored, `tcsetattr()`, `raise(SIGSTOP)`, `tcsetattr()` | works |

`tcsetattr()` of the line editor is called by the shell in the foreground. No
use of `SA_NOCLDSTOP`, `SA_RESTART`, `TIOCSCTTY`, `TIOCNOTTY` or `waitid()`.

## What was not measured

- Tilck: `TIOCSCTTY` by a leader that has another terminal; the hang-up of a
  pseudo terminal (its master is closed), on Linux too: out of scope.
- Linux: `KDSETMODE` and `KDSKBMODE` by an ordinary user on a console; as root
  they work from the background.
