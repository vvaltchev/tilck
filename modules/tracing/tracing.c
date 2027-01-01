/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/mod_sysfs.h>
#include <tilck_gen_headers/config_kernel.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/string_util.h>
#include <tilck/common/tracing/wire.h>

#include <tilck/kernel/modules.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/sync.h>
#include <tilck/kernel/ringbuf.h>
#include <tilck/kernel/datetime.h>
#include <tilck/kernel/elf_utils.h>
#include <tilck/kernel/bintree.h>
#include <tilck/kernel/syscalls.h>
#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/interrupts.h>
#include <tilck/kernel/irq_lock.h>
#include <tilck/kernel/errno.h>

#include <tilck/mods/tracing.h>

#if MOD_sysfs
    #include <tilck/mods/sysfs.h>
    #include <tilck/mods/sysfs_utils.h>
    #include <tilck/kernel/test/tracing_events.h>
#endif

/* Defined in tracing_cmd.c; registers the TILCK_CMD_DP_TRACE_* /
 * DP_TASK_* sub-commands the userspace tracer uses. */
void tracing_register_dp_cmd_handlers(void);

#define TRACE_BUF_SIZE                       (128 * KB)

struct symbol_node {

    struct bintree_node node;

    u32 sys_n;
    void *vaddr;
    const char *name;
};

static struct kcond tracing_cond;
static struct ringbuf tracing_rb;
static void *tracing_buf;

/*
 * Guards `tracing_rb`, the events that nobody has read yet. What printk()
 * prints is an event too, so the interrupt handlers write there as the tasks
 * do. Only tasks read. For the same reason, no printk() with this lock held.
 */
static struct irq_lock tracing_rb_lock = STATIC_IRQ_LOCK(LRANK_TRACING);

static u32 syms_count;
static struct symbol_node *syms_buf;
static struct symbol_node *syms_bintree;

static const struct syscall_info **syscalls_info;
static s8 (*params_slots)[MAX_SYSCALLS][6];
static s8 *syscalls_fmts;

/*
 * The list of the system calls to trace
 * ---------------------------------------
 *
 * It has three forms: the table `traced_syscalls`, that every system call looks
 * at with no lock (see tracing_is_enabled_on_sys()), its string and its count.
 *
 * To make the list from a string takes long: each of its elements is compared
 * with the names of all the system calls. So, set_traced_syscalls() makes it
 * aside, in `new_traced_syscalls`, with the preemption enabled, and then the
 * new list replaces the three forms in one short step. Who looks at the list
 * finds the old one or the new one, never a part of each.
 *
 * traced_syscalls_set_lock: one task at a time sets the list. It guards the
 * table where the new list is made.
 *
 * traced_syscalls_lock: the step that replaces the list, and the copy of its
 * string. A system call needs no lock for its one look at the table.
 */
static struct kmutex traced_syscalls_set_lock =
    STATIC_KMUTEX_INIT(traced_syscalls_set_lock, 0, LRANK_LEAF_MUTEX);

static struct preempt_lock traced_syscalls_lock =
    STATIC_PREEMPT_LOCK(LRANK_LEAF);

STATIC bool *new_traced_syscalls;
STATIC char *traced_syscalls_str;
static int traced_syscalls_count;

bool *traced_syscalls;
bool __force_exp_block;
bool __tracing_on;
bool __tracing_dump_big_bufs;
bool __tracing_initialized;
bool __trace_printk_initialized;
int __tracing_printk_lvl = 10;

const char *get_signal_name(int signum)
{
    static const char *sig_names[_NSIG] =
    {
        [SIGHUP]    = "SIGHUP",
        [SIGINT]    = "SIGINT",
        [SIGQUIT]   = "SIGQUIT",
        [SIGILL]    = "SIGILL",
        [SIGABRT]   = "SIGABRT",
        [SIGFPE]    = "SIGFPE",
        [SIGKILL]   = "SIGKILL",
        [SIGSEGV]   = "SIGSEGV",
        [SIGPIPE]   = "SIGPIPE",
        [SIGALRM]   = "SIGALRM",
        [SIGTERM]   = "SIGTERM",
        [SIGUSR1]   = "SIGUSR1",
        [SIGUSR2]   = "SIGUSR2",
        [SIGCHLD]   = "SIGCHLD",
        [SIGCONT]   = "SIGCONT",
        [SIGSTOP]   = "SIGSTOP",
        [SIGTSTP]   = "SIGTSTP",
        [SIGTTIN]   = "SIGTTIN",
        [SIGTTOU]   = "SIGTTOU",
        [SIGBUS]    = "SIGBUS",
        [SIGPOLL]   = "SIGPOLL",
        [SIGPROF]   = "SIGPROF",
        [SIGSYS]    = "SIGSYS",
        [SIGTRAP]   = "SIGTRAP",
        [SIGURG]    = "SIGURG",
        [SIGVTALRM] = "SIGVTALRM",
        [SIGXCPU]   = "SIGXCPU",
        [SIGXFSZ]   = "SIGXFSZ",
        [SIGPWR]    = "SIGPWR",
        [SIGWINCH]  = "SIGWINCH",
    };

    return sig_names[signum] ? sig_names[signum] : "";
}

static int
elf_symbol_cb(struct elf_symbol_info *i, void *arg)
{
    struct symbol_node *sym_node;
    int sys_n;

    if (!i->name || strncmp(i->name, "sys_", 4))
        return 0; /* not a syscall symbol */

    if ((sys_n = get_syscall_num(i->vaddr)) < 0) {

        /*
         * Not a syscall, just a function starting with "sys_". While apparently
         * we can remove all the non-syscall functions starting with "sys_" and
         * panic in this case, unfortunately that's not possible. The reason is
         * that in optimized builds the compiler is allowed to emit multiple
         * symbols for a given function like "foo.cold.1" or "foo.hot.2" in
         * order to separate the cold paths from the hot paths. Therefore, that
         * does happen also for actual syscall functions, but we don't recognize
         * those compiler-generated symbols as syscall functions, because they
         * are not in the syscall table. For those reasons, we cannot just panic
         * here and replace this whole check with an ASSERT().
         */
        return 0;
    }

    sym_node = &syms_buf[syms_count];

    *sym_node = (struct symbol_node) {
        .sys_n = (u32) sys_n,
        .vaddr = i->vaddr,
        .name = i->name,
    };

    bintree_node_init(&sym_node->node);

    bintree_insert_ptr(&syms_bintree,
                       sym_node,
                       struct symbol_node,
                       node,
                       vaddr);

    syms_count++;
    return 0;
}

