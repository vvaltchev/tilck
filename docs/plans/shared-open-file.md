# The shared open-file object: one handle behind every duplicate of a descriptor

Status on 2026-12-29: done, all the nine steps. The design was decided, in four
points, by the owner (2026-12-27), and so was the order of the work. This file
is the plan and the log of the work; the reasoning and the wider context are in
`storage-stack-review.html` (proposal P2, defect D-1, question Q2).

How the work is done: as for `io-cursor-plan.md`. Opus agents write the code
and the tests, one small self-contained commit at a time; the architect
session reviews every commit and keeps this file and the review up to date.
The owner said on 2026-12-27 that the development starts after `exp-work`
is pushed with the console fixes and the CI containers are rebuilt.

## Goal

Two descriptors that come from one `open()`, by `dup()` or by `fork()`,
share one open file: its position, its status flags, and its end. Before
step 7, each had a copy.

How it was found this time: a shell loop redirected to a file kept only its
last command's output.

```sh
for i in 1 2 3; do /bin/busybox echo line$i; done > x; cat x   # line3
```

Each child wrote at offset 0 of its own copy of the handle. `cmd > f 2>&1`
has the same cause.

Rules of the design, from the owner:

- A difference from Linux that a program can see needs a design reason.
  There is none here: the copies exist because nothing could keep a handle
  alive under two descriptors.
- Fail upfront or not at all. `dup()` and `fork()` allocated a handle per
  descriptor, and could fail halfway.
- Threads for user programs, with pthreads, come soon: "threads share
  aggressively the file descriptions, so keep that in mind while designing
  all the changes here". Everything below is designed for two threads of
  one process using one descriptor at the same time, on one CPU with
  preemption.

## Today

- `struct process` has `fs_handle handles[KRN_MAX_HANDLES]`: an array of
  pointers, in the process itself. The flags of each descriptor are next to it,
  in `fd_flags[KRN_MAX_HANDLES]`, since step 2: they were in the handle.
- A handle is one heap block of `MAX_FS_HANDLE_SIZE` (128 bytes on 32 bits,
  256 on 64), allocated by `open()`, `pipe()` and the like. Each
  filesystem's handle fits in it and begins with `FS_HANDLE_BASE_FIELDS`:
  the count of its references, `fs`, `fops`, `fl_flags`, `spec_flags`, `lf`, the
  mutex and the position.
- `dup()` and `fork()` take a reference to the handle, since step 7. Before,
  they called `vfs_dup()`, which allocated a block, copied the whole handle into
  it, retained the inode, and called the filesystem's `on_dup_cb`. `fork()` did
  that for every open descriptor. If an allocation or a hook failed, it closed
  the copies made so far and returned `-ENOMEM`.
- `vfs_close()` gives back a reference, since step 4, and with the last one it
  closes the file: it calls `on_release`, releases the inode, frees the block,
  releases the file lock object and the filesystem. Each descriptor has a
  reference, each mapping has one since step 6, and so does each system call
  while it runs.
- `get_fs_handle(fd)` returned a pointer with nothing held, with a TODO that
  said it stops being safe with threads. Since step 4, it returns a reference.

## The four decisions

### 1. The handle itself is the shared object

```
struct process { ...; fs_handle handles[KRN_MAX_HANDLES];
                      u8 fd_flags[KRN_MAX_HANDLES]; ... }

fs_handle (reference-counted): fs, fops, fl_flags, spec_flags, lf, lock, pos, ...
```

- The table stays in the process. A slot holds a pointer and the close-on-exec
  bit, which is the only state of a descriptor.
- `dup()` and `fork()` take a reference: no allocation, no copy, no hook,
  nothing that can fail.
- The alternative was a new object between the descriptor and the handle,
  holding only the position and the flags. It adds an allocation to every
  `open()`, keeps the copies, the hooks and the failures of `dup()` and
  `fork()`, and shares only what was moved into it.
