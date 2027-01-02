/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_mm.h>
#include <tilck_gen_headers/config_debug.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/string_util.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/switch.h>
#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/process.h>
#include <tilck/kernel/process_int.h>
#include <tilck/kernel/list.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/user.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/vdso.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/irq_lock.h>
#include <tilck/kernel/fault_resumable.h>

#if KRN_HANG_DETECTION
/*
 * Total number of context switches since boot. Single-CPU, so a plain
 * non-atomic increment is fine. Read by the hang detector in
 * sched_alive_thread() to tell "kernel is alive but nothing is making
 * progress" apart from "kernel is busy" — when the delta over an
 * interval is near zero, the watchdog assumes the system is wedged and
 * dumps every task's state. The variable is `volatile` so the compiler
 * doesn't fold the read in the watchdog into a pre-loop value.
 */
volatile u64 g_total_task_switches;
#endif

void save_current_task_state(regs_t *r,  bool irq)
{
    struct task *curr = get_curr_task();

    ASSERT(curr != NULL);

    if (irq) {
        /*
         * In case of preemption while in userspace that happens while the
         * interrupts are disabled. Make sure we ignore that fact while saving
         * the current state and always keep the IF flag set in the EFLAGS
         * register.
         */
#if defined(__i386__)
        r->eflags |= EFLAGS_IF;
#elif defined (__x86_64__)
        r->rflags |= EFLAGS_IF;
#elif defined(__riscv)
        r->sstatus |= SR_SPIE;
#elif defined(KERNEL_TEST)
        /* do nothing, that's OK */
#else
        #error Not implemented
#endif

    }

    curr->state_regs = r;
}


/*
 * Push on the user stack the FPU registers of the current task, if it uses the
 * FPU, and then a struct sig_frame, with `r` and `mask`.
 */
int push_sig_frame(regs_t *r, const ulong *mask)
{
    struct sig_frame frame = { .regs = *r };
    ulong user_sp = regs_get_usersp(r);
    int rc;

    frame.fpu_size = get_curr_task_fpu_size();
    memcpy(frame.mask, mask, sizeof(frame.mask));

    /* Align the user ESP */
    user_sp &= ALIGNED_MASK(USERMODE_STACK_ALIGN);

    if (frame.fpu_size) {

        user_sp -= pow2_round_up_at(frame.fpu_size, USERMODE_STACK_ALIGN);

        if ((rc = push_curr_task_fpu(TO_PTR(user_sp))))
            return rc; /* Oops, stack overflow */
    }

    user_sp -= sizeof(frame);

    if ((rc = copy_to_user(TO_PTR(user_sp), &frame, sizeof(frame))))
        return rc; /* As above */

    /* Now, after we saved the registers, update useresp */
    regs_set_usersp(r, user_sp);
    return 0;
}

/*
 * The opposite: the user stack pointer in `r` is at a struct sig_frame, or at
 * anything else, as user code can call rt_sigreturn() whenever it wants.
 */
int pop_sig_frame(regs_t *r, ulong *mask)
{
    const struct sig_frame *const user_frame = TO_PTR(regs_get_usersp(r));
    struct sig_frame frame;
    int rc;

    if ((rc = copy_from_user(&frame, user_frame, sizeof(frame))))
        return rc;

    if ((rc = pop_curr_task_fpu(user_frame + 1, frame.fpu_size)))
        return rc;

    restore_interrupted_regs(r, &frame.regs);
    memcpy(mask, frame.mask, sizeof(frame.mask));
    return 0;
}

