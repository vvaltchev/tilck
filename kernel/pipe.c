/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_debug.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/atomics.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/fs/vfs.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/pipe.h>
#include <tilck/kernel/fs/kernelfs.h>
#include <tilck/kernel/io_cursor.h>
#include <tilck/kernel/list.h>
#include <tilck/kernel/ringbuf.h>
#include <tilck/kernel/sync.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/test/pipe.h>

#if KRN_HANG_DETECTION
    #include <tilck/kernel/timer.h>

/*
 * Per-pipe ring of recent {init, dup, close} events. The hang detector
 * dumps this alongside the pipe's read/write handle counts when a stuck
 * task is found waiting on the pipe's not_empty/writable cond, or in its
 * line of writers — it makes the "who closed which end and when" picture
 * obvious without needing to interleave a bunch of per-syscall printks.
 * 32 entries is enough to cover a typical pipeline lifecycle plus
 * fork-inheritance noise.
 */
#define PIPE_HISTORY 32

struct pipe_event {
    u64 ts;                       /* tick counter when the op happened    */
    int tid;                      /* tid that performed the op            */
    bool is_write;                /* RD vs WR end                         */
    u16 read_handles_after;       /* counters as observed AFTER the op,   */
    u16 write_handles_after;      /* so the trail is self-explaining      */
    char op;                      /* 'I'=init, 'D'=dup, 'C'=close         */
};
#endif /* KRN_HANG_DETECTION */

struct pipe {

    KOBJ_BASE_FIELDS

    char *buf;
    struct ringbuf rb;
    struct kmutex mutex;
    struct kcond writable_cond;     /* poll(), select(): pipe_write_ready() */
    struct kcond not_empty_cond;
    struct kcond err_cond;
    struct list writers;            /* the line of writers that wait */

    atomic_int_t read_handles;
    atomic_int_t write_handles;

#if KRN_HANG_DETECTION
    /* Hang-detector bookkeeping. Off the fast path; only touched
     * inside dup/close hooks and walked by the dump helper. */
    struct list_node all_pipes_node;
    struct pipe_event history[PIPE_HISTORY];
    u8 history_idx;
#endif
};

/*
 * A blocking writer that has to wait for room waits in the pipe's line of
 * writers, which keeps them in the order in which they began to wait, and only
 * the first one of the line may write. A writer that finds others waiting joins
 * the line at its end, even if its bytes would fit: otherwise, room taken by
 * later writers could keep a write that needs more of it waiting forever (one
 * of PIPE_ATOMIC_MAX bytes needs the pipe empty). A writer leaves the line as
 * soon as it has written: a large one that still has bytes to write waits
 * again at the end, behind the others.
 *
 * Each writer waits on its own condition, signalled only when it can go on, so
 * a read wakes at most one writer. A non-blocking writer never waits, so it
 * never takes a place in the line.
 *
 * It lives on the stack of its writer, which takes it out of the line before
 * returning; the line is read and changed only under the pipe's mutex.
 */
struct pipe_writer {
    struct list_node node;          /* its place in the line, while it waits */
    struct kcond cond;              /* signalled when it may go on: valid
                                     * only while it is in the line */
    size_t need;                    /* the room it waits for */
};

/* A write that fits in an empty pipe is always able to go on, eventually */
STATIC_ASSERT(PIPE_ATOMIC_MAX <= PIPE_BUF_SIZE);

#if KRN_HANG_DETECTION
/*
 * Global registry of every live pipe. Walked by
 * debug_dump_pipe_state_for_obj() to find a pipe by one of its cond /
 * mutex pointers when a stuck task is waiting on it. Mutation
 * (add / remove on create / destroy) is protected by disable_preemption,
 * which is enough because Tilck is single-CPU and the readers (dump)
 * also run preempt-disabled.
 */
static struct list all_pipes = STATIC_LIST_INIT(all_pipes);

/*
 * Append one entry to the pipe's ring buffer. Caller MUST already hold
 * p->mutex *or* be operating during pipe construction (no concurrent
 * access yet). The dup-side caller is the one exception: it cannot
 * take the mutex (see comment in pipe_on_handle_dup) so its snapshot
 * may race slightly with a concurrent close — accepted as a debug-only
 * inaccuracy.
 */
