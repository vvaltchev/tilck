# The I/O cursor: one copy between a caller and a filesystem

Status on 2026-12-21: the design is agreed, the terminal rework that must
come first (step 0 below) included. No code is written. This file is the working plan; the reasoning and the wider context
are in `storage-stack-review.html` (proposal P1, defects D-11, D-27, D-28,
question Q8).

How the work is done: Opus agents write the code and the tests, one small
self-contained commit at a time. The architect session reviews every commit,
asks for more tests or fixes, and keeps this file and the review up to date.

## Goal

A `read()` or `write()` moves the data once, between the place where the
filesystem keeps it and the caller's memory. Today it moves twice, through a
12 KB bounce buffer per task (`io_copybuf`), and every transfer is capped at
12 KB by the size of that buffer.

Rules of the design, from the project owner:

- the minimal set of abstractions, obviously correct before fast;
- fail upfront or not at all; no allocation in the middle of a system call;
- no retry paths that almost never run;
- Tilck-native names, nothing mirrored from Linux or the BSDs.

## What is agreed

### The object

```c
struct io_cursor {

    const struct iovec *segs;   /* the caller's segments: never modified */
    u32 seg_count;
    u32 seg;                    /* index of the segment in use */
    size_t seg_done;            /* bytes already moved in that segment */
    size_t left;                /* bytes not moved yet, all segments */
    bool user;                  /* user memory, or kernel memory */
    int err;                    /* 0, or why the last copy stopped short */
    struct iovec single;        /* storage for the one-buffer calls */
};

/* Whoever starts the transfer */
void io_cursor_user(struct io_cursor *c, void *buf, size_t len);
int io_cursor_user_segs(struct io_cursor *c, const struct iovec *segs, u32 n);
void io_cursor_kernel(struct io_cursor *c, void *buf, size_t len);

/* The filesystem: each returns the bytes moved, maybe fewer than n */
size_t io_copy_to(struct io_cursor *c, const void *src, size_t n);
size_t io_copy_from(struct io_cursor *c, void *dst, size_t n);
size_t io_write_zero(struct io_cursor *c, size_t n);

/* file_ops */
ssize_t (*read) (fs_handle h, struct io_cursor *c, offt *pos);
ssize_t (*write)(fs_handle h, struct io_cursor *c, offt *pos);
```

- `io_copy_to()` is what a filesystem calls inside a `read()`: it copies
  to the caller. `io_copy_from()` is the `write()` side. `io_write_zero()`
  writes zeros to the caller, for a `read()` of a region of a file that has
  no block.
- `struct iovec` stays: it is the POSIX type of the system call.
- The field names and the exact signatures of the three `io_cursor_*()`
  functions may still change while implementing; the three copy functions
  and the struct name are settled.

### Why an object

- The user-or-kernel kind must travel with each call. The filesystem does
  the final copy, and `vfs_read()` has kernel callers (three in `elf.c`,
  two in the debug panel) whose pointers `copy_to_user()` rejects. The
  per-handle flag `VFS_SPFL_NO_USER_COPY` cannot say that.
- With an object, the kind is set in two places only, and no filesystem
  does arithmetic on a user pointer.

### Vectored I/O

- The segments are inside the cursor. A filesystem calls `io_copy_to()`
  the same way whatever the caller passed.
- So `readv()`/`writev()` are one copy and as atomic as a single call of
  the same total size, with no filesystem knowing about vectors.
- Deleted: `file_ops.readv`/`writev`, the two fallback loops in `vfs.c`,
  the two loops in ramfs.
- Why it matters here: musl's stdio always calls `writev()` with two
  segments, so every `printf` is one. Today two processes writing lines
  into one pipe can cut each other's lines.

### Lifetime

- A local variable on the kernel stack of the system call, or of the
  kernel-side `vfs_read()` wrapper. About 36 bytes on i386.
- For `readv()`/`writev()`, `segs` points at the copy the system call
  already makes in `args_copybuf`.