void
switch_to_task_safety_checks(struct task *curr, struct task *next)
{
    bool cond;
    static bool first_task_switch_passed;

    /*
     * Generally, we don't support task switches with interrupts disabled
     * simply because the current task might have ended up in the scheduler
     * by mistake, while doing a critical operation. That looks weird, but
     * why not checking against that? We have so far only *ONE* legit case
     * where entering in switch_to_task() is intentional: the first task
     * switch in kmain() to the init processs.
     *
     * In case it turns out that there are more *legit* cases where we need
     * switch to a new task with interrupts disabled, we might fix those cases
     * or decide to support that use-case, by replacing the checks below with
     * forced setting of the EFLAGS_IF bit:
     *
     *    state->eflags |= EFLAGS_IF
     *
     * For the moment, that is not necessary.
     */
    if (UNLIKELY(!are_interrupts_enabled())) {

        /*
         * Interrupts are disabled in this corner case: it's totally safe to
         * read and write the static boolean.
         */
        if (!first_task_switch_passed) {

            first_task_switch_passed = true;

        } else {

            /*
             * Oops! We're not in the first task switch and interrupts are
             * disabled: very likely there's a bug!
             */
            panic("Cannot switch away from task with interrupts disabled");
        }
    }

#if defined(__i386__)
    cond = !(next->state_regs->eflags & EFLAGS_IF);
#elif defined(__x86_64__)
    cond = !(next->state_regs->rflags & EFLAGS_IF);
#elif defined(__riscv)
    cond = !(next->state_regs->sstatus & SR_SIE) &&
           !(next->state_regs->sstatus & SR_SPIE);
#else
    cond = false;
#endif

    /*
     * Make sure in NO WAY we'll switch to a user task keeping interrupts
     * disabled. That would be a disaster. And if that happens due to a weird
     * bug, let's try to learn as much as possible about why that happened.
     */
    if (UNLIKELY(cond)) {

        const char *curr_str =
            curr->kthread_name
              ? curr->kthread_name
              : curr->pi->debug_cmdline;

        const char *next_str =
            next->kthread_name
              ? next->kthread_name
              : next->pi->debug_cmdline;

        printk("[sched] task: %d (%p, %s) => %d (%p, %s)\n",
               curr->tid, curr, curr_str,
               next->tid, next, next_str);

        if (next->running_in_kernel) {
            dump_stacktrace(
                regs_get_frame_ptr(next->state_regs),
                next->pi->pdir
            );
        }

        panic("[sched] Next task does not have interrupts enabled. "
              "In kernel: %u, timer_ready: %u, restore_old_mask: %u, "
              "sa_pending: %p, sa_mask: %p, sa_old_mask: %p",
              next->running_in_kernel,
              next->timer_ready,
              next->restore_old_mask,
              next->sa_pending[0],
              next->sa_mask[0],
              next->sa_old_mask[0]);
    }
}

void
set_current_task_in_user_mode(void)
{
    struct task *curr = get_curr_task();

    ASSERT(!is_preemption_enabled());

    curr->running_in_kernel &= ~((u32)IN_SYSCALL_FLAG);
    task_info_reset_kernel_stack(curr);

#if defined(__i386__)
    set_kernel_stack((u32)curr->state_regs);
#elif defined(__x86_64__)
    NOT_IMPLEMENTED();
#endif
}

int
sys_set_tid_address(int *tidptr)
{
    /*
     * NOTE: this syscall must always succeed. In case the user pointer
     * is not valid, we'll send SIGSEGV to the just created thread.
     */

    get_curr_proc()->set_child_tid = tidptr;
    return get_curr_task()->tid;
}

/*
 * The functions below access arch_task_members_t fields (fpu_regs, fpu_in_use)
 * that only exist on architectures where arch_task_members_t is a real struct
 * (x86, riscv). On other architectures (e.g. aarch64 stubs for KERNEL_TEST) it
 * is just a scalar, so provide trivial implementations.
 */
#if defined(arch_x86_family) || defined(__riscv)

/*
 * The child of fork() goes on with a copy of the FPU registers of its parent,
 * as it does with the other registers. The parent is running, so its registers
 * are in the FPU.
 */
static bool
fork_fpu_regs(struct task *child, struct task *parent)
{
    arch_task_members_t *const arch = get_task_arch_fields(child);
    arch_task_members_t *const parent_arch = get_task_arch_fields(parent);

    ASSERT(!is_preemption_enabled());
    ASSERT(parent == get_curr_task());

    if (!arch->fpu_regs && !allocate_fpu_regs(arch))
        return false; // out-of-memory

    save_curr_fpu_ctx_if_enabled();
    memcpy(arch->fpu_regs, parent_arch->fpu_regs, get_fpu_regs_size());
    arch->fpu_in_use = true;
    return true;
}

/* What is there can be just a copy of the parent's fields: nothing to free */
static void
clear_fpu_fields(arch_task_members_t *arch)
{
    arch->fpu_in_use = false;
    arch->fpu_regs = NULL;
}

/*
 * The FPU part of arch_specific_new_task_setup(): for a new task, that `parent`
 * creates, or for the new program of `ti`, if `parent` is NULL. Returns false
 * when there is no memory, which can happen only for a new task.
 */
