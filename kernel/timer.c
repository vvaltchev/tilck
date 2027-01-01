/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_debug.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/atomics.h>

#include <tilck/kernel/sched.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/irq.h>
#include <tilck/kernel/irq_lock.h>
#include <tilck/kernel/timer.h>
#include <tilck/kernel/elf_utils.h>
#include <tilck/kernel/worker_thread.h>
#include <tilck/kernel/datetime.h>

FASTCALL void asm_nop_loop(u32 iters);

/*
 * It guards the clock: the ticks, the time, how much each tick adds to it
 * (__tick_*) and the speed of the CPU, measured at boot (loops_per_*). The
 * timer's handler changes the clock at each tick, also in the middle of another
 * handler. Who needs just one value of 32 bits can read it without the lock.
 */
struct irq_lock time_lock = STATIC_IRQ_LOCK(LRANK_TIME);

/* Jiffies */
static u64 __ticks;        /* ticks since the timer started */

/* System time */
u64 __time_ns;             /* nanoseconds since the timer started */
u32 __tick_duration;       /* integer ns per IRQ (the truncated value) */
u32 __tick_frac_per_tick;  /* residue numerator added to acc each IRQ */
u32 __tick_frac_denom;     /* denominator: when acc >= this, +1 ns */
u32 __tick_frac_acc;       /* running residue accumulator */
int __tick_adj_val;
int __tick_adj_ticks_rem;

/* Debug counters */
u32 slow_timer_irq_handler_count;

/* Temporary global used by asm_do_bogomips_loop() */
atomic_u32_t __bogo_loops;

/*
 * Timer tree: ktimer objects ordered by absolute expiry tick (with
 * the ktimer pointer address as tiebreaker for uniqueness). The
 * cached `earliest_timer` pointer makes the common per-tick check
 * O(1). Insert, cancel, and update are O(log N); the tree remove +
 * fire processing on expiry is O(log N) per expired timer, and the
 * lock is released after each one of them.
 *
 * KTIMER_MODE_DEFERRED ktimers, on expiry, are not fired directly
 * from tick_all_timers(): they are chained onto deferred_fire_list
 * and drained by run_pending_ktimers() from inside wth 0's
 * wth_process_single_job() loop. The list is the (unbounded) queue;
 * wth 0 is the (singleton) consumer. We never enqueue into wth 0's
 * ring buffer for timer fires, so there is no slot-pressure race.
 */
static struct ktimer *timer_tree_root;
static struct ktimer *earliest_timer;
static struct list deferred_fire_list = STATIC_LIST_INIT(deferred_fire_list);

/*
 * It guards the three above and the fields of the timers that are there. For
 * the primary timer of a task, also the `timer_ready` that goes with it: see
 * task_cancel_wakeup_timer(). The timer's handler looks for the expired timers
 * at each tick, and any handler can arm or cancel a timer.
 */
static struct irq_lock timers_lock = STATIC_IRQ_LOCK(LRANK_TIMERS);

static u32 loops_per_tick;         /* Tilck bogoMips as loops/tick    */
static u32 loops_per_ms = 5000000; /* loops/millisecond (initial val)  */
static u32 loops_per_us = 5000;    /* loops/microsecond (initial val) */

u64 get_ticks(void)
{
    u64 curr_ticks;

    irq_lock_acquire(&time_lock);
    {
        curr_ticks = __ticks;
    }
    irq_lock_release(&time_lock);
    return curr_ticks;
}

static long
ktimer_cmp(const void *a, const void *b)
{
    const struct ktimer *t1 = a;
    const struct ktimer *t2 = b;

    if (t1->wakeup_at_tick != t2->wakeup_at_tick)
        return t1->wakeup_at_tick < t2->wakeup_at_tick ? -1 : 1;

    /*
     * Pointer-address tiebreaker. Two ktimers with the same expiry
     * tick still need a strict ordering for the AVL key; addresses
     * are unique per ktimer instance, so any total order on them
     * works.
     */
    if ((uintptr_t)t1 != (uintptr_t)t2)
        return (uintptr_t)t1 < (uintptr_t)t2 ? -1 : 1;

    return 0;
}

void ktimer_init(struct ktimer *t,
                 void (*fire)(struct ktimer *, void *ctx),
                 void *ctx,
                 enum ktimer_mode mode)
{
    bintree_node_init(&t->tree_node);
    t->wakeup_at_tick = 0;
    t->fire = fire;
    t->ctx = ctx;
    t->mode = mode;
    list_node_init(&t->deferred_node);
}

bool ktimer_is_armed(struct ktimer *t)
{
    bool armed;

    irq_lock_acquire(&timers_lock);
    {
        armed = t->wakeup_at_tick > 0 ||
                (t->mode == KTIMER_MODE_DEFERRED &&
                 list_is_node_in_list(&t->deferred_node));
    }
    irq_lock_release(&timers_lock);
    return armed;
}

