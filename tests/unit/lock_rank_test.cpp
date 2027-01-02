/* SPDX-License-Identifier: BSD-2-Clause */

#include <string>
#include <gtest/gtest.h>

#include "expect_panic.h"
#include "kernel_init_funcs.h"
#include "mocking.h"

extern "C" {
    #include <tilck/kernel/fs/vfs.h>
    #include <tilck/kernel/irq_lock.h>
    #include <tilck/kernel/lock_rank.h>
    #include <tilck/kernel/process.h>
    #include <tilck/kernel/process_mm.h>
    #include <tilck/kernel/process_int.h>
    #include <tilck/kernel/rwlock.h>
    #include <tilck/kernel/sched.h>
    #include <tilck/kernel/sync.h>
    #include <tilck/kernel/term.h>
    #include <tilck/kernel/test/tty_test.h>
    #include <tilck/mods/tracing.h>

    extern volatile bool __in_panic;      /* as declared by in_panic() */
    extern atomic_int_t __in_irq_count;   /* as declared by in_irq() */
}

using namespace std;
using namespace testing;

/* The unit tests have a fake kmutex: here we need the one of the kernel */
class real_kmutex : public KernelSingleton {
public:

    void kmutex_lock(struct kmutex *m) override {
        __real_kmutex_lock(m);
    }

    void kmutex_unlock(struct kmutex *m) override {
        __real_kmutex_unlock(m);
    }
};

struct mutex_of : kmutex {
    mutex_of(enum lock_rank lr, u16 fl = 0) {
        kmutex_init(this, fl, lr);
    }
};

struct rwlock_of : rwlock_wp {
    rwlock_of(enum lock_rank lr, bool recursive = false) {
        rwlock_wp_init(this, recursive, lr);
    }
};

struct plock_of : preempt_lock {
    plock_of(enum lock_rank lr) {
        preempt_lock_init(this, lr);
    }
};

struct ilock_of : irq_lock {
    ilock_of(enum lock_rank lr) {
        irq_lock_init(this, lr);
    }
};

/* Each test ends with no lock held or recorded, and the interrupts enabled */
class lock_rank_test : public Test {
protected:

    real_kmutex mutexes;

    void SetUp() override {
        if (!DEBUG_CHECKS)
            GTEST_SKIP() << "It needs DEBUG_CHECKS";
    }

    void TearDown() override {
        EXPECT_FALSE(lock_rank_is_any_held());
        EXPECT_TRUE(are_interrupts_enabled());
    }

    /* `func` acquires a lock of rank `r`, and the highest one held is `held` */
    void expect_refused(int r, int held, const function<void()> &func) {
        expect_panic(("acquiring rank " + to_string(r) +
                      " with rank " + to_string(held) + " held").c_str(), func);
    }
};

TEST_F(lock_rank_test, in_the_order_of_the_list)
{
    mutex_of fd_table(LRANK_FD_TABLE, KMUTEX_FL_RECURSIVE);
    rwlock_of fs(LRANK_FS);
    rwlock_of inode(LRANK_INODE, true);
    plock_of tasks(LRANK_TASKS);
    plock_of heaps(LRANK_KMALLOC);

    kmutex_lock(&fd_table);
    rwlock_wp_shlock(&fs);
    rwlock_wp_exlock(&inode);
    preempt_lock_acquire(&tasks);
    preempt_lock_acquire(&heaps);

    preempt_lock_release(&heaps);
    preempt_lock_release(&tasks);
    rwlock_wp_exunlock(&inode);
    rwlock_wp_shunlock(&fs);
    kmutex_unlock(&fd_table);
}

TEST_F(lock_rank_test, against_the_order)
{
    mutex_of fd_table(LRANK_FD_TABLE);
    rwlock_of fs(LRANK_FS);
    mutex_of pipe(LRANK_PIPE);
    plock_of tty(LRANK_TTY);
    plock_of tasks(LRANK_TASKS);

    kmutex_lock(&pipe);
    {
        expect_refused(500, 3000, [&]() { kmutex_lock(&fd_table); });
        expect_refused(1500, 3000, [&]() { rwlock_wp_shlock(&fs); });
        expect_refused(1500, 3000, [&]() { rwlock_wp_exlock(&fs); });
    }
    kmutex_unlock(&pipe);

    preempt_lock_acquire(&tasks);
    {
        expect_refused(5200, 5800, [&]() { preempt_lock_acquire(&tty); });
    }
    preempt_lock_release(&tasks);
}