bool
setup_task_fpu(struct task *ti, struct task *parent)
{
    arch_task_members_t *arch = get_task_arch_fields(ti);

    if (FORK_NO_COW) {

        if (parent) {

            /*
             * We parent is set, we're forking a task and we must NOT preserve
             * the FPU fields. But, if we're not forking (parent is set), it
             * means we're in execve(): in that case there's no point to reset
             * the FPU fields. Actually, here, in the NO_COW case, we MUST NOT
             * do it, in order to be sure we won't fail.
             */

            clear_fpu_fields(arch);
        }

        if (arch->fpu_regs) {

            /*
             * We already have an FPU regs buffer: just reset its contents and
             * keep it allocated.
             */
            arch->fpu_in_use = false;
            reset_fpu_regs(arch);

        } else {

            /* We don't have a FPU regs buffer: unless this is kthread,
             * allocate */
            if (LIKELY(!is_kernel_thread(ti)))
                if (!allocate_fpu_regs(arch))
                    return false; // out-of-memory
        }

    } else {

        /*
         * We're not in the NO_COW case. We have to free the fpu_regs buffer if
         * the parent is NULL. Otherwise, just reset the fields to zero.
         */

        if (parent) {
            clear_fpu_fields(arch);
        } else {
            free_task_fpu(ti);
        }
    }

    if (parent && get_task_arch_fields(parent)->fpu_in_use)
        return fork_fpu_regs(ti, parent);

    return true;
}

void
free_task_fpu(struct task *ti)
{
    arch_task_members_t *arch = get_task_arch_fields(ti);
    arch->fpu_in_use = false;
    kfree2(arch->fpu_regs, get_fpu_regs_size());
    clear_fpu_fields(arch);
}

/*
 * The next functions are for the signal handlers: see struct sig_frame. They
 * work on the registers of the current task, which are in the FPU, and use its
 * buffer for the copy to the user stack and from it. So, the preemption has to
 * be disabled: a switch to another task saves the registers in that buffer.
 */

/* The size of the FPU registers to save: 0 if the task doesn't use the FPU */
ulong
get_curr_task_fpu_size(void)
{
    arch_task_members_t *const arch = get_task_arch_fields(get_curr_task());
    return arch->fpu_in_use ? get_fpu_regs_size() : 0;
}

/* Copy the registers to the user stack: the task has to use the FPU */
int
push_curr_task_fpu(void *user_ptr)
{
    arch_task_members_t *const arch = get_task_arch_fields(get_curr_task());

    ASSERT(!is_preemption_enabled());
    ASSERT(arch->fpu_in_use);

    save_curr_fpu_ctx_if_enabled();
    return copy_to_user(user_ptr, arch->fpu_regs, get_fpu_regs_size());
}

/* If the task uses the FPU, set the initial state that a new program finds */
void
reset_curr_task_fpu(void)
{
    arch_task_members_t *const arch = get_task_arch_fields(get_curr_task());

    ASSERT(!is_preemption_enabled());

    if (!arch->fpu_in_use)
        return;

    reset_fpu_regs(arch);
    hw_fpu_enable();
    restore_current_fpu_regs(false);
    hw_fpu_disable();
}

/*
 * Load the registers from the user stack. There, a program can write anything,
 * and `size` comes from there too: if this fails, the task has to die.
 */
int
pop_curr_task_fpu(const void *user_ptr, ulong size)
{
    arch_task_members_t *const arch = get_task_arch_fields(get_curr_task());
    int rc;

    ASSERT(!is_preemption_enabled());

    if (size != 0 && size != get_fpu_regs_size())
        return -EINVAL;

    /*
     * Don't look at fpu_regs for that: with FORK_NO_COW, the task has a buffer
     * also when it does not use the FPU, and its first FPU instruction loads
     * what is there.
     */
    if (!arch->fpu_in_use)
        return 0;

    if (!size) {

        /*
         * The handler was the first one to use the FPU. The interrupted code
         * has not used it yet: it has to find there what a new program does.
         */
        reset_curr_task_fpu();
        return 0;
    }

    rc = copy_from_user(arch->fpu_regs, user_ptr, size);

    if (!rc && !can_load_fpu_regs(arch))
        rc = -EINVAL;

    if (!rc) {

        hw_fpu_enable();

        /*
         * No fault is expected here, after the check above. If it has missed
         * something, that's a bug, but the one to stop is just this program.
         */
        if (fault_resumable_call(ALL_FAULTS_MASK,
                                 &restore_current_fpu_regs,
                                 1,
                                 false))
        {
            rc = -EFAULT;
        }

        hw_fpu_disable();
    }

    if (rc) {

        /*
         * Until the task dies, each switch saves its registers in the buffer
         * and loads them. But XSAVE does not write all of it: so, nothing that
         * comes from the program can stay there.
         */
        reset_fpu_regs(arch);
    }

    return rc;
}

