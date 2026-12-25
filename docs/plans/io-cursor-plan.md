# The I/O cursor: one copy between a caller and a filesystem

Status on 2026-12-21: the design is agreed. Step 0, the terminal rework, is
implemented and reviewed on `exp-work` (`a4a9f0355`..`ce1e9ef32`); D-27 and
D-28 are fixed, and the three kernel CI workflows passed on that tree
(`1e5ed01ed`: i386 9 of 9 jobs, riscv64 15 of 15, x86_64 1 of 1). Steps 1 to
6 of the cursor are all implemented and reviewed (`c0e3357e7`..`1e961c810`,
see "Steps 1 to 3: done", "Step 4: done" and "Steps 5 and 6: done"). Not
The pipes (D-34) are fixed too (see "After the cursor"). All of it is pushed
(`exp-work` at `2e52fbaee` plus this documentation), and the three kernel CI
workflows pass on it. What is left on this plan is two decisions about
pipes. This file is the working plan; the reasoning and the wider context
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

- Tilck's behaviour needs a good design or architectural reason to differ
  from Linux's. Without one, the difference is a bug (said on 2026-12-21,
  about the pipes).
- Where a difference from Linux stays within what a program may rely on,
  the deterministic choice wins, even over one with a higher throughput in
  the general case: FIFO order for the writers that wait on a pipe, as for
  the tasks that wait on a mutex. Predictable beats fast on average, like
  mergesort against quicksort. On one CPU, without address randomisation
  and without physical I/O, a run from boot to userspace is almost fully
  deterministic (only the timer's ticks vary), and that is worth
  protecting (said on 2026-12-22, about the line of writers).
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
A transfer up to the cap is atomic.

- It is applied where the cursor of a system call is built, over the total
  of all segments. Kernel callers of `vfs_read()` are not capped, as today.
- It is a constant among the user limits (`config_userlim.h`), not a build
  option. One can be added the day someone needs it.

### The bounce buffer

`io_copybuf` is removed completely: its users are the six data system
calls, the two VFS vectored loops and ramfs's two. The allocation in
`process.c` shrinks to `args_copybuf`. `KRN_BIG_IO_BUF` loses its purpose
and is removed, with every place that sets it (build generators, CI
workflows, documentation).

### The terminal's write takes a cursor

Decided by the architect session on 2026-12-21, for the owner to veto.

After step 0 a terminal draws a write unit by unit under its write mutex,
and `term_write_in_units()` receives the whole text as one linear buffer:
for a program's write that buffer is the bounce buffer. Without it,
`tty_write()` has a cursor, and three shapes are possible:

- the tty copies a unit at a time into a chunk on its stack and calls the
  terminal's write for each: simple, but the write mutex is taken per
  call, so two programs' writes interleave every 80 bytes;
- the terminal exposes its mutex to the tty: the lock leaves its owner;
- the terminal's write takes the cursor and does the copying itself.

The third is chosen. The cursor is the kernel's one way to say "the
caller's bytes", for user and for kernel memory alike, so the terminal
uses it as a source like any filesystem does:

- `term_interface.write()` takes a `struct io_cursor *` in place of
  `(buf, len)`. Kernel callers (`tty_printk()`, the echo, the debug
  panel, the logo) build a kernel cursor over their buffer.
- The loop in `term_aux.c` keeps a chunk of one unit on its stack: it
  fills it with `io_copy_from()` with preemption enabled, draws up to and
  including the first newline as a unit, moves what is left to the front
  and tops the chunk up. The write mutex is held for the whole write, as
  today.
- A copy from user memory under the write mutex is allowed: a user copy
  never sleeps. If it stops short, the write returns what was drawn.
- A caller with preemption disabled (the PS/2 echo) always has a kernel
  cursor, and its write stays one unit.
- `write_raw()`, `printk()`'s entry, keeps `(buf, len)`: `printk()` must
  not depend on anything it does not need.

## Steps 1 to 3: done

Six commits by an Opus agent (effort xhigh), each reviewed by the architect
session, which also re-ran the build, the unit tests (339), the selftests
(25), the shell-command tests and the five new tests by name.

- `c0e3357e7` the object: `include/tilck/kernel/io_cursor.h`,
  `kernel/io_cursor.c`, 17 unit tests.
- `68db3ee86` `get_page_state(pdir, va)`: absent, read-only, copy-on-write
  or writable, in one page-table lookup. i386 and riscv64; x86_64 is
  `NOT_IMPLEMENTED()` like the rest of its paging code.
- `19c3cfdcf` the walk: `io_cursor_prepare(c, to_caller)` over the cursor's
  segments, `user_prepare_range(va, len, write)` in `process_mm_base.c` per
  range.
- `bc936badb` `vfs_read_io()`, `vfs_write_io()`, `vfs_pread_io()`,
  `vfs_pwrite_io()`; `file_ops.read_io` / `write_io` are the new
  operations, under temporary names until step 5.
- `3d3b68abc` the six system calls build user cursors. A file with only
  the old operations is served by `vfs_read_old()` / `vfs_write_old()`
  through the bounce buffer.
- `dc258f3ca` the system tests `iobuf1`..`iobuf5`.

Choices made while implementing:

- A copy to or from user memory goes one page of the caller's memory at a
  time, because `copy_to_user()` reports failure and not a count. A fault
  then stops at a page boundary, so the count returned is exact.
- A failed copy is sticky: once `err` is set the cursor moves nothing, so
  a filesystem that ignored a short count cannot put bytes past a gap.
- `io_cursor_limit(c, max)` was added: it lowers what the cursor may still
  move. It applies the bounce buffer's 12 KB today and the cap in step 5.
- The walk runs in the VFS, after the handle checks and before the file is
  called, not in the system calls: `EBADF` stays ahead of `EFAULT`, and
  only the VFS knows how much the call can move.
- A page that is present, read-only and not copy-on-write fails the walk
  as the destination of a read, on i386 and on riscv64, which is what the
  copy does.

What a program can see after step 3:

- A bad address fails before the file is called: nothing is written, the
  position does not move, a pipe keeps its data.
- D-11 is fixed: a buffer in an untouched page of a file mapping works.
- `readv()` / `writev()` check the open mode. ramfs's own did not, so
  `writev()` could write a file opened read-only.
- `write(fd, NULL, 0)` returns 0.
- The walk covers the whole buffer the call can fill. A read of a 10-byte
  file into a 4 KB buffer whose tail is unmapped now fails with `EFAULT`,
  where it returned 10. This is what "prepare upfront" means, and it is
  stricter than Linux; to confirm with the owner.

Found by the agent while reading ramfs's mmap code, not fixed, in the
review as D-29 to D-32: a read fault on a hole maps the global zero page
writable; the fault handler ignores blocks written after the `mmap()`;
`ramfs_mmap()` maps blocks at consecutive pages whatever their offsets;
a write fault on a mapping of a write-only descriptor trips an assertion.

For step 5: fbdev and sb16 are not capped today (they take the user's
pointer). With the 64 KB cap a large `write()` to `/dev/fb0` returns short.

## Step 4: done

Eleven commits by the same agent, each reviewed by the architect session,
which re-ran the build, the unit tests (353), the selftests (25), the
shell-command tests and the ten new system tests by name. No `file_ops` has
an old operation left and no driver sets `VFS_SPFL_NO_USER_COPY`.

- `4c3bdd8d9` ramfs; `1ae105a40` tests `fsio1`..`fsio3`.
- `598d0e4eb` pipes, with `ringbuf_read_span()` / `ringbuf_read_commit()` /
  `ringbuf_write_span()` / `ringbuf_write_commit()`; `22ecd1f40` test `pipe7`.
- `320521229` the tty and `/dev/tty`, and the terminal's write, which takes
  a cursor.
- `826ff9616` devfs directories, `c7fb3d397` FAT, `797d571be` `/dev/null`,
  `/dev/zero`, `/dev/full`, `8979e3898` sysfs, `5e2a70ecf` fbdev,
  `bc6c2a20f` sb16.

How the owners handle a copy that stops short:

- ramfs: the file grows only by what arrived. A block allocated for a
  write that got none of its bytes is taken out of the tree again.
- pipes and the tty's read: only what the cursor accepted leaves the ring
  or the read buffer.
- the terminal: the write returns the bytes drawn.
- sb16: a slot plays whole or not at all.
- sysfs: the buffered mode copies into the buffer the handle owns; the
  one-shot, immutable and stream modes pass `load()`/`store()` data
  through a 256-byte buffer on the stack. A stream read still loses what
  `load()` consumed if the copy to the caller fails: fixing that needs a
  `load()` that writes to a cursor.

Measured (TCG, i386 debug, medians, before and after step 4):

- ramfs read with 4 KB blocks 462 and 800 MB/s; with 64 KB blocks 690 and
  2000 MB/s.
- ramfs write with 4 KB blocks 251 and 348 MB/s; with 64 KB blocks 375
  and 571 MB/s.
- pipe with 64 KB blocks 90 and 111 MB/s.
- boot stamp of the last boot line unchanged at 0.152 s.

What a program can see after step 4:

- ramfs, `/dev/zero`, `/dev/null` and sysfs immutable files are no longer
  cut at 12 KB per call. Until step 5 a transfer on a converted owner is
  bounded only by `INT32_MAX`.
- The tty's write limit is 64 KB - 1.
- An fb read or write at the end returns 0, where it failed with `EFAULT`.
- A tty read whose copy stops short returns what was delivered.

Left for the owner to decide:

- Pipes never had the `PIPE_BUF` rule: a small write into a nearly full
  pipe puts what fits and returns short, instead of waiting for room. A
  `writev()` is now as atomic as a `write()` of the same size, but not
  all-or-nothing. Adding the rule changes blocking behaviour.

Review finding, to be folded into `8979e3898`: sysfs's 256-byte stack
buffer happens to equal the bound of `struct trace_event`. sysfs must
publish its limit and the tracing module assert that an event fits it.

## Steps 5 and 6: done

Eight commits by the same agent, each reviewed by the architect session,
which re-ran the build, the unit tests (363), the selftests (25) and the
shell-command tests at the final tree. Several review findings, and one
CI failure, were folded into the commits they belonged to; the hashes in
this file are the final ones, as pushed.

- `4e5222dae`, `e0c76a469`: a stream property's `on_undelivered()` hook in
  sysfs, and the tracing module's use of it (see below).
- `9aea44d49` the old read and write path removed; `d8f73a3d2` the cursor
  operations take the names `read` and `write`.
- `33d341bb4` `io_copybuf` removed. `bd358ffc3` `KRN_BIG_IO_BUF` removed.
- `98f0121e8` the cap, `IO_MAX_PER_CALL` (64 KB), in `config_userlim.h`,
  applied in `user_buf_cursor()` / `user_segs_cursor()` of
  `fs_syscalls.c`; with it `VFS_SPFL_RAW_MEMORY`.
- `ef0189add` test `fsio5` (the cap), `1e961c810` test `fsio6` (the
  framebuffer moves a whole frame in one call; it skips where there is no
  framebuffer, which is every CI run today).

What differs from the plan as written:

- The saving is 8 KB per user task, not 12. `struct task` held the bounce
  buffer in a union with `misc_buf`, the scratch page of `execve()` and of
  every path lookup. That page stays, as a field of its own. Measured: 8192
  bytes less kernel heap per process with 20 idle processes.
- `KRN_BIG_IO_BUF` had no build generator, CI workflow or document to
  clean up: only the option and its sysfs entry.

Decided by the owner on 2026-12-21:

- `VFS_SPFL_RAW_MEMORY`: a file that is a plain region of memory, copied to
  or from the caller with no lock held, is not bound by `IO_MAX_PER_CALL`.
  `/dev/fb0` sets it (fbdoom writes a whole frame with one `write()` and
  ignores the result). The name states the condition that makes the
  exception safe, not its effect; `O_DIRECT` was considered and rejected,
  because every Tilck file is "direct" today by the comment in `sys_open()`
  and a program could then switch the cap off for a ramfs file.
- A trace event that a read took off the tracing ring but that did not
  reach the reader is lost, and is logged with `printk()` as one line, for
  example `tracing: lost event (copy to reader failed): time 4.987654, tid
  7, syscall 3 (sys_read) exit, ret -14`.
- The stricter walk is accepted: it covers the whole buffer a call can
  fill, at most 64 KB (17 pages), so a `read()` with a count larger than
  the caller's real buffer can fail with `EFAULT` where Linux returns the
  data. The design reason is "fail upfront".
- The three kinds of sysfs value with no natural bound are not cut at
  `SYSFS_LOAD_STORE_MAX` (256): kernel-option strings became an immutable
  string read by offset, ACPI `value` and `methods` became buffered (16 KB
  per open).

Final measurements against the tree before the cursor (TCG, i386 debug,
medians): ramfs read with 4 KB blocks 500 and 800 MB/s, with 64 KB blocks
727 and 2000; ramfs write with 4 KB blocks 296 and 348, with 64 KB blocks
375 and 533; pipe with 64 KB blocks 91 and 111; boot time unchanged.

Not verified locally: the three clang build configurations (this
checkout's toolchain reports host packages that need a rebuild); x86_64 at
run time; fbdoom itself.

## After the cursor

- Pipes (D-34): done by a new agent (Opus 5.5, effort xhigh), reviewed
  by the architect session, which re-ran the build, the unit tests (368),
  the selftests (25), the shell-command tests and the 14 pipe tests.
  - `e27ef7e79` the ring buffer's room can be filled across its end before
    a commit (`ringbuf_write_span_at()`).
  - `4be48a1ef` the write path: the whole Linux table. A write of at most
    `PIPE_ATOMIC_MAX` (4096) bytes is all or nothing, even when the copy
    from the caller stops short (`pipe_copy_whole_from()` commits once); a
    blocking write waits until every byte is written; only a non-blocking
    write larger than that returns a short count.
  - `0801009ce`, `c5c07fdbb`, `b07ea094b` tests `pipe8`..`pipe14`. Six of
    the seven fail on the kernel before the fix; `pipe11` covers the cell
    that was already right. `pipe12` is a real reproducer of split records.
  - Added by the implementation: blocking writers that have to wait form a
    line, in the order in which they began to wait, and only the first may
    write; a blocking newcomer joins the end even if its bytes would fit.
    Without it a stream of small writes can keep a 4096-byte write, which
    needs the pipe empty, waiting forever. Linux has no such line: this is
    a difference with a design reason, confirmed by the owner (below).
    Non-blocking writers never wait and never join it.
  - Measured (i386 debug): 64 KB blocks faster (one system call where
    there were sixteen), 4 KB blocks the same, 100-byte blocks the same
    under KVM and 8 to 20% slower under TCG, from a different scheduling
    pattern (more context switches), not from more work per byte.
  - Readiness for `poll()` and `select()`, decided by the owner on
    2026-12-22 ("do what Linux does, from the behaviour point of view") and
    done by the same agent: `b14d09b75` a pipe is writable when a write of
    `PIPE_BUF` bytes would not block (room of at least 4096 bytes, or no
    reader left); with today's 4 KB pipe that is "when empty". `270e0ff1c`
    `poll()` reports every condition of a descriptor, so a write end with
    no reader reports `POLLERR` too. Tests `pipe15`..`pipe18` (`12ab5d423`,
    `79f141386`), all failing before the change and passing on Linux with a
    one-page pipe. Measured: a `poll()`-driven writer of 100-byte records
    took 41 s for 20 MB on the old kernel, spinning on `EAGAIN`, and 0.79 s
    now; one record per `poll()` now gets about a third of a blocking
    writer's throughput. The pipe's size did not change.
  - Found on the way, older than all this work: a signal on a condition
    variable woke a task in `poll()` or `select()` whatever it was sleeping
    on, so a task asleep in `kmutex_lock()` (its readiness check takes the
    pipe's mutex) resumed without the lock. Fixed in `1fed0aba6`, with the
    selftest `mobj_waiter_mutex` (`e73c5c733`), which panics every time
    without the fix.
  - The line of waiting writers stays: decided by the owner on 2026-12-22,
    who had wanted FIFO order there (see the rules of the design). Linux
    has none: its pipe is a ring of page-sized slots, an atomic write needs
    exactly one slot, so no writer needs more room than another; waiters
    are woken one at a time, and a newcomer may write if a slot is free.
    No program can rely on an order among blocked writers, so the results
    of `write()`, `poll()` and `select()` are the same. Known limits of the
    line: small writers wait behind a large one at its head even when
    their bytes would fit, and a non-blocking writer, which cannot wait,
    writes past the line whenever its bytes fit. The owner keeps that for
    now (2026-12-22): to revisit when Tilck is tuned for real time.
- CI: done. The first run, at `2e52fbaee`, failed in the three `minimal`
  jobs only: the new test `fsio4` read `/syst/tracing/metadata`, which a
  build without the tracing module does not have. The test now skips that
  part there; the fix was folded into the sysfs commit and the branch
  force-pushed, which the owner allows on this branch until it is merged.
  The second run, at `2e52fbaee`, passed: i386 9 of 9 jobs, riscv64 15 of
  15, x86_64 1 of 1.
- A third CI run, at the head with the ramfs `mmap` fixes, panicked once in
  i386 `gcc_fast_rel`: `VERIFY(!printk_begin_drawing())` in
  `term_unit_begin()`. `printk()` set its drawing bit about twenty lines
  before it disabled preemption, so a task could be switched away holding
  the bit. The ordering was old; the draw units made it fatal, and it also
  meant a `printk()` could be deferred behind another task's. Fixed in
  `23c26e965`, where the bit gets its contract: the bit is set only with
  preemption disabled, asserted in four places, with a unit test that
  fails before the fix. A stress run reproduced the CI panic in 71 runs
  out of 71 before the fix and in none of 15 after it. The history from
  that commit on was rewritten and force-pushed (`79f141386`).
- A fourth CI run, at that head: riscv64 15 of 15 and x86_64 1 of 1; the
  i386 job that had panicked passed, and no kernel test failed anywhere,
  but 5 of the 9 i386 jobs failed on the unit test added with the fix,
  which aborted in about half of its runs. That test is the first to run
  the real `printk()`, which panics when `get_rem_stack()` reports the
  kernel stack nearly full; in the unit tests that function masked the
  host's stack pointer, a value the host's address-space randomisation
  changes on every run (13 aborts in 100 runs locally; none with the
  randomisation off). Not a kernel defect. Fixed in the same commit
  (`23c26e965`): one test version of `get_rem_stack()` for every host, in
  the cross-arch block of `hal.h`. The abort had printed nothing, because
  the fakes wrote their message to a buffered stdout: `2fff637f8` makes
  them flush it first.
- CI ran at half its intended timer rate since July: the workflows passed
  `-DTIMER_HZ=500` and the option is `KRN_TIMER_HZ`. Fixed, with what hid
  it and two more of the kind: six stale copies of kernel config templates
  directly under `config/` (one of them still mentioned `TIMER_HZ`, so
  CMake did not report the flag as unused), a flag for an option that is
  gone in the `minimal` generator, and `./scripts/cmake_run -DRELEASE=1`,
  which the documentation promised and the script never implemented. A
  misnamed flag now gets CMake's warning.
- A fifth CI run, at `ba54e772d`, the first at the real 500 Hz: all green
  (i386 9 of 9 jobs, riscv64 15 of 15, x86_64 1 of 1), no unused-variable
  warning in any job. The two coverage jobs still run at 250 Hz: their
  flags never carried the timer rate. The longest test step takes 70 s of
  the 144 s a batch is allowed.
- How the work is run, agreed with the owner on 2026-12-22:
  - A fix always goes into the commit that introduced the problem, pushed
    or not: on a topic branch there is no history to break. The cost is
    the hashes these documents cite, and
    `scripts/dev/claude/doc_hashes remap <files>` corrects them by
    matching commit subjects (`check` shows what it would do).
  - Two more worktrees, `../tilck2` (branch `exp-wt2`) and `../tilck3`
    (`exp-wt3`), each with a symlink to this checkout's toolchain, so
    independent agents work in parallel. A build there needs nothing else.
  - Before a push: CI's own configurations locally, at least
    `gcc_fast_rel` and `minimal` with CI's flags, and the unit tests run
    several times as separate processes. Each of the three red CI runs
    would have been caught that way.
  - Preemption windows are the bugs tests find last, so they are prevented
    in the design and the review. Every new flag, bit or lock is specified
    with its invariant about preemption and an assertion wherever it is
    set or cleared; the review checks a table of every place that touches
    it against the code; and a stress test runs on a build where kernel
    code is preempted (`KRN_RESCHED_ENABLE_PREEMPT`, a minimal time slice)
    before the push. The default build never preempts kernel code.
- ramfs `mmap` (D-29 to D-32): done on 2026-12-22 by a new agent (Opus
  5.5, effort xhigh), reviewed by the architect session, which re-ran the
  build, the unit tests (368), the selftests (25), the shell-command tests
  and the 24 mapping tests by name. All four were reproduced first: with a
  writable hole, three sources of zeros (a hole read, `/dev/zero`, fresh
  anonymous memory) returned the bytes the test had written, and the
  devshell once died because its allocator got the damaged memory.
  - `40d0414ff` every change of a file's block tree is made with preemption
    disabled, so the fault handler never meets it halfway (this narrows
    D-8; the handler still cannot take the inode lock).
  - `217f757a3` (D-30) the handler maps the block the file has.
  - `7657b2093` (D-31, D-32) a page is as writable as its mapping, not as
    its descriptor.
  - `af97bbf4b` (D-29) a hole shows the zero page read-only; a write
    through a writable mapping faults again and gives it a block, which
    every other mapping of the file then shows. The upfront walk lets the
    file upgrade such a page.
  - `a75829399` (D-31) `mmap()` maps each page at its offset, holes
    included.
  - `4d71bdb48` an assertion in the mapping primitive (i386, riscv64): a
    user page of the zero page is never writable.
  - Tests `fmmap8`..`fmmap14` and `iobuf6`.
  - Measured (KVM, i386 debug): a fault costs the same as before; `mmap()`
    of a dense file costs about 80 cycles more per page; boot unchanged.
- Ten local defects, done on 2026-12-22 by two agents (Opus 5.5, effort
  xhigh) working in parallel in `../tilck2` and `../tilck3`, each defect
  reproduced first by a test that fails without its fix, reviewed commit by
  commit by the architect session and picked onto `exp-work`:
  - D-38, D-39, D-40, D-42 (`2f408f624`, `dcde233dc`, `6462fc417`,
    `6aecbf749`). D-38 was the allocator's multi-step free, not the design
    of the mmap heap: a local fix, and Q11 is not needed for it.
  - D-24, D-36, D-37, D-35, D-26 (`8979857aa`, `81053fdc0`, `571858eb1`,
    `45fe203d2`, `fd8d218c5`).
  - D-25 (`1995407a5`..`30ad3cd34`). The agent stopped on it: the one-line
    fix made two slashes behave as one, and one slash was already wrong in
    several operations. The owner decided: Linux's behaviour in all cases.
    One rule in the resolver, one line per operation for its error code;
    the test `slash1` carries the matrix measured on Linux.
  - CI at `fd8d218c5` (the first nine): green, 25 of 25 jobs.
  - Twelve defects found by the agents on the way are recorded as D-43 to
    D-54. D-50 is a race in `wth_run()`, older than this branch, that can
    stop a debug kernel; the owner asked for its fix: `48a5a1a73`, the
    state tested inside the interrupts-disabled section. Reproduced on
    purpose (riscv64, a flood on the serial console): 2 panics in 40 runs
    before, none in 400 after; no test, as a selftest cannot raise the
    device interrupt the race needs. Three more found while reading for
    it: D-55 to D-57.
  - CI at `21c9fa24d` (with D-25): 24 of 25 jobs; `interactive` failed in
    its second step, for two reasons that are on master and unrelated to
    the kernel commits: dp leaves the terminal raw after running the
    tracer (it saves the terminal's settings twice), and the `dp` and
    `tracing` tests type the next command while dp is exiting, whose
    `tcsetattr(TCSAFLUSH)` discards it (the same rate, 6 of 30 runs under
    KVM, before and after the path commits). The retry used to hide the
    first.
  - The `interactive` job fixed, at the owner's request (2026-12-22), in
    three commits: `27c7d3ca9` the runner prints the last four screens on
    a failure; `57e34dd51` `tui_term_setup()` saves the terminal's settings
    only when none are saved (the helper owns them, so every caller is
    covered); `6958c9dfd` the tests wait for the shell prompt, or for the
    next program's screen, after a key that makes a program start or exit
    (`wait_for_shell_prompt()`, `wait_for_text()` in the runner; eight
    places in dp, tracing, fbtest and the vim tests). Under CI's conditions
    and CI's test order: 0 of 30 runs passed on the first attempt before,
    60 of 60 after, none needing the retry; under KVM, 40 of 40 in each of
    three orders. Left alone: the runner takes the test order from the
    directory listing, so it differs between machines (a sorted order is
    the agent's recommendation); `Cannot start vim` is not retried in CI;
    the retry allows two retries where its message says one.
  - CI at `e0b48007d` (with the three commits above): green, 25 of 25
    jobs; `interactive` passed all six tests on the first attempt.
  - The fourteen local defects (D-43 to D-57 without D-50), at the owner's
    request (2026-12-22), by four Opus 5.6 agents in parallel, one per
    worktree (`tilck2` to `tilck5`; the owner allowed five worktrees in
    all). The split, by the code the fixes touch: VFS paths (D-45, D-46,
    D-48, D-49); the syscall layer and the runner (D-43, D-44, D-47,
    D-54); fork and paging (D-51 to D-53); the races (D-55 to D-57).
    Seventeen commits, reviewed and picked by the architect:
    - `2875c8297` D-58 (new: the resolver unlocked a filesystem reached
      through a symlink once too often; needed by D-46), `ccb079345` D-46,
      `875d508c2` D-49, `2790d8b39` D-45, `6d961804c` D-48's first half.
      D-48's second half stays open: the fix the agent proposed is a
      special case in the generic rename/link driver, and its cause is the
      second lookup that Q14 will rework.
    - `b3a7973ea` D-43, `34a6799c8` D-44, `b1be7f017` D-47, `db102914c`
      D-54.
    - `4609e5736` D-51 (wider than recorded: the default copy-on-write
      clone on i386 freed the parent's page tables too), `ede2d576b` and
      `03f74478e` D-52 (two causes, two owners), `02843fcfd` D-53,
      `1bba959f1` D-59 (new: riscv64's memory limit computed in 32 bits;
      a machine with 4200 MB panicked at its first fork).
    - `1705527bb` D-55, `d586721cd` D-56, `894c5ac6c` D-57. The stop
      protocol is now three functions in the scheduler (`task_stop()`,
      `task_continue()`, `task_end_sleep()`); `task_change_state_unsafe()`
      asserts "stop_pending implies SLEEPING" at every change of state.
      D-57 was real only when the running worker is already asleep inside
      the scheduler; the fix is in `wth_wakeup()`, nothing in
      `do_schedule()`.
    - Behaviour changed beyond the rows, each measured on Linux first:
      `O_NOFOLLOW` is honoured; `O_CREAT|O_DIRECTORY` is `EINVAL` on every
      path; `link()` of a directory onto an existing name is `EEXIST`.
    - Found on the way and not fixed: D-60 to D-83, in the review. One
      needs the owner: Q15, when a wake-up preempts a running worker
      (D-78).
    - The architect's checks on the seventeen together, before the push:
      the default build (unit tests ten times as separate processes, 379
      tests; `run_all_tests -c`); `gcc_fast_rel` and `minimal` with CI's
      flags (unit tests, `run_all_tests -c`); `gcc_nocow` with CI's flags
      on i386 and on riscv64, and riscv64 `gcc` with CI's flags
      (`run_all_tests -c`); x86_64 builds. All passed.
  - CI at `03415a0a5` (that push): riscv64 15 of 15, x86_64 1 of 1, i386
    7 of 9. `interactive` and `coverage` failed on `vim1` and `vim2`, on
    every attempt: with D-47, `access(W_OK)` gives `EROFS` on the
    read-only FAT partition, and vim marks its files `[readonly]`, as the
    same vim binary does on Linux for a tmpfs mounted read-only. Nobody
    had run the interactive tests before the push. Five expected screens
    corrected, folded into the D-47 commit (`b1be7f017` after the rewrite
    of the branch). They were made from the old screens with that one line
    replaced: `GEN_TEST_DATA=1` alone saved two half-drawn screens of
    `vim2`, as vim draws the status line a quarter of a second before the
    file. The owner's rule since then (2026-12-23): the interactive tests
    always run before a push.
  - The shell-command suite in CI took 57 s where it took 37 s. Measured
    on both heads with a CI-flags build, locally: 29.9 s before, 32.9 s
    after; the 3 s are the new tests (`sig14` and `sig15` take 1 s each)
    and no older test is slower. Why CI shows more is not known.
  - Three of the new defects, picked by the owner (2026-12-23), by the
    agents that had found them: `966f9c867` D-76 (a task that stops itself
    left the preemption count wrong: a panic on a debug kernel, a count of
    -1 for good on a release one), `283c7f1e8` D-69 (four pointers of the
    parent followed by the error path of `allocate_new_process()`),
    `63a885f89` D-63 (two exits of the loader kept the lock on the file).
    D-70 and D-71 were reproduced on the way and are not fixed.
  - D-77 (the ACPI workers never run): its first fix was not picked. With
    the workers running, ACPICA's event job enqueues on its own worker,
    which the check in `wth_enqueue_on()` refused: the first ACPI event
    with a method stopped a default debug kernel. It waited for the owner's
    answer to Q16; see below.
  - The architect's checks before the push of these: the seven
    configurations as before, and the build of CI's `interactive` job with
    its two steps (`run_all_tests -c` with Interactive 6 of 6;
    `run_interactive_test -a` three times, no test needing a retry). All
    passed.
  - CI at `04692c9d4` (with those three and the vim screens): green, 25
    of 25 jobs (runs 51401906392, 51401915900, 51401925129); `interactive`
    and `coverage` passed with no retry. The shell-command suite took 46.7
    and 45.4 s in those two jobs, against 37.0 and 39.9 s before the
    rounds: the runners' speed varies by more than the new tests add.
  - `master` was fast-forwarded to `exp-work` and pushed on 2026-12-23, at
    `0661de8c0`, by the owner's decision: 158 commits. Before it, the
    architect scanned the branch for a commit that rewrites lines of an
    earlier commit of the branch, to find a fix that should have been
    folded: 66 pairs, all steps of a series or fixes of defects older than
    the branch. One pair was put to the owner as his call and left as it
    is: `4be48a1ef` (atomic pipe writes) and `b14d09b75` (the readiness
    rule that goes with them), about twenty commits apart. The owner on
    testing every commit: CI on the tips of pushes is "good enough", with
    fixes in place for a stable history. `exp-work` is his name for the
    unstable branch, and the work goes on there.
  - D-77, after the merge: the owner answered Q16 with option A and asked
    for one commit, so that no commit introduces the panic. `de653259d`:
    `kmain()` creates the init worker before anything that can create a
    worker; `wth_create_thread()` asserts that order; `wth_enqueue_on()`
    makes its self-enqueue check only when the enqueue fails. Selftests
    `wth_all` and `wth_self` (the second panics a debug kernel with the old
    check). By the owner's decision the round of tests was a quick one, for
    the change itself: the agent ran the three `wth` selftests on a default
    build, on `gcc_fast_rel` and on riscv64 with CI's flags, and
    `run_all_tests -c` on the default build; the architect ran the two
    steps of CI's `interactive` job once (Interactive 6 of 6, no retry).
    No ACPI event was raised: that end-to-end test is the first entry of
    the new `docs/plans/TODO.md`, with the recipe that the agent used by
    hand on the first form of the fix.
  - CI at `ba422298f` (D-77 and the documents): i386 9 of 9 (run
    51432984721; `interactive` and `coverage` with no retry), x86_64 1 of 1
    (51432993291), riscv64 14 of 15 (51432989293). The job that failed is
    `gcc_12_4 (gcc_nocow)`: all the tests passed (155 of 155 shell
    commands), then the kernel panicked when the shell exited, `kfree: Heap
    not found for block: 0x0000002002423000`, from `pdir_destroy()` in
    `terminate_process()`. Recorded as D-91. What the agent that read the
    log verified, and the architect checked in the code: the block is a
    page of the RAM disk, which never goes back to the allocator as its
    count starts at 1 (`fat_ramdisk_prepare_for_mmap()`); the count is
    changed with a plain `++` or `--`, several instructions on riscv64; and
    `execve()` reaches `map_page_int()` through `fat_mmap()` with
    preemption enabled. What is inferred: a task preempted between the load
    and the store of the count overwrote the change of another task, and
    one reference was lost. Not reproduced. That code is the same on the
    master of before this work, so D-77's commit is at most a change of
    timing: the same job passed at the four heads before it, as did the
    gcc 13.3 one here. The job was not re-run, as a green run would show
    nothing.
  - CI on `master` at `0661de8c0`, started by the push of the merge: green,
    25 of 25 jobs (runs 51431500684, 51431500577, 51431500501).
  - D-91 fixed the same day, by the agent of the fork and paging defects:
    `98b3e333b`. The cause was proven, not only inferred: 8 shell loops of
    `/bin/true` panic an unmodified riscv64 `gcc_nocow` kernel with CI's
    flags in 14 s (3 runs of 3; 5 of 5 on `ca2e1dee2`, so it is older than
    this work); temporary code that recorded each update lost between the
    load and the store of a count, with an audit of the counts of the RAM
    disk's pages against their real mappings, explained every wrong count;
    all were increments under `execve()`. i386 has the window in the builds
    where the increment is several instructions (the default one, and with
    UBSAN), not in `gcc_fast_rel`. The suite itself almost never hits it:
    no panic in 24 runs without the fix. The fix: the counts are
    `atomic_u32_t`, changed only by their helpers (the architect's choice
    among three forms; the agent stopped to ask, as told). Its cost is the
    `lock` prefix on x86: +6.0% on fork + exit + wait and +2.8% on fork +
    exec + exit on i386 `gcc_fast_rel` under KVM; nothing at boot. The two
    other forms (an unlocked instruction by hand in the paging header; an
    assembler flag that drops every `lock` prefix of the kernel) are Q18,
    put to the owner. Selftest `page_ref_count`: fails without the fix on
    CI's configurations (5 or 6 runs of 6), not on a default i386 build.
    Checks: by the agent, the stress with the audit 32 times with no wrong
    count, `run_all_tests -c` 10 of 10 on riscv64 `gcc_nocow` and once on
    four other configurations, the interactive job's two steps; by the
    architect, the interactive job's two steps once more on the picked
    commit (Interactive 6 of 6, no retry) and the new selftest there.
  - Read by that agent on the way, recorded as D-92 to D-95, not fixed:
    `fbdev_mmap()` changes its list of mappings with preemption enabled
    (since 2019; the fix of D-52 added a reader of that list); two slips in
    `fat_mmap()` (a failure halfway leaves the last chunk mapped; a region
    that starts inside a cluster larger than a page); riscv64's
    `iounmap()`, which nothing calls.
  - CI at `323fb6581` (D-91's fix and the documents): green, 25 of 25 jobs
    (runs 51453534863, 51453538555, 51453542676), the two riscv64
    `gcc_nocow` jobs included; `interactive` and `coverage` with no retry.
    One green run says little about a panic that the suite hit once in
    dozens of runs: the evidence for the fix is the stress, above.
- Q18 decided by the owner on 2026-12-23: the `lock` prefix stays and the
  +6.0% on fork is accepted for now. Tried on the way: GCC emits the prefix
  for an atomic addition with the relaxed order too, which is the order of
  all of Tilck's wrappers; only loads and stores are plain there. His
  statement behind the decision, now in the review's constraints (draft
  27): more than one CPU will mean an RT multi-kernel, one instance of the
  OS per CPU with the memory hard-partitioned, a thin layer for the
  hardware that cannot be partitioned and a way for the instances to
  communicate; SMP is off the table. So most atomics will stay one-CPU ones
  for good and a few will need the prefix: two kinds, chosen per data
  structure, which rules out the assembler flag that drops every prefix.
  Not designed; an entry of `TODO.md`.
- The same day, at the owner's request, `realtime-roadmap.md` was corrected
  (three places said "SMP today" or "when SMP arrives") and F-C1 and F-C6
  were re-read under the multi-kernel statement (review draft 28). F-C1 is
  unchanged: its reason is a lock holder that sleeps, not a second CPU.
  F-C6 is narrowed: the unbounded section of `ramfs_inode_truncate()`
  stands; "each short use will need a real lock under SMP" is withdrawn,
  and so is the constraint "no new `disable_preemption()` used as a lock",
  which came from SMP being announced. What is left of it is the latency
  constraint (short and bounded) and that nothing inside sleeps. The
  owner on locking, the same day: he still likes a fine-grained lock per
  inode; the per-mount lock was a workaround for filesystems without
  finer locking (one that locks internally was meant to do nothing in the
  four per-mount functions); fine-grained locking "might have too much
  overhead for certain use-cases, and that's to evaluate further"; he
  does not like his own model and expects a smarter proposal. P4 carries
  a "to be revised" note with that, with the fact that its cost for ramfs
  was estimated and not measured (a shared lock and unlock of today's
  rwlock is four sections with preemption off), and with the model to
  examine: sections with preemption off for what is in memory and never
  sleeps, a sleeping lock per inode only where the holder may sleep. Not
  designed: it is the discussion of P4.
- The owner's idea for P4, the same day (review draft 29): the VFS calls
  locking functions at several levels of granularity and each filesystem
  implements the level it chose, the others being no-ops; no granularity
  is forced; a filesystem shared between CPUs is to be possible, as a
  true NFS may be. The architect's assessment, in P4's note: it works as
  one model on three conditions (the VFS written for the finest level;
  one fixed nesting order with every level always called; each point
  saying whether the VFS may sleep inside), and ramfs should be able to
  run at each level so that the finest is tested and its cost measured.
  Left open: whether a filesystem shared between CPUs is shared memory
  under true locks, or one owner instance with the others as clients.
- Two files created on 2026-12-23 at the owner's request, and a section
  of `CLAUDE.md` that points to them: `ROADMAP.md`, one page with the
  whole direction of the project as references to the plan files, and
  `multi-kernel.md`, a draft of his idea for more than one CPU with what
  was said that day (the thin layer and its own memory for hardware
  purposes, message passing and shared memory between instances, the
  instances watching and rebooting each other, a soft reboot of one
  instance). His rule: a design decision has to make sense now and years
  from now. On the filesystem shared between CPUs he will think about
  the shape of NFS (one owner instance, the others its clients).
- Q17 decided (review draft 30): P12 is accepted and the owner left its
  timing to the architect. The first step (the per-frame array in generic
  code, 8 bytes: the count and the kind; the boot time measured before
  and after) comes right after the open defects in the fork and mapping
  paths (D-70, D-71, D-93, D-94) and before other new work on memory; it
  is independent of the VFS work. The other fields, and the size beyond 8
  bytes, come with their first users (the file fields with P5).
- The owner's answers of 2026-12-23 to Q13 and Q15, and the round they
  started. Q13: Tilck has one user, and he wants the permission checks
  applied to root on purpose ("cannot accidentally write a read-only
  file"); so D-66 is intended behaviour, and D-19 is fixed with the
  behaviour kept. Q15: the predicate if simple, else `TODO.md`. A round
  of four Opus agents was started on the 26 local defects plus D-19 and
  D-78, in `tilck2` to `tilck5` at `f097e46a5`: fork, exec and FAT mmap
  (D-70, D-71, D-93, D-94 first, as they gate P12's first step, then
  D-85, D-88, D-89); system calls and the VFS (D-60, D-61, D-64, D-65,
  D-67, D-62, then D-19 as a report of options before any fix, and a
  table of what `access()` answers against what `open()` enforces);
  signals, wait and workers (D-84, D-80, D-81, D-78, D-82); the
  framebuffer and the small ones (D-92, D-72, D-73, D-74, D-68, D-79,
  D-75, D-95, D-90). The defect counts in the review change when the
  round is picked.
- The round's result (review draft 32), 2026-12-23: 54 commits,
  `3b0e370e3`..`189ab81dd`, 51 defects fixed; 138 found in all, 108
  fixed, 2 not defects, 28 open. How it went:
  - Each agent reported after its first group; the architect reviewed
    every kernel change, decided what its report left open, and sent it
    back with the defects it had met on the way, two or three times each.
    Decisions taken that way: D-19 by a check of the search permission
    where the path walk looks a name up, through an optional operation of
    the filesystem (the agent first measured 55 calls on 8 directory
    modes on Tilck and on Linux as the unprivileged owner; the walk
    checked nothing, ramfs only the last directory and only in some
    calls); D-98, `access()` answers what `open()` enforces, which
    partly reverts D-47's "what root gets"; D-75 by refusing an initrd
    above 4 GB, as the 32-bit fields are those of the multiboot format;
    D-116, a file mapped by a vforked process ends with it, where Linux
    keeps it in the parent (that needs mappings that own their file:
    P10); D-105, the end of `/dev/fb0` is at zero, as on Linux.
  - D-78 was "simple" in the sense the owner asked: one function,
    `task_runs_before_curr()`, no new state, the scheduler untouched;
    5 instructions per wake-up with an ordinary current task. One case
    is left, D-130.
  - D-81 has two halves. The parent parked by `vfork()` is fixed. The
    other, a task stopped in the middle of its work in the kernel, is
    confirmed and serious (a `kill -STOP` of a process that prints blocks
    the terminal for everybody, 40 rounds of 40) and is Q19: the draft
    that stops a task only on its way back to user space frees the locks
    but lets a stopped reader take input meant for another one (12 to 14
    of 20 on a terminal, measured). Not committed.
  - Not defects: D-66 (the owner's decision), D-107 (nothing can set the
    wall clock).
  - Found on the way and not about the kernel: the u-boot package for
    riscv64 reads as stale since its recipe changed on 2026-11-17
    (`--check-for-updates` with `ARCH=riscv64`), and the configure step's
    check answers for the architecture in the environment, not for the
    build's: a riscv64 build configured with `-DARCH=riscv64` passes,
    the same with `ARCH=riscv64` exported is refused. Told to the owner;
    not touched.
  - The owner, on an agent's probe that typed into the shell of one VM
    per case: the kernel still takes a command on its command line
    (`-cmd`), which the test runner used until `40d96ec05`. Tried, written
    into `CLAUDE.md`, and wrapped as `scripts/dev/claude/vmrun`.
  - Checks by the architect on the integrated tree, before the push: each
    of the 56 commits builds on its own (default configuration, kernel,
    image and unit tests); default build: 388 unit tests, the suite;
    i386 `gcc_fast_rel`, `minimal` and `gcc_nocow`, riscv64 `gcc` and
    `gcc_nocow`, all with CI's flags: the suite (run before the last five
    tty commits were picked); x86_64 builds; the interactive job's build:
    its unit tests, `run_all_tests -c` with Interactive 6 of 6, and
    `run_interactive_test -a`, no retry. The framebuffer tests skip
    without a video card, in CI too: the agents ran them by hand on
    machines with one.
  - CI on the round's first push (runs 51531980020, 51531983714,
    51531987302): i386 9 of 9 jobs and riscv64 15 of 15, the `interactive`
    and `coverage` jobs with no retry; the x86_64 build failed. The
    kernel's own symbol table has a buffer of fixed size, and the
    functions added by the round made the x86_64 kernel 16 bytes too big
    for it: an entry takes 24 bytes on 64 bits and 16 on 32, so the 128 KB
    of the 64-bit kernels held fewer symbols (5461) than the 96 KB of the
    32-bit ones (6144). The 64-bit size is now 144 KB, the same count, by
    a commit placed before the round's ones, so that each of them builds
    on x86_64 too; the branch was pushed again in place. The architect's
    checks had built x86_64 before the last five commits were picked and
    not after: the gap that let it through. Known and not changed: an
    x86_64 coverage build, which CI does not make, does not fit in its
    256 KB either.
  - CI on the branch as pushed again (`cb8232f90`): x86_64 green (run
    51534890635, its one job; the step that failed completes) and riscv64
    green (run 51534894567, 15 of 15 jobs). The i386 workflow was not run
    again: it passed on the same code (run 51531980020, 9 of 9), and the
    commit added since changes a value that only 64-bit builds use.
- Q19 corrected on 2026-12-24 (review draft 33). The owner asked why the
  stop could not be fixed without restarting system calls, as the classic
  UNIX systems have stop signals and no restart. He is right, and the
  architect's three options had missed that design: a task stops only on
  its way back to user space or in place while it sleeps in an
  interruptible wait, never while it runs in the kernel nor at the end
  of a wait for a lock; no call is interrupted. It is Tilck's model with
  three corrections, and it is the recommendation now. The architect had
  also said that a stop returning `EINTR` would break `cat`: unchecked,
  and wrong for busybox, whose reads retry on `EINTR`; the real objection
  is that POSIX has `EINTR` only for a signal that is caught, so every
  program would have to expect it where none does.
- D-81 fixed on 2026-12-24 by the architect, as the owner asked ("you
  yourself implement classic UNIX stop design as it's tricky"); review
  draft 34, commit `1ca835f2b`. What the reading found, beyond Q19's text:
  - The kernel's read/write locks wait on condition variables, so "a wait
    that a signal can end" cannot be told from the kind of the wait
    object: a task that waits its turn for an rwlock would have been
    stopped in place, with the readers blocked behind it. So the stop
    points are in the three waits that take something from others (the
    read and the write of a pipe, the read of a terminal), each of which
    knows what it holds, and not in the wait primitive.
  - The stop in those waits is made by the task itself, when it is woken
    up: it passes the wake-up on, releases what it holds and stops. So
    nothing changes in the wake-up paths, and a sleeper with a stop
    pending is neither woken by the stop nor skipped by a wake-up.
  - The earlier draft (the stop on the way back to user space) is the
    first half of the change, with its test. Added to it: the two flag
    and state changes of stop_curr_task() are made with interrupts
    disabled; a child does not inherit a pending stop (it would have
    stopped the wrong task at its first run); the panic path's freeze of
    a sleeping task no longer relies on the wake-up.
  - Checked on the commit: every CI configuration (default, i386
    `gcc_fast_rel`, `minimal`, `gcc_nocow`, riscv64 `gcc` and
    `gcc_nocow`, with their suites; x86_64 built), the interactive job
    three times with no retry; each new test and the old ones on signals
    and wait 20 times; the terminal by hand with a probe that types on
    the serial console, on three kernels (before, the first half alone,
    the whole change).
- D-136 and D-137 fixed the same day by two Opus agents (`37956e07e`,
  `ba9241999`). D-137 stopped for a decision: a null check avoided the
  panic and left the keyboard unusable, so the process now remembers the
  terminal it put in raw mode. Recorded on the way: D-139 to D-143.
  `vmrun` got a fix too: without `-b` it used the `build` of the current
  directory, which sent an agent's worktree run to the main checkout's
  kernel.
- CI at `c0f3e4b94` (D-81, D-136, D-137, review draft 34): green, 25 of
  25 jobs (runs 51666759519 for i386, 9 of 9; 51666762653 for riscv64,
  15 of 15; 51666765968 for x86_64, 1 of 1), with no retry in the
  `interactive` and `coverage` jobs. The new tests are not named in the
  logs, as the suite is run as one command there. On that result
  `master` was fast-forwarded to `c0f3e4b94` and pushed, on 2026-12-24,
  as the owner had asked ("if the CI workflows are ALL green, merge to
  master with fast-forward and push. If anything is wrong, don't do
  that"): 78 commits since the merge of the day before.
- The first step of P12 was given to an Opus agent the same day, in
  `tilck4`: the per-frame array in generic code as a structure with the
  count, then the kind of owner (8 bytes per frame), with the boot time,
  `fork()` and `execve()` measured before and after, and the room left in
  the kernel's symbol table.
- P12's first step is done (2026-12-24), in two commits by that agent,
  reviewed by the architect: `c8a2df2df` moves the array to generic code
  (`kernel/mm/pageframe.c`, `struct pageframe`, one `init_pageframes()`
  call per architecture), with no change of behaviour; `696387bb5` adds the
  kind of owner (heap, RAM disk, zero page, page table, user page), 8
  bytes per frame, set with `pf_set_kind()` and given back with
  `pf_free()`, and a check in debug builds, in those two and in
  `kfree()`. With D-91's bug put back, the stress stops at the cause:
  "Wrong owner of the pageframe ...: RAM disk, expected: user page", in
  `pdir_destroy()`. Measured: fork + exec + exit +0.19% instructions on
  i386 release (cycles within the noise), 3.1% on the debug build;
  `init_paging()` under TCG +0.1 ms with 128 MB and +0.27 ms (i386) to
  +0.45 ms (riscv64) with 1 GB, accepted by the architect (the other two
  ways, clearing by parts and packing the kind in the count, cost more
  than they save); symbol table: 519 entries free on i386 default, 466
  on `gcc_nocow` with CI's flags, 673 on x86_64. Left as before: the page
  tables of the linear mapping and the pages of ramfs files stay of the
  heap. Run by the agent on the final code: default, and with CI's flags
  i386 `gcc_fast_rel`, `gcc_nocow`, `minimal`, riscv64 `gcc` and
  `gcc_nocow`, each with the unit tests and `run_all_tests -c`; the
  x86_64 build; CI's interactive job (6 of 6, `run_interactive_test -a`
  with no retry); D-91's stress with an audit of the counts and of the
  kinds. The architect read the diffs and the logs and did not run the
  configurations again, the code being the same. Not run: clang with
  `-Wconversion` (the generator asks for packages). Found on the way:
  D-144 (a page lost when mapping the stack fails in `execve()`), D-145
  (the `minimal` build does not boot with 3 MB).
- `vmrun` left a QEMU running when a run timed out (one, with the kernel
  from before D-81's fix, sat on `sig20` for two hours): fixed, the
  script and QEMU now end together.
- CI on `dc437d769` (the two P12 commits, the `vmrun` fix, draft 35): all
  25 jobs passed (runs 51678659603 for i386, 9 of 9; 51678662853 for
  riscv64, 15 of 15; 51678666382 for x86_64, 1 of 1), no retry in the
  `interactive` and `coverage` jobs. `master` was not moved.
- The owner asked (2026-12-24) whether the per-frame array can be
  allocated at that point of the boot with much RAM. Tested: i386 default
  build with 5 MB to 3.5 GB (4 MB: boots, and the start script's fork runs
  out of memory, the same before the P12 commits), riscv64 with 128 MB to
  16 GB. `init_paging()` runs after `init_kmalloc()` has mapped every
  region and made the heaps, so the array comes from a regular heap; the
  linear mapping is 896 MB on both, so the array stops at 1.75 MB. A
  correction: the growth of the boot time "with the memory" stops there
  too; the agent's extrapolation to 4 GB on riscv64 was wrong. His second
  point, page tables that fork() does not copy, is recorded in
  `memory-management-todo.md` with the architect's reading; not decided.
- A fork() that shares the page tables, on i386 (2026-12-24), decided by
  the owner that day for x86 only. Five commits by an agent from the
  architect's design: `5aa2991f2` (a dying address space does not give back
  its mmap() addresses one by one), `de183b3b0` (a user page table has a
  count of its users), `d107b7674` (the copy of a table is a function),
  `5e26b933a` (the sharing, with two selftests), `18cef68f8` (nine system
  tests, `forkmem1..9`). Reviewed by the architect: every writer of a user
  page table, the filesystems' changes to the tables of other processes,
  the non-preemptible step, the teardown, the failure paths. Measured,
  i386 release with KVM: fork + exit + wait with 64 MB of memory from 155
  to 15.7 us, with 16 MB from 49.4 to 14.7; a small process +2.4%, within
  the noise of a change of code layout. The agent ran the full suite on
  the default build and, with CI's flags, on gcc_fast_rel, gcc_nocow,
  minimal and riscv64 gcc and gcc_nocow, the interactive tests and the
  x86_64 build; on the picked tree the architect built the default
  configuration and ran the nine new tests, fork0, fork1, fmmap13, mmap
  and the selftests shared_ptables, shared_ptable_oom, pdir_clone_oom,
  pdir_clone_dev and page_ref_count (status 0 each). The owner on the new
  failure points: fork() has to reserve upfront the memory that its copies
  need; an entry of `TODO.md`, with P11. New rows: D-146 (brk() gives
  memory that is not cleared) and D-147 (page tables left in the user part
  of the kernel's directory by the 32-bit UEFI setup; read only). Review
  draft 36.
- CI on the fork() that shares the page tables (draft 36): all 25 jobs
  passed (runs 51697423812 for i386, 9 of 9; 51697426665 for riscv64, 15
  of 15; 51697429752 for x86_64, 1 of 1), no retry in the `interactive`
  and `coverage` jobs. `master` was not moved. That head is `d2fc779ae`
  now: the series was rewritten after the run for one fix in
  place: the test `forkmem2` made its three processes by a recursion that
  GCC warned about (`-Winfinite-recursion`, a false alarm), now a loop, in
  `18cef68f8`.
- Direct boot is done (2026-12-24): QEMU's `-kernel` and `-append` on
  every architecture, and test runners with two boot modes. Nine commits by
  an agent, one per step of `direct-boot.md`: `4f078467e` (the symbol tables
  before the data, so that the bss is last), `291d8b8cb` (the kernel reads no
  ELF structure of its own image), `3867a373f` (the multiboot header gives the
  load addresses: QEMU loads the x86_64 kernel), `c32d6e7a3` (the riscv64 image
  starts with its boot header; `tilck.bin`), `3fde34836` (`run_direct_qemu` on
  every architecture), `1f6f499ef` (`--boot direct|loader` in the runners,
  direct by default), `3a9d1376c` (`vmrun` on every architecture), `d5b00651c` (CI:
  the matrix jobs direct, the i386 `interactive` and `coverage` jobs and
  the riscv64 `coverage` job through the loaders), `53100c964` (documents).
  `ed44a6ef6` is the text of `CLAUDE.md` that S1 and D1 ask for: the agent left
  it as a patch, the architect reviewed and applied it. Reviewed by the
  architect commit by commit. Where the code differs from the plan is in
  the plan's section 13 (`.init_array.*` of gcov builds, `.fini_array.*`
  dropped, the 64 KB alignment of riscv64's first segment, command-line
  words cut at 255 characters). Measured: the i386 `-kernel` boot under TCG
  is unchanged (273 ms a run, the hello line at 112 ms); one VM per test
  takes 136 s direct against 179 s through the loader on i386, and 268 s
  against 751 s on riscv64. The agent ran every commit alone on the default i386 build, and the
  final tree with CI's flags in both boot modes. On the tree merged with
  the fork() series, a second agent ran, with no failure: the default i386
  build and, with CI's flags, i386 gcc_fast_rel, gcc_nocow and minimal and
  riscv64 gcc and gcc_nocow, each with the unit tests where CI has them
  and `run_all_tests -c` in both boot modes; CI's interactive job (the
  suite through the loader and `run_interactive_test -a`); the x86_64
  build; the fork and mmap tests one VM each. Not verified: GRUB, the licheerv-nano
  board, macOS and FreeBSD hosts, riscv64 with GCC 12.4. Open with the
  owner: `-noacpi` in the default test mode; the toolchain workflows now
  boot riscv64 without the U-Boot that they build.
- CI on `b87f17dce` (direct boot, on top of the fork() series; draft 37):
  all 25 jobs passed (runs 51701374806 for i386, 9 of 9; 51701377745 for
  riscv64, 15 of 15, with GCC 12.4 and 13.3; 51701380588 for x86_64, 1 of
  1), no retry seen. The matrix jobs ran `run_all_tests -c` with the new
  default, the i386 `interactive` and `coverage` jobs and the riscv64
  `coverage` job with `--boot loader`. The test step of the matrix jobs
  took 6% less in total on i386 and 7% less on riscv64 than in the run
  before, on shared runners: within what two runs differ by. `master` was
  not moved.
- The owner decided (2026-12-24) that the toolchain workflows boot through
  the loader: `d980cb5d8`. A round on the 24 local defects started the same
  day, at his request: four Opus agents in the four worktrees on 23 of
  them, and D-130 (the scheduler) for the architect.
- The round on the 24 local defects (2026-12-24), by four Opus agents
  in the four worktrees and the architect: 23 fixed, one commit each,
  D-130 `4a952186f`,
  D-100 `e494ae9c2`,
  D-101 `4d290c9b2`,
  D-127 `3139030e6`,
  D-99 `7de46ded1`,
  D-102 `54a757b40`,
  D-103 `899bdaa7d`,
  D-128 `34b9a2ad9`,
  D-129 `b1975be65`,
  D-142 `0c6d9bb14`,
  D-121 `126e0de8c`,
  D-141 `f969fb704`,
  D-146 `6cd2c8b62`,
  D-135 `439239bc8`,
  D-144 `7d9f9f679`,
  D-147 `152397621`,
  D-145 `af544037e`,
  D-138 `a34cdbf62`,
  D-139 `db915d50d`,
  D-140 `aabecbadd`,
  D-143 `1b6a310cc`,
  D-122 `c217a1c32`,
  D-126 `b2a839d77`.
  Reviewed commit by commit and picked with no conflict. D-130 is the
  architect's: a request of reschedule made while the scheduler switches
  to a worker thread is judged again when that thread becomes current
  (three instructions on each task switch). Wider than their rows: D-147
  (with 32-bit UEFI firmware and 136 MB Tilck did not boot), D-142 (the
  interactive runner could not see a panic at all, as the kernel turned
  the VM off), D-129 (the first read consumed the file), D-144 (a leak at
  every execve() of a program with a segment in the last user page). A
  panic that a program could cause was found and fixed with D-127
  (rmdir("d/./") of an empty directory). Not fixed: D-131, a decision for
  the owner (the build, Tilck's FAT code, or both). New rows for what the
  agents met: D-148 to D-171, of which 21 are local. A new interactive
  test, `tty`, runs four terminal tests on the video console (7
  interactive tests now). Each agent ran, on its own head, the default build and a release build
  with CI's flags (suite in both boot modes on the default one), riscv64
  where it could, its new tests 20 times and the interactive tests. On the
  merged tree an agent ran, with no failure: i386 default (unit tests, the
  suite in both boot modes, and one VM per test: 43 selftests and 203
  system tests), i386 gcc_rel, gcc_fast_rel, gcc_nocow, gcc_small_offt and
  minimal and riscv64 gcc and gcc_nocow with CI's flags (suite in both boot
  modes), the x86_64 build, CI's interactive job (Interactive 7/7, no
  retry) and ten new tests 10 times each. No compiler warning on i386. Review draft 38.
- CI on the round (2026-12-25 UTC, the head before one fix in place): all
  25 jobs passed (runs 51709931937 for i386, 51709934990 for riscv64,
  51709938203 for x86_64), but the i386 `interactive` job was green only
  through the runner's retry: `fbtest` could not find the prompt after the
  new interactive test `tty`, in the same VM. Cause: the test `tty_read`
  (D-138) made its own group the foreground one of the terminal and left
  it so; that group ends with the test, and the shell of the next test was
  then in the background, its read refused. The runs made before the push
  did not meet it: the runner takes the tests in the directory's order,
  and here `tty` came last. Reproduced with `tty` first (the next test
  failed), fixed in place in D-138's commit: `tty_read`, and `tty_pgrp`
  that did the same since D-123, give the terminal back; with `tty` first,
  the seven tests pass. Two new rows: D-172 (a program that does that
  leaves the first video terminal unusable) and D-173 (the order of the
  interactive tests depends on the machine). Review draft 39.
- CI on `08dd84381` (the round with the fix of the test in place): all 25
  jobs passed (runs 51711863680 for i386, 51711866342 for riscv64,
  51711869434 for x86_64), no retry. It does not show the fix, though: in
  both i386 jobs `tty` ran last this time (the order of the directory), so
  no test followed it in the same VM. The evidence for the fix is the
  local run with `tty` first. `master` was not moved.
- The second round of 2026-12-24 on the local defects, by four Opus
  agents in the four worktrees: 23 fixed in 25 commits,
  D-131 `bc1ed1f30`,
  D-153 `69523d6e7`,
  D-156 `63e1a031c`,
  D-173 `1c9e8b814`,
  D-154 `318e0fc78`,
  D-148 `0dba31f07`,
  D-150 `118f10a41`,
  D-151 `df6e9bf01`,
  D-152 `4b89a0f1a`,
  D-159 `4b0d1809c`,
  D-158 `c9024aabf`,
  D-162 `629df3038`,
  D-160 `81b1f7d9e`,
  D-161 `5820dd85e`,
  D-170 `45427d952`,
  D-171 `6625ea768`,
  D-172 `9ae8c2fea`,
  D-165 `306060b72`,
  D-164 `87d45614d` `02a00ab75`,
  D-166 `f6df11d3b`,
  D-167 `078d70df0` `d3a7c10e6`,
  D-168 `4bdda073c`,
  D-169 `0519871a6`.
  Reviewed commit by commit and picked with no conflict. D-131 as the
  owner decided it on that day: no forced FAT32 in the build, and a
  configure check that a cluster of the ramdisk is a whole number of
  pages; the FAT code of the kernel is not touched (he checked the UEFI
  question first: the specification asks the firmware to read FAT12,
  FAT16 and FAT32, and the firmware reads the boot partition, not the
  ramdisk). One change by the architect, in D-164's second commit: the
  question "does the current task block or ignore this signal" moved from
  the terminal's code to the signal code (`curr_task_takes_signal()`).
  Rows that were wrong or short: D-159 (no overflow on ramfs, as the
  kernel is built with -fwrapv; a panic of a debug kernel on a FAT file
  instead), D-171 (riscv64 only), D-156 (four results differed, and the
  fix is in select() and poll() more than in the pipe), D-161 (the cause
  was in the UEFI bootloader), D-148 (Linux's order of the errors is not
  the same for every call). Not fixed: D-155, a decision for the owner
  (what a directory position is on ramfs). No automated test for D-160,
  D-161, D-170, D-171 (no UEFI boot in the runners; a panic) and D-169 (a
  race, shown with a widened window). New rows for what the agents met:
  D-174 to D-197, all local; D-174 is a kernel panic that a program can
  cause on i386, D-177 loses data on i386. Nine interactive tests now
  (`tty_respawn` and `tty_gfx` are new), in the order of their names.
  Checked on the merged tree (`0519871a6`) by an agent, in a worktree: i386
  default (gtests 409, the suite in both boot modes, and one VM per test:
  unit 365/365, self 43/43, shellcmd 215/215), i386 gcc_rel, gcc_fast_rel,
  gcc_nocow, gcc_small_offt and minimal and riscv64 gcc and gcc_nocow with
  CI's flags (suite in both boot modes on riscv64, through U-Boot and the
  FIT image whose script changed), the x86_64 build, CI's interactive job
  (Interactive 9/9 and `run_interactive_test -a`, no retry), the fourteen
  new tests 10 times each (two skip on a serial console and are run by the
  interactive tests), each of the 25 commits alone (default build and
  gtests), and six UEFI boots by hand (32 and 64 bit; 128 and 1024 MB;
  no video card). No compiler warning on i386. Not run: the riscv64 jobs
  with GCC 12.4, the coverage jobs, and system tests per commit. Review draft 40.
- CI on the second round of 2026-12-24 (the branch's head with review
  draft 40): all 25 jobs passed (runs 51739903811 for i386, 51739907349
  for riscv64, 51739911129 for x86_64), each run at its first attempt. The
  nine interactive tests ran in the order of their names in both i386
  jobs, with no retry: seen in the log for the run in one VM; for the run
  with one VM per test the runner hides the output of a test that passes,
  so there it is inferred from the durations. `master` was not moved.
- P12, a descriptor per page frame, was written into the review on
  2026-12-23 at the owner's request, with his statements of that day: no
  swap ever; two kinds of processes (regular and hard real-time, whose
  program is in ramfs and which never fault on I/O); the page cache accepted
  only for the regular ones. They are also in the review's constraints and
  in `memory-management-todo.md`. P5 carries a note that P12 changes its
  page object. On eviction the owner corrected the first write-up the same
  day: the cache has a limited memory of its own, so it does evict, and it
  holds both blocks and pages so that a mapped file is not duplicated;
  neither is to be designed now. Open: Q17.
- Recorded in the review for later: P11 (memory commitment, with the
  "reserved" mode to become the default), and the open defects: D-33 (the
  fault handler's panics), D-35 to D-37 (small), D-38 to D-42 (found while
  fixing the mmap code; D-38 is a panic any program can cause).

## The terminal: done (step 0)

### What was implemented, and what implementing it added

Ten commits by an Opus agent, each reviewed by the architect session.

Stage A, `printk()` leaves the escape parser:

- `a4a9f0355` `tty_printk()`, in `printk.c`; `printk_get_tty()` is the one
  place that chooses the tty for kernel messages.
- `fba8a2e74` the hello, build-type and `timer_hz` lines use it. The logo
  is a plain tty write with no trace event, as it had none before.
- `0cebabc5d` the refcount debug messages are plain text.
- `5e2312bdc` the terminals get `write_raw()`; `ae3eb6ef6` `printk()` draws
  through it.

Stage B, draw units:

- `ca38f2ae7` `tty_send_reply()`: the parser's replies go into the input
  ring without blocking and without echo, and are dropped whole if the
  ring is full (confirmed by the owner). It also fixes a panic that any
  user could trigger: `printf 'X\033[6nY'` from a shell with echo on made
  the echo take the terminal's mutex a second time.
- `23c26e965` `printk_begin_drawing()` / `printk_end_drawing()` export the
  drawing bit.
- `0afdd3fc6` units replace the action queue in both terminals:
  `term_unit_begin()` / `term_unit_end()` in `term_aux.h`,
  `term_write_in_units()` in `term_aux.c`, the unit sizes in each terminal
  (`VTERM_UNIT_MAX` 80, `STERM_UNIT_MAX` 64). `write_raw()` is the bare
  entry for `printk()`.
- `154e169ec` `__in_printk` removed.
- `ce1e9ef32` the regression selftests `term_unit_writes` and
  `term_unit_nesting` (10 passes out of 10 on the fixed tree, 0 out of 10
  on the tree before the units).

Added by the implementation, not in the design as written:

- A scheduling point between two units of a write. With
  `KRN_RESCHED_ENABLE_PREEMPT` off (the default), a timer tick that lands
  inside a unit only sets the reschedule flag, so a writer that spends
  most of its time drawing kept the CPU: during `seq 1 60000` the
  heartbeat, the echo and a `sleep 2` waited for the end of the output.
  The loop now does `if (need_reschedule()) schedule();` after each unit,
  which is what `enable_preemption()` does when that option is on.
- A nested terminal operation that is not `printk()` fails a `VERIFY()`,
  so it panics in release builds too.
- Only the last unit of a write updates the visible cursor, and only if
  the cursor is enabled. Before, every write turned the cursor on, so a
  cursor a program had hidden came back with its next write.
- The colour that a write's escape sequences set is carried from one unit
  to the next.
- Echo from the serial input's bottom half, which runs with preemption
  enabled, takes the write mutex and so waits for a program's write in
  progress. Echo from the PS/2 bottom half lands between units.

Measured (TCG, i386 debug, before and after the units): `seq 1 20000` in
text mode 2.07 s and 2.08 s; on the framebuffer 19.6 s and 19.8 s; the boot
stamp of the `timer_hz` line unchanged at 0.160 s and 0.212 s.

Verified by the agent on the final tree: unit tests (319), selftests (25),
shell-command tests, the interactive suite (6 of 6), i386 release with
UBSAN, riscv64 with UBSAN, and live checks on the framebuffer console, in
text mode and on serial. Re-run by the architect session: the build, the
unit tests, all selftests, the shell-command tests, the style check.

Noticed and left alone (all present before this work):

- With `KERNEL_SAT` and `KRN_HANG_DETECTION` in text mode, shell input
  stops (worker threads runnable but starved).
- `head` over serial reports "standard output: I/O error".
- In ash, `while read l; do ...; done < file` prints nothing.
- `fb_blink_thread` moves the cursor with preemption enabled, so a unit
  can preempt it in the middle of updating the under-cursor buffer; a
  stale character stays on the framebuffer's bottom row after a kernel
  line.
- `Ctrl+S` / `Ctrl+Q` are not implemented in the tty.
- Style-check findings in `term_actions.c.h` on lines this work did not
  touch.

The rest of this section is the design as it was agreed before the
implementation, kept for the reasoning.

## The terminal: the design (agreed on 2026-12-21)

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

0. The terminal: done, see "The terminal: done (step 0)" above.
1. `struct io_cursor` and its functions, in a header and a source file of
   their own, with unit tests: segment stepping, a copy that ends exactly
   at a segment boundary, zero-length segments, the kernel kind, a short
   copy and what `left` and `err` hold after it, `io_write_zero()`. No
   user yet.
2. The upfront walk, as one function over a cursor, for i386, x86_64 and
   riscv64, with system tests: a bad address is reported before the file
   changes (the file's size and contents are checked after the failed
   `write()`); a buffer in an untouched page of a file mapping works
   (D-11); a read-only destination fails; a copy-on-write destination
   works.
3. The VFS entry: `read`, `write`, `pread`, `pwrite`, `readv`, `writev`
   build a user cursor and call one function. `file_ops` gets the new
   operations next to the old ones; a filesystem that has only the old
   ones is served through the bounce buffer exactly as today, so nothing
   changes yet. Kernel callers keep `vfs_read(h, buf, n)`.
4. Convert the owners of `file_ops` one at a time (11 files, 30 entry
   points), each in its own commit with its tests passing: ramfs first
   (its `readv`/`writev` go away with it), then pipes, then the tty and
   the terminal's write, then the rest (devfs devices, sysfs, the tracing
   files, fbdev and sb16, which drop `VFS_SPFL_NO_USER_COPY`, FAT).
5. Remove what is left of the old path: the old operations and the
   adapter, `file_ops.readv`/`writev`, the fallback loops,
   `VFS_SPFL_NO_USER_COPY`, `io_copybuf`, `KRN_BIG_IO_BUF`; the cap
   becomes 64 KB.
6. Tests of the result: a transfer larger than 12 KB in one call; a
   `writev()` on a pipe with several writers is not interleaved; the
   memory a user task costs; the 64 KB cap returns a short count.

Review: the architect session reviews every commit, one by one. The work
stops for review after step 3, after step 4 and at the end.

Every commit builds in all configurations and passes all tests. Before a
step is called done: one i386 release build with UBSAN and one riscv64
build, as `CLAUDE.md` asks.

## Open points

- The names of the cursor's three initialising functions and of the walk.
- What the walk does with a page that is present but read-only and not
  copy-on-write, when it is the destination of a `read()`: `EFAULT`
  upfront is the intent; to confirm against each architecture's page
  flags.
