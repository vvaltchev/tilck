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
  memory: that is what removes the two panics of the ramfs fault handler
  (D-33 in the review).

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
- Open defects in the review that live in this area: D-8 (the ramfs block
  tree is used without the inode lock by `mmap` and the fault handler),
  D-29 to D-32 (ramfs `mmap`), D-33 (the fault handler's panics when memory
  runs out).
- `docs/plans/realtime-roadmap.md`: the admission step that populates and
  locks a task's memory.
- A user task still carries one page, `misc_buf`, that the I/O cursor work
  could not remove: the scratch page of `execve()` and of path lookup.
- The FPU save area is allocated in the fault of a task's first FPU
  instruction, unless `FORK_NO_COW` is set.