#else /* stub for archs without structured arch_task_members_t */

bool
setup_task_fpu(struct task *ti, struct task *parent)
{
    return true;
}

void
free_task_fpu(struct task *ti)
{
    /* nothing to do */
}

ulong
get_curr_task_fpu_size(void)
{
    return 0;
}

int
push_curr_task_fpu(void *user_ptr)
{
    return 0;
}

void
reset_curr_task_fpu(void)
{
    /* nothing to do */
}

int
pop_curr_task_fpu(const void *user_ptr, ulong size)
{
    return 0;
}

#endif /* defined(arch_x86_family) || defined(__riscv) */

NORETURN void
switch_to_task(struct task *ti)
{
    /* Save the value of ti->state_regs as it will be reset below */
    bool should_drop_top_syscall = false;
    regs_t *state = ti->state_regs;
    struct task *curr = get_curr_task();
    const bool zombie = (atomic_load(&curr->state) == TASK_STATE_ZOMBIE);

    ASSERT(curr != NULL);

#if KRN_HANG_DETECTION
    if (ti != curr)
        g_total_task_switches++;
#endif

    if (UNLIKELY(ti != curr)) {
        ASSERT(atomic_load(&curr->state) != TASK_STATE_RUNNING);
        ASSERT_TASK_STATE(atomic_load(&ti->state), TASK_STATE_RUNNABLE);
    }

    ASSERT(!is_preemption_enabled());

    /* Nobody else can release them: see sched.h and irq_lock.h */
    ASSERT(!debug_is_any_preempt_lock_held());
    ASSERT(!is_any_irq_lock_held());
    switch_to_task_safety_checks(curr, ti);

    /* Do as much as possible work before disabling the interrupts */
    task_change_state_idempotent(ti, TASK_STATE_RUNNING);
    sched_start_quantum(ti);

    if (!is_kernel_thread(curr) && !zombie) {
        save_curr_fpu_ctx_if_enabled();
    }

    if (!is_kernel_thread(ti)) {
        arch_usermode_task_switch(ti);
    }

    if (KRN_TRACK_NESTED_INTERR) {
        if (running_in_kernel(curr) && !is_kernel_thread(curr))
            should_drop_top_syscall = true;
    }

    if (UNLIKELY(zombie)) {

        irq_lock_acquire(&sched_lock);
        {
            set_curr_task(kernel_process);
        }
        irq_lock_release(&sched_lock);
        free_mem_for_zombie_task(curr);
    }

    /* From here until the end, we have to be as fast as possible */
    disable_interrupts_forced();

    /* A request made while `ti` was being chosen was not judged for it */
    if (UNLIKELY(need_reschedule()))
        sched_judge_resched_for(ti);

    if (KRN_TRACK_NESTED_INTERR) {
        if (should_drop_top_syscall)
            nested_interrupts_drop_top_syscall();
    }

    enable_preemption_nosched();
    ASSERT(is_preemption_enabled());

    if (!running_in_kernel(ti))
        task_info_reset_kernel_stack(ti);
    else if (in_syscall(ti))
        adjust_nested_interrupts_for_task_in_kernel(ti);

    set_curr_task(ti);
    ti->timer_ready = false;

    /*
     * The CPU looks at that just when it enters the kernel from user mode, and
     * at that moment the stack is empty. So, for a task that we left in the
     * kernel, it's not where its stack is now: nobody would change it before
     * the task goes back to user mode, if that's not by a system call.
     */
    set_kernel_stack(task_get_kernel_stack_top(ti));

    /*
     * A task takes its signals by itself, on its own kernel stack. If it goes
     * back to user mode from here, it has to do that on the way. No signal can
     * come between this check and user mode, as the interrupts are disabled.
     */
    if (!running_in_kernel(ti) && UNLIKELY(has_signals_to_take(ti)))
        context_switch_take_signals(state);

    context_switch(state);
}

