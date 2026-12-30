# TODO

Work that was decided to be done later. Each entry says what is missing, why
it was put off, and enough to pick it up without the conversation it came
from. Remove an entry when it is done.

## An end-to-end test of ACPI events

**Added:** 2026-12-23, with the fix of D-77 (`[wth] create the init worker
before any other one`).

**What is missing.** Until that commit, the two worker threads of the ACPI
module (`acevents`, `acmain`, created in `modules/acpi/osl_tasks.c`) never
ran a job. Now they do, and all the deferred work of ACPICA goes through
them: the methods of the general purpose events (GPEs) and the notifications
to the devices. The commit was tested by its two selftests only:

- `wth_all`: every worker thread of the system runs a job enqueued on it;
- `wth_self`: a job can enqueue another job on its own worker, which is what
  ACPICA does when the job that runs a GPE's method queues the one that
  re-enables the GPE.

The path of a real event, from the interrupt to the method and back to the
GPE enabled again, was not run with that commit. It was run by hand before
the last change to `wth_enqueue_on()`, on builds without that function's
debug check, and it worked there.

**Why it was put off.** The owner's decision: a quick round of tests for the
change itself, and the end-to-end test another day. No test in the tree
raises an ACPI event today.

**How to do it by hand.** Two builds: a default debug one and a release one.

```
qemu-system-i386 -m 128 -display none -serial stdio \
    -monitor unix:/tmp/mon,server,nowait -no-reboot -enable-kvm -cpu host \
    -kernel build/tilck -initrd build/fatpart -append -sercon
```

