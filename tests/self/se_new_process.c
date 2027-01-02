/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/atomics.h>

#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/self_tests.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/process.h>
#include <tilck/kernel/process_int.h>
#include <tilck/kernel/process_mm.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/kmalloc_debug.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/fs/vfs.h>

#include <fcntl.h>         // system header

/* What the parent has: a new process that fails to be created leaves it */
struct parent_state {

    struct mappings_info *mi;
    u32 mappings;
    u32 exe_mappings;
    int exe_refs;
    u32 file_mappings;
    int file_refs;
    int cwd_fs_refs;
    size_t used_mem;
};

/*
 * The mappings of a file, in the list that its inode would keep: two of the
 * parent, for the time of the test, and those of the child that a fork() is
 * creating, which leave the list if it fails. Each one has a reference to the
 * open file.
 */
static struct list file_mappings = STATIC_LIST_INIT(file_mappings);

static void mapped_file_unregister(struct user_mapping *um)
{
    list_remove(&um->inode_node);
    list_node_init(&um->inode_node);
}

/* An open file that does just that: nobody reads it, nor maps it */
static const struct file_ops mapped_file_ops = {
    .unregister_mapping = mapped_file_unregister,
};

static struct fs_handle_base mapped_file = { .fops = &mapped_file_ops };

static int get_mapped_file_refs(void)
{
    return get_ref_count(&mapped_file);
}

static int get_exe_refs(struct process *pi)
{
    struct fs_handle_base *const exe = pi->mi->exe;
    return get_ref_count(exe);
}

static void get_parent_state(struct process *pi, struct parent_state *s)
{
    struct user_mapping *um;

    *s = (struct parent_state) {
        .mi = pi->mi,
        .exe_refs = get_exe_refs(pi),
        .file_refs = get_mapped_file_refs(),
        .cwd_fs_refs = get_ref_count(pi->cwd.fs),
        .used_mem = debug_kmalloc_get_used_mem(),
    };

    list_for_each_ro(um, &pi->mi->mappings, pi_node) {
        VERIFY(um->mi == pi->mi);
        s->mappings++;
        s->exe_mappings += um->h == pi->mi->exe;
    }

    list_for_each_ro(um, &file_mappings, inode_node) {
        VERIFY(um->mi == pi->mi);
        s->file_mappings++;
    }
}

static void
check_parent_state(struct process *pi, const struct parent_state *expected)
{
    struct parent_state s;

    get_parent_state(pi, &s);
    VERIFY(s.mi == expected->mi);
    VERIFY(s.mappings == expected->mappings);
    VERIFY(s.exe_mappings == expected->exe_mappings);
    VERIFY(s.exe_refs == expected->exe_refs);
    VERIFY(s.file_mappings == expected->file_mappings);
    VERIFY(s.file_refs == expected->file_refs);
    VERIFY(s.cwd_fs_refs == expected->cwd_fs_refs);
    VERIFY(s.used_mem == expected->used_mem);
}

/* Destroys a process that never ran, leaving its page directory */
static void destroy_new_process(struct task *ti)
{
    struct process *const pi = ti->pi;

    if (pi->vforked)
        vforked_child_transfer_dispose_mi(pi);

    process_free_mappings_info(pi);
    atomic_store(&ti->state, TASK_STATE_ZOMBIE);
    free_common_task_allocs(ti);
    free_task(ti);
}

/*
 * Makes each allocation of allocate_new_process() fail in turn, until it
 * succeeds. Returns the number of times it failed.
 */
static u32 new_process_fail_each_alloc(struct task *parent, pdir_t *pdir)
{
    struct process *const parent_pi = parent->pi;
    struct parent_state state;
    struct task *ti;
    u32 count = 0;
    int new_refs;
    int new_exe_refs;

    get_parent_state(parent_pi, &state);

    while (true) {

        debug_kmalloc_inject_fail(count, 0 /* min_size */);

        if ((ti = allocate_new_process(parent, create_new_pid(), pdir)))
            break;

        check_parent_state(parent_pi, &state);
        count++;
    }

    /* The failure is still armed, for the first allocation from now on */
    VERIFY(kmalloc(1) == NULL);

    new_refs = get_mapped_file_refs() - state.file_refs;
    new_exe_refs = get_exe_refs(parent_pi) - state.exe_refs;

    if (ti->pi->vforked) {

        /* It has nothing of its own: the address space is its parent's */
        VERIFY(new_refs == 0);
        VERIFY(new_exe_refs == 0);

    } else {

        /* One for the file of the program, and one for each mapping of it */
        VERIFY(new_refs == (int)state.file_mappings);
        VERIFY(new_exe_refs == 1 + (int)state.exe_mappings);
    }

    destroy_new_process(ti);
    check_parent_state(parent_pi, &state);
    return count;
}

