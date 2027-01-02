# Tilck's roadmap

One page with the whole direction of the project. Each area says where
Tilck is, where it is going, and which file has the details: this file holds
references, not designs.

**The rule it serves.** A design decision has to make sense now and also
years from now, when Tilck is a real-time multi-kernel that runs on several
more architectures, with real storage and networking. Before proposing an
abstraction or an interface, read the areas it touches.

**Keeping it current.** A new plan file gets a line here. A direction that
changes is changed here in the same commit. Where an area has no plan file,
this file says so, with the source of what is known.

## Where Tilck is going

From `README.md`, "Future plans", and the owner's statements recorded in the
files below.

- Embedded systems that need a fully deterministic, very low-latency system:
  the gap between Embedded Linux and the real-time operating systems.
- Small: it boots and runs in 3 MB of memory today, and boot time is counted
  in milliseconds (`CLAUDE.md`, "Boot time and runtime latency are
  non-negotiable").
- Compatible with Linux at the binary level as a convenience, to run
  existing programs. It is not a rewrite of Linux and must not become one;
  not a desktop system.

## What holds for good

Decisions that every area below is designed under.

- **No SMP.** More than one CPU means one instance of Tilck per CPU:
  `multi-kernel.md`.
- **Two kinds of processes, and no soft real time.** Regular ones, and hard
  real-time ones with strict limits (their program in ramfs, no page fault
  that does I/O, a declared share of the CPU): `realtime-roadmap.md` and the
  constraints of `storage-stack-review.html`.
- **No swap.** The same constraints, and `memory-management-todo.md`.
- **Minimal and obviously correct, before fast.** A system call fails
  upfront or not at all; no layers of caches and deferred work that make the
  system unpredictable. The constraints of `storage-stack-review.html`.
- **A difference from Linux that a program can see needs a design reason.**
  The same place.
- **Original code under BSD-2-Clause.** `CLAUDE.md`, "Originality and
  licensing".

## The areas

### Real time

- Today: a fair scheduler; no real-time class.
- Direction: a hard real-time class with admission control and analytical
  bounds, and an audit of every section with interrupts or preemption off.
- Details: `realtime-roadmap.md`. The scheduler as it is: `docs/scheduler.md`.
  Every section with the preemption off, and what each one guards:
  `preemption-disabled-study.html`. They will become instances of one lock
  type, `preempt_lock`, and then real locks where that is possible.
  What the interrupt handlers share with the tasks has a lock of its own kind,
  `irq_lock`: `irq-locks.html`, with the places where a lock does not fit.
  One order for all the locks, checked in debug builds: `lock-ranking.html`.
  The first sections that became real locks (the tracer's filter, `brk()`,
  `mmap()`), commit by commit: `sleeping-locks-review.html`.

### More than one CPU

- Today: one CPU.
- Direction: a real-time multi-kernel; a thin layer for the hardware that
  cannot be partitioned; communication between instances; each instance
  watched by the others and rebootable on its own.
- Details: `multi-kernel.md` (a draft of ideas; years away).

### Threads in user programs

- Today: a process has one thread. The kernel has its own threads.
- Direction: threads for user programs, with pthreads on top, soon (the
  owner, 2026-12-27). The threads of a process share its address space and
  its table of descriptors, and so every open file behind it: what is
  designed now for a process's descriptors, mappings and signals has to
  hold when two of its threads use them at the same time, on one CPU, with
  preemption.
- Details: no plan file yet. The shared open-file object
  (`shared-open-file.md`) is the first design made with it in mind: a
  system call holds a reference to the handle it uses, which is what lets
  one thread close a descriptor while another is blocked on it.

### Storage and filesystems

- Today: ramfs, a read-only FAT32 over the RAM disk, devfs, sysfs; no block
  layer, no page cache, no mounting of devices. The I/O path makes one copy
  (P1, done). An open file is one object, shared by the duplicates of its
  descriptor, by its mappings and by the system calls that use it (P2, done).
- Direction: an inode owned by the VFS, a locking model with levels chosen
  by each filesystem, a page cache with a limited memory of its own that
  holds both blocks and pages, a block layer, FAT32 on a real device,
  mounting, file locks. From `README.md`: a few filesystems in the kernel
  (FAT32, maybe ext2), not every kind of block device, FUSE to be
  considered. A network filesystem may be supported.
- Direction, added on 2026-12-25: FAT16/32 with create and write, tested on
  Linux through a tool of our own; block devices in memory that are
  created, partitioned, formatted and mounted from Tilck, before any real
  disk; and filesystems that reach their blocks through an interface that
  works with no page cache at all, for a device or for a whole build.
- Details: `storage-stack-review.html` (findings, proposals P1 to P12, the
  open defects, the order of the phases, the open questions).
  `fat-and-block-devices.md` is the study of the FAT code and the first
  shape of that interface.
  `io-cursor-plan.md` is P1's plan and the log of that work;
  `shared-open-file.md` is P2's: the design, decided on 2026-12-27, and
  the log of that work, done on 2026-12-29;
  `session-handoff.md` says where it stands.

### Memory management

- Today: a buddy-style kmalloc with several heaps, a ref-count per page
  frame, a list of mappings per process.
- Direction: a descriptor per page frame (P12), an address-space map (P10),
  memory commitment so that no fault can fail (P11), an allocator that
  counts whole pages.
- Details: `memory-management-todo.md` (the owner's notes) and P10 to P12 in
  `storage-stack-review.html`.

### Architectures

- Today: i386 (the best supported one), riscv64, x86_64 (builds; it does
  not run user programs yet).
- The tiers, as the owner set them on 2026-12-24. First tier: aarch64
  (first of all, though the port does not exist yet) and x86_64. Second
  tier, for now: riscv64 and i386. i386 came first for the owner's personal
  reasons, and is the best supported today; the order above is where the
  project is going, as Tilck is for embedded systems, where ARM is the most
  widespread. 32-bit ARM comes after aarch64.
- What it means for a design: it has to fit aarch64 and x86_64 first. An
  optimization may be done on x86 only and left as a TODO for riscv64 (the
  fork() that shares the page tables is the first case).
- Direction beyond that: CPUs without an MMU (`README.md`; restated by the
  owner on 2026-12-25). Tilck is to scale from the Cortex-R kind, with a
  few MB of RAM and no virtual memory, up to the Cortex-A kind with a few
  GB. The CPUs with an MMU are the first class for now; the others come
  later. What it means for a design today: virtual memory is not to be an
  assumption that can never be removed. Without it there is no memory
  mapping of files, and a filesystem works with its block equal to the
  device's block, always with direct I/O.
- A milestone named in `README.md`: networking and storage on one specific
  board, such as a Raspberry Pi 3 or 4, after the port to ARM64.
- Details: no plan file yet.

### Booting

- Today: Tilck's own BIOS and UEFI loaders on x86, U-Boot on riscv64; the
  kernel is entered by multiboot 1 on x86 and by the Linux `Image`
  convention on riscv64, and its internal boot-info format is the multiboot
  info. QEMU's `-kernel` and `-append` work on every architecture (on
  x86_64, as far as that port goes), and the test runners boot that way by
  default or through the loaders.
- Direction, not decided: a boot-info structure owned by the kernel, the
  Linux x86 protocol, Tilck as an EFI application.
- Details: `direct-boot.md` (the plan, done), `boot-protocols-study.md` and
  `boot-protocols.html` (the study behind it).

### Networking

- Today: none.
- Direction, from `README.md`: basic support, perhaps UDP and IP only at
  first, on a limited set of network cards.
- Details: no plan file yet.

### Security

- Today: no security model, on purpose. There is only root, and every program
  can use what the kernel has for debugging.
- What comes first is isolation, reliability and latency (the owner,
  2027-01-01). A program that can stop the kernel or break another program is a
  defect of those, and it gets fixed. Who may use a facility is not a question
  for now.
- Direction: security becomes a project of its own only years from now, and it
  will be very different from the one of a server OS. Tilck is a real-time OS
  for deeply embedded systems, with no access from outside. It will run on
  application-class systems as well, so some minimal considerations may be
  worth it, but after networking, ssh and the like. Even then, many of the holes
  will be closed by compile-time options: what a product doesn't need is not in
  its kernel.
- Details: no plan file yet.

### Drivers and hardware

- Today: a flat registry of drivers with no notion of a device or of a bus
  (noted in the last section of `storage-stack-review.html`); ACPI through
  ACPICA.
- Direction: not written down. Block devices, partitions, the multi-kernel's
  thin layer and the soft reboot will all ask for an owner per device.
- Details: no plan file yet.

### The console and the terminal

- Today: reworked in 2026 (line editing, then the write path as step 0 of
  P1).
- Details: `tty-canonical-editing-redesign.md` and `io-cursor-plan.md`; the
  debug panel's port to user space: `dp-feature-spec.md`.
- The input side of the tty (how a typed byte is taken, the line being
  typed, what a reader gets and how it sleeps): redesigned and built on
  2026-12-28 and 29, `tty-input-design.md`; to read it, with diagrams and the
  code of before next to the new one: `tty-input-redesign.html`. Its rule:
  input never waits for output.
- Job control, as on Linux (stop signals, orphaned groups, the terminal's
  rules for the background, BusyBox's shell built with it): in progress
  since 2026-12-24, `job-control.md`; what Linux does, measured:
  `job-control-linux-reference.md`.
- Two proposals under discussion, not decided: a stop signal that acts at
  once, also in the middle of a system call, `sigstop.html`; and after that
  one, SA_RESTART, `syscall-restart.html`.

### Debugging on the machine itself

- Today: a debugger in the kernel, with a few commands, after a panic and on a
  running system (`docs/debugging.md`, "Tilck's own debugger"); the debug panel
  `dp` and the syscall tracer, in user space.
- Direction, proposed and not decided: the list of the tasks with what each one
  waits for, the backtrace of any task, and a way to get in when the system does
  not answer. For the physical machines, where no GDB can be connected.
- Details: `panic-and-debugger.html`, the page to read, and
  `debugger-design.md`, the specification.

### The toolchain and the package manager

- Today: `toolchain5`, built by the Ruby package manager.
- Direction: a portable host stack, a tree that can be relocated, a schema
  meant to last ten years.
- Details: `docs/package_manager.md` (the reference), `toolchain5.md`,
  `portable-host-stack.md`, `pkgmgr-schema-longevity-review.md`,
  `pkgmgr-functional-core.md`, `pkgmgr-correctness-proof.md`,
  `pkgmgr-rebuild-triggers-review.md` (when a rebuild is asked for with no
  need, and when one is needed and not asked for),
  `pkgmgr-build-env-macos-handoff.md` (how the fixed environment of a
  build is validated on a Mac),
  `pkgmgr-ci-in-five-minutes.md`, `library-abi-stability-report.md` with
  `research/`, `gnuefi-arch-asymmetry.md`.

### Tests and CI

- Today: unit tests, kernel selftests, system tests and interactive tests,
  on GitHub Actions for three architectures.
- Details: `docs/testing.md` (the reference),
  `azure-to-github-actions-migration.md`, `interactive-tests-qmp.md`,
  `unit-tests-in-run-all-tests.md`, `coverage-viewer-plan.md` with
  `coverage-viewer-feature-spec.md`.

### Source style

- Details: `docs/contributing.md` (the reference), `indent-4-spaces.md`
  with `indent-4-spaces-followups.md`, `python-style.md`.

## Work that was put off

`TODO.md`: entries decided to be done later, each with enough to pick it up.

## The order of work

The owner's order, said on 2026-12-22: known defects before any new
architecture. Inside an area the order is in its own file; for the storage
work it is the section "Roadmap" of `storage-stack-review.html`.