static void
record_pipe_event(struct pipe *p, char op, bool is_write)
{
    struct pipe_event *ev = &p->history[p->history_idx % PIPE_HISTORY];

    ev->ts = get_ticks();
    ev->tid = get_curr_tid();
    ev->op = op;
    ev->is_write = is_write;
    ev->read_handles_after = (u16)atomic_load(&p->read_handles);
    ev->write_handles_after = (u16)atomic_load(&p->write_handles);
    p->history_idx++;
}
#endif /* KRN_HANG_DETECTION */

/*
 * Moves bytes from the ring to the caller, one contiguous run of the ring at a
 * time. Only what the caller's memory accepted leaves the ring.
 */
STATIC size_t
pipe_copy_to(struct pipe *p, struct io_cursor *c)
{
    size_t tot = 0;
    size_t len, n;
    u8 *span;

    while ((len = ringbuf_read_span(&p->rb, &span)) > 0) {

        n = io_copy_to(c, span, len);
        ringbuf_read_commit(&p->rb, n);
        tot += n;

        if (n < len)
            break;
    }

    return tot;
}

/* As pipe_copy_to(), the other way: only what arrived enters the ring */
STATIC size_t
pipe_copy_from(struct pipe *p, struct io_cursor *c)
{
    size_t tot = 0;
    size_t len, n;
    u8 *span;

    while ((len = ringbuf_write_span(&p->rb, &span)) > 0) {

        n = io_copy_from(c, span, len);
        ringbuf_write_commit(&p->rb, n);
        tot += n;

        if (n < len)
            break;
    }

    return tot;
}

/* The free room in the pipe */
static inline size_t
pipe_room(struct pipe *p)
{
    return PIPE_BUF_SIZE - ringbuf_get_elems(&p->rb);
}

/*
 * As pipe_copy_from(), but all or nothing: copies all the bytes the cursor has
 * into the room, then commits them at once. If the copy stops short, nothing
 * enters the ring. Returns the bytes written: all of them, or zero.
 */
STATIC size_t
pipe_copy_whole_from(struct pipe *p, struct io_cursor *c)
{
    const size_t tot = c->left;
    size_t off = 0;
    size_t len, n;
    u8 *span;

    ASSERT(tot <= pipe_room(p));

    while (off < tot) {

        len = MIN(ringbuf_write_span_at(&p->rb, off, &span), tot - off);
        n = io_copy_from(c, span, len);
        off += n;

        if (n < len)
            return 0;
    }

    ringbuf_write_commit(&p->rb, tot);
    return tot;
}

/*
 * Signals the first writer of the line when it can go on: when the room is
 * enough for it, or when no reader is left (it then fails with EPIPE). Called
 * after anything that could make it so: a read, a writer leaving the line, the
 * last reader going away.
 */
static void
pipe_wake_first_writer(struct pipe *p)
{
    struct pipe_writer *w;

    if (list_is_empty(&p->writers))
        return;

    w = list_first_obj(&p->writers, struct pipe_writer, node);

    if (pipe_room(p) >= w->need || atomic_load(&p->read_handles) == 0)
        kcond_signal_one(&w->cond);
}

/*
 * True if the writer can write now: the room is enough, and no writer is
 * waiting before it. A non-blocking writer has no place in the line and does
 * not look at it: it writes whenever its bytes fit.
 */
static bool
pipe_writer_can_write(struct pipe *p, struct pipe_writer *w, bool nonblock)
{
    if (pipe_room(p) < w->need)
        return false;

    return nonblock                   ||
           list_is_empty(&p->writers) ||
           p->writers.first == &w->node;
}

/* The writer takes its place in the line, if it has none, and waits there */
static void
pipe_writer_wait(struct pipe *p, struct pipe_writer *w)
{
    if (!list_is_node_in_list(&w->node)) {
        kcond_init(&w->cond);
        list_add_tail(&p->writers, &w->node);
    }

    kcond_wait(&w->cond, &p->mutex, KCOND_WAIT_FOREVER);
}

/* The writer leaves the line, if it is in it: the next one may go on */
static void
pipe_writer_leave(struct pipe *p, struct pipe_writer *w)
{
    if (!list_is_node_in_list(&w->node))
        return;

    list_remove(&w->node);
    list_node_init(&w->node);
    kcond_destroy(&w->cond);
    pipe_wake_first_writer(p);
}

/*
 * A task with a stop pending leaves the pipe here, unlocked, until SIGCONT:
 * see stop_curr_task_in_wait(). Its caller starts over then, as everything
 * could have changed.
 */
static void pipe_stop_curr_task(struct pipe *p)
{
    kmutex_unlock(&p->mutex);
    stop_curr_task_in_wait();
    kmutex_lock(&p->mutex);
}