- Why Linux has two objects (`struct file` and its private data): most of
  its files need no private part, its drivers are many, of unknown sizes
  and loaded as modules, and a uniform object serves its lockless lookup.
  None of that holds here. The handle is the two in one block: a filesystem
  that needs more than fits puts a pointer in its own part.

### 2. A mapping holds a reference to its handle

- POSIX: `mmap()` adds a reference to the file that a `close()` of the
  descriptor does not remove. A program that opens, maps and closes keeps
  its mapping, and a shared writable one goes on reaching the file.
- Before step 6, `close()` removed the mappings, with no error.
- So: `mmap()` takes a reference, `munmap()` and the end of the address
  space drop it. `remove_all_mappings_of_handle()` went, and so did the
  loop of `fork()` that re-pointed the mappings.
- The review left this to P10 (the inode as the backing object of a
  mapping). It does not need to wait, and does not get in P10's way.

### 3. One mutex per handle protects all of its mutable state

- A read or a write through the implicit position is three steps: read the
  position, do the I/O, store the new one. With two tasks on one handle the
  three have to be whole, or both write at the same offset.
- The lock is taken in the VFS, which is the one place that uses the
  implicit position since P1 (`vfs_read()` and `vfs_write()` pass
  `&hb->h_fpos`): by `read`, `write`, `lseek` and `getdents`, on a file
  that has a position. Pipes and ttys have none and never take it.
  `pread` and `pwrite` do not take it.
- Always taken, not only when the handle is shared. Taking it only then is
  what Linux does to save an uncontended lock; the count can change during
  the call (a `fork()`, a new thread), and making that safe is hard
  reasoning for two cheap operations.
- It protects the position and what goes along with it: FAT's cursor of the
  last cluster read, the position of a directory. The rule: without the lock,
  a call neither writes nor reads what the lock protects.
- **This is a correction, made with step 5 (2026-12-29).** The form that the
  owner decided was: the lock protects everything in the handle that a call
  changes, the buffer of a sysfs file too; a call that takes the lock may write
  to the handle, and one that does not (`pread`, `pwrite`, `fstat`, `ioctl`,
  `mmap`) writes nothing in it. Every field of every handle was checked against
  that, and it was wrong in both directions:
  - Too weak. A `pread()` on FAT wrote nothing in the handle, but it copied the
    cursor from there: two words, that a `read()` could be changing. Now it
    starts from the first cluster.
  - Too strong. Some fields are changed by who has no descriptor, and cannot
    take the lock of a handle: `unlink()` moves forward the entry where the
    handles of a directory are, and `sync()` stores the buffers of the open
    files of sysfs. A `pread()` and a `pwrite()` use that buffer too. These
    fields have a lock of their file system: the one of the entries in ramfs,
    the mutex of the buffers in sysfs.
  - Two fields need no lock, as they are a single word where an operation looks
    just once: the status flags, as a `fcntl()` must not wait for a `read()`,
    and the length of the last text of a one-shot file of sysfs.
- A file has a position if it has a `seek` function. That's how the VFS knows,
  and a file whose `read()` or `write()` can wait for its own reasons has none:
  pipes, ttys, the sound card, the events of the tracer.
- An atomic position, with a lockless `lseek`, was considered and dropped.
  It does not make the three steps whole, and a lockless seek beside locked
  reads and writes gives results that no order of the calls explains: a
  seek that is lost, or a position that is "where the seek went, plus what
  was written somewhere else".
- Order: the handle's lock first, then whatever the filesystem takes.
  Nothing takes it while holding a lock of a filesystem.

### 4. A system call holds a reference while it uses a handle

- `get_fs_handle(fd)` returns the handle with a reference taken under the
  process's `fslock`; the call ends with a put. A `close()` from another
  thread only empties the slot: a `read()` that is blocked goes on with the
  file it began with, and the file is released when it returns.
