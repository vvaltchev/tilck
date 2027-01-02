/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>

/*
 * The order of the locks.
 *
 * Each lock of the kernel has a rank, that is its place in the list below: from
 * the outermost lock to the innermost one. Who creates a lock gives it the rank
 * as an argument of its init function, and the rank never changes after that,
 * with one exception: see LRANK_ASPACE_NEW.
 * When all the code follows one list, tasks cannot wait for each other in a
 * circle: no deadlock is possible. A debug build panics at the first acquire
 * against the order, even if nobody had to wait. There are three laws:
 *
 *    1. To acquire a lock, every lock held must have a LOWER rank.
 *
 *    2. A lock that counts its acquires can be acquired again by who holds it,
 *       no matter what else is held: the holder never waits for it, and its
 *       order was checked the first time. Such locks are: every preempt_lock,
 *       every irq_lock, a kmutex with KMUTEX_FL_RECURSIVE and, just for the
 *       exclusive side, a recursive rwlock_wp. For any other lock, that is a
 *       mistake.
 *
 *    3. Two locks of the same rank are never held together. There are two
 *       exceptions: see LRANK_SEVERAL, below the list, and LRANK_ACPI_IRQ.
 *
 * There are three kinds of locks, each with its part of the list:
 *
 *    - Below LRANK_BORDER: the locks that can wait, kmutex and rwlock_wp.
 *
 *    - From there on: the locks that cannot, as they just disable the
 *      preemption: preempt_lock.
 *
 *    - From LRANK_IRQ_BORDER on: the locks that disable the interrupts as well:
 *      irq_lock.
 *
 * Therefore, the first law says two more things: never acquire a lock that can
 * wait while holding one that cannot, and never acquire a preempt_lock while
 * holding an irq_lock. In the second case, printk() is the exception, because
 * it has to work with any lock held: so, the two locks used while drawing,
 * LRANK_DRAWING and LRANK_FPU_CONTEXT, can be acquired with an irq_lock held.
 *
 * What is not a lock has no rank: a piece of code with just the preemption or
 * the interrupts disabled, a kcond and a ksem, as nobody holds it.
 *
 * To add a lock, look first for the rank that it can share. If nothing but the
 * allocator and printk() is used while it's held, that's LRANK_LEAF, or
 * LRANK_IRQ_LEAF for an irq_lock, that cannot use the allocator. Otherwise, it
 * needs a new rank, with a number between the ones of its neighbours: there is
 * room between them, and the other ranks do not change.
 *
 * FREE, in the comments below, marks an order that is a choice: today, no code
 * holds that lock together with the neighbours that are named. As long as
 * that's true, it can be changed.
 */
enum lock_rank {

    /* No rank was given. That's a mistake: no lock can have it */
    LRANK_NONE            = 0,

    /*
     * -------------------- The locks that can wait --------------------
     */

    /*
     * process.fslock: the table of the descriptors and the current directory.
     * open(), chdir() and dup() hold it around everything else.
     */
    LRANK_FD_TABLE        = 500,

    /*
     * mappings_info.layout_lock: one change of an address space at a time. It's
     * held around a whole brk(), mmap() or munmap(), and fork() acquires it
     * with LRANK_FD_TABLE held. A file maps its pages with this lock held, also
     * in a page fault: so, it comes before all the locks of the file systems.
     * FREE with LRANK_OPEN_FILE: a read() prepares the memory of its caller
     * before it locks the file, see user_prepare_range().
     */
    LRANK_ASPACE_LAYOUT   = 750,

    /*
     * fs_handle_base.lock: the position in an open file. It's held around a
     * whole read() or write(). FREE with LRANK_FD_TABLE.
     */
    LRANK_OPEN_FILE       = 1000,

    /*
     * The `rwlock` of ramfs_data, devfs_data and sysfs_data: the tree of the
     * names. A path walk holds it. There is one rank for all the file systems,
     * as two of them are never locked together.
     */
    LRANK_FS              = 1500,

    /*
     * mp_mutex: the table of the mount points. Every path walk acquires it
     * while it holds the lock of a file system.
     */
    LRANK_MOUNTS          = 2000,

    /*
     * ramfs_inode.rwlock: the contents and the size of a file. It's acquired
     * with any of the first three held. FREE with LRANK_MOUNTS.
     */
    LRANK_INODE           = 2500,

    /*
     * pipe.mutex: the buffer and the two ends of a pipe. FREE with all the
     * locks that can wait: it's here because, as LRANK_INODE, it guards the
     * contents of an object.
     */
    LRANK_PIPE            = 3000,

    /*
     * The `write_lock` of vterm and sterm: a whole write on a terminal, as what
     * two programs write must not be mixed. FREE with all the locks that can
     * wait: it's here for the same reason as LRANK_PIPE.
     */
    LRANK_TERM_WRITE      = 3500,

    /*
     * sysfs_data.buf_lock: the buffers of the open files of sysfs. It's
     * acquired with any of the first four held, by open(), read(), write() and
     * sync(). The functions that get and set a property run with it held.
     */
    LRANK_SYSFS_BUF       = 4000,