const char *
tracing_get_syscall_name(u32 n)
{
    void *ptr;
    struct symbol_node *node;

    if (!(ptr = get_syscall_func_ptr(n)))
        return NULL;

    node = bintree_find_ptr(syms_bintree, ptr, struct symbol_node, node, vaddr);

    if (!node)
        return NULL;

    return node->name;
}

int
tracing_get_param_idx(const struct syscall_info *si, const char *name)
{
    for (int i = 0; i < si->n_params; i++) {

        const struct sys_param_info *p = &si->params[i];

        /*
         * NOTE: using pointer comparison instead of strcmp() for strings.
         * This code assumes that in the metadata the same string literal will
         * be used both for the parameter name and the
         * `helper_param_name` field.
         */
        if (p->name == name)
            return i;
    }

    return -1;
}

static void
trace_syscall_enter_save_params(const struct syscall_info *si,
                                struct trace_event *e)
{
    int idx;
    struct syscall_event_data *const se = &e->sys_ev;
    char *buf = NULL;
    size_t bs = 0;

    if (!si)
        return;

    for (int i = 0; i < si->n_params; i++) {

        const struct sys_param_info *p = &si->params[i];
        const struct sys_param_type *t = p->type;

        if (t->save && (p->kind == sys_param_in || p->kind == sys_param_in_out))
        {
            long sz = -1;

            if (p->helper_param_name) {

                idx = tracing_get_param_idx(si, p->helper_param_name);
                ASSERT(idx >= 0);

                sz = (long) se->args[idx];
            }

            tracing_get_slot(e, si, i, &buf, &bs);
            ASSERT(buf && bs > 0);

            t->save(TO_PTR(se->args[i]), sz, buf, bs);
        }
    }
}

static void
trace_syscall_exit_save_params(const struct syscall_info *si,
                               struct trace_event *e)
{
    int idx;
    struct syscall_event_data *const se = &e->sys_ev;
    char *buf = NULL;
    size_t bs = 0;

    if (!si)
        return;

    for (int i = 0; i < si->n_params; i++) {

        const struct sys_param_info *p = &si->params[i];
        const struct sys_param_type *t = p->type;
        const bool outp =
            p->kind == sys_param_out || p->kind == sys_param_in_out;

        if (t->save && (!exp_block(si) || outp))
        {
            long sz = -1;

            if (p->helper_param_name) {

                idx = tracing_get_param_idx(si, p->helper_param_name);
                ASSERT(idx >= 0);

                sz = (long) se->args[idx];
            }

            tracing_get_slot(e, si, i, &buf, &bs);
            ASSERT(buf && bs > 0);

            t->save(TO_PTR(se->args[i]), sz, buf, bs);
        }
    }
}

static void
enqueue_trace_event(struct trace_event *e)
{
    bool success;

    irq_lock_acquire(&tracing_rb_lock);
    {
        success = ringbuf_write_elem(&tracing_rb, e);
    }
    irq_lock_release(&tracing_rb_lock);

    if (success && !in_irq() && !is_any_irq_lock_held()) {
        /*
         * Signal the condition only if we succeeded in writing the event to our
         * ring buffer, we're not inside an IRQ handler and our caller holds no
         * irq_lock. The last one can happen because printk() works with any
         * lock held: to wake up the reader there would change the state of a
         * task in the middle of somebody else's work on the same things. Not
         * signaling a few events is not a problem because the reader cannot be
         * stuck forever: it *must* give up and retry periodically.
         */
        kcond_signal_one(&tracing_cond);
    }
}

/*
 * Public injection wrapper used by the TILCK_CMD_DP_TRACE_INJECT_EVENT
 * handler (gated by __tracing_test_mode in tracing_cmd.c). Bypasses
 * the per-task .traced / per-syscall filter / save logic: the caller
 * controls every byte of the event.
 */
void
tracing_inject_event(struct trace_event *e)
{
    enqueue_trace_event(e);
}

void
trace_syscall_enter_int(u32 sys,
                        ulong a1,
                        ulong a2,
                        ulong a3,
                        ulong a4,
                        ulong a5,
                        ulong a6)
{
    struct trace_event e;
    const struct syscall_info *si = tracing_get_syscall_info(sys);

    if (!get_curr_task()->traced)
        return; /* the current task is not traced */

    if (si && !exp_block(si))
        return; /* don't trace the enter event */

    e = (struct trace_event) {

        .type = te_sys_enter,
        .tid = get_curr_tid(),
        .sys_time = get_sys_time(),
        .sys_ev = {
            .sys = sys,
            .args = {a1,a2,a3,a4,a5,a6}
        }
    };

    trace_syscall_enter_save_params(si, &e);
    enqueue_trace_event(&e);
}

void
trace_syscall_exit_int(u32 sys,
                       long retval,
                       ulong a1,
                       ulong a2,
                       ulong a3,
                       ulong a4,
                       ulong a5,
                       ulong a6)
{
    struct trace_event e;
    const struct syscall_info *si = tracing_get_syscall_info(sys);

    if (!get_curr_task()->traced)
        return; /* the current task is not traced */

    e = (struct trace_event) {
        .type = te_sys_exit,
        .tid = get_curr_tid(),
        .sys_time = get_sys_time(),
        .sys_ev = {
            .sys = sys,
            .retval = retval,
            .args = {a1,a2,a3,a4,a5,a6}
        }
    };

    trace_syscall_exit_save_params(si, &e);
    enqueue_trace_event(&e);
}