- Done now, with P2, and not with the threads: P2 brings the count and
  touches the table and its lookups, and the rule is one from the start
  (whoever uses a handle holds a reference). The owner had wanted get and
  put for a long time, as the prerequisite for threads.
- `poll()` and `select()` use many handles, and wait on objects that go away
  with their files: they take all the references once, at the beginning, and
  give them back at the end. They looked for each descriptor again at each
  step.
- A put that is missed on an error path is a leak. Each system call is a
  thin function around one that takes the handle, with one exit; and a
  debug check says that no system call returns holding one.

## What follows from them

- The filesystem's close runs once per open file, when the last reference
  goes: in `close()`, in a `dup2()` over an open descriptor, in `execve()`
  for the close-on-exec ones, at the end of a process, at a `munmap()`, or
  at the put of a system call. All of them in the context of a task, with
  the preemption enabled: a release can sleep.
- `on_dup_cb` goes, in devfs, kernelfs and sysfs. The pipe's count of its
  open ends per descriptor goes: an end is closed when its handle is
  released. With it goes the constraint that the pipe's hook cannot take
  the pipe's mutex, because `fork()` calls it with the preemption disabled.
  The sysfs hook flushed one copy's buffer before the other diverged: there
  is one buffer now.
- The test device whose `dup()` fails goes, and so do the tests of a `dup()`
  that fails and of a `fork()` that fails while it copies the handles. A
  `fork()` can still fail before that, for the memory of the new process.