    /*
     * The mutexes of ACPICA. To read the file of a battery, sysfs gets there
     * with LRANK_SYSFS_BUF held. They have an order of their own, that is up to
     * ACPICA, and for us they are semaphores: see AcpiOsWaitSemaphore().
     */
    LRANK_ACPI            = 4500,

    /*
     * traced_syscalls_set_lock and i8042_mutex: one small thing each. It's the
     * rank of all the mutexes that need no other lock that can wait inside, as
     * LRANK_LEAF is for the locks that cannot wait. A new small mutex comes
     * here.
     */
    LRANK_LEAF_MUTEX      = 4700,

    /*
     * rwlock_wp.m: the state of a rwlock_wp. Both to acquire and to release
     * such a lock take it, for a few instructions, with any of the above held.
     * As nothing is acquired inside, it has to be the last one that can wait.
     */
    LRANK_RWLOCK_STATE    = 4900,

    /*
     * ------------------- The locks that cannot wait -------------------
     */

    /*
     * kb_devices_lock: the list of the keyboards. Who registers a handler of
     * the keys gives it to each keyboard inside.
     */
    LRANK_KB_DEVICES      = 5050,

    /*
     * keypress_handlers_lock, in the driver of a keyboard: the handlers of its
     * keys. They run with it held, and the one of the terminals acquires the
     * next two.
     */
    LRANK_KB_HANDLERS     = 5100,

    /*
     * tty.tty_lock: the input, the settings and the session of a terminal.
     * Ctrl+C, TIOCSCTTY, TIOCNOTTY and TIOCSPGRP look for the tasks inside.
     */
    LRANK_TTY             = 5200,

    /*
     * curr_tty_lock: which terminal is on the screen. ALT + Fn is a key for a
     * terminal, handled with its LRANK_TTY held, and puts another one there.
     * FREE with the next one.
     */
    LRANK_CURR_TTY        = 5500,

    /*
     * tasks_lock: the table of the tasks and their family ties. Who sends a
     * signal looks for the task, and then acquires its LRANK_SIGNALS.
     */
    LRANK_TASKS           = 5800,

    /*
     * process.signals_lock: the signals of a process. A signal that stops or
     * kills a process is told to its parent, with another signal: this is the
     * exception to the third law.
     */
    LRANK_SIGNALS         = 6100,

    /*
     * ramfs_inode.blocks_lock: the blocks of a file, its size, and who maps
     * them. FREE with the ones above.
     */
    LRANK_FILE_BLOCKS     = 6400,

    /*
     * mappings_info.aspace_lock: the pages of an address space, one step at a
     * time. It comes after the lock of the file, because a change of the file
     * changes the pages of every address space that maps it, one after the
     * other.
     */
    LRANK_ASPACE          = 6700,

    /*
     * The same lock, of an address space that a fork() is still filling. Each
     * step of the copy needs this one and the LRANK_ASPACE of the original. In
     * the end, when nobody has it, duplicate_address_space() gives it the rank
     * that all the others have.
     */
    LRANK_ASPACE_NEW      = 6850,

    /*
     * shared_ptables_lock (i386): the page tables that two processes share
     * after a fork(). To change a page table acquires it, with LRANK_ASPACE
     * held or not.
     */
    LRANK_SHARED_PTABLES  = 7000,

    /*
     * mnt_fs.pss_tree_lock: the files in use as a program, or for writing. FREE
     * with the four above.
     */
    LRANK_PSS_TREE        = 7300,

    /*
     * hi_vmem_lock: the heap of the high virtual addresses. The stack of a new
     * task comes from there, with LRANK_TASKS held.
     */
    LRANK_HI_VMEM         = 7900,

    /*
     * devfs_mtime_lock, sysfs_mtime_lock, all_pipes_lock and the owner_lock of
     * sb16: one small thing each. It's the rank of all the locks that need
     * nothing inside but the next three. A new small lock comes here.
     */
    LRANK_LEAF            = 8500,

    /*
     * kmalloc_lock: the heaps. Nearly all of the above allocate memory while
     * they are held, and so does the handler of the page faults.
     */
    LRANK_KMALLOC         = 9000,

    /*
     * drawing_lock: who draws on a terminal, printk() included. It comes after
     * the allocator because printk() has to work with any lock held, but the
     * next one. Therefore, nothing can be allocated while drawing.
     */
    LRANK_DRAWING         = 9500,

    /*
     * fpu_context_lock: the FPU registers, while the kernel uses them. The
     * frame buffer copies its lines with them, while drawing. Nothing comes
     * inside: it's the only preempt_lock under which printk() cannot be used.
     */
    LRANK_FPU_CONTEXT     = 10000,

    /*
     * ----------- The locks that keep the interrupt handlers out -----------
     */

    /*
     * The spinlocks of ACPICA. It holds them around calls to our functions: the
     * one that runs a job, for example. Their order is up to ACPICA, and all of
     * them have this rank: this is the second exception to the third law.
     */
    LRANK_ACPI_IRQ        = 11000,