static ssize_t pipe_read(fs_handle h, struct io_cursor *c, offt *pos)
{
    struct kfs_handle *kh = h;
    struct pipe *p = (void *)kh->kobj;
    bool sig_pending = false;
    ssize_t rc = 0;

    ASSERT(*pos == 0);

    if (!c->left)
        return 0;

    kmutex_lock(&p->mutex);

    while (true) {

        if (UNLIKELY(get_curr_task()->stop_pending)) {

            /*
             * A stopped task takes no data. If it was woken up for some, that
             * wake-up goes to the next reader.
             */
            if (!ringbuf_is_empty(&p->rb))
                kcond_signal_one(&p->not_empty_cond);

            pipe_stop_curr_task(p);
            continue;
        }

        if (!ringbuf_is_empty(&p->rb)) {
            rc = (ssize_t)pipe_copy_to(p, c);
            break; /* We read something, or the copy failed */
        }

        if (atomic_load(&p->write_handles) == 0) {
            /* No more writers, always return 0, no matter what. */
            break;
        }

        if (kh->fl_flags & O_NONBLOCK) {
            rc = -EAGAIN;
            break;
        }

        /* Wait for writers to fill up the buffer */
        kcond_wait(&p->not_empty_cond, &p->mutex, KCOND_WAIT_FOREVER);

        /* After wake up */
        if (pending_signals()) {
            sig_pending = true;
            break;
        }
    }

    if (rc > 0) {

        const size_t room = pipe_room(p);

        /*
         * We made room. If the pipe has just become writable (see
         * pipe_write_ready()), wake up whoever polls for that: only then, as
         * its answer did not change otherwise. And wake up the first writer
         * of the line, if the room is now enough for it (see pipe_writer).
         */
        if (room >= PIPE_ATOMIC_MAX && room - (size_t)rc < PIPE_ATOMIC_MAX)
            kcond_signal_all(&p->writable_cond);

        pipe_wake_first_writer(p);
    }

    /*
     * Wake up one blocked reader instead of all of them.
     *
     * Rationale: it is totally possible that just a single reader will empty
     * the whole buffer and, after that, the other readers will wake up just to
     * discover they need to go back sleeping again. To spare those unnecessary
     * context switches, a writer wakes up a single reader and, after it's done,
     * the reader wakes up another one if the buffer is still not empty.
     */
    if (!ringbuf_is_empty(&p->rb)) {
        /* The buffer is not empty: wake up one more reader, if any */
        kcond_signal_one(&p->not_empty_cond);
    }

    /* Unlock the pipe's state lock and return */
    kmutex_unlock(&p->mutex);
    return !sig_pending ? rc : -EINTR;
}

/*
 * A write of at most PIPE_ATOMIC_MAX bytes is atomic: it waits until all of
 * them fit, then puts them in the pipe at once, as one contiguous piece; with
 * O_NONBLOCK, it puts them if they fit now, or fails with EAGAIN. A larger
 * write puts what fits and waits for room for the rest, until all of it is
 * written, in pieces between which other writes can land; with O_NONBLOCK, it
 * puts what fits now and returns that count, or fails with EAGAIN if the pipe
 * is full.
 *
 * A write that stops early returns the count written so far or, if it wrote
 * nothing, the reason: EPIPE (with SIGPIPE, sent anyway) when no reader is
 * left, EINTR on a signal while it waits, or the copy's error, through the VFS,
 * when the caller's memory fails. An atomic write then puts nothing.
 */