/* The irq_locks come after all the others, and have their own order */
TEST_F(lock_rank_test, irq_locks)
{
    mutex_of pipe(LRANK_PIPE);
    plock_of tasks(LRANK_TASKS);
    ilock_of timers(LRANK_TIMERS);
    ilock_of sched(LRANK_SCHED), other_sched(LRANK_SCHED);

    kmutex_lock(&pipe);
    preempt_lock_acquire(&tasks);
    irq_lock_acquire(&timers);
    irq_lock_acquire(&sched);
    {
        irq_lock_acquire(&timers);      /* its holder can always do that */
        irq_lock_release(&timers);
        expect_refused(13000, 13000, [&]() { irq_lock_acquire(&other_sched); });
    }
    irq_lock_release(&timers);          /* not the last one acquired */
    expect_refused(12500, 13000, [&]() { irq_lock_acquire(&timers); });

    irq_lock_release(&sched);
    irq_lock_acquire(&timers);
    irq_lock_release(&timers);
    preempt_lock_release(&tasks);
    kmutex_unlock(&pipe);
}

/* Nothing that waits, and no preempt_lock, but for the two used to draw */
TEST_F(lock_rank_test, other_locks_with_an_irq_lock_held)
{
    mutex_of pipe(LRANK_PIPE);
    rwlock_of fs(LRANK_FS);
    plock_of heaps(LRANK_KMALLOC);
    plock_of drawing(LRANK_DRAWING);
    plock_of fpu(LRANK_FPU_CONTEXT);
    ilock_of sched(LRANK_SCHED);

    irq_lock_acquire(&sched);
    {
        expect_refused(3000, 13000, [&]() { kmutex_lock(&pipe); });
        expect_refused(1500, 13000, [&]() { rwlock_wp_shlock(&fs); });
        expect_refused(9000, 13000, [&]() { preempt_lock_acquire(&heaps); });

        preempt_lock_acquire(&drawing);
        preempt_lock_acquire(&fpu);
        preempt_lock_release(&fpu);
        preempt_lock_release(&drawing);
    }
    irq_lock_release(&sched);
}

/* Never wait with a preempt_lock held, whatever the mutexes held are */
TEST_F(lock_rank_test, a_wait_with_a_preempt_lock_held)
{
    mutex_of fd_table(LRANK_FD_TABLE);
    mutex_of pipe(LRANK_PIPE);
    rwlock_of fs(LRANK_FS);
    plock_of tasks(LRANK_TASKS);

    kmutex_lock(&fd_table);
    preempt_lock_acquire(&tasks);
    {
        expect_refused(3000, 5800, [&]() { kmutex_lock(&pipe); });
        expect_refused(1500, 5800, [&]() { rwlock_wp_shlock(&fs); });
    }
    preempt_lock_release(&tasks);
    kmutex_unlock(&fd_table);
}

/* The record goes away with the last release, and not before */
TEST_F(lock_rank_test, a_recursive_lock_acquired_again_by_its_holder)
{
    mutex_of fd_table(LRANK_FD_TABLE, KMUTEX_FL_RECURSIVE);
    rwlock_of inode(LRANK_INODE, true);
    mutex_of pipe(LRANK_PIPE);
    plock_of tty(LRANK_TTY);
    plock_of tasks(LRANK_TASKS);

    kmutex_lock(&fd_table);
    rwlock_wp_exlock(&inode);
    kmutex_lock(&pipe);
    {
        kmutex_lock(&fd_table);
        EXPECT_TRUE(kmutex_trylock(&fd_table));
        rwlock_wp_exlock(&inode);

        preempt_lock_acquire(&tty);
        preempt_lock_acquire(&tasks);
        preempt_lock_acquire(&tty);
        preempt_lock_release(&tty);
        preempt_lock_release(&tasks);
        expect_refused(5200, 5200, [&]() {
            plock_of other_tty(LRANK_TTY);
            preempt_lock_acquire(&other_tty);
        });
        preempt_lock_release(&tty);

        rwlock_wp_exunlock(&inode);
        kmutex_unlock(&fd_table);
        kmutex_unlock(&fd_table);
    }
    kmutex_unlock(&pipe);

    expect_refused(2500, 2500, [&]() {
        rwlock_of other_inode(LRANK_INODE);
        rwlock_wp_shlock(&other_inode);
    });
    rwlock_wp_exunlock(&inode);

    expect_refused(500, 500, [&]() {
        mutex_of other_table(LRANK_FD_TABLE);
        kmutex_lock(&other_table);
    });
    kmutex_unlock(&fd_table);
}