void
trace_printk_raw_int(short level, const char *buf, size_t buf_size)
{
    struct trace_event e;

    ASSERT(level >= 1);

    if (!__trace_printk_initialized)
        return;

    if (__tracing_printk_lvl < level)
        return;

    e = (struct trace_event) {
        .type = te_printk,
        .tid = get_curr_tid(),
        .sys_time = get_sys_time(),
        .p_ev = {
            .level = level,
        }
    };

    buf_size = MIN(buf_size, sizeof(e.p_ev.buf));
    memcpy(e.p_ev.buf, buf, buf_size);
    enqueue_trace_event(&e);
}

void
trace_printk_int(short level, const char *fmt, ...)
{
    struct trace_event e;
    va_list args;
    int written;

    ASSERT(level >= 1);

    if (!__trace_printk_initialized)
        return;

    if (__tracing_printk_lvl < level)
        return;

    e = (struct trace_event) {
        .type = te_printk,
        .tid = get_curr_tid(),
        .sys_time = get_sys_time(),
        .p_ev = {
            .level = level,
            .in_irq = in_irq(),
        }
    };

    va_start(args, fmt);
    written = vsnprintk(e.p_ev.buf, sizeof(e.p_ev.buf), fmt, args);
    va_end(args);

    if (UNLIKELY(written == 0))
        return;

    if (e.p_ev.buf[written - 1] != '\n') {

        if (LIKELY(written + 2 <= (int)sizeof(e.p_ev.buf))) {

            ASSERT(e.p_ev.buf[written] == '\0');
            e.p_ev.buf[written] = '\n';
            e.p_ev.buf[written + 1] = '\0';

        } else {

            /* No room for the newline and the final \0: cut the message */
            char trunc[] = TRACE_PRINTK_TRUNC_STR;
            memcpy(e.p_ev.buf + sizeof(e.p_ev.buf) - sizeof(trunc),
                   trunc,
                   sizeof(trunc));
        }
    }

    enqueue_trace_event(&e);
}

void
trace_signal_delivered_int(int target_tid, int signum)
{
    struct task *ti;
    struct trace_event e;
    bool traced;

    preempt_lock_acquire(&tasks_lock);
    {
        ti = get_task(target_tid);
        traced = ti && ti->traced; /* after the release, it could be gone */
    }
    preempt_lock_release(&tasks_lock);

    if (!traced)
        return; /* there is no such task, or it's not traced */

    e = (struct trace_event) {
        .type = te_signal_delivered,
        .tid = target_tid,
        .sys_time = get_sys_time(),
        .sig_ev = {
            .signum = signum
        }
    };

    enqueue_trace_event(&e);
}

void
trace_task_killed_int(int signum)
{
    struct trace_event e;

    if (!get_curr_task()->traced)
        return; /* the current task is not traced */

    e = (struct trace_event) {
        .type = te_killed,
        .tid = get_curr_tid(),
        .sys_time = get_sys_time(),
        .sig_ev = {
            .signum = signum
        }
    };

    enqueue_trace_event(&e);
}

bool read_trace_event_noblock(struct trace_event *e)
{
    bool success;

    /* We must NOT consume trace events from IRQ handlers, of course */
    ASSERT(!in_irq());

    irq_lock_acquire(&tracing_rb_lock);
    {
        success = ringbuf_read_elem(&tracing_rb, e);
    }
    irq_lock_release(&tracing_rb_lock);
    return success;
}

bool read_trace_event(struct trace_event *e, u32 timeout_ticks)
{
    bool success = read_trace_event_noblock(e);

    if (!success) {

        success = kcond_wait(&tracing_cond, NULL, timeout_ticks);

        if (success)
            success = read_trace_event_noblock(e);
    }

    return success;
}

const struct syscall_info *
tracing_get_syscall_info(u32 n)
{
    if (n >= MAX_SYSCALLS)
        return NULL;

    return syscalls_info[n];
}

#define NULL_TRACE_EVENT                           ((struct trace_event *)0)

#define GET_SLOT(e, fmt_n, slot_n)       ((e)->sys_ev.fmt##fmt_n.d##slot_n)

#define GET_SLOT_ABS_OFF(fmt_n, slot_n)                                    \
    ((ulong)GET_SLOT(NULL_TRACE_EVENT, fmt_n, slot_n))

#define GET_SLOT_OFF(fmt_n, slot_n)                                        \
    (GET_SLOT_ABS_OFF(fmt_n, slot_n) - GET_SLOT_ABS_OFF(fmt_n, 0))

#define GET_SLOT_SIZE(fmt_n, slot_n)                                       \
    sizeof(GET_SLOT(NULL_TRACE_EVENT, fmt_n, slot_n))

#define CAN_USE_SLOT(sys, fmt_n, slot_n, size)                             \
    (GET_SLOT_SIZE(fmt_n, slot_n) >= size && is_slot_free(sys, slot_n))

static const size_t fmt_offsets[2][4] = {

    /* fmt 0 */
    {
        GET_SLOT_ABS_OFF(0, 0),
        GET_SLOT_ABS_OFF(0, 1),
        GET_SLOT_ABS_OFF(0, 2),
        GET_SLOT_ABS_OFF(0, 3),
    },

    /* fmt 1 */
    {
        GET_SLOT_ABS_OFF(1, 0),
        GET_SLOT_ABS_OFF(1, 1),
        GET_SLOT_ABS_OFF(1, 2),
        0,
    },
};

static const size_t fmt_sizes[2][4] = {

    /* fmt 0 */
    {
        GET_SLOT_SIZE(0, 0),
        GET_SLOT_SIZE(0, 1),
        GET_SLOT_SIZE(0, 2),
        GET_SLOT_SIZE(0, 3),
    },

    /* fmt 1 */
    {
        GET_SLOT_SIZE(1, 0),
        GET_SLOT_SIZE(1, 1),
        GET_SLOT_SIZE(1, 2),
        0,
    },
};

