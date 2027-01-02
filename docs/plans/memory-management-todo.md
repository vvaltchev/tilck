# Memory management: draft TODO notes

An informal list, not a plan and not a design. It collects the project
owner's notes from the discussion of 2026-12-21, so they are not lost; each
item still has to be discussed before any work starts. The work comes after
the I/O and filesystem items of `storage-stack-review.html`.

Lines marked "checked" are facts read in the code on that day. Everything
else is an idea or a decision of the owner as he stated it.

## Memory commitment: no page fault can fail

Written up as proposal P11 in `storage-stack-review.html`. In short:

- Promise memory by reservation: `mmap()`, `brk()`, `fork()` and `execve()`
  fail upfront with `ENOMEM`, and a page fault always finds its page.
- Four modes: eager (no faults at all), reserved (faults that cannot fail),
  overcommitted up to a limit, unlimited (today).
- "Reserved" becomes the default once it exists: it guarantees with
  arithmetic alone that no fault fails, without allocating and clearing
  every page at `mmap()`, which is slow.
- The setting was first imagined as one number in sysfs: -1 unlimited, 0 no
  overcommit, a positive value as a percentage of the memory present at
  boot. If a run-time setting is not practical, it is a boot option.
- It must cover file mappings and page tables too, not only anonymous
  memory. The ramfs fault handler does not panic anymore when the memory is
  over (D-33 in the review, `cd0ec8529`), but it still fails: the program is
  killed, or its system call gets `ENOMEM`.

## How the reservation is counted

- The minimum block of the kernel allocator's main heaps becomes 4 KB, the
  page size. Every free block is then a whole number of pages and the count
  of free pages is exact. Whatever serves small objects consumes those 4 KB
  pages.
- Allocations between 2048 and 4095 bytes are served by the big heaps.
- Whatever the block size, kmalloc already has the concept of allocating
  and releasing real physical pages: a heap has two function pointers for
  that. The kernel's own heaps do not use them; the heaps that hand out
  user virtual memory do. The reservation should go through those two
  functions, following kmalloc's model strictly.
- Checked: the main heaps' minimum block is 2048 bytes today
  (`SMALL_HEAP_MAX_ALLOC + 1` in `kmalloc_heaps.c.h`); the two pointers are
  `valloc_and_map` and `vfree_and_unmap` in `struct kmalloc_heap`, set
  through `kmalloc_create_heap()`; the per-process mmap heap sets them in
  `create_process_mmap_heap()` (`process_mm.c`), to the zero-page mappers by
  default and to the allocating ones under `MMAP_NO_COW`.

## Replace the small-heaps allocator

- Move away from the small heaps and remove them from kmalloc entirely.
- Replace them with two things: a slab allocator, and a general-purpose
  free-list allocator (dlmalloc, for example).
- Checked: a small heap is a 32 KB chunk taken from a main heap, with a
  32-byte minimum block, serving allocations up to 2047 bytes
  (`kmalloc_small_heaps.c.h`, `SMALL_HEAP_SIZE`, `SMALL_HEAP_MBS`).
- Decided by the owner on 2026-12-21: the general-purpose allocator is
  written from scratch, more deterministic than dlmalloc and tailored to
  Tilck's use cases; dlmalloc is used in the unit tests, on the host, for
  performance comparison, and is not kernel code.
- How that came about. The owner prefers original code in general and
  finds dlmalloc's coding style not very good, but was not sure a
  from-scratch allocator could be as good, with third-party dlmalloc as the
  alternative (its license is permissive). The considerations that settled
  it:
  - The techniques (boundary tags, segregated size bins, immediate
    coalescing) are well known and need none of dlmalloc's code. What cannot
    be claimed without measuring is its tuning for general workloads.
  - Tilck's goal is the best performance under a bounded algorithmic
    complexity, which dlmalloc does not aim at. A design whose allocation
    and free take a constant number of steps whatever the heap's state (the
    two-level segregated-fit technique) fits a kernel with real-time
    ambitions better, and is small enough to be obviously correct.
  - A host-side benchmark in the unit tests drives both allocators with the
    same recorded and randomized workloads and compares fragmentation and
    speed.