static void run_with_file_mappings(struct task *parent, u32 *fork, u32 *vfork)
{
    struct process *const pi = parent->pi;
    struct user_mapping *um[2];

    for (u32 i = 0; i < ARRAY_SIZE(um); i++) {

        /*
         * Nothing looks at what it maps, nor where: only at the two lists and
         * at the count of the open file.
         */
        um[i] = new_user_mapping(pi->mi, USER_MAPPING_MMAP,
                                 &mapped_file, NULL, PAGE_SIZE, 0, 0);
        VERIFY(um[i] != NULL);
        list_add_tail(&file_mappings, &um[i]->inode_node);
    }

    VERIFY(get_mapped_file_refs() == 1 + ARRAY_SIZE(um));

    /* Any page directory but the parent's: nothing looks into it */
    *fork = new_process_fail_each_alloc(parent, get_kernel_pdir());

    /* The parent's one: this is how a vfork()-ed process is told */
    *vfork = new_process_fail_each_alloc(parent, pi->pdir);

    for (u32 i = 0; i < ARRAY_SIZE(um); i++) {
        process_remove_user_mapping(um[i]);
        free_user_mapping(um[i]);
    }

    VERIFY(get_mapped_file_refs() == 1);
}

/*
 * A fork() or a vfork() that runs out of memory while it creates the process
 * object, at any point, leaves the parent as it was and no memory allocated.
 * The parent is the process that runs this test, which has to go on after it.
 *
 * With the interrupts disabled, as nothing else must allocate memory: neither
 * take the failure meant for the new process, nor change the amount in use.
 */
void selftest_new_process_oom(void)
{
    struct task *const parent = se_get_user_task();
    u32 fork, vfork;
    ulong var;

    if (!DEBUG_CHECKS) {
        printk("new_process_oom: needs DEBUG_CHECKS=1 for kmalloc failures\n");
        se_regular_end();
        return;
    }

    retain_obj(&mapped_file);        /* our reference: nobody closes it */
    disable_preemption();
    disable_interrupts(&var);
    {
        run_with_file_mappings(parent, &fork, &vfork);
    }
    enable_interrupts(&var);
    enable_preemption();
    release_obj(&mapped_file);

    printk("fork(): %u failures\n", fork);
    printk("vfork(): %u failures\n", vfork);
    se_regular_end();
}

REGISTER_SELF_TEST(new_process_oom, se_short, &selftest_new_process_oom)

/*
 * Makes each allocation of allocate_new_thread() fail in turn, until it
 * succeeds. Returns the number of times it failed.
 */
static u32 new_thread_fail_each_alloc(void)
{
    const size_t used_mem = debug_kmalloc_get_used_mem();
    struct process *const pi = kernel_process->pi;
    struct task *ti;
    u32 count = 0;

    while (true) {

        debug_kmalloc_inject_fail(count, 0 /* min_size */);

        if ((ti = allocate_new_thread(pi, create_new_kernel_tid(), true)))
            break;

        VERIFY(debug_kmalloc_get_used_mem() == used_mem);
        count++;
    }

    /* The failure is still armed, for the first allocation from now on */
    VERIFY(kmalloc(1) == NULL);

    /* It never ran */
    atomic_store(&ti->state, TASK_STATE_ZOMBIE);
    free_common_task_allocs(ti);
    free_task(ti);
    VERIFY(debug_kmalloc_get_used_mem() == used_mem);
    return count;
}

static void new_thread_never_runs(void *unused)
{
    NOT_REACHED();
}

/* A kthread_create() that fails leaves the preemption as it was */
static void new_thread_check_preemption(void)
{
    const int count = get_preempt_disable_count();

    debug_kmalloc_inject_fail(0, 0 /* min_size */);
    VERIFY(kthread_create(&new_thread_never_runs, 0, NULL) == -ENOMEM);
    VERIFY(get_preempt_disable_count() == count);
}

/* The same for a kernel thread that is created with its I/O buffers */
void selftest_new_thread_oom(void)
{
    ulong var;
    u32 count;

    if (!DEBUG_CHECKS) {
        printk("new_thread_oom: needs DEBUG_CHECKS=1 for kmalloc failures\n");
        se_regular_end();
        return;
    }

    disable_preemption();
    disable_interrupts(&var);
    {
        count = new_thread_fail_each_alloc();
        new_thread_check_preemption();
    }
    enable_interrupts(&var);
    enable_preemption();

    printk("allocate_new_thread(): %u failures\n", count);
    se_regular_end();
}

REGISTER_SELF_TEST(new_thread_oom, se_short, &selftest_new_thread_oom)