bool
tracing_get_slot(struct trace_event *e,
                 const struct syscall_info *si,
                 int p_idx,
                 char **buf,
                 size_t *size)
{
    s8 fmt;

    ASSERT(e->type == te_sys_enter || e->type == te_sys_exit);
    const s8 slot = (*params_slots)[e->sys_ev.sys][p_idx];

    if (slot == NO_SLOT)
        return false;

    fmt = syscalls_fmts[si->sys_n];
    *buf = (char *)e + fmt_offsets[fmt][slot];
    *size = fmt_sizes[fmt][slot];
    return true;
}

static bool
is_slot_free(u32 sys, int slot)
{
    ASSERT(slot >= 0);

    for (int i = 0; i < 6; i++)
        if ((*params_slots)[sys][i] == slot)
            return false;

    return true;
}

static bool
alloc_for_fmt0(u32 sys, int p_idx, size_t size)
{
    s8 slot = NO_SLOT;

    if (!size)
        return true; /* we're fine: no need to allocate for this param */

    if (CAN_USE_SLOT(sys, 0, 3, size))
        slot = 3;
    else if (CAN_USE_SLOT(sys, 0, 2, size))
        slot = 2;
    else if (CAN_USE_SLOT(sys, 0, 1, size))
        slot = 1;
    else if (CAN_USE_SLOT(sys, 0, 0, size))
        slot = 0;
    else
        return false; /* we failed: another fmt is needed for this syscall */

    (*params_slots)[sys][p_idx] = slot;
    return true;     /* everything is alright */
}

static bool
alloc_for_fmt1(u32 sys, int p_idx, size_t size)
{
    s8 slot = NO_SLOT;

    if (!size)
        return true; /* we're fine: no need to allocate for this param */

    if (CAN_USE_SLOT(sys, 1, 2, size))
        slot = 2;
    else if (CAN_USE_SLOT(sys, 1, 1, size))
        slot = 1;
    else if (CAN_USE_SLOT(sys, 1, 0, size))
        slot = 0;
    else
        return false; /* we failed: another fmt is needed for this syscall */

    (*params_slots)[sys][p_idx] = slot;
    return true;     /* everything is alright */
}

static void
tracing_populate_syscalls_info(void)
{
    const struct syscall_info *si;

    for (si = tracing_metadata; si->sys_n != INVALID_SYSCALL; si++) {
        syscalls_info[si->sys_n] = si;
    }
}

static void
tracing_reset_slot_info(u32 sys)
{
    for (int j = 0; j < 6; j++)
        (*params_slots)[sys][j] = NO_SLOT;
}

static void
tracing_allocate_slots_for_params(void)
{
    const struct syscall_info *si;
    bool failed;

    for (u32 i = 0; i < MAX_SYSCALLS; i++)
        tracing_reset_slot_info(i);

    for (si = tracing_metadata; si->sys_n != INVALID_SYSCALL; si++) {

        const struct sys_param_info *p = si->params;
        const u32 sys_n = si->sys_n;

        failed = false;
        syscalls_fmts[sys_n] = 0; /* fmt 0 */

        for (int i = 0; i < si->n_params; i++)
            if ((failed = !alloc_for_fmt0(sys_n, i, p[i].type->slot_size)))
                break;

        if (!failed)
            continue;

        failed = false;
        syscalls_fmts[sys_n] = 1; /* fmt 1 */
        tracing_reset_slot_info(sys_n);

        for (int i = 0; i < si->n_params; i++)
            if ((failed = !alloc_for_fmt1(sys_n, i, p[i].type->slot_size)))
                break;

        if (!failed)
            continue;

        panic("Unable to alloc param slots for syscall #%u", sys_n);
    }
}

static void
debug_tracing_dump_syscalls_fmt(void)
{
    const struct syscall_info *si;
    s8 fmt;

    for (si = tracing_metadata; si->sys_n != INVALID_SYSCALL; si++) {
        fmt = syscalls_fmts[si->sys_n];
        printk("sys #%u -> fmt %d\n", si->sys_n, fmt);
    }
}

void
get_traced_syscalls_str(char *buf, size_t len)
{
    preempt_lock_acquire(&traced_syscalls_lock);
    {
        memcpy(buf, traced_syscalls_str, MIN(len, TRACED_SYSCALLS_STR_LEN));
    }
    preempt_lock_release(&traced_syscalls_lock);
}

int
get_traced_syscalls_count(void)
{
    return traced_syscalls_count;
}

/*
 * Minimalistic wildcard matching function.
 *
 * It supports only '*' at the end of an expression like:
 *
 *    ab*      matches:  abc, ab, abcdefgh, etc.
 *      *      matches EVERYTHING
 *
 * And the jolly character '?' which matches exactly one character (any).
 *
 * NOTE:
 *    ab*c     matches NOTHING because '*' must be the last char, if present.
 *
 */
STATIC bool
simple_wildcard_match(const char *str, const char *expr)
{
    for (; *str && *expr; str++, expr++) {

        if (*expr == '*')
            return !expr[1]; /* always fail if '*' is NOT the last char */

        if (*str != *expr && *expr != '?')
            return false; /* not a match */
    }

    /* Both `expr` and `str` ended: match */
    if (!*expr && !*str)
        return true;

    /* If `str` just ended while `expr` has just one more '*': match */
    if (*expr == '*' && !expr[1])
        return true;

    return false; /* not a match */
}

STATIC int
handle_sys_trace_arg(const char *arg)
{
    struct bintree_walk_ctx ctx;
    struct symbol_node *n;
    bool match_sign = true;

    if (!*arg)
        return 0; /* empty string */

    if (*arg == '!') {

        if (!arg[1])
            return 0; /* empty negation string */

        match_sign = false;
        arg++;
    }

    bintree_in_order_visit_start(&ctx,
                                 syms_bintree,
                                 struct symbol_node,
                                 node,
                                 false);

    while ((n = bintree_in_order_visit_next(&ctx))) {

        if (simple_wildcard_match(n->name + 4, arg))
            new_traced_syscalls[n->sys_n] = match_sign;
    }

    return 0;
}

