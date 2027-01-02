/* SPDX-License-Identifier: BSD-2-Clause */
/* style_check: disable hex_literal_lowercase */

#include <tilck_gen_headers/config_mm.h>

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <errno.h>
#include <stdlib.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/mman.h>

#include "devshell.h"
#include "sysenter.h"
#include "test_common.h"

int cmd_brk(int argc, char **argv)
{
    const size_t alloc_size = 1024 * 1024;

    void *orig_brk = (void *)syscall(SYS_brk, 0);
    void *b = orig_brk;

    size_t tot_allocated = 0;

    for (int i = 0; i < 128; i++) {

        void *new_brk = b + alloc_size;

        b = (void *)syscall(SYS_brk, b + alloc_size);

        if (b != new_brk)
            break;

        tot_allocated += alloc_size;
    }

    //printf("tot allocated: %u KB\n", tot_allocated / 1024);

    b = (void *)syscall(SYS_brk, orig_brk);

    if (b != orig_brk) {
        printf("Unable to free mem with brk()\n");
        return 1;
    }

    return 0;
}

/* The memory that brk() gives is zero, also where the heap has shrunk before */
int cmd_brk2(int argc, char **argv)
{
    const size_t pg = getpagesize();
    const size_t size = 64 * pg;
    char *orig_brk, *heap, *res;

    orig_brk = (void *)syscall(SYS_brk, 0);
    heap = (void *)(((ulong)orig_brk + pg - 1) & ~(pg - 1));

    for (int i = 0; i < 4; i++) {

        res = (void *)syscall(SYS_brk, heap + size);
        DEVSHELL_CMD_ASSERT(res == heap + size);

        for (size_t j = 0; j < size; j++)
            DEVSHELL_CMD_ASSERT(heap[j] == 0);

        memset(heap, 'a' + i, size);
        res = (void *)syscall(SYS_brk, heap);
        DEVSHELL_CMD_ASSERT(res == heap);
    }

    res = (void *)syscall(SYS_brk, orig_brk);
    DEVSHELL_CMD_ASSERT(res == orig_brk);
    return 0;
}

/* A vforked child, that has our memory, moves the break to `new_brk` */
static void brk3_in_vforked_child(char *new_brk)
{
    int pid, rc, wstatus;

    if (!(pid = vfork()))
        _exit((char *)syscall(SYS_brk, new_brk) != new_brk);

    DEVSHELL_CMD_ASSERT(pid > 0);
    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
}

static void brk3_set(char *new_brk)
{
    char *const res = (void *)syscall(SYS_brk, new_brk);
    DEVSHELL_CMD_ASSERT(res == new_brk);
}

static void brk3_check(const char *exp_brk)
{
    char *const res = (void *)syscall(SYS_brk, 0);

    printf("The break is at %p, expected: %p\n", res, exp_brk);
    DEVSHELL_CMD_ASSERT(res == exp_brk);
}

/*
 * The break is a part of the memory of a process: if a vforked child moves it,
 * it moves for the parent too, which can go on from there.
 */
int cmd_brk3(int argc, char **argv)
{
    const size_t pg = getpagesize();
    char *orig_brk, *heap;

    orig_brk = (void *)syscall(SYS_brk, 0);
    heap = (void *)(((ulong)orig_brk + pg - 1) & ~(pg - 1));

    brk3_set(heap + 16 * pg);
    brk3_in_vforked_child(heap + 8 * pg);
    brk3_check(heap + 8 * pg);
    brk3_set(heap + 4 * pg);

    brk3_in_vforked_child(heap + 8 * pg);
    brk3_check(heap + 8 * pg);
    memset(heap, 'b', 8 * pg);
    brk3_set(heap + 16 * pg);
    DEVSHELL_CMD_ASSERT(heap[8 * pg - 1] == 'b' && heap[8 * pg] == 0);

    brk3_set(orig_brk);
    return 0;
}