- No allocation, no release, no reference count. Nothing may keep the
  pointer after the call returns; all I/O is synchronous.

### The one new obligation of a filesystem

A copy can move fewer bytes than asked. Then the filesystem stops and
returns what was moved so far. It never chooses an errno for a failed copy:
the VFS returns the count, or `c->err` if the count is zero.

### Faults: prepare upfront, no retry

A user copy never sleeps and never calls a filesystem (the fault handler
resumes the copy at its fixup before the page-fault handler runs). That
stays, so a copy is safe under any sleeping lock.

Before the filesystem is called and before any lock is taken, the VFS walks
the pages of the buffer:

- an unmapped address is `EFAULT` there, before anything changed;
- an absent page of a file mapping is populated there, by calling the
  mapping's fault function as an ordinary function (this fixes D-11).

The walk does not resolve copy-on-write: a large buffer that receives a few
bytes would be committed whole. Copy-on-write faults are resolved inside the
fault handler during the copy, as today.

What this gives:

- `write()` fails upfront or not at all. The exception is another process
  truncating a file that the buffer is a mapping of; the copy then stops
  short, safely.
- `read()` can still stop midway with `ENOMEM` on a copy-on-write page,
  for as long as lazy allocation exists.
- Nothing is lost on a failed read: a pipe consumes only what
  `io_copy_to()` accepted.
- The walk is a guarantee only while an address space has one thread, as
  today. With user threads it becomes a best effort over the fault-safe
  copy.

### The cap

64 KB per call, returning a short count, as the 12 KB limit does today. It
bounds how long an inode lock is held and how many pages the walk visits.
A transfer up to the cap is atomic. A build option may set the value.

### The bounce buffer

`io_copybuf` is removed completely: its users are the six data system
calls, the two VFS vectored loops and ramfs's two. The allocation in
`process.c` shrinks to `args_copybuf`. `KRN_BIG_IO_BUF` loses its purpose:
remove it, or turn it into the option that sets the cap.

## The terminal: fixed first (design agreed on 2026-12-21)

### How the tty uses buffers today

- Input ring, 1 KB per tty: raw characters. In canonical mode the line is
  assembled here until a delimiter arrives, and backspace edits it here
  (see `tty-canonical-editing-redesign.md`, resolved in June 2026).
- Read buffer, 4 KB per descriptor, copied on `dup()` and `fork()`: it
  carries a completed line from the ring to the caller and keeps what the
  caller's buffer could not take. Under the cursor its `memcpy()` to the
  caller becomes `io_copy_to()`; nothing else changes. (It arguably belongs
  to the tty and not to the descriptor; not part of this plan.)
- Output: no buffer of its own. `tty_write()` hands the bounce buffer's
  pointer to the terminal, which wraps it in an action and runs it or
  queues it (`term_execute_or_enqueue_action_template()` in `term_aux.h`).

### Two defects, found by reading the code and then reproduced

- D-27, a queued action outlives its bytes. A caller that finds the queue
  not empty returns at once, and its action still points at its buffer.
  For a tty write that is the bounce buffer: the task's next `read()` or
  `write()` overwrites it, its exit frees it. `printk()` and the keyboard
  echo pass pointers to their own stack. Example: C is drawing, A waits
  for the lock, B writes "first" and then "second line"; C, which drains
  the queue before it unlocks, later draws B's first action from a buffer
  that now holds "second".
- D-28, two actions run nested on one terminal. A caller with preemption
  disabled that finds the queue empty runs its action without the lock,
  assuming nobody is in the middle of one. The task holding the lock is
  preemptible, and the queue is empty while it runs the action it popped.
  This matches the heartbeat line that split the shell's prompt in CI run
  50889098322.