/* Makes the list that `str` describes, in `new_traced_syscalls` */
STATIC int
set_traced_syscalls_int(const char *str)
{
    char *p, buf[32];
    int rc;
    const char *s = str;

    if (strlen(str) >= TRACED_SYSCALLS_STR_LEN)
        return -ENAMETOOLONG;

    for (p = buf; *s; s++) {

        if (*s == ',' || *s == ' ') {
            *p = 0;
            p = buf;

            if ((rc = handle_sys_trace_arg(buf)))
                return rc;

            continue;
        }

        /* The last byte of the buffer is for the final \0 */
        if (p == buf + sizeof(buf) - 1)
            return -ENAMETOOLONG;

        *p++ = *s;
    }

    if (p > buf) {

        *p = 0;

        if ((rc = handle_sys_trace_arg(buf)))
            return rc;
    }

    return 0;
}

/* The new list replaces the old one, in its three forms */
static void
replace_traced_syscalls(const char *str)
{
    const size_t len = strlen(str);
    int count = 0;

    for (int i = 0; i < MAX_SYSCALLS; i++)
        count += new_traced_syscalls[i];

    preempt_lock_acquire(&traced_syscalls_lock);
    {
        memcpy(traced_syscalls, new_traced_syscalls, MAX_SYSCALLS);
        memcpy(traced_syscalls_str, str, len + 1);
        traced_syscalls_count = count;
    }
    preempt_lock_release(&traced_syscalls_lock);
}

int
set_traced_syscalls(const char *s)
{
    int rc;

    kmutex_lock(&traced_syscalls_set_lock);
    {
        bzero(new_traced_syscalls, MAX_SYSCALLS);

        /* The long part. A string that is not valid changes nothing */
        if (!(rc = set_traced_syscalls_int(s)))
            replace_traced_syscalls(s);
    }
    kmutex_unlock(&traced_syscalls_set_lock);
    return rc;
}

int
tracing_get_in_buffer_events_count(void)
{
    int rc;

    irq_lock_acquire(&tracing_rb_lock);
    {
        rc = (int)ringbuf_get_elems(&tracing_rb); // integer narrowing
    }
    irq_lock_release(&tracing_rb_lock);
    return rc;
}

static void
tracing_init_oom_panic(const char *buf_name)
{
    panic("Unable to allocate %s in init_tracing()", buf_name);
}

/* ----------------- /syst/tracing/events stream file ------------------- */

#if MOD_sysfs

static offt
tracing_events_load(struct sysobj *obj, void *data,
                    void *buf, offt sz, offt off)
{
    if (sz < (offt)sizeof(struct trace_event))
        return -EINVAL;

    if (read_trace_event_noblock((struct trace_event *)buf))
        return (offt)sizeof(struct trace_event);

    if (pending_signals())
        return -EINTR;

    /*
     * Park for up to 100ms waiting for an event. Returning -EAGAIN on
     * timeout (rather than looping back to a fresh kcond_wait) is the
     * key to a responsive userspace tracer: the dp tool's live loop
     * polls stdin between events, but the events read parks here in
     * the kernel — without a bounded wait, a 'q' / Enter keypress
     * sits in stdin until the next event arrives. With this 100ms
     * cap, the read returns -EAGAIN ten times a second when idle, the
     * userspace loop continues, picks up the keypress, and exits.
     *
     * Mirrors the cadence the in-kernel modules/debugpanel/dp_tracing.c
     * TUI used (read_trace_event(&e, KRN_TIMER_HZ / 10)).
     */
    if (kcond_wait_sig(&tracing_cond, NULL, KRN_TIMER_HZ / 10)) {

        /* Woken by an event — try the noblock read once more. */
        if (read_trace_event_noblock((struct trace_event *)buf))
            return (offt)sizeof(struct trace_event);
    }

    if (pending_signals())
        return -EINTR;

    return -EAGAIN;
}

/*
 * An event that a read took off the ring but did not copy to the reader is
 * lost. It is logged with printk(), as one line rendered by the function
 * below, so that it can still be recovered from the kernel's log.
 *
 * At most LOST_EV_TEXT_MAX chars of a printk event's text are shown, and the
 * line fits in LOST_EV_LINE_SZ: both within what printk() writes in one call.
 */
#define LOST_EV_TEXT_MAX                                      96
#define LOST_EV_LINE_SZ                                      200

/*
 * The text of a printk event, made printable: up to its first NUL (a full
 * buffer has none), without its trailing newlines, with each inner newline as
 * "\n" and any other control char as '?'. Longer than LOST_EV_TEXT_MAX
 * chars, it is cut there and ends with "...". `out` holds LOST_EV_TEXT_MAX + 4
 * bytes.
 */
static void
lost_event_printk_text(const struct printk_event_data *p, char *out)
{
    size_t len = 0, n = 0;

    while (len < sizeof(p->buf) && p->buf[len])
        len++;

    while (len > 0 && p->buf[len - 1] == '\n')
        len--;

    for (size_t i = 0; i < len; i++) {

        const u8 ch = (u8)p->buf[i];
        const size_t w = ch == '\n' ? 2 : 1;

        if (n + w > LOST_EV_TEXT_MAX) {
            memcpy(out + n, "...", 4);
            return;
        }

        if (ch == '\n') {
            out[n++] = '\\';
            out[n++] = 'n';
        } else {
            out[n++] = (ch < ' ' || ch == 0x7f) ? '?' : p->buf[i];
        }
    }

    out[n] = 0;
}

/* " (name)" after a number, or nothing when the number has no name */
static void
lost_event_name(char *buf, size_t sz, const char *name)
{
    if (name && *name)
        snprintk(buf, sz, " (%s)", name);
    else
        buf[0] = 0;
}

/* A signal's name, when it is a valid signal */
static const char *
lost_event_sig_name(int signum)
{
    return signum > 0 && signum < _NSIG ? get_signal_name(signum) : NULL;
}

/*
 * Renders a lost event as one line in `buf`, cut to fit `sz`: why it is
 * there, the event's time in seconds, its tid, and per type what is cheap and
 * safe to show.
 */