- Still open: the design itself, and what happens if the measurements show
  the from-scratch allocator clearly worse where it matters (third-party
  dlmalloc was the fallback named in the discussion).

## A structure per page frame

- The owner, on 2026-12-23: a proper, minimal data structure for each
  physical page frame, more than a reference count, with the concept of
  ownership and the bookkeeping fields that the storage model needs. Linux
  2.6 had a 40-byte structure per page; Tilck's should be similar in
  purpose, smaller and simpler. It may be needed for the page cache.
- Written up as proposal P12 in `storage-stack-review.html`: 16 bytes on
  i386 (the count, the kind of owner, flags, and a union that belongs to
  the owner), no list or tree links, a field added only with its first
  user. Accepted on 2026-12-23 (Q17 there): the first step, the array in
  generic code with 8 bytes per frame (the count and the kind), comes
  right after the open defects in the fork and mapping paths; the other
  fields and the final size with their first users.
- The first step is done (2026-12-24, `c8a2df2df` and `696387bb5`): `struct
  pageframe` in `kernel/mm/pageframe.c`, the count and one byte for the
  kind of owner (heap, RAM disk, zero page, page table, user page). Before
  it, the only per-frame state was `u32 *pageframes_refcount`, with its
  helpers duplicated in the x86 and riscv directories. Cost at boot: the
  array is cleared, +0.1 ms with 128 MB and up to +0.45 ms with 1 GB under
  TCG; with 16 bytes it would be as much again.

## A fork() that does not copy the page tables

- The owner, on 2026-12-24: the linear mapping uses 4 MB pages because, at
  boot, there is no mapped memory to allocate page tables from, and he
  wanted no allocation of page tables while mapping memory. He would like a
  "super fast fork() that doesn't even copy the page tables", and saw the
  4 MB pages as the obstacle: "the page tables are allocated inside 4-MB
  mappings and I cannot make them CoW easily". His idea: a two-step boot,
  4 MB pages first, then, once all the memory is mapped, allocate the page
  tables one by one, fill them, and replace the 4 MB entries.
- The architect's reading (2026-12-24, to be decided by the owner):
  - The two-step conversion is feasible, but it would not make a page table
    copy-on-write. The kernel writes a page table through its linear
    address, and a linear address cannot be pointed at another frame: after
    the copy, the same instruction would write the old table again. So the
    code that changes an entry has to ask for a private table before
    writing, with or without 4 KB pages; and once it asks, the write
    protection of the table's page adds nothing.
  - What sharing needs is already there or small: a count of users per
    table (the count of `struct pageframe`, unused for a `PF_PTABLE` frame
    today); on x86, the write bit of the directory entry, which makes the
    whole 4 MB range read-only for user mode, and for the kernel too
    (`CR0.WP` is set); one function in the paging code through which every
    writer of a user entry gets a private table. riscv64 has no permission
    bits in the entries that point at a table: there, the entry is made
    invalid and the first access protects the leaves or takes the copy.
  - Cost of the conversion that would be avoided: at 896 MB, 223 page
    tables (892 KB) in place of 223 entries of 4 MB, about 228000 entries
    to fill at boot, and the kernel's own accesses going through 4 KB TLB
    entries.
  - The gain is not measured. A shell of busybox has 3 page tables and 129
    mapped pages (i386), so today's fork copies 12 KB and changes 129
    counts; the gain grows with the size of the process.
- Decided by the owner on 2026-12-24: do it, on x86 only ("I wanna just
  have the faster fork()"; riscv64 is skipped for now, an entry of
  `TODO.md`), and no conversion of the linear mapping. An Opus agent
  implements it from the architect's design:
  - a count of users per user page table (the count of its `struct
    pageframe`); `fork()` shares a table that has only private pages
    (directory entries read-only, with a software bit), and still copies one
    that has pages of file mappings, so that the filesystems' code, which
    changes other processes' tables in paths that cannot fail, is not
    touched;
  - one function through which every writer of a user entry gets a private
    table (the write fault first, in the same fault as the page's own
    copy);
  - `pdir_destroy()` only drops the count of a table that others use.
  - New failure points, in the class of the page copy at fault time: the
    table copy at fault time; `munmap()` and a shrinking `brk()` in a table
    shared with a live relative. P11 will have to count one page per shared
    table.