Both are reproduced on the kernel at `f42ebcf98` by two selftests,
`term_stale_write` and `term_nested_write`, in `tests/self/se_term_actions.c`
(written by an agent, reviewed and re-run by the architect session; not
committed, because they fail on today's kernel). They drive a private video
terminal whose video interface records what is drawn and pauses the drawing
task in the middle of an action, which is the window a timer preemption
opens at random.

- D-27: written `CCCCCCCCAAAAfirstsecond linekernel`, drawn
  `CCCCCCCCAAAAseconsecond linekernel`. Both of B's writes and a
  `printk()`-shaped write (stack buffer, preemption disabled) returned
  with none of their bytes drawn.
- D-28: drawn `CCCCPPPPCCCC`, with two drawing calls in progress at once.

What the reproduction added, from the agent's reading (not run):

- D-27 needs a holder in the middle of an action plus one waiter, so
  three tasks; with two it needs a preemption in a window of a few
  instructions.
- It is easier to hit than three unrelated writers suggest: a tty has no
  `writev`, so the VFS fallback copies each segment into the bounce buffer
  and writes it. One `writev()` with two segments, which is what musl's
  stdio does on every flush, is B's two writes inside one system call.
- A writer that exits before the queue is drained has its bounce buffer
  freed, so the action reads freed memory.
- `__tilck_vprintk()` reuses its stack buffer as the temporary buffer for
  flushing its ring right after the direct flush, so a queued `printk()`
  action can be overwritten before `printk()` even returns.

Once the terminal runs draw units, the tests' pause never fires (drawing
is not preemptible), so they need reworking to stay meaningful: for D-28,
inject the nested `printk()` from inside the drawing callback, as an
interrupt handler would, and assert its text comes after the unit; for
D-27, keep checking that every write's bytes are drawn when it returns.

The bounce buffer is what keeps D-27 mostly harmless for tty writes, so it
cannot be removed before the terminal is fixed.

### How it got here

- Until April 2018 `printk()` wrote raw characters straight to the term
  layer: no lock, no queue, no parser.
- `a56eb056` (2018-04-13): `printk()` gets its ring; a call nested in
  another, from an IRQ handler, appends and the outer call flushes.