STATIC void
tracing_render_lost_event(const struct trace_event *e, char *buf, size_t sz)
{
    const u32 secs = (u32)(e->sys_time / TS_SCALE);
    const u32 usecs = (u32)((e->sys_time % TS_SCALE) / 1000);
    const u32 sys = e->sys_ev.sys;
    const int signum = e->sig_ev.signum;
    char text[LOST_EV_TEXT_MAX + 4];
    char what[LOST_EV_TEXT_MAX + 16];
    char nm[32];

    switch (e->type) {

        case te_sys_enter:
            lost_event_name(nm, sizeof(nm), tracing_get_syscall_name(sys));
            snprintk(what, sizeof(what), "syscall %u%s enter", sys, nm);
            break;

        case te_sys_exit:
            lost_event_name(nm, sizeof(nm), tracing_get_syscall_name(sys));
            snprintk(what, sizeof(what), "syscall %u%s exit, ret %ld",
                     sys, nm, e->sys_ev.retval);
            break;

        case te_printk:
            lost_event_printk_text(&e->p_ev, text);
            snprintk(what, sizeof(what), "printk \"%s\"", text);
            break;

        case te_signal_delivered:
            lost_event_name(nm, sizeof(nm), lost_event_sig_name(signum));
            snprintk(what, sizeof(what), "signal %d%s delivered", signum, nm);
            break;

        case te_killed:
            lost_event_name(nm, sizeof(nm), lost_event_sig_name(signum));
            snprintk(what, sizeof(what), "killed by signal %d%s", signum, nm);
            break;

        default:
            snprintk(what, sizeof(what), "type %d", (int)e->type);
            break;
    }

    snprintk(buf, sz, "tracing: lost event (copy to reader failed): "
                      "time %u.%06u, tid %d, %s",
                      secs, usecs, e->tid, what);
}

/*
 * The stream's on_undelivered(): runs in the reader's task, inside its read
 * of the events file, with no lock held. When printk() is traced, its line
 * becomes an event on the ring like any other: a later read takes it, and this
 * function is not called again until a read's copy fails again.
 */
static void
tracing_events_on_undelivered(struct sysobj *obj,
                              void *data,
                              const void *buf,
                              offt len,
                              offt delivered)
{
    struct trace_event e;
    char line[LOST_EV_LINE_SZ];

    if (len != (offt)sizeof(e))
        return;   /* not an event: load() returns whole events only */

    memcpy(&e, buf, sizeof(e));   /* `buf` is not aligned for an event */
    tracing_render_lost_event(&e, line, sizeof(line));
    printk("%s\n", line);
}

static const struct sysobj_prop_type tracing_events_prop_type = {
    .buf_type       = SYSFS_BUF_STREAM,
    .load           = &tracing_events_load,
    .on_undelivered = &tracing_events_on_undelivered,
};

/* A read of the stream loads one whole event, or fails with -EINVAL */
STATIC_ASSERT(sizeof(struct trace_event) <= SYSFS_LOAD_STORE_MAX);

DEF_STATIC_SYSOBJ_PROP(events, &tracing_events_prop_type);

/* ----------------- /syst/tracing/metadata immutable blob -------------- */

/*
 * Static metadata describing every traced syscall, exposed to userspace
 * as a single immutable read-only file. Built once at module init from
 * the in-memory tracing_metadata + slot allocation tables and never
 * mutated afterwards. Wire format defined in <tilck/common/tracing/wire.h>.
 *
 * The userspace tracer (dp -t / tracer) mmaps or read()s this file once
 * on startup and uses it to render trace events without needing any of
 * the kernel's struct sys_param_type / struct syscall_info layouts.
 */

static char *tracing_meta_blob;
static size_t tracing_meta_blob_size;

/*
 * Map a kernel `&ptype_X` pointer to its stable wire enum value. Single
 * source of truth lives here; userspace mirrors only the integer ids.
 */
static u8 tracing_ptype_to_id(const struct sys_param_type *t)
{
    if (t == &ptype_int)           return TR_PT_INT;
    if (t == &ptype_voidp)         return TR_PT_VOIDP;
    if (t == &ptype_oct)           return TR_PT_OCT;
    if (t == &ptype_errno_or_val)  return TR_PT_ERRNO_OR_VAL;
    if (t == &ptype_errno_or_ptr)  return TR_PT_ERRNO_OR_PTR;
    if (t == &ptype_open_flags)    return TR_PT_OPEN_FLAGS;
    if (t == &ptype_doff64)        return TR_PT_DOFF64;
    if (t == &ptype_whence)        return TR_PT_WHENCE;
    if (t == &ptype_int32_pair)    return TR_PT_INT32_PAIR;
    if (t == &ptype_u64_ptr)       return TR_PT_U64_PTR;
    if (t == &ptype_signum)        return TR_PT_SIGNUM;
    if (t == &ptype_buffer)        return TR_PT_BUFFER;
    if (t == &ptype_big_buf)       return TR_PT_BIG_BUF;
    if (t == &ptype_path)          return TR_PT_PATH;
    if (t == &ptype_iov_in)        return TR_PT_IOV_IN;
    if (t == &ptype_iov_out)       return TR_PT_IOV_OUT;

    /* Layer 1 — symbolic register-value ptypes. */
    if (t == &ptype_mmap_prot)        return TR_PT_MMAP_PROT;
    if (t == &ptype_mmap_flags)       return TR_PT_MMAP_FLAGS;
    if (t == &ptype_wait_options)     return TR_PT_WAIT_OPTIONS;
    if (t == &ptype_access_mode)      return TR_PT_ACCESS_MODE;
    if (t == &ptype_ioctl_cmd)        return TR_PT_IOCTL_CMD;
    if (t == &ptype_fcntl_cmd)        return TR_PT_FCNTL_CMD;
    if (t == &ptype_sigprocmask_how)  return TR_PT_SIGPROCMASK_HOW;
    if (t == &ptype_prctl_option)     return TR_PT_PRCTL_OPTION;
    if (t == &ptype_clone_flags)      return TR_PT_CLONE_FLAGS;
    if (t == &ptype_mount_flags)      return TR_PT_MOUNT_FLAGS;
    if (t == &ptype_madvise_advice)   return TR_PT_MADVISE_ADVICE;

    /* Layer 2 — context-dependent struct ptrs. */
    if (t == &ptype_ioctl_argp)       return TR_PT_IOCTL_ARGP;
    if (t == &ptype_fcntl_arg)        return TR_PT_FCNTL_ARG;

    /* Layer 3 — fixed struct ptrs. */
    if (t == &ptype_wstatus)          return TR_PT_WSTATUS;

    return TR_PT_NONE;
}

