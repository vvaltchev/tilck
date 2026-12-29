/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/string_util.h>

#include <tilck/kernel/self_tests.h>
#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/process.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/syscalls.h>
#include <tilck/kernel/pipe.h>
#include <tilck/kernel/fs/vfs.h>

/*
 * The kernel threads belong to one process, so they have one table of
 * descriptors, and nobody else uses that. They do here what two threads of a
 * program can do: one uses a descriptor and the other one closes it.
 */

#define FD_READ       3
#define FD_WRITE      4
#define FD_OTHER      5

static char open_file_buf[8];

/* What open() does, with a handle that we have already */
static void open_file_set_fd(int fd, fs_handle h)
{
    struct process *const pi = get_curr_proc();

    VERIFY(h != NULL);
    kmutex_lock(&pi->fslock);
    {
        VERIFY(!pi->handles[fd]);
        pi->handles[fd] = h;
    }
    kmutex_unlock(&pi->fslock);
}

static bool open_file_is_open(int fd)
{
    const fs_handle h = get_fs_handle(fd);

    if (h)
        put_fs_handle(h);

    return h != NULL;
}

/* As read(FD_READ), but in a buffer of the kernel: the pipe is empty */
static void open_file_reader(void *unused)
{
    const fs_handle h = get_fs_handle(FD_READ);

    VERIFY(h != NULL);
    VERIFY(vfs_read(h, open_file_buf, sizeof(open_file_buf)) == 4);
    put_fs_handle(h);
}

/* Waits for a thread to block. It must not end before that. */
static void open_file_wait_for_sleep(int tid)
{
    enum task_state state;
    struct task *ti;

    do {

        kernel_sleep(1);

        disable_preemption();
        {
            ti = get_task(tid);
            VERIFY(ti != NULL);
            state = atomic_load(&ti->state);
        }
        enable_preemption();
        VERIFY(state != TASK_STATE_ZOMBIE);

    } while (state != TASK_STATE_SLEEPING);
}

/* Has the pipe lost its last reader? */
static bool open_file_is_pipe_broken(void)
{
    const fs_handle h = get_fs_handle(FD_WRITE);
    int events;

    VERIFY(h != NULL);
    events = vfs_except_ready(h);
    put_fs_handle(h);
    return events != 0;
}

/*
 * While a thread is blocked in a read() on a pipe, the descriptor is closed, or
 * replaced by a dup2(). The number is free at once, or it's of the other file,
 * and the read() goes on with the pipe, which loses its reader only after that.
 */
static void open_file_close_in_use(bool use_dup2)
{
    struct pipe *p;
    fs_handle h;
    int tid;

    printk("- %s\n", use_dup2 ? "dup2()" : "close()");
    bzero(open_file_buf, sizeof(open_file_buf));

    VERIFY((p = create_pipe()) != NULL);
    open_file_set_fd(FD_READ, pipe_create_read_handle(p));
    open_file_set_fd(FD_WRITE, pipe_create_write_handle(p));
    VERIFY(vfs_open("/dev/null", &h, O_RDWR, 0) == 0);
    open_file_set_fd(FD_OTHER, h);

    VERIFY((tid = kthread_create(&open_file_reader, 0, NULL)) > 0);
    open_file_wait_for_sleep(tid);

    if (use_dup2) {

        VERIFY(sys_dup2(FD_OTHER, FD_READ) == FD_READ);
        h = get_fs_handle(FD_READ);
        VERIFY(h && !is_pipe_handle(h));
        put_fs_handle(h);

    } else {

        VERIFY(sys_close(FD_READ) == 0);
        VERIFY(!open_file_is_open(FD_READ));
        VERIFY(sys_close(FD_READ) == -EBADF);
    }

    VERIFY(!open_file_is_pipe_broken());
    h = get_fs_handle(FD_WRITE);
    VERIFY(vfs_write(h, "abcd", 4) == 4);
    put_fs_handle(h);

    kthread_join(tid, true);
    VERIFY(!memcmp(open_file_buf, "abcd", 4));
    VERIFY(open_file_is_pipe_broken());

    if (use_dup2)
        VERIFY(sys_close(FD_READ) == 0);

    VERIFY(sys_close(FD_WRITE) == 0);
    VERIFY(sys_close(FD_OTHER) == 0);
}

static void open_file_dir_seeker(void *h)
{
    VERIFY(vfs_seek(h, 2, SEEK_SET) == 2);
}

/*
 * The entries of a directory of ramfs come and go with the exclusive lock of
 * the file system held. An lseek() walks them, so it has to wait for that.
 */
static void open_file_seek_in_locked_dir(void)
{
    struct fs_handle_base *hb;
    fs_handle h;
    int tid;

    printk("- lseek() on a directory\n");
    VERIFY(vfs_open("/", &h, O_RDONLY, 0) == 0);
    hb = h;

    vfs_fs_exlock(hb->fs);
    {
        VERIFY((tid = kthread_create(&open_file_dir_seeker, 0, h)) > 0);
        open_file_wait_for_sleep(tid);
        VERIFY(hb->dir_pos == 0);
    }
    vfs_fs_exunlock(hb->fs);

    kthread_join(tid, true);
    VERIFY(hb->dir_pos == 2);
    vfs_close(h);
}

/*
 * A file whose read() sleeps between the two halves of what it does: it looks
 * at the position, and then moves it by one.
 */

#define SLOW_READS    5

static int slow_seen[2 * SLOW_READS];   /* how many reads began at each one */
static int slow_inside;                 /* how many are there now... */
static int slow_max_inside;             /* ...and the most at the same time */