static ssize_t pipe_write(fs_handle h, struct io_cursor *c, offt *pos)
{
    struct kfs_handle *kh = h;
    struct pipe *p = (void *)kh->kobj;
    const bool nonblock = !!(kh->fl_flags & O_NONBLOCK);
    const bool whole = c->left <= PIPE_ATOMIC_MAX;
    struct pipe_writer w;
    size_t written = 0;
    ssize_t rc = 0;
    size_t n;

    ASSERT(*pos == 0);

    if (!c->left)
        return 0;

    w.need = whole ? c->left : 1;
    list_node_init(&w.node);

    kmutex_lock(&p->mutex);

    while (true) {

        if (UNLIKELY(get_curr_task()->stop_pending)) {

            /*
             * A stopped task writes nothing, and gives up its place in the
             * line: the next writer goes on.
             */
            pipe_writer_leave(p, &w);
            pipe_stop_curr_task(p);
            continue;
        }

        if (atomic_load(&p->read_handles) == 0) {

            /* Broken pipe */
            send_signal(get_curr_pid(), SIGPIPE, true);
            rc = -EPIPE;
            break;
        }

        if (pipe_writer_can_write(p, &w, nonblock)) {

            n = whole ? pipe_copy_whole_from(p, c) : pipe_copy_from(p, c);
            written += n;

            /* Wake up one blocked reader: see the comments in pipe_read() */
            if (n > 0)
                kcond_signal_one(&p->not_empty_cond);

            /* After writing, a writer gives its turn to the next one */
            pipe_writer_leave(p, &w);

            if (!c->left || c->err)
                break; /* All written, or the copy failed */

            continue; /* The pipe is full: a large write goes on */
        }

        if (nonblock) {
            rc = -EAGAIN;
            break;
        }

        if (pending_signals()) {
            rc = -EINTR;
            break;
        }

        /* Wait for a reader to make room, and for our turn */
        pipe_writer_wait(p, &w);
    }

    pipe_writer_leave(p, &w);
    kmutex_unlock(&p->mutex);
    return written ? (ssize_t)written : rc;
}

static int pipe_read_ready(fs_handle h)
{
    bool ret;
    struct kfs_handle *kh = h;
    struct pipe *p = (void *)kh->kobj;

    kmutex_lock(&p->mutex);
    {
        ret = !ringbuf_is_empty(&p->rb) ||
                atomic_load(&p->write_handles) == 0;
    }
    kmutex_unlock(&p->mutex);
    return ret;
}

static struct kcond *pipe_get_rready_cond(fs_handle h)
{
    struct kfs_handle *kh = h;
    struct pipe *p = (void *)kh->kobj;
    return &p->not_empty_cond;
}

/*
 * As on Linux, a pipe is writable when a write of PIPE_BUF bytes would not
 * block: when the room is at least PIPE_ATOMIC_MAX, or when no reader is left,
 * as a write then fails at once (poll() also reports POLLERR then, see
 * pipe_except_ready()). Today's pipe holds PIPE_BUF_SIZE bytes, so writable
 * means empty. Being told "writable", a non-blocking writer of a record does
 * not get EAGAIN for lack of room, unless another write takes the room first.
 *
 * The line of writers does not count here: a non-blocking writer does not
 * look at it, and a blocking one may still wait behind it (see pipe_writer).
 */
static int pipe_write_ready(fs_handle h)
{
    bool ret;
    struct kfs_handle *kh = h;
    struct pipe *p = (void *)kh->kobj;

    kmutex_lock(&p->mutex);
    {
        ret = pipe_room(p) >= PIPE_ATOMIC_MAX ||
                atomic_load(&p->read_handles) == 0;
    }
    kmutex_unlock(&p->mutex);
    return ret;
}

static struct kcond *pipe_get_wready_cond(fs_handle h)
{
    struct kfs_handle *kh = h;
    struct pipe *p = (void *)kh->kobj;
    return &p->writable_cond;
}

static int pipe_except_ready(fs_handle h)
{
    struct kfs_handle *kh = h;
    struct pipe *p = (void *)kh->kobj;
    int ret = 0;

    kmutex_lock(&p->mutex);
    {
        if (atomic_load(&p->read_handles) == 0)
            ret |= POLLERR;

        if (atomic_load(&p->write_handles) == 0)
            ret |= POLLHUP;
    }
    kmutex_unlock(&p->mutex);
    return ret;
}

static struct kcond *pipe_get_except_cond(fs_handle h)
{
    struct kfs_handle *kh = h;
    struct pipe *p = (void *)kh->kobj;
    return &p->err_cond;
}

/*
 * Each end of a pipe has one operation. For the other one, it is never ready:
 * with no func at all, select() and poll() would take it as always ready.
 */
static int pipe_never_ready(fs_handle h)
{
    return false;
}

static const struct file_ops static_ops_pipe_read_end =
{
    .read = pipe_read,
    .read_ready = pipe_read_ready,
    .write_ready = pipe_never_ready,
    .except_ready = pipe_except_ready,
    .get_rready_cond = pipe_get_rready_cond,
    .get_except_cond = pipe_get_except_cond,
};

static const struct file_ops static_ops_pipe_write_end =
{
    .write = pipe_write,
    .read_ready = pipe_never_ready,
    .except_ready = pipe_except_ready,
    .write_ready = pipe_write_ready,
    .get_wready_cond = pipe_get_wready_cond,
    .get_except_cond = pipe_get_except_cond,
};