/* The other locks: once, whatever the ranks say */
TEST_F(lock_rank_test, not_recursive_acquired_again_by_its_holder)
{
    mutex_of pipe(LRANK_PIPE);
    rwlock_of fs(LRANK_FS);
    rwlock_of inode(LRANK_INODE, true);

    kmutex_lock(&pipe);
    {
        expect_panic("!kmutex_is_curr_task_holding_lock", [&]() {
            kmutex_lock(&pipe);
        });
    }
    kmutex_unlock(&pipe);

    rwlock_wp_exlock(&fs);
    {
        expect_refused(1500, 1500, [&]() { rwlock_wp_exlock(&fs); });
        expect_refused(1500, 1500, [&]() { rwlock_wp_shlock(&fs); });
    }
    rwlock_wp_exunlock(&fs);

    /* A shared lock is never recursive */
    rwlock_wp_shlock(&inode);
    {
        expect_refused(2500, 2500, [&]() { rwlock_wp_shlock(&inode); });
        expect_refused(2500, 2500, [&]() { rwlock_wp_exlock(&inode); });
    }
    rwlock_wp_shunlock(&inode);
}

TEST_F(lock_rank_test, two_locks_of_the_same_rank)
{
    mutex_of m1(LRANK_PIPE), m2(LRANK_PIPE);
    plock_of l1(LRANK_LEAF), l2(LRANK_LEAF);

    kmutex_lock(&m1);
    {
        expect_refused(3000, 3000, [&]() { kmutex_lock(&m2); });
    }
    kmutex_unlock(&m1);

    preempt_lock_acquire(&l1);
    {
        expect_refused(8500, 8500, [&]() { preempt_lock_acquire(&l2); });
    }
    preempt_lock_release(&l1);
}

/* The exception: the signals of several processes, with the tasks' lock */
TEST_F(lock_rank_test, several_signals_locks)
{
    plock_of tasks(LRANK_TASKS);
    plock_of child(LRANK_SIGNALS), parent(LRANK_SIGNALS);
    plock_of heaps(LRANK_KMALLOC);

    preempt_lock_acquire(&tasks);
    preempt_lock_acquire(&child);
    preempt_lock_acquire(&parent);
    {
        preempt_lock_acquire(&heaps);
        {
            /* It's not an exception to the first law */
            expect_refused(6100, 9000, [&]() {
                plock_of other(LRANK_SIGNALS);
                preempt_lock_acquire(&other);
            });
        }
        preempt_lock_release(&heaps);
    }
    preempt_lock_release(&child);

    /* One of the two is still recorded */
    expect_refused(5800, 6100, [&]() {
        plock_of other_tasks(LRANK_TASKS);
        preempt_lock_acquire(&other_tasks);
    });

    preempt_lock_release(&parent);
    preempt_lock_release(&tasks);

    preempt_lock_acquire(&child);
    {
        expect_refused(6100, 6100, [&]() { preempt_lock_acquire(&parent); });
    }
    preempt_lock_release(&child);
}

/* The other exception: the spinlocks of ACPICA */
TEST_F(lock_rank_test, several_acpi_irq_locks)
{
    ilock_of l1(LRANK_ACPI_IRQ), l2(LRANK_ACPI_IRQ), l3(LRANK_ACPI_IRQ);
    ilock_of leaf(LRANK_IRQ_LEAF);

    irq_lock_acquire(&l1);
    irq_lock_acquire(&l2);
    irq_lock_acquire(&leaf);
    {
        /* It's not an exception to the first law */
        expect_refused(11000, 14000, [&]() { irq_lock_acquire(&l3); });
    }
    irq_lock_release(&leaf);
    irq_lock_release(&l1);
    irq_lock_acquire(&l3);
    irq_lock_release(&l2);
    irq_lock_release(&l3);
}