static ssize_t slow_read(fs_handle h, struct io_cursor *c, offt *pos)
{
    const offt p = *pos;

    disable_preemption();
    {
        slow_seen[p]++;
        slow_inside++;
        slow_max_inside = MAX(slow_max_inside, slow_inside);
    }
    enable_preemption();

    kernel_sleep(1);

    disable_preemption();
    {
        slow_inside--;
    }
    enable_preemption();

    *pos = p + 1;
    return 1;
}

static offt slow_seek(fs_handle h, offt off, int whence)
{
    return -EINVAL;
}

static const struct file_ops slow_ops_with_pos = {
    .read = slow_read,
    .seek = slow_seek,
};

static const struct file_ops slow_ops_stream = {
    .read = slow_read,
};

static void open_file_slow_reader(void *h)
{
    char c;

    for (int i = 0; i < SLOW_READS; i++)
        VERIFY(vfs_read(h, &c, 1) == 1);
}

/*
 * Two threads read from one open file at the same time. If it has a position,
 * each read() is whole: it begins where the one before it ended. Otherwise it's
 * a stream, and they don't wait for each other.
 */
static void open_file_two_readers(bool with_pos)
{
    struct fs_handle_base *hb;
    fs_handle h;
    int tids[2];

    printk("- two readers, %s position\n", with_pos ? "with a" : "no");
    bzero(slow_seen, sizeof(slow_seen));
    slow_max_inside = 0;

    /* Any file is fine, as its functions are replaced */
    VERIFY(vfs_open("/dev/null", &h, O_RDONLY, 0) == 0);
    hb = h;
    hb->fops = with_pos ? &slow_ops_with_pos : &slow_ops_stream;

    for (int i = 0; i < 2; i++)
        VERIFY((tids[i] = kthread_create(&open_file_slow_reader, 0, h)) > 0);

    kthread_join_all(tids, ARRAY_SIZE(tids), true);
    VERIFY(slow_max_inside == (with_pos ? 1 : 2));

    if (with_pos) {

        for (int i = 0; i < 2 * SLOW_READS; i++)
            VERIFY(slow_seen[i] == 1);

        VERIFY(hb->h_fpos == 2 * SLOW_READS);
    }

    vfs_close(h);
}

enum pos_op {
    POS_OP_READ,
    POS_OP_WRITE,
    POS_OP_LSEEK,
    POS_OP_GETDENTS,
    POS_OP_PREAD,
    POS_OP_PWRITE,
    POS_OP_COUNT,
};

struct pos_op_ctx {
    enum pos_op op;
    fs_handle file;
    fs_handle dir;
};

static void open_file_do_pos_op(void *arg)
{
    struct pos_op_ctx *ctx = arg;
    char buf[2] = "x";

    switch (ctx->op) {

        case POS_OP_READ:
            VERIFY(vfs_read(ctx->file, buf, 1) == 1);
            break;

        case POS_OP_WRITE:
            VERIFY(vfs_write(ctx->file, buf, 1) == 1);
            break;

        case POS_OP_LSEEK:
            VERIFY(vfs_seek(ctx->file, 0, SEEK_SET) == 0);
            break;

        case POS_OP_GETDENTS:
            /* There is no room for any entry */
            VERIFY(vfs_getdents64(ctx->dir, NULL, 0) == -EINVAL);
            break;

        case POS_OP_PREAD:
            VERIFY(vfs_pread(ctx->file, buf, 1, 0) == 1);
            break;

        case POS_OP_PWRITE:
            VERIFY(vfs_pwrite(ctx->file, buf, 1, 0) == 1);
            break;

        default:
            NOT_REACHED();
    }
}

/* Who uses the position of an open file waits for its lock, and only they do */
static void open_file_who_takes_the_lock(void)
{
    static const char path[] = "/se_open_file";
    struct fs_handle_base *hb;
    struct pos_op_ctx ctx;
    int tid;

    printk("- who takes the lock\n");
    VERIFY(vfs_open(path, &ctx.file, O_CREAT | O_RDWR, 0644) == 0);
    VERIFY(vfs_write(ctx.file, "abcd", 4) == 4);
    VERIFY(vfs_seek(ctx.file, 0, SEEK_SET) == 0);
    VERIFY(vfs_open("/", &ctx.dir, O_RDONLY, 0) == 0);

    for (int op = 0; op < POS_OP_COUNT; op++) {

        const bool waits = op < POS_OP_PREAD;

        ctx.op = op;
        hb = op == POS_OP_GETDENTS ? ctx.dir : ctx.file;

        kmutex_lock(&hb->lock);
        {
            tid = kthread_create(&open_file_do_pos_op, 0, &ctx);
            VERIFY(tid > 0);

            if (waits)
                open_file_wait_for_sleep(tid);
            else
                kthread_join(tid, true);
        }
        kmutex_unlock(&hb->lock);

        if (waits)
            kthread_join(tid, true);
    }

    vfs_close(ctx.dir);
    vfs_close(ctx.file);
    VERIFY(vfs_unlink(path) == 0);
}

void selftest_open_file(void)
{
    open_file_close_in_use(false);
    open_file_close_in_use(true);
    open_file_seek_in_locked_dir();
    open_file_two_readers(true);
    open_file_two_readers(false);
    open_file_who_takes_the_lock();
    se_regular_end();
}

REGISTER_SELF_TEST(open_file, se_short, &selftest_open_file)