- Measured before (i386, release build, KVM): fork + exit + wait takes
  13.9 us for a small process, 49.6 us with 16 MB of private memory and
  156 us with 64 MB; cloning and destroying the tables is 25%, 73% and 88%
  of it. A small process writes in every one of its two or three tables at
  each fork, so the gain is for the large ones.
- Done on 2026-12-24, on i386: `5aa2991f2`, `de183b3b0`, `d107b7674`, `5e26b933a`,
  `18cef68f8` (the review, P12, "A fork() that shares the page tables", has
  the description and the full table).
  - Measured after: fork + exit + wait takes 14.2 us for a small process
    (+2.4%, within what a change of code layout does), 14.7 us with 16 MB
    (-70%) and 15.7 us with 64 MB (-90%); when the child writes one byte,
    24.1 and 24.9 us.
  - Where the code differs from the design: the pages of anonymous
    mappings were already left to `pdir_destroy()` at exit, and what cost
    time was giving each range back to the mmap heap right before
    destroying it (removed, on both architectures); a file mapped with no
    page yet can sit in a shared table, so its first fault takes the
    private table before calling the filesystem; `user_prepare_range()`
    can return `-ENOMEM`.
  - Left: the first table of a program is still copied, as its text is a
    file mapping (one that no filesystem changes in another process, so it
    could be shared); `munmap()` of a whole shared table copies it and
    then empties it.
  - The owner on the new failure points (2026-12-24): fork() has to count
    the memory that its copies can need and reserve it in one step; an
    entry of `TODO.md`, for when the accounting of P11 exists.

## No swap; the page cache is for regular processes only

The owner's statements of 2026-12-23, recorded with their consequences in
P12 and in the constraints of the review:

- Tilck will never support swap.
- There are two kinds of processes, regular ones and hard real-time ones;
  no soft real time. A hard real-time process is very limited: its ELF
  binary must live in ramfs, it can never take a page fault that does I/O,
  and it declares upfront its share of the CPU, allocated by hard
  partitioning. A bound on how long its regular I/O may block is an idea
  he is not sure about; if added, it limits the real-time processes only.
- Even a page cache brings indeterminism and complexity. It is accepted
  because it is useful to the regular processes, so that third-party
  software can run without real-time expectations.
- The page cache will have a limited memory dedicated to it, so eviction is
  necessary every time a new page or block is to be cached and there is no
  room for it. The cache must hold both the blocks and the pages, which
  allows memory-mapping without duplication; that will be the complex part.
  Not to be designed now.

## Arbitrary-sized allocations, in particular of user virtual memory

- kmalloc allocates only powers of two, and getting an allocation that ends
  at a page boundary takes various tricks. For user virtual memory this is
  a mess today.
- A general-purpose allocator for the user virtual address space would help
  a lot: it must hand out ranges of any size.
- Related in the review: F-M5 (the mmap area has two owners: the list of
  mappings and a per-process kmalloc heap that hands out addresses) and P10
  (the address-space map).

## Related items already recorded elsewhere

- P10 in the review: the address-space map (a tree in place of the list,
  flags, `prot` as the source of the page-table flags, an address-space
  lock, the inode as the backing object).
- The defects of the review that were in this area are fixed: D-8 (the ramfs
  block tree was used without a common lock by `read()` and the fault
  handler), D-29 to D-32 (ramfs `mmap`), D-33 (the fault handler's panics
  when memory ran out).
- `docs/plans/realtime-roadmap.md`: the admission step that populates and
  locks a task's memory.
- A user task still carries one page, `misc_buf`, that the I/O cursor work
  could not remove: the scratch page of `execve()` and of path lookup.
- The FPU save area is allocated in the fault of a task's first FPU
  instruction, unless `FORK_NO_COW` is set.