void destroy_pipe(struct pipe *p)
{
#if KRN_HANG_DETECTION
    disable_preemption();
    {
        list_remove(&p->all_pipes_node);
    }
    enable_preemption();
#endif

    ASSERT(list_is_empty(&p->writers));
    kcond_destroy(&p->err_cond);
    kcond_destroy(&p->not_empty_cond);
    kcond_destroy(&p->writable_cond);
    kmutex_destroy(&p->mutex);
    ringbuf_destory(&p->rb);
    kfree2(p->buf, PIPE_BUF_SIZE);
    kfree_obj(p, struct pipe);
}

#if KRN_HANG_DETECTION

struct pipe *debug_get_pipe_for_handle(fs_handle h, bool *is_write_end)
{
    struct kfs_handle *kh;
    struct fs_handle_base *hb = h;

    if (!h)
        return NULL;

    /* Discriminate by file_ops pointer comparison: kfs_handle is shared
     * across all kernelfs object kinds, but the fops table is unique
     * per pipe end. Pipes are the only kernelfs consumer today; if
     * another one shows up, this stays correct because we explicitly
     * test against pipe-specific fops only. */
    if (hb->fops == &static_ops_pipe_read_end) {
        *is_write_end = false;
    } else if (hb->fops == &static_ops_pipe_write_end) {
        *is_write_end = true;
    } else {
        return NULL;
    }

    kh = (void *)h;
    return (struct pipe *)kh->kobj;
}

/*
 * True if `obj` is the condition of a writer in the pipe's line. The line
 * changes under the pipe's mutex, so it is walked only when nobody holds the
 * mutex: we run with preemption disabled, and a holder could have been
 * preempted halfway through a change.
 */
static bool
debug_is_writer_in_line(struct pipe *p, void *obj)
{
    struct pipe_writer *w;

    if (p->mutex.owner_task)
        return false;

    list_for_each_ro(w, &p->writers, node) {
        if (obj == &w->cond)
            return true;
    }

    return false;
}

void debug_dump_pipe_state_for_obj(void *obj)
{
    struct pipe *p;
    struct pipe_writer *w;

    ASSERT(!is_preemption_enabled());

    list_for_each_ro(p, &all_pipes, all_pipes_node) {

        if (obj != &p->not_empty_cond        &&
            obj != &p->writable_cond         &&
            obj != &p->err_cond              &&
            obj != &p->mutex                 &&
            !debug_is_writer_in_line(p, obj))
        {
            continue;
        }

        const char *which =
            obj == &p->not_empty_cond ? "not_empty_cond" :
            obj == &p->writable_cond  ? "writable_cond"  :
            obj == &p->err_cond       ? "err_cond"       :
            obj == &p->mutex          ? "mutex"          :
                                        "writer_cond";

        printk(NO_PREFIX "    pipe(%p) [%s]: read_handles=%d write_handles=%d "
               "rb_used=%zu/%u\n",
               p, which,
               atomic_load(&p->read_handles),
               atomic_load(&p->write_handles),
               ringbuf_get_elems(&p->rb), (unsigned)PIPE_BUF_SIZE);

        /* The line of writers, first to last, when it can be walked */
        if (!p->mutex.owner_task) {
            list_for_each_ro(w, &p->writers, node) {
                printk(NO_PREFIX "      writer_cond(%p) need=%zu\n",
                       &w->cond, w->need);
            }
        }

        /* Replay the per-pipe event ring in chronological order
         * (oldest first). Empty slots (op == 0) are pre-recording
         * leftovers from kzalloc; skip them. */
        for (int i = 0; i < PIPE_HISTORY; i++) {
            u8 idx = (u8)((p->history_idx + i) % PIPE_HISTORY);
            struct pipe_event *ev = &p->history[idx];
            if (ev->op == 0)
                continue;
            printk(NO_PREFIX
                   "      ts=%llu tid=%d op=%c %s -> r=%u w=%u\n",
                   (ulonglong)ev->ts, ev->tid, ev->op,
                   ev->is_write ? "WR" : "RD",
                   (unsigned)ev->read_handles_after,
                   (unsigned)ev->write_handles_after);
        }
    }
}

#endif /* KRN_HANG_DETECTION */