static void
tracing_fill_param(struct tr_wire_param *out,
                   const struct syscall_info *si,
                   const struct sys_param_info *pi)
{
    bzero(out, sizeof(*out));

    out->type_id        = pi->type ? tracing_ptype_to_id(pi->type)
                                   : TR_PT_NONE;
    out->kind           = (u8)pi->kind;
    out->invisible      = pi->invisible      ? 1 : 0;
    out->real_sz_in_ret = pi->real_sz_in_ret ? 1 : 0;
    out->helper_idx     = pi->helper_param_name
                          ? (s8)tracing_get_param_idx(si, pi->helper_param_name)
                          : -1;

    if (pi->name) {
        strncpy(out->name, pi->name, TR_PNAME_MAX - 1);
        out->name[TR_PNAME_MAX - 1] = '\0';
    }
}

static void
tracing_init_meta_blob(void)
{
    struct tr_wire_syscall *out;
    const u32 n_ptype = TR_PT_COUNT;

    /* Fixed mapping: index = enum tr_ptype_id value. */
    const struct sys_param_type *ptable[TR_PT_COUNT] = {
        [TR_PT_INT]            = &ptype_int,
        [TR_PT_VOIDP]          = &ptype_voidp,
        [TR_PT_OCT]            = &ptype_oct,
        [TR_PT_ERRNO_OR_VAL]   = &ptype_errno_or_val,
        [TR_PT_ERRNO_OR_PTR]   = &ptype_errno_or_ptr,
        [TR_PT_OPEN_FLAGS]     = &ptype_open_flags,
        [TR_PT_DOFF64]         = &ptype_doff64,
        [TR_PT_WHENCE]         = &ptype_whence,
        [TR_PT_INT32_PAIR]     = &ptype_int32_pair,
        [TR_PT_U64_PTR]        = &ptype_u64_ptr,
        [TR_PT_SIGNUM]         = &ptype_signum,
        [TR_PT_BUFFER]         = &ptype_buffer,
        [TR_PT_BIG_BUF]        = &ptype_big_buf,
        [TR_PT_PATH]           = &ptype_path,
        [TR_PT_IOV_IN]         = &ptype_iov_in,
        [TR_PT_IOV_OUT]        = &ptype_iov_out,
        [TR_PT_MMAP_PROT]       = &ptype_mmap_prot,
        [TR_PT_MMAP_FLAGS]      = &ptype_mmap_flags,
        [TR_PT_WAIT_OPTIONS]    = &ptype_wait_options,
        [TR_PT_ACCESS_MODE]     = &ptype_access_mode,
        [TR_PT_IOCTL_CMD]       = &ptype_ioctl_cmd,
        [TR_PT_FCNTL_CMD]       = &ptype_fcntl_cmd,
        [TR_PT_SIGPROCMASK_HOW] = &ptype_sigprocmask_how,
        [TR_PT_PRCTL_OPTION]    = &ptype_prctl_option,
        [TR_PT_CLONE_FLAGS]     = &ptype_clone_flags,
        [TR_PT_MOUNT_FLAGS]     = &ptype_mount_flags,
        [TR_PT_MADVISE_ADVICE]  = &ptype_madvise_advice,
        [TR_PT_IOCTL_ARGP]      = &ptype_ioctl_argp,
        [TR_PT_FCNTL_ARG]       = &ptype_fcntl_arg,
        [TR_PT_WSTATUS]         = &ptype_wstatus,
    };

    /* Count syscalls for which we have metadata (non-NULL entry in
     * syscalls_info, populated by tracing_populate_syscalls_info). */
    u32 n_sys = 0;

    for (u32 i = 0; i < MAX_SYSCALLS; i++)
        if (syscalls_info[i])
            n_sys++;

    tracing_meta_blob_size =
        sizeof(struct tr_wire_header)
        + n_ptype * sizeof(struct tr_wire_ptype_info)
        + n_sys   * sizeof(struct tr_wire_syscall);

    tracing_meta_blob = kzmalloc(tracing_meta_blob_size);

    if (!tracing_meta_blob)
        tracing_init_oom_panic("tracing_meta_blob");

    /* Header. */
    struct tr_wire_header *const h = (void *)tracing_meta_blob;
    *h = (struct tr_wire_header) {
        .magic         = TR_WIRE_MAGIC,
        .version       = TR_WIRE_VERSION,
        .ptype_count   = (u16)n_ptype,
        .syscall_count = n_sys,
    };

    /* ptype info table. */
    struct tr_wire_ptype_info *const pt = (void *)(h + 1);
    for (u32 i = 0; i < n_ptype; i++) {

        const struct sys_param_type *t = ptable[i];

        if (!t)
            continue; /* shouldn't happen given the static init above */

        pt[i].ui_type   = (u8)t->ui_type;
        pt[i].slot_size = (u8)t->slot_size;

        if (t->name) {
            strncpy(pt[i].name, t->name, sizeof(pt[i].name) - 1);
            pt[i].name[sizeof(pt[i].name) - 1] = '\0';
        }
    }

    /* Syscall table. */
    out = (void *)(pt + n_ptype);

    for (u32 sn = 0; sn < MAX_SYSCALLS; sn++) {

        const struct syscall_info *si = syscalls_info[sn];

        if (!si)
            continue;

        bzero(out, sizeof(*out));
        out->sys_n        = sn;
        out->n_params     = si->n_params;
        out->exp_block    = si->exp_block ? 1 : 0;
        out->ret_type_id  = si->ret_type ? tracing_ptype_to_id(si->ret_type)
                                                    : TR_PT_NONE;
        out->fmt          = (u8)syscalls_fmts[sn];

        for (int p = 0; p < TR_MAX_PARAMS; p++) {
            out->slots[p] = (*params_slots)[sn][p];
            tracing_fill_param(&out->params[p], si, &si->params[p]);
        }

        out++;
    }
}