    /*
     * acpi_heap_lock: the heap of ACPICA, and the list of what it frees where
     * kfree() cannot be used. FREE with its next neighbours.
     */
    LRANK_ACPI_HEAP       = 11300,

    /*
     * irq_handlers_lock: who handles each interrupt. The last handler that goes
     * away masks the interrupt, with LRANK_IRQ_LEAF.
     */
    LRANK_IRQ_HANDLERS    = 11600,

    /*
     * wth_sleep_lock: a worker thread that has no jobs goes to sleep. It looks
     * at the timers inside, changes its state and wakes up who waits for it.
     */
    LRANK_WTH_SLEEP       = 12000,

    /*
     * timers_lock: the tree of the timers. The one that ends the sleep of a
     * task does it with this lock held.
     */
    LRANK_TIMERS          = 12500,

    /*
     * sched_lock: the state of the tasks, the tree of the ones that are ready
     * to run and the time that each has used.
     */
    LRANK_SCHED           = 13000,

    /*
     * The registers of the interrupt controllers, the stack for the entry in
     * the kernel and the like: one small thing each, often a device. It's the
     * rank of all the irq_locks that need nothing inside but the next two. A
     * new one comes here.
     */
    LRANK_IRQ_LEAF        = 14000,

    /*
     * tracing_rb_lock: the buffer of the traced events. What printk() prints
     * goes there too: so, printk() cannot be used while it's held.
     */
    LRANK_TRACING         = 14500,

    /*
     * time_lock: the clock. The time is read everywhere, so nothing comes
     * inside. Not even printk(), which puts the time in front of a message.
     */
    LRANK_TIME            = 15000,

    /*
     * Out of the list: not checked, and nobody knows that it's held. It's ONLY
     * for the locks of the tests, that have to break the laws.
     */
    LRANK_UNCHECKED       = 0xffff,
};

/* From here on, the locks that cannot wait. It's not a rank */
#define LRANK_BORDER                                        5000

/* From here on, the locks that disable the interrupts. It's not a rank */
#define LRANK_IRQ_BORDER                                   10500

/*
 * The exception to the third law: several locks of the rank LRANK_SEVERAL can
 * be held together, as long as a lock of the rank LRANK_SEVERAL_UNDER is held.
 * The order among them does not matter, because the second lock keeps two such
 * groups apart.
 */
#define LRANK_SEVERAL                              LRANK_SIGNALS
#define LRANK_SEVERAL_UNDER                          LRANK_TASKS

/* How many locks that can wait a task can hold: see struct task */
#define LRANK_TASK_SLOTS                                       6

/*
 * What the locks call, in the debug builds: see lock_rank.c. The functions with
 * `_wait` are for the locks that can wait, held by the current task, the ones
 * with `_nowait` for the preempt_locks and the ones with `_irq` for the
 * irq_locks. A lock acquired again by who holds it calls none of them: see the
 * second law.
 */
struct task;

#if DEBUG_CHECKS

    /* Before the wait: checks the order and records the lock as held */
    void lock_rank_acquire_wait(u16 rank);

    /* For a try that has succeeded: it cannot wait, so there is no check */
    void lock_rank_acquired_by_try(u16 rank);

    /* When the lock is really released */
    void lock_rank_release_wait(u16 rank);

    /* Just the check: could the current task acquire such a lock now? */
    void lock_rank_check_wait(u16 rank);

    void lock_rank_acquire_nowait(u16 rank);
    void lock_rank_release_nowait(u16 rank);

    void lock_rank_acquire_irq(u16 rank);
    void lock_rank_release_irq(u16 rank);

    /* No irq_lock is held anymore: see irq_locks_reset() */
    void lock_rank_reset_irq(void);

    /* `ti` is a new task: it holds nothing, even if it's a copy of another */
    void lock_rank_reset_task(struct task *ti);

    /* Does the current task hold any lock, of the three kinds? */
    bool lock_rank_is_any_held(void);

    /* Called after each system call, with its function: panics if it does */
    void check_no_held_locks(void *syscall_func);

#else

    static ALWAYS_INLINE void lock_rank_acquire_wait(u16 rank) { }
    static ALWAYS_INLINE void lock_rank_acquired_by_try(u16 rank) { }
    static ALWAYS_INLINE void lock_rank_release_wait(u16 rank) { }
    static ALWAYS_INLINE void lock_rank_check_wait(u16 rank) { }
    static ALWAYS_INLINE void lock_rank_acquire_nowait(u16 rank) { }
    static ALWAYS_INLINE void lock_rank_release_nowait(u16 rank) { }
    static ALWAYS_INLINE void lock_rank_acquire_irq(u16 rank) { }
    static ALWAYS_INLINE void lock_rank_release_irq(u16 rank) { }
    static ALWAYS_INLINE void lock_rank_reset_irq(void) { }
    static ALWAYS_INLINE void lock_rank_reset_task(struct task *ti) { }
    static ALWAYS_INLINE bool lock_rank_is_any_held(void) { return false; }
    static ALWAYS_INLINE void check_no_held_locks(void *syscall_func) { }

#endif