1. *A GPE with a method, on the default machine.* At the shell prompt, in
   the monitor, about two seconds apart: `device_add e1000,id=n1`,
   `device_add e1000,id=n2`, `device_del n1`. Then a shell command, then
   `system_powerdown`.
   - Right: `ACPI: got GPE #1` after each of the three, the shell answers,
     the machine powers off.
   - The workers do not run (as before D-77): the line shows after the first
     command only. The power-off works anyway: it does not use the workers.
   - The self-enqueue is refused (D-77's first form, on a debug kernel): a
     panic after the first command, `Expected TO BE in an IRQ handler`.
2. *The same on q35.* Add `-machine q35 -device
   pcie-root-port,id=rp1,chassis=1 -device pcie-root-port,id=rp2,chassis=2`,
   then `device_add e1000,id=n1,bus=rp1` and `device_add
   e1000,id=n2,bus=rp2`. Two GPE lines are expected.
3. *A notification to a device's handler.* Add `-acpitable file=ssdt.aml`,
   with a table that has two power button devices, where a method of the
   second, evaluated while the ACPI module walks the namespace, notifies the
   first. No monitor command is needed.
   - Right: at boot, `ACPI: power button notify event, device: 0x..., val:
     0x80`.
   - Wrong: the line is missing.

   The table used was written byte by byte. This is the same in ASL, not
   compiled:

   ```
   DefinitionBlock ("", "SSDT", 2, "TILCK ", "NOTIFY  ", 1)
   {
       Scope (\_SB)
       {
           Device (PBT0) { Name (_HID, EisaId ("PNP0C0C")) }
           Device (PBT1)
           {
               Name (_HID, EisaId ("PNP0C0C"))
               Method (_UID) { Notify (\_SB.PBT0, 0x80) Return (One) }
           }
       }
   }
   ```
4. *The workers at a glance.* In `dp`, key `5` (tasks): `acevents` and
   `acmain` must be in state `s` (sleeping), not `r`.

**What an automated test needs.** The QEMU monitor, for `device_add`. The
runner of the interactive tests already talks to it (`tests/runners/lib/
qmp.py`); the system tests do not.

**To look at in the same round.**

- A level-triggered GPE whose method does not clear its source: before D-77
  it was cut off after the first event, as nothing re-enabled it; now it
  fires again and again. Inferred from the code, not seen. It is the first
  thing to check on real hardware.
- `AcpiOsExecute()` stops the kernel when the 64-job queue of a worker is
  full, in release builds too.
- The handler of the power button devices (`modules/acpi/powerbtn.c`) only
  prints a line.

## Atomics without the `lock` prefix for the state of one CPU

**Added:** 2026-12-23, with the decision on Q18 of the storage review, after
the fix of D-91 (`[paging] a change of a page's ref-count is one indivisible
step`).

**What is missing.** Every atomic read-modify-write of the x86 kernel
carries the `lock` prefix: the default i386 build has about 300 such
instructions, a release one about 420. On one CPU the prefix protects
nothing, as an interrupt cannot split a single instruction, and it costs
time. The fix of D-91 put it on the path of every page mapped and unmapped:

| i386 `gcc_fast_rel`, KVM, median cycles | before | with the fix |
|---|---|---|
| fork + exit + wait | 19249 | 20408 (+6.0%) |
| fork + exec + exit | 70697 | 72701 (+2.8%) |

The compiler gives no way out. GCC emits the prefix for an atomic addition
with the relaxed order too, which is the order that all the wrappers in
`include/tilck/common/atomics.h` use (tried with the i386 compiler of the
toolchain: `lock xadd` for relaxed and for the strictest order alike; only
loads and stores are plain instructions). A plain `++` is no substitute: it
may be compiled as a load, an addition and a store, which is the window of
D-91.

**Why it was put off.** The owner's decision: accept the cost for the
moment, keep the prefix, and think about it later.

**The direction, from the owner.** Tilck will support more than one CPU as a
real-time multi-kernel, never as SMP: most of the OS runs independently on
each CPU, with the memory hard-partitioned; a thin layer manages the
hardware that cannot be partitioned, for all the CPUs; the instances have a
way to communicate. So:

- most atomics guard the state of one CPU, for good, and should use the
  cheaper instructions;
- the few that guard a data structure shared between CPUs need the true
  ones, with the prefix; they are rare, and they have to be tracked one by
  one.

That is two kinds of atomics, chosen per data structure.

**What it rules out.** The assembler flag `-Wa,-momit-lock-prefix=yes`,
which removes every prefix of the kernel at once. It was measured (fork +
exit + wait 18934 cycles, 1.6% below the figure before the fix; a `getuid()`
469 to 456), so it tells what there is to gain. It cannot tell one kind from
the other, and clang does not accept it.

**To think about, when this is picked up.**

- How the one-CPU kind is written. The compiler's builtins always give the
  prefix, so on x86 it is inline assembly behind the wrappers of
  `atomics.h`: the knowledge belongs there and not in the callers (a form
  written by hand in the paging header alone was turned down for that
  reason). riscv64 has no prefix: its atomic addition is one instruction
  (`amoadd.w`) either way. Its cost against a plain load, addition and
  store was not measured on real hardware.
- Which kind is the default. If the one-CPU kind is, the shared ones must be
  named at each use, and one that is forgotten is a race on real hardware
  only.
- 64-bit atomics on i386 (`cmpxchg8b`, 25 uses in the default build) and
  the compare-and-swap ones: the same question, one instruction each.
- What can measure it: the figures above came from a loop of `fork()` under
  KVM, with the cycle counter.

## A fork() that shares the page tables, on riscv64

**Added:** 2026-12-24, when the owner decided to do it on x86 only: "skip
the fork() optimization on riscv64 for now ... Having the faster fork() on
x86 is good enough for now."

**What is missing.** On x86, `fork()` shares each page table that has only
private pages between parent and child, read-only at the directory level,
and a table is copied only when one of them writes in its 4 MB range (the
design is in `memory-management-todo.md`, "A fork() that does not copy the
page tables"). riscv64 keeps the fork that copies every table.

**Why it was put off.** A riscv64 entry that points at a page table has no
permission bits, so a whole range cannot be made read-only through it. The
variant that works there: make the entry invalid, keeping the table's
address in it, and on the first access either protect the leaves (once per
table, for all its users) or take the copy. It is more code in the fault
path, on an architecture that is second tier for now.

**What was measured** (i386, 2026-12-24): cloning and destroying the page
tables is 73% of a fork + exit + wait for a process with 16 MB of private
memory and 88% with 64 MB; for a shell it is 25%, and every one of its two
or three tables is written by parent and child at each fork, so there is
little to gain for small processes.


## A fork() that reserves upfront the memory that its copies will need

**Added:** 2026-12-24, by the owner, when the fork() that shares the page
tables was done on i386: "fork() needs to evaluate first the memory
required and reserve the memory needed, atomically. Since we don't have
the memory reservation accounting yet (I think we'll do that later), we
just add that to the TODO."

**What is missing.** After a fork(), a write can need memory that nobody
has set aside: one page for the copy of the page (so it has always been)
and, on i386, one more for the copy of the page table. When there is none,
the process is killed, or the system call that was writing returns
`-ENOMEM`; `munmap()` and a shrinking `brk()` can fail the same way while a
relative uses the same tables. fork() should count the worst case, reserve
it in one step and fail itself when it cannot, so that no later write does.

**Why it was put off.** It needs the accounting of reserved memory, which
is P11 of the review (memory commitment) and is not built.

**What to keep in mind.**

- What to count: one page per private page that parent and child share
  after the fork, and one per page table that they share.
- The reservation shrinks as the copies are made, and goes away when one
  of the two users of a page or of a table does.
- A build with `FORK_NO_COW` has none of these failures: its fork() copies
  everything, and fails upfront.

## An idea, discarded for now: small FAT clusters laid out in runs of a page

**Added:** 2026-12-24, by the owner, while deciding D-131. Not planned: it
is kept here so that the idea and the reason against it are not lost.

**The context.** Tilck maps the files of its ramdisk straight from the
ramdisk's memory, so a cluster of the ramdisk has to be a whole number of
pages: `FATPART_CLUSTER_SIZE` is a multiple of 8 sectors (8 x 512 = 4096),
which the configure step enforces since D-131. With a smaller cluster the
kernel turns mmap off for the volume and `execve()` loads every segment by
copy.

**The idea.** Keep a small cluster (1 sector) and have the build lay the
ramdisk out so that the clusters of every file come in runs of 8 that are
contiguous and start on a page boundary, as if the cluster were 8 sectors.
The FAT itself does not know: any reader sees an ordinary volume with small
clusters, and Tilck can still map a file one page at a time. The ramdisk is
read-only, so the layout cannot decay.

**Why it was discarded.** In the owner's words, it "will force more special
handling in Tilck as it needs to make sure that FAT is truly special": the
kernel would have to verify, or be told, that this volume has that layout,
and to keep a second path for the volumes that do not. Only Tilck's own
ramdisk is used as initrd, so the build can simply give it the cluster size
that mmap needs. Running programs from other FAT volumes comes much later,
with a page cache and real storage, and will not need this.

**What it would have given.** Less space lost at the end of each file (half
a cluster on average: 256 bytes instead of 2 KB), and enough clusters for a
real FAT32 in a small volume. The second point mattered when the UEFI
firmware read the ramdisk's partition; since 2020 it reads the separate boot
partition, and the ramdisk's FAT type no longer matters to any firmware.

## A study of the whole signal handling as one design

**Added:** 2026-12-24, by the owner, while deciding one point of the job
control plan (`job-control.md`): "we need to study the whole signals
handling holistically and at that point we could reconsider this decision.
For now, the simplest option you recommend is good enough."

**What is missing.** The signal code grew one case at a time: the handlers,
then the stop of a task (D-81), then job control. Nobody has looked at it
as one design: where each kind of action is taken (by the sender, at
delivery, in a wait), what a pending signal is for each of them, how the
mask, the handlers that cannot nest and `sigsuspend()` fit together, and
what `SA_RESTART`, `SA_SIGINFO` and nested handlers would need.

**The decision to reconsider then.** A stop signal that the target blocks
stays pending and stops the task at delivery, on the way back to user
space, while an unblocked one is acted on by the sender, as D-81 made it.
So a stop has two paths. The alternatives that were on the table:

- act where the mask changes (`sigprocmask()`, `sigsuspend()`, the return
  from a handler): nothing new at delivery, but the same rule in three
  places;
- take every stop at delivery, blocked or not, which is Linux's model and
  has one path only: it replaces the sender-side stop of D-81, and a task
  running in user mode stops at its next entry in the kernel (the next tick
  at the latest) instead of at once.

**Why it was put off.** Job control needed only the simplest of the three,
and the study is a piece of design work of its own.

**Added by the job control work, same day.** Two more points for the study:

- **The mask of each handler.** Job control made the signal mask the only
  record of a running handler (`job-control.md`, step 2.1), but every
  handler still runs with all the signals blocked. `sa_mask` and
  `SA_NODEFER` need a mask per signal in each process: 512 bytes more on
  i386, where a task and its process must fit in 1024.
- **What the frame of a handler holds.** Whether the state of the FPU of the
  interrupted code has to be saved there too was not checked.

**Added by the lock ranking, 2026-12-30** (`lock-ranking.html`). Two more
points for the study, both about the order of the locks:

- **Two signals' locks held together.** A signal that stops or ends a
  process tells the parent with the lock of the child still held, so the
  lock of the parent is taken inside it. The ranking allows several locks of
  that rank only while the tasks' lock is held; the owner's decision of that
  day: "keep it allowed with the tasks' lock held, for now". The other way
  is to tell the parent after the lock of the child is released: then no two
  signals' locks are ever held together and the exception goes away. It is a
  change inside the sending of the signals.
- **The sections that are still plain.** `sigaction()`, the delivery of the
  signals and a stop change the signals of the current process first, and
  then need the table of the tasks to tell the parent: the signals' lock and
  then the tasks' one, against the list. When they take the names of the two
  locks, they have to take the tasks' lock first, or be cut in two.

## A draw unit is bounded in bytes, not in work

**Added:** 2026-12-27, from the review of the console that followed the
fixes of the escape sequences (`CSI M` and the others).

**What is missing.** A terminal draws a write one unit at a time, with the
preemption disabled for the whole unit, so that nothing else changes the
terminal in the middle (`include/tilck/kernel/term_aux.h`,
`kernel/tty/term_aux.c`). A unit is at most 80 bytes, or up to a newline:
the comment there says "a line of the screen at most". That bounds the
bytes, and not the work that they ask for:

- `\v` and `\f` are line feeds that do not end a unit. 80 of them on the
  last row are 80 redraws of the whole screen in one unit.
- `ESC M` on the first row of the screen is 40 redraws per unit, `CSI S`
  26, and entering and leaving the alternate screen 5, each with two copies
  of the whole screen.

So a program can keep the preemption disabled for as long as tens of full
redraws take, by writing 80 bytes. Nothing is corrupted by it: it is a
question of latency, which matters for the real-time direction of the
project (`realtime-roadmap.md`).

**Why it was put off.** The owner's decision: first the console's behaviour
is made right, then this is looked at. It was found by reading and has not
been measured: the first step is to measure one redraw on the framebuffer
and in text mode, on real hardware, and so the worst unit.

**What to consider.** A unit could end after the first action that redraws
more than a row, or carry a budget of work instead of a count of bytes. The
software scroll of the whole screen at each line feed is the largest cost,
and a framebuffer scroll that moves the pixels would shrink all of it.

## A study of every section with the preemption disabled

**Added:** 2026-12-29, by the owner, while discussing where a stop signal
takes effect (`sigstop.html`): "I wanted Tilck to be "very preemptable", not
just that it supports kernel preemption. Indeed, that includes having only
small windows where preemption is disabled. A technically preemptable kernel
where most of the time preemption is disabled is not really much
preemptable." And: "Tilck disables preemption too much."

**What to do.** Study all the cases of disabled preemption, give each one a
label, "like the Linux's "local locks"", and see what can be done to make
them shorter.

**State, 2026-12-29.** The study is done: `preemption-disabled-study.html`
(161 calls in 61 files, 28 groups by what they guard, with its questions for
the owner). His plan after it has three steps: a lock that only disables the
preemption, but is instantiated and used like a regular lock; almost all of
today's blocks replaced by instances of it; then, instance by instance, which
ones can become a real lock that leaves the preemption on. The name is his
choice of that day: `preempt_lock` (`struct preempt_lock`, taken with
`preempt_lock_acquire(&l)`, released with `preempt_lock_release(&l)`). Its
design is chapter 12 of the study, approved on 2026-12-30.

**What is missing.** `disable_preemption()` is called in 160 places of
`kernel/` and `modules/`, and none of them says what it protects. It is one
lock for everything: a task that changes a terminal keeps out the ones that
want a list of tasks. So nobody can tell which sections could be split, moved
to a mutex, or left out. Some that are long, by reading:

- `do_fork()` is one section from its beginning to its end, with the copy of
  the address space and of all the handles;
- a signal to a process group walks all the tasks of the system in one
  section (`send_signal_to_group()`), and does the work of the signal for
  each task of the group in there;
- the bottom half of the keyboard has the preemption disabled for the whole
  key, with its echo;
- a unit of a write on a terminal: see the entry above;
- nine entries of the i386 table of the system calls run the whole call like
  that (`SYSFL_NO_PREEMPT`): the signal masks, `pause()`, `ppoll()`,
  `pselect6()`.

**Why it was put off.** The owner's decision: "not now (just save the note in
a TODO)".

**What to consider.**

- The label. A name for what is protected, given where the section begins and
  ends. In a normal build it is `disable_preemption()` as today, and costs
  nothing. In a debug build it can say which section is the longest, and
  check that the data of a label is touched only under that label. Once a
  label is the only guard of its data, it can become a mutex, or nothing at
  all, without looking at the rest of the kernel.
- What Linux calls "local locks" is the idea only: the name, the interface
  and the code have to be ours (`CLAUDE.md`, "Originality and licensing").
- It is the other half of the audit of `realtime-roadmap.md` (its sections 3
  and R7). That one measures how long the sections are, to prove a bound.
  This one says what each is for, to make them shorter. The labels come first:
  a measure by label says where to work.
- The sections with the interrupts disabled need the same, and there are
  fewer of them.

## A study of where Tilck differs from POSIX with no reason

**Added:** 2026-12-27, during the design of the shared open-file object
(P2 of `storage-stack-review.html`).

**What is missing.** Nobody has gone through what Tilck implements and
compared it with what POSIX requires. The differences are found one at a
time, each when a program trips on it, and each turned out to be a defect
and not a decision. The ones found in December 2026 alone:

- `dup()` and `fork()` gave each descriptor its own file position, where
  POSIX has them share one (D-1): a shell loop redirected to a file kept
  only the last command's output.
- `close()` removed the mappings made through the descriptor, where POSIX
  says that a mapping holds its own reference to the file and survives the
  close. A program that opened, mapped and closed lost its mapping.
- A special character of the terminal set to 0 was not disabled: a typed
  NUL ended the line.
- Ctrl+W and Ctrl+U in canonical mode reached the reader as bytes.
- `dup()` could fail with `-ENOMEM`, where POSIX does not allow it.

The owner's rule is that a difference from Linux needs a design reason, and
that one without a reason is a defect. The study is the list of them: for
each system call and each kernel interface that Tilck has, what POSIX and
Linux require, what Tilck does, and for every difference whether it is
decided (with the reason and where it is written) or a defect.

**Why it was put off.** The owner's decision: it is a large piece of work of
its own, and the storage stack's design comes first.

**How to start.** By interface, not by program: the list of the system calls
that Tilck implements is short (about a hundred), and each has a POSIX page
and a Linux manual page with a section on what is standard. The areas where
the defects above were found are the ones to read first: descriptors and
open files, memory mappings, the terminal, signals and job control, the
semantics of `fork()` and `execve()`. The deliberate differences that exist
are few and known: the mode bits are enforced on root, and a terminal in
graphics mode goes back to text when its process ends. Whether an existing
conformance test suite can be run against Tilck, as a tool outside the
tree, is a question for the owner: its license decides how.

## Flow control on a real serial line: the RTS line

**Added:** 2026-12-28, with decision 7 of `tty-input-design.md`. The owner:
"We need to do it eventually."

**What is missing.** When the input buffer of a serial tty is full and a
reader can make room, the driver stops taking bytes out of the UART, and
goes on when the tty calls it. In QEMU that loses nothing: the emulated
UART is not given more than it can keep. On a real line nothing tells the
other side to stop: the UART keeps 16 bytes and loses what comes after
them. Both UART drivers raise RTS once, when the port is set up
(`MCR_DTR | MCR_RTS`), and never touch it again.

**Why it was put off.** It is a feature of the driver, apart from the
redesign of the tty's input. At 115200 baud it takes a reader that makes no
room for 90 ms to lose a byte, and many cables have three wires and no RTS
at all.

**What to consider.**

- The two moments exist already: the driver's loop that ends because the
  tty does not want a byte, and the function that the tty calls when there
  is room. RTS goes down in the first and up in the second. The other side
  may send a few bytes more after RTS goes down: the 16 bytes of the FIFO
  are for those, so the line goes down when the tty refuses, not when the
  FIFO is full.
- It works only if the other side looks at its CTS: a terminal program with
  hardware flow control turned on, and a cable with the wire. Whether to do
  it always or only with `CRTSCTS` in the termios, which Tilck does not
  have. With the wire not connected, lowering RTS changes nothing.
- The other half of `CRTSCTS`: our writes do not look at CTS either, so a
  slow terminal on the other side loses what we send.
- A 16750 can do both by itself (`MCR_AUTOFLOW_CTRL`, defined and not used
  in `modules/serial/generic_x86/uart_8250.c`): what it does with a UART
  that does not have it, and which of the boards have one.
- Without the wire, the same in software: `IXOFF`, where the tty sends the
  STOP character when it refuses and START when it goes on. Tilck takes
  START and STOP out of the input with `IXON` and does nothing else with
  them.
- The test: to check first whether QEMU's UART looks at RTS before it gives
  a byte to the guest (not checked). If it does not, it needs a real board,
  or two serial ports of one VM connected to each other.

## The size of the terminal on the other side of a serial line

**Added:** 2026-12-28, from the third review of the line editing, after the
erase of the echo became an operation of the terminal.

**The defect** that comes from it, the erase of a typed line, is the issue #137
of `vvaltchev/tilck_issues`. This entry is for the feature that would fix it.

**What is missing.** The serial terminal says 25 rows and 80 columns to the
programs, and counts its own column from the bytes that it sends, with that
width. It cannot know how wide the terminal on the other side is: a window
of 120 or 200 columns is common. Where the two differ, the erase of a typed
line is not exact:

- a tab typed in columns 72 to 79 of a wider terminal: it has a tab stop
  at column 80, and we take 79 for the last column, so the erase goes back
  one cell less than the tab went forward. A tab after the 80th cell goes
  to 88 there, and its erase sends nothing;
- the 160th cell of a typed line on a wider terminal, and each 80 after
  it: our column starts again from 0 after 80 and theirs does not, so the
  column that the erase names (`ESC [ 80 G`) is the wrong one, and 80 cells
  are blanked;
- the last column of a wider terminal (the 100th cell on 100 columns): we
  do not know that its row is full, and `BS SP BS` erases the cell before;
- on a wider terminal, what is typed after a line of more than 80 cells
  was erased back to before the 80th: our column is wrong until the next
  carriage return;
- on a terminal of exactly 80 columns, with `ECHOCTL` off, after the erase
  of a backspace or of a carriage return typed past the last cell, the
  next character goes over that cell;
- on exactly 80 columns, a line longer than a row is erased only in its
  last row, as a backspace does not go up.

What is exact today: a line of text and tabs within the first 80 cells, on
80 columns or more (on more, with no tab from column 72 on); and plain text
up to the 159th cell on a wider terminal, if it does not reach that
terminal's last column and does not go on after an erase that took it back
to before the 80th cell. The list with the bytes of each case is at the top
of `modules/serial/serial_term.c`. The programs have the same problem in
their own way: a full-screen one draws for 80x25 whatever the window is.

**Why it was put off.** The owner's decision: the limits are written down
(in `modules/serial/serial_term.c` and in
`tty-canonical-editing-redesign.md`), and asking the other side is a feature
of its own.

**What to consider.** A terminal can be asked: the cursor is sent far to the
bottom right and its position is requested (`ESC [ 6 n`), or the size is
requested directly where the terminal answers that. The reply comes in as
input, mixed with what the user types, so somebody has to take it out of
the stream: that is the hard part, with when to ask (at the first open, and
again when the user resizes the window, which nothing tells us). What the
size is then used for: the serial terminal's own column, `TIOCGWINSZ` for
the programs, and `SIGWINCH`.