int cmd_mmap(int argc, char **argv)
{
    void *arr[1024];
    const int iters_count = 10;
    const size_t alloc_size = 1 * MB;
    int max_mb = -1;

    ull_t tot_duration = 0;

    for (int iter = 0; iter < iters_count; iter++) {

        int i;
        ull_t start = RDTSC();

        for (i = 0; i < 64; i++) {

            void *res;

            errno = 0;

            res = mmap(NULL,
                       alloc_size,
                       PROT_READ | PROT_WRITE,
                       MAP_ANONYMOUS | MAP_PRIVATE,
                       -1,
                       0);

            if (res == (void *)-1) {
                i--;
                break;
            }

            arr[i] = res;
        }

        i--;
        tot_duration += (RDTSC() - start);

        if (max_mb < 0) {

            max_mb = i;

        } else {

            if (i != max_mb) {
                printf("[iter: %u] Unable to alloc max_mb (%u) "
                       "as previous iters\n", iter, max_mb);
                return 1;
            }
        }

        printf("[iter: %u][mmap_test] Mapped %u MB\n", iter, i + 1);

        start = RDTSC();

        for (; i >= 0; i--) {

            int rc = munmap(arr[i], alloc_size);

            if (rc != 0) {
                printf("munmap(%p) failed with error: %s\n",
                       arr[i], strerror(errno));
                return 1;
            }
        }

        tot_duration += (RDTSC() - start);
    }

    printf("\nAvg. cycles for mmap + munmap %u MB: %llu million\n",
           max_mb + 1, (tot_duration / iters_count) / 1000000);

    return 0;
}

static void no_munmap_bad_child(void)
{
    const size_t alloc_size = 128 * KB;

    void *res = mmap(NULL,
                     alloc_size,
                     PROT_READ | PROT_WRITE,
                     MAP_ANONYMOUS | MAP_PRIVATE,
                     -1,
                     0);

    if (res == (void *)-1) {
        printf(STR_CHILD "mmap %zu KB failed!\n", alloc_size / KB);
        exit(1);
    }

    /* DO NOT munmap the memory, expecting the kernel to do that! */
    exit(0);
}

int cmd_mmap2(int argc, char **argv)
{
    int child;
    int wstatus;

    child = fork();

    if (!child)
        no_munmap_bad_child();

    waitpid(child, &wstatus, 0);
    return 0;
}

static void mmap3_write(void *addr)
{
    /* Expecting SIGSEGV here, as `addr` is not mapped anymore */
    *(volatile char *)addr = 'x';
}

static int mmap3_check_unmapped(void *addr)
{
    return test_sig(&mmap3_write, addr, SIGSEGV, 0, 0);
}

/*
 * munmap() of a range covering more than one mapping, and the gaps between
 * them: every mapped page in the range gets un-mapped, the rest is skipped.
 */
int cmd_mmap3(int argc, char **argv)
{
    const size_t pg = getpagesize();
    char *p;
    int rc;

    p = mmap(NULL,
             5 * pg,
             PROT_READ | PROT_WRITE,
             MAP_ANONYMOUS | MAP_PRIVATE,
             -1,
             0);

    DEVSHELL_CMD_ASSERT(p != (void *)-1);
    memset(p, 'a', 5 * pg);

    /* Make a hole in the middle: pages 0-1 and 3-4 stay mapped */
    rc = munmap(p + 2 * pg, pg);
    DEVSHELL_CMD_ASSERT(rc == 0);

    /* Un-map pages 1-3: the end of a mapping, the hole, the start of another */
    rc = munmap(p + pg, 3 * pg);
    DEVSHELL_CMD_ASSERT(rc == 0);

    DEVSHELL_CMD_ASSERT(p[0] == 'a');
    DEVSHELL_CMD_ASSERT(p[4 * pg] == 'a');
    DEVSHELL_CMD_ASSERT(mmap3_check_unmapped(p + pg) == 0);
    DEVSHELL_CMD_ASSERT(mmap3_check_unmapped(p + 3 * pg) == 0);

    /* Un-map everything left, starting from a mapped page */
    rc = munmap(p, 5 * pg);
    DEVSHELL_CMD_ASSERT(rc == 0);

    DEVSHELL_CMD_ASSERT(mmap3_check_unmapped(p) == 0);
    DEVSHELL_CMD_ASSERT(mmap3_check_unmapped(p + 4 * pg) == 0);

    if (running_on_tilck()) {

        /* A range reaching past the end of the area for mappings */
        rc = munmap(p, 1024 * MB);
        DEVSHELL_CMD_ASSERT(rc < 0);
        DEVSHELL_CMD_ASSERT(errno == EINVAL);
    }

    return 0;
}

