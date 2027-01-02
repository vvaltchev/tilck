/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * The memory of a process and the one of its child are two different things
 * after a fork(), whatever the kernel shares between them to make the fork()
 * cheap: pages and, on some architectures, whole page tables. These tests
 * change one of the two address spaces, in all the ways that a process has, and
 * check that the other one does not see it, or the other way around.
 */

#include <tilck_gen_headers/config_mm.h>

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <errno.h>
#include <stdlib.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/mman.h>

#include "devshell.h"
#include "test_common.h"

/* More than two page tables, on every architecture (4 MB each on i386) */
#define FMEM_SIZE                                   (10 * MB)
#define FMEM_PAGE                                        4096
#define FMEM_PAGES                    (FMEM_SIZE / FMEM_PAGE)

/* A step of ~1 MB, for the tests that don't need to touch all the pages */
#define FMEM_STEP                                         251

static const char fmem_file[] = "/tmp/fork_mem_file";

/* The first word and the last one of the n-th page at `buf` */
static volatile unsigned *fmem_word(void *buf, size_t n, bool last)
{
    return (unsigned *)((char *)buf + n * FMEM_PAGE)
            + (last ? FMEM_PAGE / sizeof(unsigned) - 1 : 0);
}

static unsigned fmem_val(char owner, size_t n)
{
    return ((unsigned)owner << 24) | (unsigned)n;
}

static void fmem_write_page(void *buf, size_t n, char owner)
{
    *fmem_word(buf, n, false) = fmem_val(owner, n);
    *fmem_word(buf, n, true) = fmem_val(owner, n);
}

static void fmem_write(void *buf, size_t first, size_t end, char owner)
{
    for (size_t n = first; n < end; n++)
        fmem_write_page(buf, n, owner);
}

/* Is `owner` the last one that wrote to the n-th page at `buf`? */
static bool fmem_is_page_of(void *buf, size_t n, char owner)
{
    return *fmem_word(buf, n, false) == fmem_val(owner, n) &&
           *fmem_word(buf, n, true) == fmem_val(owner, n);
}

static bool fmem_is_of(void *buf, size_t first, size_t end, char owner)
{
    for (size_t n = first; n < end; n++) {

        if (!fmem_is_page_of(buf, n, owner)) {
            printf("[%d] page %zu: 0x%x instead of 0x%x\n", getpid(), n,
                   *fmem_word(buf, n, false), fmem_val(owner, n));
            return false;
        }
    }

    return true;
}

/* Are those pages all zero, as the ones that the kernel has just given are? */
static bool fmem_is_zero(void *buf, size_t first, size_t end)
{
    const unsigned *const words = (void *)fmem_word(buf, first, false);
    const size_t count = (end - first) * FMEM_PAGE / sizeof(unsigned);

    for (size_t i = 0; i < count; i++) {

        if (words[i]) {
            printf("[%d] word %zu: 0x%x instead of 0\n",
                   getpid(), i, words[i]);
            return false;
        }
    }

    return true;
}

