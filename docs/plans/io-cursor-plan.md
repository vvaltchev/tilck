# The I/O cursor: one copy between a caller and a filesystem

Status on 2026-12-21: the design is agreed, except for the terminal (step 0
below), where three options are on the table and none is chosen. No code is
written. This file is the working plan; the reasoning and the wider context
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

## The terminal: found while checking the tty, not settled

### How the tty uses buffers today

- Input ring, 1 KB per tty: raw characters, backspace editing.
- Read buffer, 4 KB per descriptor, copied on `dup()` and `fork()`: line
  assembly and leftovers in canonical mode. Under the cursor its
  `memcpy()` to the caller becomes `io_copy_to()`; nothing else changes.
  (It arguably belongs to the tty and not to the descriptor; that is not
  part of this plan. See also `tty-canonical-editing-redesign.md`, not
  yet compared with this plan.)
- Output: no buffer of its own. `tty_write()` hands the bounce buffer's
  pointer to the terminal, which wraps it in an action and runs it or
  queues it (`term_execute_or_enqueue_action_template()` in `term_aux.h`).

### Two defects, from reading the code; neither is reproduced

- D-27, a queued action outlives its bytes. A caller that finds the queue
  not empty returns at once, and its action still points at its buffer.
  For a tty write that is the bounce buffer: the task's next `read()` or
  `write()` overwrites it, its exit frees it. `printk()` and the keyboard
  echo pass pointers to their own stack. Example: C is drawing, A waits
  for the lock, B writes "first" and then "second line"; A later draws B's
  first action from a buffer that now holds "second".
- D-28, two actions run nested on one terminal. A caller with preemption
  disabled (`printk()`) that finds the queue empty runs its action without
  the lock, assuming nobody is in the middle of one. The task holding the
  lock is preemptible, and the queue is empty while it runs the action it
  popped. This matches the heartbeat line that split the shell's prompt in
  CI run 50889098322.

The bounce buffer is what keeps D-27 mostly harmless for tty writes, so it
cannot be removed before the terminal is fixed.

### Three ways to fix them; none is chosen

1. Repair the hand-over. Callers that can sleep take the terminal's lock
   and run their write directly. `printk()` copies into its own ring when
   the terminal is busy, and the lock holder flushes it. Smallest change;
   still a hand-over protocol with a race to argue about, and `printk()`
   keeps drawing with preemption disabled.
2. The terminal is a plain locked object and `printk()` goes through its
   ring (recommended). Every terminal operation takes one mutex.
   `printk()` always appends to its ring; a caller that can sleep then
   flushes it under the mutex, any other wakes a flusher thread; panic
   draws directly. The action queue, its full-queue handling and the
   no-lock branch are deleted. Price: a message printed from a context
   that cannot sleep appears when the flusher runs, and a flood can fill
   the ring (messages dropped with a marker).
3. An output ring per tty. Uniform, but a buffer per tty, blocking logic
   for writers, and the colour of each write in the ring.

To verify before choosing 2: that every caller of a terminal other than
`printk()` can sleep (keyboard handling is believed to run in a worker
thread), and what the panic path and the early-boot path need.

With option 2, the new `tty_write()` locks the terminal, loops copying
from the cursor into a chunk of about 256 bytes on its stack and drawing
it, and unlocks. No buffer per tty, none per task.

## Order of work

0. The terminal, before anything else.
   - Write a reproducer for D-27 (several processes writing known patterns
     to one tty, a check of what comes out) and one for D-28 (the same
     with a `printk()` source). Each must fail on today's kernel.
   - Choose among the three options, with the reproducers' results.
   - Fix; the reproducers become regression tests.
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

- The terminal option (step 0).
- Whether the cap is a build option, and what becomes of `KRN_BIG_IO_BUF`.
- The size of the stack chunk in `tty_write()`.