TEST_F(lock_rank_test, releases_in_another_order)
{
    mutex_of fd_table(LRANK_FD_TABLE);
    mutex_of file(LRANK_OPEN_FILE);
    rwlock_of fs(LRANK_FS);
    mutex_of pipe(LRANK_PIPE);
    plock_of tty(LRANK_TTY), tasks(LRANK_TASKS), heaps(LRANK_KMALLOC);

    kmutex_lock(&fd_table);
    rwlock_wp_shlock(&fs);
    kmutex_lock(&pipe);
    rwlock_wp_shunlock(&fs);           /* from the middle */
    expect_refused(1000, 3000, [&]() { kmutex_lock(&file); });

    kmutex_unlock(&pipe);              /* the last one */
    kmutex_lock(&file);
    kmutex_unlock(&fd_table);          /* the first one */
    expect_refused(500, 1000, [&]() { kmutex_lock(&fd_table); });
    rwlock_wp_shlock(&fs);
    rwlock_wp_shunlock(&fs);
    kmutex_unlock(&file);

    preempt_lock_acquire(&tty);
    preempt_lock_acquire(&tasks);
    preempt_lock_acquire(&heaps);
    preempt_lock_release(&tasks);
    preempt_lock_release(&tty);
    expect_refused(5800, 9000, [&]() { preempt_lock_acquire(&tasks); });
    preempt_lock_release(&heaps);
    preempt_lock_acquire(&tasks);
    preempt_lock_release(&tasks);
}

/* A try cannot wait: it's not checked, but what it gets is recorded */
TEST_F(lock_rank_test, a_try_against_the_order)
{
    mutex_of fd_table(LRANK_FD_TABLE);
    mutex_of file(LRANK_OPEN_FILE);
    mutex_of pipe(LRANK_PIPE);

    kmutex_lock(&pipe);
    EXPECT_TRUE(kmutex_trylock(&fd_table));
    expect_refused(1000, 3000, [&]() { kmutex_lock(&file); });
    kmutex_unlock(&pipe);

    expect_refused(500, 500, [&]() {
        mutex_of other_table(LRANK_FD_TABLE);
        kmutex_lock(&other_table);
    });
    kmutex_lock(&file);
    kmutex_unlock(&file);
    kmutex_unlock(&fd_table);
}

/* A lock that was never initialized, or that got a rank of the other kind */
TEST_F(lock_rank_test, not_a_rank_for_the_lock)
{
    struct preempt_lock zeros = {};
    struct irq_lock irq_zeros = {};
    mutex_of no_rank(LRANK_NONE);
    mutex_of m_leaf(LRANK_LEAF), m_sched(LRANK_SCHED);
    rwlock_of rw_leaf(LRANK_LEAF);
    plock_of l_pipe(LRANK_PIPE), l_sched(LRANK_SCHED);
    ilock_of i_pipe(LRANK_PIPE), i_fpu(LRANK_FPU_CONTEXT);

    expect_panic("0 is no rank for a preempt_lock", [&]() {
        preempt_lock_acquire(&zeros);
    });
    expect_panic("0 is no rank for a lock that can wait", [&]() {
        kmutex_lock(&no_rank);
    });
    expect_panic("0 is no rank for a lock that can wait", [&]() {
        kmutex_trylock(&no_rank);
    });
    expect_panic("8500 is no rank for a lock that can wait", [&]() {
        kmutex_lock(&m_leaf);
    });
    expect_panic("8500 is no rank for a lock that can wait", [&]() {
        rwlock_wp_shlock(&rw_leaf);
    });
    expect_panic("3000 is no rank for a preempt_lock", [&]() {
        preempt_lock_acquire(&l_pipe);
    });
    expect_panic("13000 is no rank for a lock that can wait", [&]() {
        kmutex_lock(&m_sched);
    });
    expect_panic("13000 is no rank for a preempt_lock", [&]() {
        preempt_lock_acquire(&l_sched);
    });
    expect_panic("0 is no rank for an irq_lock", [&]() {
        irq_lock_acquire(&irq_zeros);
    });
    expect_panic("3000 is no rank for an irq_lock", [&]() {
        irq_lock_acquire(&i_pipe);
    });
    expect_panic("10000 is no rank for an irq_lock", [&]() {
        irq_lock_acquire(&i_fpu);
    });
}

/* Neither checked, nor seen by who comes after */
TEST_F(lock_rank_test, unchecked)
{
    mutex_of m1(LRANK_UNCHECKED), m2(LRANK_UNCHECKED);
    mutex_of fd_table(LRANK_FD_TABLE);
    plock_of l1(LRANK_UNCHECKED), l2(LRANK_UNCHECKED);
    plock_of tty(LRANK_TTY);

    kmutex_lock(&m1);
    kmutex_lock(&fd_table);
    preempt_lock_acquire(&l1);
    preempt_lock_acquire(&tty);
    preempt_lock_acquire(&l2);
    kmutex_lock(&m2);

    kmutex_unlock(&m2);
    preempt_lock_release(&l2);
    preempt_lock_release(&tty);
    preempt_lock_release(&l1);
    kmutex_unlock(&fd_table);
    kmutex_unlock(&m1);
}