static offt
tracing_meta_get_buf_sz(struct sysobj *obj, void *data)
{
    return (offt)tracing_meta_blob_size;
}

static offt
tracing_meta_load(struct sysobj *obj, void *data,
                  void *buf, offt sz, offt off)
{
    if (off < 0 || (size_t)off > tracing_meta_blob_size)
        return -EINVAL;

    const size_t remaining = tracing_meta_blob_size - (size_t)off;
    const size_t to_copy   = MIN((size_t)sz, remaining);

    memcpy(buf, tracing_meta_blob + off, to_copy);
    return (offt)to_copy;
}

static void *
tracing_meta_get_data_ptr(struct sysobj *obj, void *data)
{
    return tracing_meta_blob;
}

static const struct sysobj_prop_type tracing_meta_prop_type = {
    .buf_type     = SYSFS_BUF_IMMUTABLE,
    .get_buf_sz   = &tracing_meta_get_buf_sz,
    .load         = &tracing_meta_load,
    .get_data_ptr = &tracing_meta_get_data_ptr,
};

DEF_STATIC_SYSOBJ_PROP(metadata, &tracing_meta_prop_type);

DEF_STATIC_SYSOBJ_TYPE(tracing_sysobj_type,
                       &prop_events,
                       &prop_metadata,
                       NULL);

static void
register_tracing_sysfs_obj(void)
{
    /*
     * The `tracing` object IS a directory (every sysobj is); each prop
     * registered on its type becomes a file under /syst/tracing/. We
     * expose two:
     *   /syst/tracing/events    -- streaming live trace events
     *   /syst/tracing/metadata  -- immutable blob, syscall metadata
     */
    struct sysobj *tracing_obj =
        sysfs_create_obj(&tracing_sysobj_type, NULL, NULL);

    if (!tracing_obj)
        return;

    if (sysfs_register_obj(NULL, &sysfs_root_obj, "tracing", tracing_obj) < 0)
        sysfs_destroy_unregistered_obj(tracing_obj);
}

#else  /* !MOD_sysfs */

/*
 * Defensive stubs: in practice MOD_tracing has a hard dep on MOD_sysfs
 * (modules/tracing/module_deps), so this branch is unreachable when
 * the tracing module is being compiled in. The stubs let the file
 * still compile if someone forces a build matrix where MOD_tracing=1
 * and MOD_sysfs=0 (which CMake will reject at configure time anyway).
 */
static void tracing_init_meta_blob(void) { /* no-op */ }
static void register_tracing_sysfs_obj(void) { /* no-op */ }

#endif /* MOD_sysfs */

/*
 * It's not a part of init_trace_printk() because printk() calls that one while
 * drawing, and nobody can allocate memory there: see term_aux.h.
 */
void
alloc_trace_printk_buf(void)
{
    if (tracing_buf)
        return;

    if (!(tracing_buf = kzmalloc(TRACE_BUF_SIZE)))
        tracing_init_oom_panic("tracing_buf");
}

void
init_trace_printk(void)
{
    /*
     * Who comes second finds it done, also a printk() in an interrupt handler:
     * otherwise, the events already in the buffer would be lost.
     */
    irq_lock_acquire(&tracing_rb_lock);
    {
        if (!__trace_printk_initialized) {

            ASSERT(tracing_buf != NULL);
            ringbuf_init(&tracing_rb,
                         TRACE_BUF_SIZE / sizeof(struct trace_event),
                         sizeof(struct trace_event),
                         tracing_buf);

            kcond_init(&tracing_cond);
            __trace_printk_initialized = true;
        }
    }
    irq_lock_release(&tracing_rb_lock);
}

void
init_tracing(void)
{
    alloc_trace_printk_buf();
    init_trace_printk();

    if (!(syms_buf = kalloc_array_obj(struct symbol_node, MAX_SYSCALLS)))
        tracing_init_oom_panic("syms_buf");

    if (!(syscalls_info = kzalloc_array_obj(void *, MAX_SYSCALLS)))
        tracing_init_oom_panic("syscalls_info");

    if (!(params_slots = kmalloc(sizeof(*params_slots))))
        tracing_init_oom_panic("params_slots");

    if (!(syscalls_fmts = kzalloc_array_obj(s8, MAX_SYSCALLS)))
        tracing_init_oom_panic("syscalls_fmts");

    if (!(traced_syscalls = kmalloc(MAX_SYSCALLS)))
        tracing_init_oom_panic("traced_syscalls");

    if (!(new_traced_syscalls = kmalloc(MAX_SYSCALLS)))
        tracing_init_oom_panic("new_traced_syscalls");

    if (!(traced_syscalls_str = kmalloc(TRACED_SYSCALLS_STR_LEN)))
        tracing_init_oom_panic("traced_syscalls_str");

    foreach_symbol(elf_symbol_cb, NULL);

    tracing_populate_syscalls_info();
    tracing_allocate_slots_for_params();

    set_traced_syscalls("*");

    /* Build the immutable /syst/tracing/metadata blob from the now-
     * populated syscalls_info + params_slots + syscalls_fmts. After
     * this point the metadata is read-only by construction. */
    tracing_init_meta_blob();

    /* Expose /syst/tracing/{events,metadata} for the userspace `dp`
     * tool. MOD_tracing has a hard dep on MOD_sysfs (declared in
     * modules/tracing/module_deps), so this is unconditional. */
    register_tracing_sysfs_obj();

    /* Register the TILCK_CMD_DP_TRACE_* / DP_TASK_* sub-commands the
     * userspace tracer uses. They live in tracing_cmd.c so dp -t
     * keeps working even when MOD_debugpanel is compiled out. */
    tracing_register_dp_cmd_handlers();

    __tracing_initialized = true;
}

static struct module dp_module = {

    .name = "tracing",
    .priority = MOD_tracing_prio,
    .init = &init_tracing,
};

REGISTER_MODULE(&dp_module);