void ktimer_arm(struct ktimer *t, u64 ticks)
{
    ASSERT(ticks > 0);

    irq_lock_acquire(&timers_lock);
    {
        if (t->wakeup_at_tick > 0) {
            bintree_remove(&timer_tree_root,
                           t,
                           ktimer_cmp,
                           struct ktimer,
                           tree_node);
            bintree_node_init(&t->tree_node);
        }

        t->wakeup_at_tick = get_ticks() + ticks;

        bintree_insert(&timer_tree_root,
                       t,
                       ktimer_cmp,
                       struct ktimer,
                       tree_node);

        earliest_timer = bintree_get_first_obj(timer_tree_root,
                                               struct ktimer,
                                               tree_node);
    }
    irq_lock_release(&timers_lock);
}

bool ktimer_cancel(struct ktimer *t)
{
    bool cancelled = false;

    irq_lock_acquire(&timers_lock);
    {
        if (t->wakeup_at_tick > 0) {

            /* In the AVL tree, not yet expired. */
            bintree_remove(&timer_tree_root,
                           t,
                           ktimer_cmp,
                           struct ktimer,
                           tree_node);
            bintree_node_init(&t->tree_node);

            if (earliest_timer == t) {
                earliest_timer = bintree_get_first_obj(timer_tree_root,
                                                       struct ktimer,
                                                       tree_node);
            }

            t->wakeup_at_tick = 0;
            cancelled = true;

        } else if (t->mode == KTIMER_MODE_DEFERRED         &&
                   list_is_node_in_list(&t->deferred_node))
        {
            /* Expired, queued on the deferred-fire list, not yet run. */
            list_remove(&t->deferred_node);
            list_node_init(&t->deferred_node);
            cancelled = true;
        }
        /* else: it's not armed, and timer.h says what that means */
    }
    irq_lock_release(&timers_lock);
    return cancelled;
}

/*
 * Primary-timer fire callback for tasks. Runs in tick_all_timers()
 * IRQ context with timers_lock held (KTIMER_MODE_IRQ).
 */
void task_primary_timer_fire(struct ktimer *t, void *ctx)
{
    struct task *pos = CONTAINER_OF(t, struct task, primary_timer);

    pos->timer_ready = true;
    task_end_sleep(pos);
}

void task_set_wakeup_timer(struct task *ti, u64 ticks)
{
    /*
     * The last wait of the task has left nothing behind: see the comment of
     * task_cancel_wakeup_timer().
     */
    ASSERT(!ktimer_is_armed(&ti->primary_timer));
    ASSERT(!ti->timer_ready);
    ktimer_arm(&ti->primary_timer, ticks);
}

/*
 * Called by each wait that has armed the timer, when it's over, no matter what
 * ended it. Otherwise, the timer would end the next wait of the task.
 *
 * The two steps are one step for the handler: if the timer fired between them,
 * it would leave `timer_ready` set, and the next wait would not even begin.
 */
void task_cancel_wakeup_timer(struct task *ti)
{
    irq_lock_acquire(&timers_lock);
    {
        ktimer_cancel(&ti->primary_timer);
        ti->timer_ready = false;
    }
    irq_lock_release(&timers_lock);
}

/*
 * Fire the earliest timer, if it has expired at the tick `now`, or queue it, if
 * it's a deferred one. Return false if there is no such timer.
 */
static bool
fire_one_expired_timer(u64 now)
{
    struct ktimer *t;
    bool expired;

    irq_lock_acquire(&timers_lock);
    {
        t = earliest_timer;
        expired = t && t->wakeup_at_tick <= now;

        if (expired) {

            bintree_remove(&timer_tree_root,
                           t,
                           ktimer_cmp,
                           struct ktimer,
                           tree_node);
            bintree_node_init(&t->tree_node);
            t->wakeup_at_tick = 0;

            earliest_timer = bintree_get_first_obj(timer_tree_root,
                                                   struct ktimer,
                                                   tree_node);

            if (t->mode == KTIMER_MODE_IRQ) {

                t->fire(t, t->ctx);

            } else {

                list_add_tail(&deferred_fire_list, &t->deferred_node);

                /*
                 * This needs no lock: it just CASes the worker's task
                 * SLEEPING -> RUNNABLE and conditionally raises
                 * need_resched. No-op when wth 0 is already running or
                 * runnable.
                 */
                wth_wakeup_top();
            }
        }
    }
    irq_lock_release(&timers_lock);
    return expired;
}

static void
tick_all_timers(void)
{
    const u64 now = get_ticks();

    /* The other interrupts can come after each timer */
    while (fire_one_expired_timer(now)) { }
}

