# Tilck on more than one CPU: a real-time multi-kernel (draft)

**Status:** a draft of ideas, written on 2026-12-23 from the project owner's
statements of that day. Nothing here is designed and nothing is decided
beyond the first section. The work is years away. The file exists so that
the design decisions taken today do not close this road: read it before
proposing anything that touches CPUs, locking, atomics, memory ownership or
the ownership of hardware.

## What is decided

- **No SMP, ever.** "A regular SMP support for Tilck like Linux and the
  other modern OSs do is off the table."
- **More than one CPU means a multi-kernel.** "The grand vision is Tilck
  supporting multiple-CPUs as an RT multi-kernel rather than SMP. So, most
  of the OS will run completely independently on each CPU with a
  hard-partitioning for the memory, but there will be a thin layer managing
  the hardware that cannot be partitioned that will be used by all the CPUs,
  plus there will be a way for the various instances of the OS to
  communicate."

So one instance of Tilck runs on each CPU. An instance is a one-CPU kernel,
as Tilck is today, and nearly all of the kernel's state stays the state of
one CPU for good.

## The parts, as the owner described them

- **The instances.** Independent kernels, one per CPU, each with its own
  part of the memory.
- **The thin layer.** It manages the hardware that cannot be partitioned,
  for all the CPUs. The goal is to keep it "as thin as possible". It needs
  a way to allocate and free memory "in the rare cases it's needed for
  hardware purposes only". It is the only place that needs locking and
  atomics that are safe between CPUs: "true SMP-safe atomics must be
  supported. Just, that will be needed in rare cases."
- **Communication between instances.** Message passing, "and probably also
  direct shared memory, so that processes can communicate efficiently". The
  owner's remark: "it won't be trivial either".
- **Watching each other.** The instances "could check each other
  periodically and quickly detect if an instance crashed and have the
  ability to reboot it".
- **Independent reboot.** "For any purpose, each instance should be
  independently rebootable, so that kernel options might be changed. So,
  we'll need to support some sort of soft reboot as well."

## What it already changed

Consequences drawn on 2026-12-23, each recorded where it belongs:

- **No design is justified by SMP.** The storage review's constraint "SMP is
  announced" was replaced, and its rule "no new `disable_preemption()` used
  as a lock" withdrawn: on one CPU a short, bounded section with preemption
  off, in which nothing sleeps, is a correct lock. See
  `storage-stack-review.html`, the constraints and finding F-C6.
- **Two kinds of atomics.** Most guard the state of one CPU and need no
  `lock` prefix on x86; the few that guard a structure shared between CPUs
  need the true ones. Today every atomic pays the prefix. See `TODO.md`,
  "Atomics without the `lock` prefix for the state of one CPU".
- **Locking in the filesystems.** The owner does not want one granularity
  forced on every filesystem: the VFS is to call locking functions at
  several levels, and a filesystem implements the level it chose. See P4's
  note in `storage-stack-review.html`.
- **The real-time roadmap.** A real-time task belongs to one instance and to
  its CPU. See `realtime-roadmap.md`.

## Open

- **A filesystem shared between CPUs.** The owner: "since a true NFS might
  also be supported, I think it would be natural to support also a cross-CPU
  shared filesystem and that one would require true SMP locking." Two shapes
  are on the table: shared structures under true locks, which need shared
  memory and an allocator of their own; or the shape of NFS, where one
  instance owns the filesystem and the others are its clients over the
  channel between instances, so that true locks are needed in that channel
  only. The owner on the second: "that might be better, I don't know. I'll
  think about it." Whatever is chosen, the storage and filesystem
  abstractions have to allow both.

## What to keep in mind today

This section is the architect's reading of the above, not the owner's
words. It is here to be corrected.

- **Do not justify a design by a second CPU, and do not block the thin
  layer either.** Kernel state belongs to an instance. A structure that
  could one day belong to the thin layer (the owner of a device that cannot
  be partitioned) should have one owner and a small interface, so that
  moving it does not mean finding every user.
- **An instance must not assume that it owns the machine.** Today the kernel
  takes all the memory and every device it finds. Code that receives its
  memory ranges and its devices from a description, as it already does from
  the boot loader's memory map, will need less change than code that probes
  and claims.
- **A soft reboot means that the kernel can be started again without the
  firmware.** So whatever the boot path sets up must be something that a
  running instance can set up again or hand over, and a driver needs a way
  to release its device. Tilck has neither a shutdown path for drivers nor
  a second way in.
- **The communication channel is a kernel interface like any other.**
  Message passing between instances and shared memory between processes of
  different instances will go through the same objects that the VFS and the
  memory manager define now: file handles, mappings, page frames with an
  owner (P12 in `storage-stack-review.html`).

## Not covered at all yet

How the instances are started and by whom; how the memory is divided and
whether the division can change; which hardware cannot be partitioned on
each architecture; what an instance may differ in from another (the kernel
options are meant to be changeable per instance); how a crashed instance is
told from a busy one; what a process of one instance can name in another.