static void *fmem_mmap(size_t size)
{
    void *res = mmap(NULL, size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    DEVSHELL_CMD_ASSERT(res != MAP_FAILED);
    return res;
}

/* Is there something mapped at `ptr`? The kernel reads it, not us */
static bool fmem_is_mapped(void *ptr)
{
    int fds[2], rc, err;

    rc = pipe(fds);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = write(fds[1], ptr, 1);
    err = errno;
    close(fds[0]);
    close(fds[1]);

    DEVSHELL_CMD_ASSERT(rc == 1 || err == EFAULT);
    return rc == 1;
}

/*
 * A child, and the pipes to take turns with it: the child runs `func`, and each
 * of the two sides waits, in fmem_turn(), until the other one calls it or ends.
 */
struct fmem_child {

    int pid;
    int rfd;
    int wfd;
};

typedef void (*fmem_child_func)(struct fmem_child *c, void *arg);

static void fmem_pass(struct fmem_child *c)
{
    const int rc = write(c->wfd, "t", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
}

static void fmem_wait(struct fmem_child *c)
{
    char b;
    const int rc = read(c->rfd, &b, 1);

    /* No byte: the other side is dead, because it failed */
    DEVSHELL_CMD_ASSERT(rc == 1);
}

/* It's the other side's turn: wait until it's ours again */
static void fmem_turn(struct fmem_child *c)
{
    fmem_pass(c);
    fmem_wait(c);
}

static void
fmem_fork(struct fmem_child *c, fmem_child_func func, void *arg)
{
    int to_child[2], to_parent[2];
    int rc;

    rc = pipe(to_child);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = pipe(to_parent);
    DEVSHELL_CMD_ASSERT(rc == 0);

    c->pid = fork();
    DEVSHELL_CMD_ASSERT(c->pid >= 0);

    if (!c->pid) {
        close(to_child[1]);
        close(to_parent[0]);
        c->rfd = to_child[0];
        c->wfd = to_parent[1];
        func(c, arg);
        _exit(0);
    }

    close(to_child[0]);
    close(to_parent[1]);
    c->rfd = to_parent[0];
    c->wfd = to_child[1];
}

/* The child has nothing else to do: it must end with status 0 */
static void fmem_join(struct fmem_child *c)
{
    int wstatus, rc;

    rc = waitpid(c->pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == c->pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
    close(c->rfd);
    close(c->wfd);
}

/* The pages that each side writes in forkmem1: some of them are the same */
static bool forkmem1_child_page(size_t n)
{
    return n % 2 == 1;
}

static bool forkmem1_parent_page(size_t n)
{
    return n % 3 == 0;
}

static void forkmem1_child(struct fmem_child *c, void *buf)
{
    /* What the parent wrote before the fork() */
    DEVSHELL_CMD_ASSERT(fmem_is_of(buf, 0, FMEM_PAGES, 'p'));

    for (size_t n = 0; n < FMEM_PAGES; n++) {
        if (forkmem1_child_page(n))
            fmem_write_page(buf, n, 'c');
    }

    fmem_turn(c);

    /* The parent has written too, also to pages that we have written to */
    for (size_t n = 0; n < FMEM_PAGES; n++) {
        const char owner = forkmem1_child_page(n) ? 'c' : 'p';
        DEVSHELL_CMD_ASSERT(fmem_is_page_of(buf, n, owner));
    }
}

/* What the child writes is not seen by the parent, and the opposite */
int cmd_forkmem1(int argc, char **argv)
{
    struct fmem_child c;
    void *buf = fmem_mmap(FMEM_SIZE);

    fmem_write(buf, 0, FMEM_PAGES, 'p');
    fmem_fork(&c, &forkmem1_child, buf);
    fmem_wait(&c);

    /* The child has written */
    DEVSHELL_CMD_ASSERT(fmem_is_of(buf, 0, FMEM_PAGES, 'p'));

    for (size_t n = 0; n < FMEM_PAGES; n++) {
        if (forkmem1_parent_page(n))
            fmem_write_page(buf, n, 'q');
    }

    fmem_pass(&c);
    fmem_join(&c);

    for (size_t n = 0; n < FMEM_PAGES; n++) {
        const char owner = forkmem1_parent_page(n) ? 'q' : 'p';
        DEVSHELL_CMD_ASSERT(fmem_is_page_of(buf, n, owner));
    }

    munmap(buf, FMEM_SIZE);
    return 0;
}

/*
 * forkmem2: a process, its child and its grandchild, each one driven by the
 * test with one-byte commands. All of them have the same memory at first: each
 * one writes to its own pages and to a page that all of them write to.
 */
#define FM2_PROCS                                           3
#define FM2_COMMON_PAGE                                   100

struct forkmem2_hello {
    int id;
    pid_t pid;
};

struct forkmem2_ctx {

    void *buf;
    int cmd[FM2_PROCS][2];         /* the test writes, the process reads */
    int reply[2];                  /* the processes write, the test reads */
};

static bool forkmem2_check(void *buf, int id, bool written)
{
    for (size_t n = 0; n < FMEM_PAGES; n += FMEM_STEP) {

        /* Our own pages, after we have written to them, and all the others */
        const bool ours = written && (n / FMEM_STEP) % FM2_PROCS == (size_t)id;
        const char owner = ours ? (char)('a' + id) : 'p';

        if (!fmem_is_of(buf, n, n + 1, owner))
            return false;
    }

    return fmem_is_of(buf, FM2_COMMON_PAGE, FM2_COMMON_PAGE + 1,
                      written ? (char)('a' + id) : 'p');
}

static void forkmem2_proc(struct forkmem2_ctx *ctx, int id)
{
    struct forkmem2_hello hello;
    bool ok, written = false;
    char cmd;
    int rc;

    /* The kernel reaps our child: the test wants to know when it's gone */
    signal(SIGCHLD, SIG_IGN);

    /* Each process but the last one makes the next one, and stays itself */
    while (id + 1 < FM2_PROCS) {

        rc = fork();
        DEVSHELL_CMD_ASSERT(rc >= 0);

        if (rc)
            break;

        id++;
    }

    hello = (struct forkmem2_hello) { .id = id, .pid = getpid() };
    rc = write(ctx->reply[1], &hello, sizeof(hello));
    DEVSHELL_CMD_ASSERT(rc == sizeof(hello));

    while (read(ctx->cmd[id][0], &cmd, 1) == 1 && cmd != 'x') {

        ok = forkmem2_check(ctx->buf, id, written);

        if (cmd == 'w') {

            for (size_t n = 0; n < FMEM_PAGES; n += FMEM_STEP) {
                if ((n / FMEM_STEP) % FM2_PROCS == (size_t)id)
                    fmem_write_page(ctx->buf, n, (char)('a' + id));
            }

            fmem_write_page(ctx->buf, FM2_COMMON_PAGE, (char)('a' + id));
            written = true;
        }

        rc = write(ctx->reply[1], ok ? "y" : "n", 1);
        DEVSHELL_CMD_ASSERT(rc == 1);
    }

    _exit(0);
}

static void forkmem2_cmd(struct forkmem2_ctx *ctx, int id, char cmd)
{
    char reply;
    int rc;

    rc = write(ctx->cmd[id][1], &cmd, 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    rc = read(ctx->reply[0], &reply, 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    DEVSHELL_CMD_ASSERT(reply == 'y');
}

static void forkmem2_exit(struct forkmem2_ctx *ctx, int id, pid_t pid)
{
    int rc;

    rc = write(ctx->cmd[id][1], "x", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);

    /* The first process is our child. For the others, init is the parent */
    if (id == 0) {
        rc = waitpid(pid, NULL, 0);
        DEVSHELL_CMD_ASSERT(rc == pid);
        return;
    }

    for (int i = 0; i < 1000 && !kill(pid, 0); i++)
        usleep(1000);

    DEVSHELL_CMD_ASSERT(kill(pid, 0) < 0 && errno == ESRCH);
}

/* `order`: who ends first, second and third. `write`: does anybody write? */
static void forkmem2_run(const int *order, bool do_write)
{
    struct forkmem2_ctx ctx;
    struct forkmem2_hello hello;
    pid_t pids[FM2_PROCS];
    int rc;

    ctx.buf = fmem_mmap(FMEM_SIZE);
    fmem_write(ctx.buf, 0, FMEM_PAGES, 'p');
    rc = pipe(ctx.reply);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < FM2_PROCS; i++) {
        rc = pipe(ctx.cmd[i]);
        DEVSHELL_CMD_ASSERT(rc == 0);
    }

    rc = fork();
    DEVSHELL_CMD_ASSERT(rc >= 0);

    if (!rc)
        forkmem2_proc(&ctx, 0);

    for (int i = 0; i < FM2_PROCS; i++) {
        rc = read(ctx.reply[0], &hello, sizeof(hello));
        DEVSHELL_CMD_ASSERT(rc == sizeof(hello));
        pids[hello.id] = hello.pid;
    }

    /* We are one more user of the same memory: stop being one */
    munmap(ctx.buf, FMEM_SIZE);

    for (int i = 0; i < FM2_PROCS; i++)
        forkmem2_cmd(&ctx, i, do_write ? 'w' : 'c');

    for (int i = 0; i < FM2_PROCS; i++) {

        for (int j = i; j < FM2_PROCS; j++)
            forkmem2_cmd(&ctx, order[j], 'c');

        forkmem2_exit(&ctx, order[i], pids[order[i]]);
    }

    for (int i = 0; i < FM2_PROCS; i++) {
        close(ctx.cmd[i][0]);
        close(ctx.cmd[i][1]);
    }

    close(ctx.reply[0]);
    close(ctx.reply[1]);
}

/* Three generations with the same memory, which end in every possible order */
int cmd_forkmem2(int argc, char **argv)
{
    static const int orders[][FM2_PROCS] =
    {
        { 0, 1, 2 },
        { 0, 2, 1 },
        { 1, 0, 2 },
        { 1, 2, 0 },
        { 2, 0, 1 },
        { 2, 1, 0 },
    };

    for (int i = 0; i < ARRAY_SIZE(orders); i++) {
        forkmem2_run(orders[i], false);
        forkmem2_run(orders[i], true);
    }

    return 0;
}

/* What the pipe of forkmem3 brings to the n-th page of the buffer */
static void forkmem3_send(int fd, size_t pages, char owner)
{
    static unsigned page[FMEM_PAGE / sizeof(unsigned)];
    int rc;

    for (size_t n = 0; n < pages; n++) {

        for (int i = 0; i < ARRAY_SIZE(page); i++)
            page[i] = fmem_val(owner, n);

        rc = write(fd, page, sizeof(page));
        DEVSHELL_CMD_ASSERT(rc == (int)sizeof(page));
    }
}

/* Fills the first `pages` pages of `buf` by calling read(), from a child */
static void forkmem3_read_all(void *buf, size_t pages, char owner)
{
    const size_t tot = pages * FMEM_PAGE;
    int fds[2], rc, pid;

    rc = pipe(fds);
    DEVSHELL_CMD_ASSERT(rc == 0);

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        close(fds[0]);
        forkmem3_send(fds[1], pages, owner);
        _exit(0);
    }

    close(fds[1]);

    for (size_t off = 0; off < tot; off += (size_t)rc) {
        rc = read(fds[0], (char *)buf + off, tot - off);
        DEVSHELL_CMD_ASSERT(rc > 0);
    }

    close(fds[0]);
    rc = waitpid(pid, NULL, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
}

static void forkmem3_child(struct fmem_child *c, void *buf)
{
    /* The parent has called read() after the fork(): we don't see that */
    fmem_wait(c);
    DEVSHELL_CMD_ASSERT(fmem_is_of(buf, 0, FMEM_PAGES, 'p'));

    forkmem3_read_all(buf, FMEM_PAGES, 'd');
    DEVSHELL_CMD_ASSERT(fmem_is_of(buf, 0, FMEM_PAGES, 'd'));
}

/*
 * As forkmem1, but it's the kernel that writes to the memory of each of the two
 * processes, for a read(). All the pages at once, no one of which has been
 * touched after the fork().
 */
int cmd_forkmem3(int argc, char **argv)
{
    struct fmem_child c;
    void *buf = fmem_mmap(FMEM_SIZE);

    fmem_write(buf, 0, FMEM_PAGES, 'p');
    fmem_fork(&c, &forkmem3_child, buf);

    forkmem3_read_all(buf, FMEM_PAGES, 'q');
    DEVSHELL_CMD_ASSERT(fmem_is_of(buf, 0, FMEM_PAGES, 'q'));

    fmem_pass(&c);
    fmem_join(&c);

    DEVSHELL_CMD_ASSERT(fmem_is_of(buf, 0, FMEM_PAGES, 'q'));
    munmap(buf, FMEM_SIZE);
    return 0;
}

/* The mappings that forkmem4 makes after the fork(): next to the first one */
#define FM4_PAGES                                          16

static void forkmem4_child(struct fmem_child *c, void *buf)
{
    void *ours;

    /* The parent has a new mapping, and it has written to it */
    fmem_wait(c);
    DEVSHELL_CMD_ASSERT(fmem_is_of(buf, 0, FM4_PAGES, 'p'));

    ours = fmem_mmap(FM4_PAGES * FMEM_PAGE);

    for (size_t n = 0; n < FM4_PAGES; n++)
        DEVSHELL_CMD_ASSERT(*fmem_word(ours, n, false) == 0);

    fmem_write(ours, 0, FM4_PAGES, 'c');
    fmem_turn(c);

    /* The parent has checked its mapping and removed it */
    DEVSHELL_CMD_ASSERT(fmem_is_of(ours, 0, FM4_PAGES, 'c'));
    DEVSHELL_CMD_ASSERT(fmem_is_of(buf, 0, FM4_PAGES, 'p'));
}

/* What parent and child mmap() after the fork() is of each one */
int cmd_forkmem4(int argc, char **argv)
{
    struct fmem_child c;
    void *buf = fmem_mmap(FM4_PAGES * FMEM_PAGE);
    void *ours;

    fmem_write(buf, 0, FM4_PAGES, 'p');
    fmem_fork(&c, &forkmem4_child, buf);

    ours = fmem_mmap(FM4_PAGES * FMEM_PAGE);
    fmem_write(ours, 0, FM4_PAGES, 'q');
    fmem_turn(&c);

    /* The child has done the same, likely at the same address */
    DEVSHELL_CMD_ASSERT(fmem_is_of(ours, 0, FM4_PAGES, 'q'));
    DEVSHELL_CMD_ASSERT(fmem_is_of(buf, 0, FM4_PAGES, 'p'));
    munmap(ours, FM4_PAGES * FMEM_PAGE);
    DEVSHELL_CMD_ASSERT(!fmem_is_mapped(ours));

    fmem_pass(&c);
    fmem_join(&c);
    munmap(buf, FM4_PAGES * FMEM_PAGE);
    return 0;
}

/* The parts of the memory that forkmem5 un-maps: they start inside a table */
#define FM5_PARENT_FIRST                                  100
#define FM5_PARENT_END                                   1500
#define FM5_CHILD_FIRST                                  1200
#define FM5_CHILD_END                                    2400

static void forkmem5_unmap(void *buf, size_t first, size_t end)
{
    char *const ptr = (char *)buf + first * FMEM_PAGE;
    const int rc = munmap(ptr, (end - first) * FMEM_PAGE);

    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(fmem_is_mapped(ptr - 1));
    DEVSHELL_CMD_ASSERT(!fmem_is_mapped(ptr));
    DEVSHELL_CMD_ASSERT(!fmem_is_mapped((char *)buf + end * FMEM_PAGE - 1));
    DEVSHELL_CMD_ASSERT(fmem_is_mapped((char *)buf + end * FMEM_PAGE));
}

static void forkmem5_child(struct fmem_child *c, void *buf)
{
    /* The parent has un-mapped a part of its memory: ours is all there */
    fmem_wait(c);
    DEVSHELL_CMD_ASSERT(fmem_is_of(buf, 0, FMEM_PAGES, 'p'));

    forkmem5_unmap(buf, FM5_CHILD_FIRST, FM5_CHILD_END);
    fmem_turn(c);

    DEVSHELL_CMD_ASSERT(fmem_is_of(buf, 0, FM5_CHILD_FIRST, 'p'));
    DEVSHELL_CMD_ASSERT(fmem_is_of(buf, FM5_CHILD_END, FMEM_PAGES, 'p'));
}

/* What parent and child munmap() after the fork() stays there for the other */
int cmd_forkmem5(int argc, char **argv)
{
    struct fmem_child c;
    void *buf = fmem_mmap(FMEM_SIZE);

    fmem_write(buf, 0, FMEM_PAGES, 'p');
    fmem_fork(&c, &forkmem5_child, buf);

    forkmem5_unmap(buf, FM5_PARENT_FIRST, FM5_PARENT_END);
    fmem_turn(&c);

    DEVSHELL_CMD_ASSERT(fmem_is_of(buf, 0, FM5_PARENT_FIRST, 'p'));
    DEVSHELL_CMD_ASSERT(fmem_is_of(buf, FM5_PARENT_END, FMEM_PAGES, 'p'));
    munmap(buf, FMEM_SIZE);
    DEVSHELL_CMD_ASSERT(!fmem_is_mapped(buf));

    fmem_pass(&c);
    fmem_join(&c);
    return 0;
}

/* The heap of forkmem6: its size at the fork(), and how it changes later */
#define FM6_PAGES                                        1600
#define FM6_DIFF_PAGES                                   1100

/* Moves the program break by calling the kernel, not libc's allocator */
static void forkmem6_set_brk(char *brk)
{
    char *const res = (char *)syscall(SYS_brk, brk);
    DEVSHELL_CMD_ASSERT(res == brk);
}

static void forkmem6_child(struct fmem_child *c, void *arg)
{
    char *const heap = arg;

    /* The parent has shrunk its heap */
    fmem_wait(c);
    DEVSHELL_CMD_ASSERT(fmem_is_of(heap, 0, FM6_PAGES, 'p'));

    /* Now ours grows, and then it shrinks to nothing */
    forkmem6_set_brk(heap + (FM6_PAGES + FM6_DIFF_PAGES) * FMEM_PAGE);
    DEVSHELL_CMD_ASSERT(
        fmem_is_zero(heap, FM6_PAGES, FM6_PAGES + FM6_DIFF_PAGES)
    );
    fmem_write(heap, FM6_PAGES, FM6_PAGES + FM6_DIFF_PAGES, 'c');
    fmem_turn(c);

    DEVSHELL_CMD_ASSERT(fmem_is_of(heap, 0, FM6_PAGES, 'p'));
    DEVSHELL_CMD_ASSERT(
        fmem_is_of(heap, FM6_PAGES, FM6_PAGES + FM6_DIFF_PAGES, 'c')
    );
    forkmem6_set_brk(heap);
    DEVSHELL_CMD_ASSERT(!fmem_is_mapped(heap));
    fmem_turn(c);
}

/* The heap of the parent and the one of the child grow and shrink apart */
int cmd_forkmem6(int argc, char **argv)
{
    const size_t left = FM6_PAGES - FM6_DIFF_PAGES;
    struct fmem_child c;
    char *orig, *heap;

    orig = (char *)syscall(SYS_brk, 0);
    heap = (char *)(((ulong)orig + FMEM_PAGE - 1) & ~(ulong)(FMEM_PAGE - 1));

    forkmem6_set_brk(heap + FM6_PAGES * FMEM_PAGE);
    fmem_write(heap, 0, FM6_PAGES, 'p');
    fmem_fork(&c, &forkmem6_child, heap);

    forkmem6_set_brk(heap + left * FMEM_PAGE);
    DEVSHELL_CMD_ASSERT(!fmem_is_mapped(heap + left * FMEM_PAGE));
    fmem_turn(&c);

    /* The heap of the child has grown: ours has not, and it grows back now */
    DEVSHELL_CMD_ASSERT(!fmem_is_mapped(heap + left * FMEM_PAGE));
    DEVSHELL_CMD_ASSERT(fmem_is_of(heap, 0, left, 'p'));
    forkmem6_set_brk(heap + FM6_PAGES * FMEM_PAGE);
    DEVSHELL_CMD_ASSERT(fmem_is_zero(heap, left, FM6_PAGES));
    fmem_write(heap, left, FM6_PAGES, 'q');
    fmem_turn(&c);

    /* The child has no heap any more */
    DEVSHELL_CMD_ASSERT(fmem_is_of(heap, 0, left, 'p'));
    DEVSHELL_CMD_ASSERT(fmem_is_of(heap, left, FM6_PAGES, 'q'));
    fmem_pass(&c);
    fmem_join(&c);
    forkmem6_set_brk(orig);
    return 0;
}

/* The files of forkmem7 and forkmem8 */
#define FM7_PAGES                                           4

static int fmem_open_file(size_t pages)
{
    int fd, rc;

    fd = open(fmem_file, O_CREAT | O_TRUNC | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    rc = ftruncate(fd, (off_t)(pages * FMEM_PAGE));
    DEVSHELL_CMD_ASSERT(rc == 0);
    return fd;
}

static void *fmem_mmap_file(int fd)
{
    void *res = mmap(NULL, FM7_PAGES * FMEM_PAGE, PROT_READ | PROT_WRITE,
                     MAP_SHARED, fd, 0);

    DEVSHELL_CMD_ASSERT(res != MAP_FAILED);
    return res;
}

struct forkmem7_arg {
    void *buf;
    int fd;
};

static void forkmem7_child(struct fmem_child *c, void *ptr)
{
    struct forkmem7_arg *arg = ptr;
    void *file;

    /* The parent has mapped the file, and it has written to its first page */
    fmem_wait(c);
    DEVSHELL_CMD_ASSERT(fmem_is_of(arg->buf, 0, FMEM_PAGES, 'p'));

    file = fmem_mmap_file(arg->fd);
    DEVSHELL_CMD_ASSERT(fmem_is_page_of(file, 0, 'f'));
    fmem_write_page(file, 1, 'g');
    fmem_write(arg->buf, 0, FMEM_PAGES, 'c');
    fmem_turn(c);

    /* The parent has removed its mapping: the page is still in the file */
    DEVSHELL_CMD_ASSERT(fmem_is_page_of(file, 0, 'f'));
    DEVSHELL_CMD_ASSERT(fmem_is_page_of(file, 1, 'g'));
    DEVSHELL_CMD_ASSERT(fmem_is_of(arg->buf, 0, FMEM_PAGES, 'c'));
}

/*
 * A file mapped after the fork(), next to memory that parent and child have in
 * common, is the same file for both, and that memory stays of each one.
 */
int cmd_forkmem7(int argc, char **argv)
{
    struct forkmem7_arg arg;
    struct fmem_child c;
    void *file;

    arg.buf = fmem_mmap(FMEM_SIZE);
    arg.fd = fmem_open_file(FM7_PAGES);
    fmem_write(arg.buf, 0, FMEM_PAGES, 'p');
    fmem_fork(&c, &forkmem7_child, &arg);

    file = fmem_mmap_file(arg.fd);
    fmem_write_page(file, 0, 'f');
    fmem_turn(&c);

    DEVSHELL_CMD_ASSERT(fmem_is_page_of(file, 1, 'g'));
    DEVSHELL_CMD_ASSERT(fmem_is_of(arg.buf, 0, FMEM_PAGES, 'p'));
    munmap(file, FM7_PAGES * FMEM_PAGE);
    DEVSHELL_CMD_ASSERT(!fmem_is_mapped(file));
    fmem_pass(&c);
    fmem_join(&c);

    munmap(arg.buf, FMEM_SIZE);
    close(arg.fd);
    unlink(fmem_file);
    return 0;
}

static void forkmem8_child(struct fmem_child *c, void *ptr)
{
    struct forkmem7_arg *arg = ptr;
    int rc;

    /* The file grows: both mappings show its pages from their next access */
    rc = ftruncate(arg->fd, FM7_PAGES * FMEM_PAGE);
    DEVSHELL_CMD_ASSERT(rc == 0);
    fmem_write(arg->buf, 0, 2, 'c');
    fmem_turn(c);
    DEVSHELL_CMD_ASSERT(fmem_is_page_of(arg->buf, 2, 'q'));
}

/*
 * The mapping of a file with nothing in it, made before the fork(): the first
 * page of the file gets there after it, in each of the two processes, once by a
 * write of the process and once by a write() that reads from there.
 */
int cmd_forkmem8(int argc, char **argv)
{
    struct forkmem7_arg arg;
    struct fmem_child c;

    arg.fd = fmem_open_file(0);
    arg.buf = fmem_mmap_file(arg.fd);
    fmem_fork(&c, &forkmem8_child, &arg);
    fmem_wait(&c);

    DEVSHELL_CMD_ASSERT(fmem_is_mapped(arg.buf));
    DEVSHELL_CMD_ASSERT(fmem_is_of(arg.buf, 0, 2, 'c'));
    fmem_write_page(arg.buf, 2, 'q');
    fmem_pass(&c);
    fmem_join(&c);

    munmap(arg.buf, FM7_PAGES * FMEM_PAGE);
    close(arg.fd);
    unlink(fmem_file);
    return 0;
}

/* Runs another program, whose output is not interesting */
static void forkmem9_exec(void)
{
    const int fd = open("/dev/null", O_WRONLY);

    DEVSHELL_CMD_ASSERT(fd >= 0);
    dup2(fd, 1);
    execl(get_devshell_path(), "devshell", "-c", "help", NULL);
    _exit(1);
}

/*
 * The parent does nothing while its child lives, which exits at once or runs
 * another program. Then all the memory is the parent's again, to be written.
 */
int cmd_forkmem9(int argc, char **argv)
{
    void *buf = fmem_mmap(FMEM_SIZE);
    int pid, rc, wstatus;

    fmem_write(buf, 0, FMEM_PAGES, 'a');

    for (int i = 0; i < 6; i++) {

        pid = fork();
        DEVSHELL_CMD_ASSERT(pid >= 0);

        if (!pid) {

            if (i % 2)
                forkmem9_exec();

            _exit(0);
        }

        rc = waitpid(pid, &wstatus, 0);
        DEVSHELL_CMD_ASSERT(rc == pid);
        DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && !WEXITSTATUS(wstatus));

        DEVSHELL_CMD_ASSERT(fmem_is_of(buf, 0, FMEM_PAGES, (char)('a' + i)));
        fmem_write(buf, 0, FMEM_PAGES, (char)('a' + i + 1));
        DEVSHELL_CMD_ASSERT(
            fmem_is_of(buf, 0, FMEM_PAGES, (char)('a' + i + 1))
        );
    }

    munmap(buf, FMEM_SIZE);
    return 0;
}

/*
 * forkmem10: a process makes children that end while it goes on, and while some
 * of their siblings do. All of them have the same memory at first: a buffer of
 * six page tables (on i386), most of whose pages are zeros, a small mapping
 * next to it, and the heap. Each process writes just to a half of the buffer:
 * so, each table and each page has from one to all of them as its users.
 *
 * With FORK_NO_COW each process has a copy of the whole buffer: it has to be
 * smaller.
 */
#define FM10_CHILDREN                                      60
#define FM10_ALIVE                                          4
#define FM10_PAGES ((FORK_NO_COW ? 8 : 24) * MB / FMEM_PAGE)
#define FM10_PART_PAGES                  (4 * MB / FMEM_PAGE)
#define FM10_PARTS                                          2
#define FM10_STEP                                         509
#define FM10_SMALL_PAGES                                    8
#define FM10_SMALL_SIZE        (FM10_SMALL_PAGES * FMEM_PAGE)

struct forkmem10_mem {

    char *buf;                     /* FM10_PAGES pages */
    char *map;                     /* FM10_SMALL_PAGES pages, as the heap */
    char *heap;
    char buf_owner[FM10_PARTS];    /* who wrote to each part of `buf` */
    char small_owner;              /* who wrote to `map` and to the heap */
};

static int forkmem10_part_of(size_t n)
{
    return n / FM10_PART_PAGES % FM10_PARTS;
}

static void forkmem10_write_part(struct forkmem10_mem *m, int part, char owner)
{
    for (size_t n = 0; n < FM10_PAGES; n += FM10_STEP) {
        if (forkmem10_part_of(n) == part)
            fmem_write_page(m->buf, n, owner);
    }

    m->buf_owner[part] = owner;
}

static void forkmem10_write_small(struct forkmem10_mem *m, char owner)
{
    fmem_write(m->map, 0, FM10_SMALL_PAGES, owner);
    fmem_write(m->heap, 0, FM10_SMALL_PAGES, owner);
    m->small_owner = owner;
}

/* The memory has what this process wrote, or its parent before the fork() */
static void forkmem10_check(struct forkmem10_mem *m)
{
    const char small = m->small_owner;

    for (size_t n = 0; n < FM10_PAGES; n += FM10_STEP) {
        const char owner = m->buf_owner[forkmem10_part_of(n)];
        DEVSHELL_CMD_ASSERT(fmem_is_page_of(m->buf, n, owner));
        DEVSHELL_CMD_ASSERT(fmem_is_zero(m->buf, n + 1, n + 2));
    }

    DEVSHELL_CMD_ASSERT(fmem_is_of(m->map, 0, FM10_SMALL_PAGES, small));
    DEVSHELL_CMD_ASSERT(fmem_is_of(m->heap, 0, FM10_SMALL_PAGES, small));
}

/* Changes the memory in all the ways that a process has */
static void forkmem10_change(struct forkmem10_mem *m, int part, char owner)
{
    int rc;

    forkmem10_check(m);
    forkmem10_write_part(m, part, owner);

    rc = munmap(m->map, FM10_SMALL_SIZE);
    DEVSHELL_CMD_ASSERT(rc == 0);
    m->map = fmem_mmap(FM10_SMALL_SIZE);
    DEVSHELL_CMD_ASSERT(fmem_is_zero(m->map, 0, FM10_SMALL_PAGES));

    forkmem6_set_brk(m->heap);
    forkmem6_set_brk(m->heap + FM10_SMALL_SIZE);
    DEVSHELL_CMD_ASSERT(fmem_is_zero(m->heap, 0, FM10_SMALL_PAGES));

    forkmem10_write_small(m, owner);
    forkmem10_check(m);
}

static void forkmem10_child(struct forkmem10_mem *m, int i)
{
    /* Two times out of four, it's the part that the parent changes now */
    forkmem10_change(m, i / FM10_PARTS % FM10_PARTS, (char)-i);

    if (i % 3 == 0)
        kill(getpid(), SIGKILL);

    _exit(0);
}

/* Waits for a child. With WNOHANG, returns false if no one has ended */
static bool forkmem10_reap(int options)
{
    int wstatus;
    const int pid = waitpid(-1, &wstatus, options);

    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid)
        return false;

    DEVSHELL_CMD_ASSERT(wstatus == 0 || wstatus == SIGKILL);
    return true;
}

static void forkmem10_family(void *unused)
{
    const ulong brk = (ulong)syscall(SYS_brk, 0);
    struct forkmem10_mem m;
    int pid, alive = 0;

    m.heap = (char *)((brk + FMEM_PAGE - 1) & ~(ulong)(FMEM_PAGE - 1));
    forkmem6_set_brk(m.heap + FM10_SMALL_SIZE);
    m.buf = fmem_mmap(FM10_PAGES * FMEM_PAGE);
    m.map = fmem_mmap(FM10_SMALL_SIZE);
    forkmem10_write_small(&m, 'p');

    for (int part = 0; part < FM10_PARTS; part++)
        forkmem10_write_part(&m, part, 'p');

    for (int i = 1; i <= FM10_CHILDREN; i++) {

        pid = fork();
        DEVSHELL_CMD_ASSERT(pid >= 0);

        if (!pid)
            forkmem10_child(&m, i);

        alive++;
        forkmem10_change(&m, i % FM10_PARTS, (char)i);

        while (alive > 0 && forkmem10_reap(alive < FM10_ALIVE ? WNOHANG : 0))
            alive--;
    }

    for (; alive > 0; alive--)
        forkmem10_reap(0);

    forkmem10_check(&m);
}

/*
 * Processes that end, by themselves or by a signal, in the middle of what the
 * others do with the same pages and page tables: fork(), writes, munmap(),
 * mmap() and brk(). Nobody sees what somebody else writes, and at the end none
 * of all that memory is still in use.
 */
int cmd_forkmem10(int argc, char **argv)
{
    check_mem_given_back(&forkmem10_family);
    return 0;
}