/* What the semaphores of ACPICA do: only the check */
TEST_F(lock_rank_test, check_without_a_record)
{
    mutex_of sysfs_buf(LRANK_SYSFS_BUF);
    plock_of heaps(LRANK_KMALLOC);

    kmutex_lock(&sysfs_buf);
    lock_rank_check_wait(LRANK_ACPI);
    lock_rank_check_wait(LRANK_ACPI);
    kmutex_unlock(&sysfs_buf);

    preempt_lock_acquire(&heaps);
    {
        expect_refused(4500, 9000, [&]() {
            lock_rank_check_wait(LRANK_ACPI);
        });
    }
    preempt_lock_release(&heaps);
}

/* A handler runs over what a task holds, and it leaves the record as it was */
TEST_F(lock_rank_test, in_an_interrupt_handler)
{
    plock_of tasks(LRANK_TASKS);
    plock_of fpu(LRANK_FPU_CONTEXT);
    plock_of drawing(LRANK_DRAWING);

    preempt_lock_acquire(&fpu);
    {
        atomic_store(&__in_irq_count, 1);
        {
            preempt_lock_acquire(&drawing);
            preempt_lock_release(&drawing);
        }
        atomic_store(&__in_irq_count, 0);

        expect_refused(5800, 10000, [&]() { preempt_lock_acquire(&tasks); });
    }
    preempt_lock_release(&fpu);
}

/*
 * The same for the irq_locks is checked: nothing interrupts who holds one, so
 * all the ones in the list were acquired by the handler itself.
 */
TEST_F(lock_rank_test, irq_locks_in_an_interrupt_handler)
{
    plock_of tasks(LRANK_TASKS);
    plock_of heaps(LRANK_KMALLOC);
    ilock_of timers(LRANK_TIMERS);
    ilock_of sched(LRANK_SCHED);

    preempt_lock_acquire(&heaps);
    {
        atomic_store(&__in_irq_count, 1);
        {
            preempt_lock_acquire(&tasks);
            preempt_lock_release(&tasks);

            irq_lock_acquire(&sched);
            {
                expect_refused(12500, 13000, [&]() {
                    irq_lock_acquire(&timers);
                });
                expect_refused(5800, 13000, [&]() {
                    preempt_lock_acquire(&tasks);
                });
            }
            irq_lock_release(&sched);
        }
        atomic_store(&__in_irq_count, 0);
    }
    preempt_lock_release(&heaps);
}

/* A panic prints, no matter what is held */
TEST_F(lock_rank_test, in_a_panic)
{
    mutex_of fd_table(LRANK_FD_TABLE);
    plock_of fpu(LRANK_FPU_CONTEXT);
    plock_of drawing(LRANK_DRAWING);

    preempt_lock_acquire(&fpu);
    {
        __in_panic = true;
        {
            preempt_lock_acquire(&drawing);
            lock_rank_check_wait(LRANK_ACPI);
            kmutex_lock(&fd_table);
            kmutex_unlock(&fd_table);
            preempt_lock_release(&drawing);
        }
        __in_panic = false;
    }
    preempt_lock_release(&fpu);
}

/* In a panic nothing is checked, and irq_locks_reset() forgets what was held */
TEST_F(lock_rank_test, irq_locks_in_a_panic)
{
    mutex_of pipe(LRANK_PIPE);
    plock_of tasks(LRANK_TASKS);
    ilock_of sched(LRANK_SCHED);
    ilock_of leaf(LRANK_IRQ_LEAF);
    ulong var;

    disable_interrupts(&var);
    irq_lock_acquire(&leaf);
    {
        __in_panic = true;
        {
            irq_lock_acquire(&sched);
            preempt_lock_acquire(&tasks);
            kmutex_lock(&pipe);
            kmutex_unlock(&pipe);
            preempt_lock_release(&tasks);
            irq_lock_release(&sched);
        }
        __in_panic = false;
    }
    irq_locks_reset();
    enable_interrupts(&var);

    EXPECT_FALSE(lock_rank_is_any_held());
    irq_lock_acquire(&sched);
    irq_lock_release(&sched);
}

/* A terminal that keeps what printk() draws on it */
class printk_on_a_fake_term : public KernelSingleton {
public:

    static string drawn;
    static bool drawn_with_interrupts;

    struct term_interface intf = {};
    const struct term_interface *const saved_intf = __curr_term_intf;
    const int saved_trace_lvl = tracing_get_printk_lvl();