/* munmap() of an address that is not page-aligned fails and changes nothing */
int cmd_mmap4(int argc, char **argv)
{
    const size_t pg = getpagesize();
    char *p;
    int rc;

    p = mmap(NULL,
             3 * pg,
             PROT_READ | PROT_WRITE,
             MAP_ANONYMOUS | MAP_PRIVATE,
             -1,
             0);

    DEVSHELL_CMD_ASSERT(p != (void *)-1);
    memset(p, 'a', 3 * pg);

    rc = munmap(p + pg + 1, pg);
    DEVSHELL_CMD_ASSERT(rc < 0);
    DEVSHELL_CMD_ASSERT(errno == EINVAL);

    DEVSHELL_CMD_ASSERT(p[pg] == 'a');
    DEVSHELL_CMD_ASSERT(p[2 * pg] == 'a');

    rc = munmap(p, 3 * pg);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/* Maps `len` bytes of anonymous memory, filled with 'a' */
static char *mmap5_anon(size_t len)
{
    char *p = mmap(NULL,
                   len,
                   PROT_READ | PROT_WRITE,
                   MAP_ANONYMOUS | MAP_PRIVATE,
                   -1,
                   0);

    DEVSHELL_CMD_ASSERT(p != MAP_FAILED);
    memset(p, 'a', len);
    return p;
}

/*
 * Maps `len` bytes, anonymous memory or the file `fd`, as many as the whole
 * area for mappings on Tilck has, then un-maps them: their pages are gone,
 * and on Tilck the area is whole again, so the same mapping fits in it twice.
 */
static void mmap5_whole_area(size_t len, int fd)
{
    const int flags = fd < 0 ? MAP_ANONYMOUS | MAP_PRIVATE : MAP_SHARED;
    char *p;
    int rc;

    for (int i = 0; i < 2; i++) {

        p = mmap(NULL, len, PROT_READ | PROT_WRITE, flags, fd, 0);
        DEVSHELL_CMD_ASSERT(p != MAP_FAILED);
        printf("Mapped %zu MB at %p\n", len / MB, p);

        if (running_on_tilck())
            DEVSHELL_CMD_ASSERT(p == (void *)USER_MMAP_BEGIN);

        p[0] = 'a';
        p[len - 1] = 'z';
        rc = munmap(p, len);
        DEVSHELL_CMD_ASSERT(rc == 0);

        DEVSHELL_CMD_ASSERT(mmap3_check_unmapped(p) == 0);
        DEVSHELL_CMD_ASSERT(mmap3_check_unmapped(p + len - 1) == 0);
    }
}

/*
 * Un-maps the `count` pages of `p` from the page `first`, which do not start
 * at the alignment of the biggest power of two in their size. Those pages go
 * away, the other `tot` pages stay, and a new mapping of `count` pages lands
 * on none of the pages that stay.
 */
static void
mmap5_unmap_part(char *p, size_t tot, size_t first, size_t count)
{
    const size_t pg = getpagesize();
    char *q;
    int rc;

    rc = munmap(p + first * pg, count * pg);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (size_t i = 0; i < tot; i++) {
        if (i < first || i >= first + count)
            DEVSHELL_CMD_ASSERT(p[i * pg] == 'a');
        else
            DEVSHELL_CMD_ASSERT(mmap3_check_unmapped(p + i * pg) == 0);
    }

    q = mmap5_anon(count * pg);

    for (size_t i = 0; i < tot; i++) {

        char *const page = p + i * pg;

        if (i < first || i >= first + count) {
            DEVSHELL_CMD_ASSERT(page < q || page >= q + count * pg);
            DEVSHELL_CMD_ASSERT(*page == 'a');
        }
    }

    rc = munmap(q, count * pg);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

/*
 * munmap() of a mapping as big as the whole area for mappings, anonymous and
 * of a file, and of parts of mappings that do not start at the alignment of
 * their size: in the middle of a mapping, at its end, and at its start, then
 * left to the exit of the process.
 */
int cmd_mmap5(int argc, char **argv)
{
    const size_t pg = getpagesize();
    int fd, rc, child, wstatus;
    char *p;

    printf("A mapping as big as the area for mappings\n");
    mmap5_whole_area(USER_MMAP_MIN_SZ, -1);

    printf("A mapping of a file as big as the area for mappings\n");
    fd = open("/tmp/mmap5_file", O_CREAT | O_TRUNC | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    rc = ftruncate(fd, USER_MMAP_MIN_SZ);
    DEVSHELL_CMD_ASSERT(rc == 0);
    mmap5_whole_area(USER_MMAP_MIN_SZ, fd);
    close(fd);
    rc = unlink("/tmp/mmap5_file");
    DEVSHELL_CMD_ASSERT(rc == 0);

    printf("Un-map the 2 pages in the middle of 4\n");
    p = mmap5_anon(4 * pg);
    mmap5_unmap_part(p, 4, 1, 2);
    rc = munmap(p, 4 * pg);
    DEVSHELL_CMD_ASSERT(rc == 0);

    printf("Un-map the last 2 pages of 3\n");
    p = mmap5_anon(3 * pg);
    mmap5_unmap_part(p, 3, 1, 2);
    rc = munmap(p, 3 * pg);
    DEVSHELL_CMD_ASSERT(rc == 0);

    printf("Un-map the first page of 3, then exit\n");
    child = fork();
    DEVSHELL_CMD_ASSERT(child >= 0);

    if (!child) {
        p = mmap5_anon(3 * pg);
        _exit(munmap(p, pg) != 0);
    }

    rc = waitpid(child, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == child);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
    return 0;
}

/* Maps two pages of anonymous memory, without PROT_WRITE */
static char *mmap6_map(int prot)
{
    const int flags = MAP_ANONYMOUS | MAP_PRIVATE;
    char *p = mmap(NULL, 2 * getpagesize(), prot, flags, -1, 0);

    DEVSHELL_CMD_ASSERT(p != MAP_FAILED);
    return p;
}

static void mmap6_check_zero(const char *p)
{
    for (int i = 0; i < 2 * getpagesize(); i++)
        DEVSHELL_CMD_ASSERT(p[i] == 0);
}

/* Writes to a mapping that no fork() has seen, after having read from it */
static void mmap6_map_and_write(void *arg)
{
    char *p = mmap6_map(*(int *)arg);

    mmap6_check_zero(p);
    mmap3_write(p);
}

/*
 * Anonymous memory mapped without PROT_WRITE is zero, and it stays so: a write
 * to it fails, of the process, of its child and of the kernel.
 */
int cmd_mmap6(int argc, char **argv)
{
    static int prots[] = { PROT_READ, PROT_READ | PROT_EXEC };
    const size_t pg = getpagesize();
    int rc, fds[2];
    char *p, *q, c;

    rc = pipe(fds);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < ARRAY_SIZE(prots); i++) {

        p = mmap6_map(prots[i]);
        mmap6_check_zero(p);

        rc = test_sig(&mmap6_map_and_write, &prots[i], SIGSEGV, 0, 0);
        DEVSHELL_CMD_ASSERT(rc == 0);
        rc = test_sig(&mmap3_write, p + pg, SIGSEGV, 0, 0);
        DEVSHELL_CMD_ASSERT(rc == 0);

        /* The kernel reads from it, and it doesn't write to it */
        rc = write(fds[1], p + pg, 1);
        DEVSHELL_CMD_ASSERT(rc == 1);
        rc = read(fds[0], p + pg, 1);
        DEVSHELL_CMD_ASSERT(rc < 0 && errno == EFAULT);
        rc = read(fds[0], &c, 1);
        DEVSHELL_CMD_ASSERT(rc == 1 && c == 0);
        mmap6_check_zero(p);

        /* Its addresses are given back, to a mapping that can be written */
        rc = munmap(p, pg);
        DEVSHELL_CMD_ASSERT(rc == 0);
        DEVSHELL_CMD_ASSERT(mmap3_check_unmapped(p) == 0);
        DEVSHELL_CMD_ASSERT(p[pg] == 0);
        rc = munmap(p + pg, pg);
        DEVSHELL_CMD_ASSERT(rc == 0);

        q = mmap5_anon(2 * pg);
        rc = munmap(q, 2 * pg);
        DEVSHELL_CMD_ASSERT(rc == 0);
    }

    close(fds[0]);
    close(fds[1]);
    return 0;
}

/*
 * The system call as it is, as the libc refuses some lengths by itself. The
 * offset is a number of pages, and the memory can be read and written.
 */
static long
raw_mmap(size_t len, int flags, int fd, size_t pgoff)
{
    const int prot = PROT_READ | PROT_WRITE;

#ifdef SYS_mmap2
    return syscall(SYS_mmap2, NULL, len, prot, flags, fd, pgoff);
#else
    return syscall(SYS_mmap, NULL, len, prot, flags, fd, pgoff * 4096);
#endif
}

/*
 * mmap() of so many bytes that rounding them up to a page gives zero, or just
 * less than that: it fails, for anonymous memory and for a file.
 */
int cmd_mmap7(int argc, char **argv)
{
    static const size_t lens[] = { -1ul, -4094ul, -4095ul, -4096ul, -8192ul };
    static const char path[] = "/tmp/mmap7_file";
    const size_t pg = getpagesize();
    int fd, rc, failures = 0;
    long res;
    char *p;

    fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    rc = ftruncate(fd, pg);
    DEVSHELL_CMD_ASSERT(rc == 0);

    p = mmap5_anon(pg);

    for (int i = 0; i < 2 * ARRAY_SIZE(lens); i++) {

        const size_t len = lens[i / 2];
        const bool anon = !(i % 2);

        errno = 0;
        res = anon ? raw_mmap(len, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0)
                   : raw_mmap(len, MAP_SHARED, fd, 0);

        printf("mmap(), %s, %#zx bytes: %#lx, errno: %d, expected: %d\n",
               anon ? "anonymous" : "a file", len, res, errno, ENOMEM);

        failures += res != -1 || errno != ENOMEM;
    }

    /* The mapping made before is still there, and new ones can be made */
    DEVSHELL_CMD_ASSERT(p[0] == 'a' && p[pg - 1] == 'a');
    rc = munmap(p, pg);
    DEVSHELL_CMD_ASSERT(rc == 0);
    p = mmap5_anon(pg);
    rc = munmap(p, pg);
    DEVSHELL_CMD_ASSERT(rc == 0);

    close(fd);
    rc = unlink(path);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(failures == 0);
    return 0;
}

/*
 * mmap() of a part of a file that goes past the last offset that there is: a
 * page of it, or more, would be at the beginning of the file.
 */
int cmd_mmap8(int argc, char **argv)
{
    static const char path[] = "/tmp/mmap8_file";
    const size_t pg = getpagesize();
    const size_t last = (size_t)-1 / pg;    /* the last page of all */
    const struct {
        size_t pgoff;
        size_t pages;
    } cases[] = {
        { last,     1 },
        { last,     2 },
        { last - 1, 2 },
        { last - 1, 4 },
#ifdef SYS_mmap2
        { last + 1, 1 },    /* The offset itself, in bytes, wraps to 0 */
        { -1ul,     1 },
#else
        { last / 2, 1 },    /* Up to 2^63, that an offset in a file can't be */
#endif
    };

    int fd, rc, failures = 0;
    long res;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    rc = write(fd, "A", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {

        const size_t len = cases[i].pages * pg;

        errno = 0;
        res = raw_mmap(len, MAP_SHARED, fd, cases[i].pgoff);
        printf("%zu pages at the page %#zx: %#lx, errno: %d, expected: %d\n",
               cases[i].pages, cases[i].pgoff, res, errno, EOVERFLOW);

        failures += res != -1 || errno != EOVERFLOW;
    }

    /* A page of the file that is there */
    res = raw_mmap(pg, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(res != -1);
    DEVSHELL_CMD_ASSERT(*(char *)res == 'A');
    rc = munmap((void *)res, pg);
    DEVSHELL_CMD_ASSERT(rc == 0);

    close(fd);
    rc = unlink(path);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(failures == 0);
    return 0;
}

static size_t fork_oom_alloc_size;

static void fork_oom_child(void *buf)
{
    printf("Child [%d]: writing to the whole CoW buffer...\n", getpid());
    memset(buf, 0xBB, fork_oom_alloc_size);
    printf("Child [%d]: done, without failing! [unexpected]\n", getpid());
    exit(0);
}

/*
 * This is a simply code to empirically discover how much memory we can commit
 * at the moment.
 */
static void estimate_usable_mem_child(size_t step_size, int rfd, int wfd)
{
    size_t mem = 0;
    int rc;

    printf(STR_CHILD "Pid: %d\n", getpid());

    while (true) {

        char *buf = malloc(step_size);
        memset(buf, 'A', step_size);
        mem += step_size;

        //printf(STR_CHILD "Committed mem: %zu MB\n", mem / MB);
        rc = write(wfd, &mem, sizeof(mem));

        if (rc < 0) {
            printf(STR_CHILD "write on pipe failed: %s\n", strerror(errno));
            break;
        }
    }

    /* We're not supposed to get here */
}

static size_t mm_estimate_usable_mem_int(size_t step_size)
{
    int rc, pipefd[2];
    int rfd, wfd, wstatus;
    pid_t childpid;
    size_t msg;
    size_t mem = 0;

    printf(STR_PARENT "Estimating usable memory..\n");

    rc = pipe(pipefd);
    DEVSHELL_CMD_ASSERT(rc >= 0);

    rfd = pipefd[0];
    wfd = pipefd[1];

    childpid = fork();
    DEVSHELL_CMD_ASSERT(childpid >= 0);

    if (!childpid) {
        estimate_usable_mem_child(step_size, rfd, wfd);
        exit(0);
    }

    rc = fcntl(rfd, F_SETFL, O_NONBLOCK);

    if (rc < 0) {
        printf(STR_PARENT "fcntl failed: %s\n", strerror(errno));
        goto out;
    }

    while (true) {

        rc = read(rfd, &msg, sizeof(msg));

        if (rc < 0) {

            if (errno == EAGAIN) {

                rc = waitpid(childpid, &wstatus, WNOHANG);

                if (rc < 0) {
                    printf(STR_PARENT "waitpid failed: %s\n", strerror(errno));
                    break;
                }

                if (rc == childpid) {

                    if (WIFEXITED(wstatus)) {
                        printf(STR_PARENT "[unexpected] child exited "
                               "with: %d\n", WEXITSTATUS(wstatus));
                    } else {
                        printf(STR_PARENT "Child killed by signal %d\n",
                               WTERMSIG(wstatus));
                    }

                    break;
                }

                usleep(50 * 1000);
                continue;
            }

            printf(STR_PARENT "read from pipe failed: %s\n", strerror(errno));
            mem = 0;
            goto out;
        }

        if (rc == 0) {

            if (mem > 0)
                printf(STR_PARENT "read 0\n");
            else
                printf(STR_PARENT "unexpected read 0\n");

            break;
        }

        /* Update the max memory we were able to commit */
        mem = msg;
    }

    if (mem) {
        printf(STR_PARENT "Estimated usable memory: %zu MB\n", mem / MB);
    }

out:
    close(rfd);
    close(wfd);
    return mem;
}

size_t mm_estimate_usable_mem(void)
{
    static size_t est_usable_mem;

    if (!est_usable_mem) {

        est_usable_mem = mm_estimate_usable_mem_int(1 * MB);

        if (est_usable_mem < 16 * MB) {

            /* We'd need a more accurate estimate */
            printf("Pid [%d]: Too little usable memory: %zu MB. "
                   "Let's do a finer estimation.\n",
                   getpid(), fork_oom_alloc_size / MB);

            est_usable_mem = mm_estimate_usable_mem_int(4 * KB);

            if (!est_usable_mem) {
                printf("ERROR: unable to estimate usable memory!\n");
                return 0;
            }

            printf("Pid [%d]: Estimated usable mem: %zu KB\n",
                   getpid(), est_usable_mem / KB);

        } else {

            printf("Pid [%d]: Estimated usable mem: %zu MB\n",
                   getpid(), est_usable_mem / MB);
        }
    }

    return est_usable_mem;
}

/*
 * Alloc a lot of CoW memory and check that the kernel kills the process in
 * case an attempt to copy a CoW page fails because we're out of memory.
 */
int cmd_fork_oom(int argc, char **argv)
{
    void *buf;
    int rc;

    if (FORK_NO_COW) {
        printf(PFX "[SKIP] because FORK_NO_COW=1\n");
        return 0;
    }

    if (!getenv("TILCK")) {
        printf(PFX "[SKIP] because we're not running on Tilck\n");
        return 0;
    }

    fork_oom_alloc_size = mm_estimate_usable_mem();
    DEVSHELL_CMD_ASSERT(fork_oom_alloc_size != 0);

    if (fork_oom_alloc_size <= 500 * MB) {

        /*
         * Alloc just a bit more than half of the available memory, because in
         * any case it won't be possible both the parent and child process to
         * commit all of that. This makes the test a bit faster ;-)
         */

        fork_oom_alloc_size = fork_oom_alloc_size / 2 + fork_oom_alloc_size / 8;

    } else {

        /*
         * We're running on a machine with plenty of memory, but Tilck's heap
         * for user mappings is limited to 512 MB at the moment. Therefore, if
         * we don't commit enough memory, it's possible this test to fail
         * because the overall memory on the system will be enough for both the
         * parent and the child.
         *
         * Therefore, in this case we just alloc a bit less than the maximum
         * possible, leaving some space for the fork() itself to succeed.
         */
        fork_oom_alloc_size -= 1 * MB;
    }

    if (fork_oom_alloc_size >= 8 * MB)
        printf("Parent [%d]: Alloc %zu MB...\n",
               getpid(), fork_oom_alloc_size / MB);
    else
        printf("Parent [%d]: Alloc %zu KB...\n",
               getpid(), fork_oom_alloc_size / KB);

    buf = malloc(fork_oom_alloc_size);

    if (!buf) {
        printf("Parent [%d]: Alloc failed!\n", getpid());
        exit(1);
    }

    printf("Parent [%d]: Write to the buffer...\n", getpid());
    memset(buf, 0xAA, fork_oom_alloc_size);
    printf("Parent: Done. Now, fork()..\n");

    rc = test_sig(&fork_oom_child, buf, SIGKILL, 0, 0);
    free(buf);
    return rc;
}