static void pipe_on_handle_close(fs_handle h)
{
    int old;
    struct kfs_handle *kh = h;
    struct pipe *p = (void *)kh->kobj;

    /*
     * Take p->mutex around BOTH the handle-count decrement and the wakeup
     * broadcast. Every reader/writer in pipe_read()/pipe_write() checks
     * read_handles/write_handles inside this same mutex right before deciding
     * to call kcond_wait(). If we decremented and signalled outside the
     * mutex, a reader that had just observed write_handles > 0 and was about
     * to enter kcond_wait could be preempted between the predicate check and
     * the wait; this close path would then signal an empty wait_list, and
     * the reader would later sleep forever (lost wakeup -> tid stuck waiting
     * on an EOF that nobody will ever broadcast).
     */
    kmutex_lock(&p->mutex);
    {
        old = atomic_fetch_sub(
            (kh->fl_flags & O_WRONLY) ? &p->write_handles : &p->read_handles,
            1
        );

        ASSERT(old > 0);

#if KRN_HANG_DETECTION
        record_pipe_event(p, 'C', !!(kh->fl_flags & O_WRONLY));
#endif

        if (old == 1) {
            kcond_signal_all(&p->writable_cond);
            kcond_signal_all(&p->not_empty_cond);
            kcond_signal_all(&p->err_cond);

            /*
             * With no reader left, the writers in the line fail with EPIPE,
             * one after the other: each one leaving wakes up the next.
             */
            pipe_wake_first_writer(p);
        }
    }
    kmutex_unlock(&p->mutex);
}

static void pipe_on_handle_dup(fs_handle h)
{
    struct kfs_handle *kh = h;
    struct pipe *p = (void *)kh->kobj;
    bool is_write = !!(kh->fl_flags & O_WRONLY);

    /*
     * MUST NOT take p->mutex here. This callback runs inside fork's
     * fork_dup_all_handles(), which executes with preemption disabled
     * (do_fork holds disable_preemption around the whole handle copy).
     * kmutex_lock() can block, and a blocking call from a preempt-disabled
     * context trips ASSERT(get_preempt_disable_count()==1) inside
     * save_regs_and_schedule().
     *
     * The atomic increment is correct on its own; the per-pipe history
     * snapshot below races slightly with a concurrent close (the recorded
     * read_handles/write_handles snapshot may be off by a concurrent
     * decrement) but that's acceptable for a debug aid.
     */
    if (is_write)
        atomic_fetch_add(&p->write_handles, 1);
    else
        atomic_fetch_add(&p->read_handles, 1);

#if KRN_HANG_DETECTION
    record_pipe_event(p, 'D', is_write);
#endif
}

struct pipe *create_pipe(void)
{
    struct pipe *p;

    if (!(p = (void *)kzalloc_obj(struct pipe)))
        return NULL;

    if (!(p->buf = kmalloc(PIPE_BUF_SIZE))) {
        kfree_obj(p, struct pipe);
        return NULL;
    }

    p->on_handle_close = &pipe_on_handle_close;
    p->on_handle_dup = &pipe_on_handle_dup;
    p->destory_obj = (void *)&destroy_pipe;
    ringbuf_init(&p->rb, PIPE_BUF_SIZE, 1, p->buf);
    kmutex_init(&p->mutex, 0);
    kcond_init(&p->writable_cond);
    kcond_init(&p->not_empty_cond);
    kcond_init(&p->err_cond);
    list_init(&p->writers);

#if KRN_HANG_DETECTION
    /* history[] zero-initialized by kzalloc_obj; history_idx starts at 0 */
    list_node_init(&p->all_pipes_node);

    /* Record creation event (no concurrent access yet, no need for mutex) */
    record_pipe_event(p, 'I', false);

    disable_preemption();
    {
        list_add_tail(&all_pipes, &p->all_pipes_node);
    }
    enable_preemption();
#endif

    return p;
}

fs_handle pipe_create_read_handle(struct pipe *p)
{
    fs_handle res = NULL;

    res = kfs_create_new_handle(&static_ops_pipe_read_end, (void *)p, O_RDONLY);

    if (res != NULL)
        atomic_fetch_add(&p->read_handles, 1);

    return res;
}

fs_handle pipe_create_write_handle(struct pipe *p)
{
    fs_handle res = NULL;

    res = kfs_create_new_handle(&static_ops_pipe_write_end, (void*)p, O_WRONLY);

    if (res != NULL)
        atomic_fetch_add(&p->write_handles, 1);

    return res;
}

bool is_pipe_handle(fs_handle h)
{
    const struct fs_handle_base *hb = h;

    return hb->fops == &static_ops_pipe_read_end ||
           hb->fops == &static_ops_pipe_write_end;
}