    printk_on_a_fake_term() {

        drawn.clear();
        drawn_with_interrupts = false;

        init_kmalloc_for_tests();
        alloc_trace_printk_buf();       /* for the first flush of the ring */
        tracing_set_printk_lvl(0);      /* no trace event for the printk()s */

        intf.is_initialized = [](term *) { return true; };
        intf.write_raw = [](term *, const char *buf, size_t len, u8) {
            drawn.append(buf, len);
            drawn_with_interrupts |= are_interrupts_enabled();
        };
        __curr_term_intf = &intf;

        disable_interrupts_forced();    /* as in init_console() */
        printk_flush_ringbuf();
        enable_interrupts_forced();
    }

    ~printk_on_a_fake_term() {
        __curr_term_intf = saved_intf;
        tracing_set_printk_lvl(saved_trace_lvl);
    }

    /* The real printk(), instead of the test binary's stand-in */
    void tilck_vprintk(u32 flags, const char *fmt, va_list args) override {
        __real_tilck_vprintk(flags, fmt, args);
    }
};

string printk_on_a_fake_term::drawn;
bool printk_on_a_fake_term::drawn_with_interrupts;

/* It works, draws at once, and the interrupts stay disabled */
TEST_F(lock_rank_test, printk_with_an_irq_lock_held)
{
    printk_on_a_fake_term fake;
    ilock_of sched(LRANK_SCHED);

    irq_lock_acquire(&sched);
    {
        printk("with an irq_lock held\n");
        EXPECT_NE(fake.drawn.find("with an irq_lock held\n"), string::npos);
        EXPECT_FALSE(fake.drawn_with_interrupts);
        EXPECT_FALSE(are_interrupts_enabled());
    }
    irq_lock_release(&sched);
}

/* What is checked at the end of each system call */
TEST_F(lock_rank_test, a_system_call_that_leaves_a_lock)
{
    mutex_of fd_table(LRANK_FD_TABLE);
    plock_of tasks(LRANK_TASKS);
    ilock_of sched(LRANK_SCHED);
    int syscall_func;

    kmutex_lock(&fd_table);
    {
        expect_panic("did not release a lock of rank 500", [&]() {
            check_no_held_locks(&syscall_func);
        });
    }
    kmutex_unlock(&fd_table);

    preempt_lock_acquire(&tasks);
    {
        expect_panic("did not release a lock of rank 5800", [&]() {
            check_no_held_locks(&syscall_func);
        });
    }
    preempt_lock_release(&tasks);

    irq_lock_acquire(&sched);
    {
        expect_panic("did not release a lock of rank 13000", [&]() {
            check_no_held_locks(&syscall_func);
        });
    }
    irq_lock_release(&sched);
    check_no_held_locks(&syscall_func);
}

static int no_op_retain_inode(struct mnt_fs *, vfs_inode_ptr_t)
{
    return 0;
}

/*
 * do_fork() holds the lock of the descriptors while the child is created as a
 * copy of the parent: the child does not hold it.
 */
TEST_F(lock_rank_test, the_child_of_a_fork_holds_nothing)
{
    struct task *const prev = get_curr_task();
    struct fs_ops fsops = {};
    struct mnt_fs fs = {};
    struct task_and_process tp = {};
    struct task *const parent = &tp.main_task_obj;
    struct process *const pi = &tp.process_obj;
    struct mappings_info mi = {};
    struct task *child;
    int inode;

    init_kmalloc_for_tests();
    fsops.retain_inode = &no_op_retain_inode;
    fs.fsops = &fsops;
    parent->pi = pi;
    mi.pdir = (pdir_t *)0x1000;                 /* never accessed */
    pi->pdir = mi.pdir;
    pi->mi = &mi;
    pi->cwd.fs = &fs;
    pi->cwd.fs_path.inode = &inode;
    init_task_lists(parent);
    init_process_lists(pi);
    set_curr_task(parent);

    kmutex_lock(&pi->fslock);
    {
        child = allocate_new_process(parent, 100, pi->mi);
        ASSERT_TRUE(child != nullptr);

        set_curr_task(child);
        EXPECT_FALSE(lock_rank_is_any_held());
        set_curr_task(parent);
        EXPECT_TRUE(lock_rank_is_any_held());
    }
    kmutex_unlock(&pi->fslock);

    child->pi->mi = nullptr;           /* it's the parent's, as in a vfork() */
    free_common_task_allocs(child);
    set_curr_task(prev);
}