bool ktimer_has_pending_deferred(void)
{
    bool res;

    irq_lock_acquire(&timers_lock);
    {
        res = !list_is_empty(&deferred_fire_list);
    }
    irq_lock_release(&timers_lock);
    return res;
}

/* Take the first timer out of the deferred-fire list. NULL if it's empty */
static struct ktimer *
take_deferred_timer(void)
{
    struct ktimer *t = NULL;

    irq_lock_acquire(&timers_lock);
    {
        if (!list_is_empty(&deferred_fire_list)) {

            t = list_first_obj(&deferred_fire_list,
                               struct ktimer,
                               deferred_node);
            list_remove(&t->deferred_node);
            list_node_init(&t->deferred_node);
        }
    }
    irq_lock_release(&timers_lock);
    return t;
}

/*
 * Run the callback of the first timer in the deferred-fire list. Return false
 * if the list is empty.
 *
 * To take the timer out of the list and to run its callback is one step, with
 * the preemption disabled around both. In the middle of it the timer is not in
 * the list anymore, and its callback has not finished: as no other task can run
 * there, ktimer_cancel() can promise what timer.h says.
 */
static bool
run_one_deferred_timer(void)
{
    struct ktimer *t;

    disable_preemption();
    {
        t = take_deferred_timer();

        if (t)
            t->fire(t, t->ctx);
    }
    enable_preemption();
    return t != NULL;
}

void run_pending_ktimers(void)
{
    /* The preemption is enabled between two timers */
    while (run_one_deferred_timer()) { }
}

static ALWAYS_INLINE void kernel_sleep_int(u64 ticks, bool sig)
{
    struct task *curr = get_curr_task();
    u64 end_ticks, now;

    if (in_panic()) {

        /*
         * Typically, we don't sleep in panic of course but, if the
         * kopt_panic_kb is enabled we'll run a mini interactive debugger, which
         * might run the debug panel itself, which calls kernel_sleep(). Because
         * don't really have a scheduler nor a timer anymore, just fake it by
         * returning immediately. All the code after panic(), run under special
         * conditions where every hack is allowed :-)
         */
        return;
    }

    DEBUG_ONLY(check_not_in_irq_handler());
    ASSERT(are_interrupts_enabled());

    if (!ticks) {
        kernel_yield();
        return;
    }

    end_ticks = get_ticks() + ticks;

    do {

        disable_preemption();

        if (sig && pending_signals()) {

            /* Who sent the signal could not wake us up: see kcond_wait_sig() */
            enable_preemption();
            return;
        }

        task_change_state(curr, TASK_STATE_SLEEPING);
        task_set_wakeup_timer(curr, ticks);
        kernel_yield_preempt_disabled();
        task_cancel_wakeup_timer(curr);

        /*
         * A sleep that a signal can end has just two ways to end: its time has
         * passed, or a signal is pending. If we are here for neither of them,
         * a signal woke us up and then it was discarded, before we ran: see
         * discard_opposite_signals(). The caller must see nothing of that.
         */
        now = get_ticks();
        ticks = end_ticks - now;

    } while (sig && now < end_ticks);
}

void kernel_sleep(u64 ticks)
{
    kernel_sleep_int(ticks, false);
}

/*
 * As kernel_sleep(), for a sleep that a signal sent to the current task has to
 * end: it does not sleep at all if such a signal is pending already. See
 * kcond_wait_sig(). When it returns, either the time has passed or a signal is
 * pending: the caller checks pending_signals() to know which of the two.
 */
void kernel_sleep_sig(u64 ticks)
{
    kernel_sleep_int(ticks, true);
}

void kernel_sleep_ms(u64 ms)
{
    kernel_sleep(MAX(1u, ms_to_ticks(ms)));
}

/*
 * Has the timer interrupted its own handler? If so, that handler was too slow:
 * count that, and there's nothing else to do for this interrupt. Called before
 * the handlers, with the interrupts still disabled.
 */
bool timer_handle_nested_irq(void)
{
    ASSERT(!are_interrupts_enabled());

    if (!in_nested_irq_num(X86_PC_TIMER_IRQ))
        return false;

    slow_timer_irq_handler_count++;
    return true;
}

static enum irq_action timer_irq_handler(void *ctx)
{
    u32 ns_delta;
    ASSERT(are_interrupts_enabled());