- `hb->pi` goes: a shared handle has no one process. Its readers (the mapping
  code and the framebuffer's driver) mean the address space of the mapping, and
  the page directory there: `um->mi->pdir`. A vforked child has the one of its
  parent.
- `fcntl(F_SETFL)` through one descriptor shows through its duplicates, in
  other processes too, as on Linux: a program that sets `O_NONBLOCK` on its
  standard input sets it for the shell that started it.
- Two processes that share a directory's handle read one stream.

## Details that the implementation settles

- A slot of the table is one element of two arrays, the pointers and the flags.
  It was to be a struct of the two, but on i386 the padding of 16 of them would
  bring `struct task_and_process` from 976 bytes to 1040, and a process would
  take a block of 2 KB in place of 1. With the two arrays, it's 992. One
  function fills a slot and one empties it, so the two are always in step.
- `dup2()` over an open descriptor replaces the slot under `fslock` and
  releases the old handle after the lock is given back. So do `close()`,
  `execve()` and the end of a process. Done with step 2.
- The names: the filesystem's `on_close` is `on_release` now, as it's the
  release of an open file, and not something that each `close()` does.
- The end of a process closes its descriptors first, and then removes its
  mappings. (Until 2027-01-01. Since then the memory goes first, mappings
  included, as on Linux: it's freed before the process is a zombie, and others
  might need it. So a mapping of the child cannot cause that error anymore.)
  The other order was considered, for a parent that waits for the end
  of a pipe to know that its child is over, and then runs a program that the
  child had mapped to write. It can get an `ETXTBSY`. But that's so on Linux
  too, so there is no reason to promise more. Measured there, 60 times for each
  row, with a child that also has a file that is slow to close:

  | what the child has | `ETXTBSY` |
  |---|---:|
  | a mapping; the pipe on fd 20, the slow file on 21 | 0 |
  | a mapping; the slow file on fd 21, the pipe on 22 | 60 |
  | the pipe on fd 20, the slow file on 21, the program on 22 | 0 |
  | the program on fd 20, the slow file on 21, the pipe on 22 | 60 |

  Inferred from that, and not from the sources of Linux: the files are released
  in the reverse of the order in which they are dropped, so the last one is the
  file of a mapping.
- The largest handle still fits in its block with the mutex (20 bytes on 32
  bits, 32 on 64): it's the one of sysfs on i386, 92 bytes of 128, and the one
  of devfs on 64 bits, 144 of 256. The static assertions check it, now for sysfs
  too.

## Acceptance

Each is a test. All of them failed before, but for the one of the pipes: the
count per descriptor gave the right end there.

- the shell loop above keeps its three lines; `cmd > f 2>&1` keeps both
  streams (`openfile4`);
- after `fork()`, a write of the child moves the parent's position, and the
  other way round; the same after `dup()` (`openfile1`);
- a mapping works after the `close()` of its descriptor, and a shared
  writable one still reaches the file (`fmmap24`, `fmmap25`);
- the reader of a pipe gets the end of file when the last descriptor of the
  write end is closed, and not before, across `fork()` and `dup()`; the
  writer gets `EPIPE` by the same rule (`openfile3`);
- `fcntl(F_SETFL)` through one duplicate is read through the other
  (`openfile2`);
- two tasks that write through one handle at the same time lose nothing
  (`openfile5`, and the selftest `open_file`).

Measured before and after: `fork()` of a process with many open
descriptors, and `read()` and `write()` on a file of ramfs, for the cost of
the lock.

## The order of the work

Decided on 2026-12-29. Each commit builds and passes the tests by itself.

Before anything was shared. `dup()` and `fork()` still copied, and a program saw
no change but for the fixes in 1 and 6:

1. **Two open defects of sysfs, D-180 and D-181.** A second write on one
   handle, and a write after a seek past the data. With a shared handle, a
   second write on the same one is what each shell loop does. Done.
2. **A slot of the table is the handle and its flags.** `fd_flags` leaves the
   handle. Done.
3. **`hb->pi` goes.** Its readers mean the process of the mapping. The design
   had this after the sharing, but a child would then have a handle with its
   parent's process in it. Done.
4. **The reference count, with get and put.** `get_fs_handle()` takes a
   reference under `fslock`, and each lookup gives it back. The last put
   releases the open file. A debug check: no system call returns holding one.
   Done.
5. **One mutex per handle**, taken by the VFS in `read`, `write`, `lseek` and
   `getdents` on a file that has a position. Every field of every handle is
   checked against the rule of decision 3. Done.
6. **A mapping holds a reference** (D-83). `remove_all_mappings_of_handle()`
   goes, and `fork()` has no mappings to re-point: the child's ones hold the
   same handle. Done.

The change:

7. **`dup()` and `fork()` take a reference and copy nothing** (D-1), with the
   acceptance tests above. `fork()` reads the table of its process, so it has to
   hold `fslock` from before it disables the preemption until it has all the
   references: see the Log, step 4. Done.

What goes away after it:

8. **The code of the copies:** `vfs_dup()`, the hooks of devfs, kernelfs and
   sysfs, the pipe's count per descriptor, the test device whose `dup()`
   fails, the way back of a `fork()` that failed halfway. Done.
9. **The names and the documents:** `on_close` is the release of an open
   file; the review closes D-1, D-83, D-180 and D-181. Done, but for the
   review, which is the architect's.

## Log

- 2026-12-27: the four decisions, in a design discussion one point at a
  time. Recorded here, in the review (P2, Q2) and in the roadmap.
- 2026-12-29: the order of the work, agreed with the owner. No commit since
  the design has touched the files that it speaks of. One correction to it:
  `hb->pi` has to go before the handles are shared, not after.
- 2026-12-29, the measure before the work, at `dc73c4ace`, on i386 with KVM
  (Core Ultra 9 285T). `min` is in cycles of the TSC. The clock of the CPU
  changes from a run to the next, by 20% and more, so the other column is the
  median of a call divided by the one of `getuid()` in the same VM: from a run
  to another that moves by 5%, and by 10% for `fork()`.

  | | debug, min | / getuid | release, min | / getuid |
  |---|---:|---:|---:|---:|
  | `getuid()` | 671 | 1.00 | 638 | 1.00 |
  | `lseek()` | 800 | 1.19 | 755 | 1.18 |
  | `read()`, 1 byte | 841 | 1.26 | 780 | 1.22 |
  | `read()`, 4 KB | 888 | 1.33 | 790 | 1.24 |
  | `write()`, 1 byte | 865 | 1.30 | 804 | 1.26 |
  | `write()`, 4 KB | 912 | 1.37 | 832 | 1.30 |
  | `pread()`, 1 byte | 834 | 1.25 | 772 | 1.21 |
  | `pwrite()`, 1 byte | 859 | 1.28 | 796 | 1.25 |
  | `fork()`, 3 descriptors | 14000 | 21.55 | 9714 | 15.48 |
  | `fork()`, 16 descriptors | 17070 | 26.33 | 10680 | 17.13 |
  | the same and `_exit()`, `waitpid()`, 3 | 27438 | 41.70 | 18578 | 29.39 |
  | the same and `_exit()`, `waitpid()`, 16 | 32024 | 48.86 | 20224 | 32.11 |

  How to get it again. The devshell has `fork_perf`, with 3 descriptors only,
  and `fs_perf2`, which writes to a file that grows, so a program of its own
  does it. It opens a file of 64 KB in `/tmp`, writes all of it once, and times
  2000 batches of 16 calls each, from position 0 for each batch: `min` and
  median of a batch, by 16. Then it closes the file, opens it again as many
  times as it takes to have 3 and then 16 descriptors, and times 4000 times a
  `fork()` in the parent, and up to the end of `waitpid()`. It runs as
  `taskset -c 6 vmrun -b <build> -o run /initrd/usr/bin/p2perf`, on one of the
  fast cores, 30 times for each build, one build after the other in turn: the
  least of the `min`, and the median of the ratios. The builds are the default
  one and `build_generators/gcc_fast_rel`. The program gets in the image with
  no change to the tree, by a `userapps/extra/p2perf/manifest.txt` in the build
  directory with the path of its binary. To compare, build this commit again
  and run the two in turn. `vmrun cmd fork_perf` agrees: 36475 to 41516 and
  25137 to 26728, as an average.
- 2026-12-29, step 1: D-180 and D-181 are fixed. Both were real, in a unit test:
  after a second write on one handle, the close stored nothing, and a `sync()`
  after that never ended; and a write after a seek past the data left there
  what the heap had.
- 2026-12-29, step 2: the flags of a descriptor are in the process, in an array
  of their own, and not in a struct with the pointer: see "Details that the
  implementation settles". `fill_handle_slot()` and `empty_handle_slot()` are
  the only ones that change a slot, with `fslock` held, and nobody closes a
  file with that lock held anymore, but for an `open()` that fails halfway in
  sysfs. That's a part of step 4 already done. A `dup2()` that failed for lack
  of memory left in the table a handle that it had freed: now it duplicates
  first, and changes the table only after that.
- 2026-12-29, step 3: a handle does not know its process. Who un-maps the pages
  of a file asks the mapping, `um->pi`. That's the current process in every path
  there is, or the parent of a vforked child, which has the same page directory.
  But not always the page directory in use: during an `execve()`, that's already
  the one of the new program. An assertion went with the field, on the mappings
  that a vforked child leaves to its parent: none of them can have a handle of
  the child. Step 6 makes that fine, as the mapping keeps its handle alive.
- 2026-12-29, before step 4: two more places that used a handle in a way that
  the count does not allow, both in sysfs. An `open()` that fails halfway closed
  the handle, with `fslock` held, and it lost a reference to the file system.
  And `sync()` used the handles of other processes with nothing that kept them
  there: it also lost what they had to store. The buffers and the list that it
  walks have a mutex of their own now, one for the whole sysfs. The hook of
  `dup()` cannot take it, as `fork()` calls that with the preemption disabled:
  so it does not store what the old handle has in its buffer anymore.
- 2026-12-29, before step 4: ramfs has a list of the open handles of each
  directory. The close of one takes the lock of that list now, so a handle that
  is being closed is not reachable from there.
- 2026-12-29, step 4: a handle has a count. The table has a reference for each
  slot, and a system call has one from the lookup to its end. The selftest
  `open_file` has two kernel threads, that share the table of the kernel's
  process: one is blocked in a `read()` on a pipe while the other one closes
  that descriptor, or replaces it. That's what two threads of a program will do.
- 2026-12-29, step 4, what is left for the threads. `fork()` copies the table
  with the preemption disabled but with no lock. Another thread could have been
  preempted in the middle of a `dup2()`, with the slot empty, or with a handle
  there and not its flags yet. So `fork()` has to take `fslock`, before it
  disables the preemption. That's for step 7: until then, a `fork()` that fails
  halfway closes the copies that it made, and nobody can close a file with that
  lock held. `execve()` and the end of a process need nothing more: they empty
  one slot at a time with the lock held, and by then all the other threads of
  the process have to be gone, for other reasons too.
- 2026-12-29, before step 5: `lseek()` on a directory of ramfs walks its entries
  with the lock that protects them, the one of the file system. That's D-157.
  It's also what protects the entry where a handle is: `unlink()` moves that
  forward, in the handles of anybody.
- 2026-12-29, before step 5: `fcntl(F_SETFL)` can change the flags of an open
  file while another task uses it, so each operation has to look at them once. A
  `read()` on a terminal did that twice, and could fail with `EAGAIN` with some
  bytes there. All the other ones are fine.
- 2026-12-29, step 5: a handle has a mutex, and the VFS holds it in `read()`,
  `write()`, `lseek()` and `getdents()` on a file with a position. The rule of
  decision 3 was wrong, and it's corrected there. The message of the commit has
  the list of all the files, and the one of all the fields of the handles.
- 2026-12-29, the measure after step 5, done as the one before the work, with
  the three kernels in turn in the same session: `dc73c4ace`, the commit before
  the mutex, and the one with it. The `min`, in cycles:

  | | debug | | | release | | |
  |---|---:|---:|---:|---:|---:|---:|
  | | before | step 4 | step 5 | before | step 4 | step 5 |
  | `getuid()` | 669 | 670 | 670 | 638 | 638 | 639 |
  | `lseek()` | 800 | 817 | 846 | 755 | 773 | 804 |
  | `read()`, 1 byte | 842 | 876 | 906 | 778 | 799 | 831 |
  | `read()`, 4 KB | 890 | 921 | 944 | 790 | 808 | 837 |
  | `write()`, 1 byte | 867 | 896 | 928 | 804 | 823 | 854 |
  | `write()`, 4 KB | 913 | 941 | 968 | 831 | 849 | 880 |
  | `pread()`, 1 byte | 832 | 869 | 870 | 771 | 784 | 785 |
  | `pwrite()`, 1 byte | 858 | 889 | 890 | 796 | 807 | 807 |
  | `fork()`, 3 descriptors | 14146 | 13834 | 14144 | 9334 | 9332 | 9406 |
  | `fork()`, 16 descriptors | 17284 | 16964 | 17724 | 10412 | 10464 | 10840 |

  The mutex costs about 30 cycles for each call that takes it, and nothing for
  the others. The reference costs from 11 to 21 in a release build, and up to 37
  in a debug one, which counts them in the task too. A `read()` of 1 byte is 7%
  slower than before the work, with the two. `fork()` prepares a mutex for each
  copy of a handle now: that goes away with the copies, in step 7.
- 2026-12-29, step 6: a mapping of a file has a reference to its handle, so it
  works until it is un-mapped, whatever happens to the descriptor. The child of
  a `fork()` has mappings of the same handles as its parent. What a vforked
  child maps stays with its parent, which is what Linux does. A reference that
  can be the last one is given back with the preemption enabled: `munmap()`
  first moves the mappings that go away to a list of its own, `execve()` frees
  the ones of the old program after the switch to the new one, and the end of a
  process removes them one at a time. The critical section of an `execve()` is
  shorter for that. `ETXTBSY` came with it: as on Linux, a file is busy for
  `execve()` as long as somebody has a mapping of it made with a descriptor that
  could write, also with no descriptor anymore.
- 2026-12-29, step 7: `dup()` and `fork()` take a reference. Nothing uses the
  copies of a handle anymore: they go with step 8. `fork()` holds `fslock` from
  before it disables the preemption until each descriptor of the child has its
  reference, and gives it back before a `vfork()` sleeps. That's the last thing
  it does, when it cannot fail anymore, so there is no reference to give back on
  the way out of one that fails. The acceptance tests are `openfile1` to
  `openfile5`: they pass on Linux too.
- 2026-12-29, the measure after step 7, done as the ones above: `dc73c4ace`, the
  commit before the sharing, and the one with it. The `min`, in cycles:

  | | debug | | | release | | |
  |---|---:|---:|---:|---:|---:|---:|
  | | before | step 6 | step 7 | before | step 6 | step 7 |
  | `fork()`, 3 descriptors | 13660 | 13776 | 13256 | 9308 | 9352 | 9072 |
  | `fork()`, 16 descriptors | 15160 | 17076 | 13346 | 10338 | 10722 | 9134 |
  | with exit and wait, 3 | 26588 | 27598 | 26438 | 17834 | 18424 | 17998 |
  | with exit and wait, 16 | 29654 | 33010 | 26748 | 19490 | 20730 | 18062 |

  A descriptor more costs 5 cycles to a `fork()` in a release build, in place of
  79 before the work. With 16 of them, a `fork()` is 12% faster than before the
  work, and one with its exit and its wait 7%. With 3, these two are 3% faster
  and 1% slower. The other calls cost what they did after step 5.
- 2026-12-29, step 7, what a driver keeps in a handle, now that it's the one of
  many processes. The ttys have the status flags, and `/dev/tty` also has the
  terminal that it goes to, set by the `open()`: that's of the open file, and
  not of the process, on Linux too. The framebuffer has nothing. ramfs, FAT and
  sysfs have what the step 5 looked at.
- 2026-12-29, step 7, `O_NONBLOCK` on a terminal is of the shell too now. Who
  sets it on its standard input is `dp`, the tracer, `termtest` and the `less`
  of BusyBox, and all of them put it back. A `dp` that gets a `SIGKILL` does
  not, and the next `cat` fails with `EAGAIN`, as it would on Linux: the shell
  itself works, as it knows about that. `fbdoom` sets it on a terminal that it
  opens by itself.
- 2026-12-29, step 8: the code of the copies is gone. An end of a pipe is open
  or closed, with no count: it has one handle, and its `on_handle_close` is the
  close of the end. The hang detector had the last 32 events of each pipe, that
  were the ones of the descriptors: now it says, for each end, whether it's
  open, or who closed it and when. The descriptors of a stuck pipe are in its
  dump of the tasks, as before. A handle is always born zeroed, as nobody fills
  it with a copy.
- 2026-12-29, after step 9, D-209: a file with no seek function has no position,
  so `pread()` and `pwrite()` on it are an `ESPIPE`, in the VFS, as `lseek()`.
  `read()` and `write()` are the only ones that get to a pipe, a tty and a
  stream of sysfs now, always with the position 0, that they assert. The order
  of the errors is the one measured on Linux: a negative offset (`EINVAL`), a
  descriptor that is not open (`EBADF`), a file with no position (`ESPIPE`), the
  direction (`EBADF`), and only then the length and the buffer. `/dev/null`,
  `/dev/zero` and `/dev/full` take any offset. The test is `fsio14`.