- May 2018: the term gets the action queue ("apply the printk pattern to
  term"), and `3052d754` makes a write `(buf, len)`: from here an action
  carries a pointer. Safe while only interrupt handlers could arrive
  behind a running action.
- `e17656e2` (2018-07-05): the term gets a filter hook and the tty installs
  its escape parser there. Every write to that term is parsed from then
  on, `printk()`'s included; `printk()` never chose that.
- `8ac70330` (2020-02-05): the hello message starts using colour escapes.
- `39e6f8c4`, `196765de` (2020-02-17/18): a mutex per term, which stops
  nesting for callers that can sleep, and the branch that runs without
  the lock when preemption is disabled, which keeps it for the others.
- `a3df0f1b` (2020-07-18): `printk()` writes on the calling process's tty.

### Requirements for `printk()`, from the project owner

- It is the last resort for showing something that lets a problem be
  debugged. That cannot be given up, whatever else has to give.
- Always synchronous: the text is on the screen or the serial port before
  it returns. It cannot fail, never waits, is never rescheduled, and
  allocates nothing.
- The only queuing allowed is nested on the same stack: an interrupt
  handler that interrupted code which is drawing, with the text drawn
  before that code finishes.
- Ordering with tty output is best effort. When ordering and delivery
  conflict, delivery wins.
- It does not parse escape sequences and shares no parser state with
  the tty.

### The design: draw units

1. A terminal changes only inside a unit: a short stretch with preemption
   disabled. Between two units its state is consistent.
2. Nobody waits to start a unit. On one CPU, whoever runs with preemption
   disabled has the terminal to itself. Interrupts stay enabled.
3. Only an interrupt handler can arrive inside a unit, and only its
   `printk()` may touch a terminal. That call copies its text into
   `printk()`'s ring, and the interrupted unit draws the ring before it
   ends.
4. Callers that can sleep hold a per-terminal write mutex for their whole
   write, so they never interleave with each other. `printk()`, echo and
   scroll do not take it: they land between two units of a long write.

The mechanism for rule 3 exists: it is the bit `printk()` sets for itself
today (`first_printk`), in the same atomic word as the ring's positions, so
that "the ring is empty" and "clear the bit" are one step. It stays in
`printk.c`, which exports it; every unit sets it, not only `printk()`.

```c
/* printk.c: the existing mechanism, exported (names to be chosen) */
bool printk_enter_drawing(void);   /* sets the bit; true if already set */
void printk_leave_drawing(void);   /* draws the ring, clears the bit */

/* term layer: a unit of tty_write(), echo or scroll */
disable_preemption();
nested = printk_enter_drawing();
ASSERT(!nested);                   /* only printk() may arrive nested */
draw(bytes);                       /* through the escape parser */
printk_leave_drawing();
enable_preemption();

/* printk(): as today, except that a unit may have set the bit */
disable_preemption();
if (!printk_enter_drawing()) {
    draw raw, PRINTK_COLOR;
    printk_leave_drawing();
} else {
    append to the ring;            /* if full: draw raw now */
}
enable_preemption();
```

Ownership:

- `printk.c` keeps the ring, the bit and the colours. Text drawn late from
  the ring keeps `PRINTK_RINGBUF_FLUSH_COLOR`; text drawn at once because
  the ring was full keeps `PRINTK_NOSPACE_IN_RBUF_FLUSH_COLOR`. `printk()`
  makes both choices, as today.
- The term layer has no flag, no ring and no colour policy. It offers
  `printk()` two entries: the unit, and the bare raw draw for the ring-full
  case and for panic.
- Deleted: the action queue in both terminals, its full-queue handling,
  the branch that runs without the lock, `__in_printk`.

Unit sizes: a `printk()` call is one unit (prefix and message; bounded by
its 224-byte buffer). A unit of `tty_write()` is up to a newline, at most
80 bytes on a video terminal and 64 on a serial one (at 115200 baud a
character takes about 87 µs, so 64 bytes are about 5.6 ms without
preemption). Echo and scroll are one unit each.

What an interrupt in the middle of a unit looks like: A's unit draws
"hello w", a handler calls `printk("disk error\n")`, which is copied to the
ring; A's unit draws "orld\n", then the ring, then clears the bit. The
screen shows A's line whole, then the kernel line.

### `printk()` and `tty_printk()`

- `printk()` draws raw: `term_action_direct_write()` on the video
  terminal, one colour per call, `\r` added before `\n` as its early-boot
  path does. It keeps choosing its terminal as today (the calling
  process's tty's terminal, or the current one with
  `KRN_PRINTK_ON_CURR_TTY`; all of them during shutdown).
- `printk()` never moves the view. If the user has scrolled back
  (Shift+PgUp), its text is written into the terminal's buffer at the live
  position, through the null video interface that background ttys already
  use (`no_output_vi`), and shows when the user scrolls down again. Only
  panic forces the view to the bottom. If enough lines arrive to reuse the
  history rows being viewed, the view moves forward by those lines. A
  program's output keeps snapping the view to the bottom, as today:
  changing that is outside this work.
- `printk()` updates the visible cursor at the end of its unit, as a
  normal write does, when the view is at the bottom and the cursor is
  enabled. The raw write action does neither of these two things today,
  so `printk()`'s unit does them itself.
- What raw text between two units of a program's write can and cannot
  affect: the escape parser, the colours, the attributes and the selected
  character set belong to the tty and are untouched. The screen and its
  one cursor position are shared, so a full-screen program's layout is
  spoiled until it redraws, as today.
- `tty_printk()` is new: the same format syntax; asserts that it is not in
  an IRQ handler and that preemption is enabled; formats into a buffer on
  its stack; saves the trace event as `printk()` does; adds the same
  `[ t.ttt]` prefix; then writes through the tty like a program (write
  mutex, units, escape parser). It cannot be used before a tty exists.
- Moved to `tty_printk()` or a tty write: the hello line, the build type
  and `timer_hz` in `misc.c`, and the logo and banner (today
  `term_write()` with a character-set escape). All run in
  `do_async_init()`, a kernel thread, after `init_modules()`.
- Staying `printk()` and becoming plain text: the refcount debug messages
  in `debug.c`, which can be called from anywhere.
- The test runner recognises the kernel's banner by `Hello from Tilck `
  and kernel lines by the prefix; both stay.

### Who calls a terminal, and from where

- `tty_write()`, `tty_printk()`, the debug panel: tasks that can sleep.
  Write mutex, then units.
- `printk()`: anywhere. One unit, or the ring when nested.
- PS/2 keyboard: the IRQ handler only stores scancodes;
  `kb_irq_bottom_half()` runs in the `kb` worker thread with preemption
  disabled. Echo, Shift+PgUp scrolling and tty switching are units.
- Serial input: `ser_bh_handler()` runs in a worker thread with preemption
  enabled; its echo is a unit.
- Panic: everything draws directly, as today.

### To settle while implementing

- The parser's replies: a cursor-position query (`ESC[6n`) makes the
  tty's parser inject the reply as input with `block = true` from inside
  the write. Inside a unit that cannot block. Proposed, not confirmed by
  the owner yet: put the reply in the input ring without blocking and
  without echo, and drop it if the ring is full (today that case blocks
  the program inside `write()`). What today's code does when echo is on
  at that moment is not checked.
- How the reproducers land: they fail on today's kernel, so they cannot
  be committed before the fix as ordinary tests.
- The names of the two functions `printk.c` exports.

### Testing rules

- The console gtests drive the tty synchronously and cannot see timing
  bugs (the lesson of `tty-canonical-editing-redesign.md`). The
  reproducers for D-27 and D-28 are system tests on a running kernel.
- Every commit that touches the terminal, the echo path or `printk()`'s
  drawing is verified live, on the framebuffer console and in text mode,
  with the QEMU monitor's `sendkey` for special keys. The live cases of
  that document (erase, tabs, a wrapped line, backspace at the start of
  the input) are regression checks here.

### How the cursor fits

`tty_write()` copies at most one unit from the cursor into a chunk on its
stack, with preemption enabled, and draws that chunk as a unit. No bounce
buffer, no buffer per tty. Until the cursor exists the same loop runs over
the bounce buffer, so this step lands first, on its own.

## Order of work

0. The terminal, before anything else.
   - Reproducers: done, `tests/self/se_term_actions.c`, uncommitted. Both
     fail on today's kernel, 10 runs out of 10.
   - `printk.c` exports its nesting bit; `printk()` draws raw.
   - `tty_printk()`; the decorated boot messages move to it; the refcount
     messages become plain text.
   - The term layer runs units; `tty_write()` loops over units under the
     write mutex; echo and scroll become units. Video and serial terminal.
   - The action queue and what served it are deleted.
   - The reproducers pass and stay as regression tests; live verification
     as the testing rules above say.
1. Introduce `struct io_cursor` and its functions, with unit tests for the
   segment stepping, the short copy and the kernel kind. No user yet.
2. The upfront walk, with system tests: a bad address reported before the
   file changes; a buffer in an untouched page of a file mapping (D-11).
3. The VFS entry: the six system calls over one function, with the old
   `file_ops` signature kept behind a temporary adapter.
4. Convert the owners of `file_ops` one at a time (11 files, 30 entry
   points): ramfs first, then pipes, tty, the rest. Each conversion is its
   own commit with its tests passing.
5. Remove the adapter, `file_ops.readv`/`writev`, the fallback loops,
   `VFS_SPFL_NO_USER_COPY`, `io_copybuf`; raise the cap to 64 KB.
6. Tests of the result: a transfer larger than 12 KB in one call; an
   atomic `writev()` on a pipe with several writers; the memory per task.

Every commit builds in all configurations and passes all tests. Before a
step is called done: one i386 release build with UBSAN and one riscv64
build, as `CLAUDE.md` asks.

## Open points

- The three points listed under "To settle while implementing".
- Whether the cap is a build option, and what becomes of `KRN_BIG_IO_BUF`.
- The stack chunk in `tty_write()` is one unit (80 bytes at most).