    irq_lock_acquire(&time_lock);
    {
        if (__tick_adj_ticks_rem) {
            ns_delta = (u32)((s32)__tick_duration + __tick_adj_val);
            __tick_adj_ticks_rem--;
        } else {
            ns_delta = __tick_duration;
        }

        __ticks++;
        __time_ns += ns_delta;

        /*
         * Fractional-ns accumulator: hw_timer_setup() gave us
         * (frac_per_tick, frac_denom) capturing the sub-ns residue
         * of the ideal tick interval. Add the residue each IRQ; when
         * the accumulator crosses the denominator, "spend" one ns of
         * residue by bumping __time_ns by 1 and subtracting. Net
         * effect: __time_ns advances at exactly (divisor / PIT_FREQ)
         * * TS_SCALE per IRQ on average, with no software-induced
         * drift from the truncation that just-using-__tick_duration
         * would accumulate.
         *
         * On arches that didn't bother filling in fractional info,
         * __tick_frac_per_tick is 0 and the if-branch never fires.
         */
        __tick_frac_acc += __tick_frac_per_tick;

        if (__tick_frac_acc >= __tick_frac_denom) {
            __tick_frac_acc -= __tick_frac_denom;
            __time_ns       += 1;
        }
    }
    irq_lock_release(&time_lock);

    sched_account_ticks();
    tick_all_timers();
    return IRQ_HANDLED;
}

static enum irq_action measure_bogomips_irq_handler(void *ctx);

DEFINE_IRQ_HANDLER_NODE(timer, timer_irq_handler, NULL);
DEFINE_IRQ_HANDLER_NODE(measure_bogomips, measure_bogomips_irq_handler, NULL);

struct bogo_measure_ctx {
    bool started;
    bool pass_start;
    u32 ticks;
};

static enum irq_action measure_bogomips_irq_handler(void *arg)
{
    struct bogo_measure_ctx *ctx = arg;

    if (!ctx->started)
        return IRQ_NOT_HANDLED;

    if (UNLIKELY(!ctx->pass_start)) {

        /*
         * First IRQ: reset the loops value.
         *
         * Reason: the asm_do_bogomips_loop() has been spinning already when we
         * received this IRQ, but we cannot be sure that it started spinning
         * immediately after a tick. In order to increase the precision, just
         * discard the loops so far in this partial tick and start counting zero
         * from now, when the timer IRQ just arrived.
         */
        atomic_store(&__bogo_loops, 0);
        ctx->pass_start = true;
        return IRQ_NOT_HANDLED;
    }

    /* Successive IRQs */
    if (++ctx->ticks == MEASURE_BOGOMIPS_TICKS) {

        /* We're done */
        irq_uninstall_handler(X86_PC_TIMER_IRQ, &measure_bogomips);

        irq_lock_acquire(&time_lock);
        {
            loops_per_tick =
                atomic_load(&__bogo_loops)
                    * BOGOMIPS_CONST/MEASURE_BOGOMIPS_TICKS;
            loops_per_ms = loops_per_tick / (1000 / KRN_TIMER_HZ);
            loops_per_us = loops_per_ms / 1000;
            atomic_store(&__bogo_loops, (u32)-1);
        }
        irq_lock_release(&time_lock);
    }

    return IRQ_NOT_HANDLED;   /* always allow the real IRQ handler to go */
}

static void do_bogomips_loop(void *arg)
{
    void asm_do_bogomips_loop(void);
    struct bogo_measure_ctx *ctx = arg;

    ASSERT(is_preemption_enabled());
    disable_preemption();
    {
        ctx->started = true;
        asm_do_bogomips_loop();
    }
    enable_preemption();
    printk("Tilck bogoMips: %u.%03u\n", loops_per_us, loops_per_ms % 1000);
}

void delay_us(u32 us)
{
    u32 loops;
    ASSERT(us <= 100 * 1000);

    if (LIKELY(loops_per_us >= 10))
        loops = us * loops_per_us;
    else
        loops = (us * loops_per_ms) / 1000;

    if (LIKELY(loops > 0))
        asm_nop_loop(loops);
}

void init_timer(void)
{
    static struct bogo_measure_ctx ctx;
    struct hw_timer_info info;

    measure_bogomips.context = &ctx;

    hw_timer_setup(TS_SCALE / KRN_TIMER_HZ, &info);

    irq_lock_acquire(&time_lock);
    {
        __tick_duration      = info.ns_per_tick;
        __tick_frac_per_tick = info.frac_per_tick;
        __tick_frac_denom    = info.frac_denom;
        __tick_frac_acc      = 0;
    }
    irq_lock_release(&time_lock);

    /*
     * Wire up the RTC Update-Ended interrupt now that workers and
     * IRQs are both initialized. UIE on the chip stays OFF until a
     * caller waits via rtc_wait_for_second_edge(); the install here
     * just gets the kcond and handler in place. No-op on arches
     * without UIE support (weak stub in kernel/misc.c).
     */
    init_rtc_uie();

    printk("*** Init the kernel timer\n");

    if (!wth_enqueue_anywhere(WTH_PRIO_HIGHEST, &do_bogomips_loop, &ctx))
        panic("Timer: unable to enqueue job in wth 0");

    irq_install_handler(X86_PC_TIMER_IRQ, &measure_bogomips);
    irq_install_handler(X86_PC_TIMER_IRQ, &timer);
}
