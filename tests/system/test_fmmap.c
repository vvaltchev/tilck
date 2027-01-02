/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * Shared mappings of a ramfs file that has holes, or that gets blocks after
 * the mmap(). Each page of a mapping shows the page of the file at its own
 * offset: a block, or zeros for a hole. A write through a mapping that allows
 * it reaches the file, a write through one that does not is a SIGSEGV, and
 * the zeros the kernel hands out stay zeros.
 */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <errno.h>
#include <stdlib.h>
#include <fcntl.h>
#include <signal.h>
#include <setjmp.h>
#include <sched.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/fb.h>
#include <linux/kd.h>

#include "devshell.h"
#include "sysenter.h"
#include "test_common.h"

static const char fm_file[] = "/tmp/fmmap_file";
static const char fm_file2[] = "/tmp/fmmap_file2";
static const char fm_probe[] = "/tmp/fmmap_probe";
static const char fm_poison[] = "zeros that are not zeros";

static char fm_read_byte(const char *p)
{
    return *(const volatile char *)p;
}

static void fm_write_byte(char *p, char c)
{
    *(volatile char *)p = c;
}

/* Reads at `arg`: the body of a child */
static void fm_read_child(void *arg)
{
    fm_read_byte(arg);
}

/* Writes `fm_poison` at `arg`: the body of a child */
static void fm_write_poison(void *arg)
{
    memcpy(arg, fm_poison, sizeof(fm_poison));
}

/* A file of `pages` pages, all of them holes, open for reading and writing */
static int fm_sparse(const char *path, size_t pages)
{
    int fd, rc;

    fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(fd > 0);

    rc = ftruncate(fd, (off_t)(pages * getpagesize()));
    DEVSHELL_CMD_ASSERT(rc == 0);
    return fd;
}

/* A file of `pages` pages, the i-th filled with the byte `fill[i]` or a hole */
static int fm_create(const char *path, const char *fill, size_t pages)
{
    const size_t pg = getpagesize();
    char *buf = malloc(pg);
    int fd, rc;

    DEVSHELL_CMD_ASSERT(buf != NULL);
    fd = fm_sparse(path, pages);

    for (size_t i = 0; i < pages; i++) {

        if (!fill[i])
            continue;

        memset(buf, fill[i], pg);
        rc = pwrite(fd, buf, pg, (off_t)(i * pg));
        DEVSHELL_CMD_ASSERT(rc == (int)pg);
    }

    free(buf);
    return fd;
}

static void fm_remove(int fd, const char *path)
{
    int rc;

    close(fd);
    rc = unlink(path);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

/*
 * Tells if the `len` bytes at `buf` are all zeros, and prints 16 of them: from
 * the first one that is not a zero, if any.
 */
static bool fm_all_zeros(const char *what, const char *buf, size_t len)
{
    size_t off = 0, end;

    while (off < len && !buf[off])
        off++;

    const bool zeros = off == len;

    off = zeros ? 0 : off & ~(size_t)15;
    end = off + 16 < len ? off + 16 : len;
    printf("    %-24s at %4zu:", what, off);

    for (size_t i = off; i < end; i++)
        printf(" %02x", (unsigned char)buf[i]);

    printf("%s\n", zeros ? "" : "   <-- NOT ZEROS");
    return zeros;
}

/*
 * Returns true if the zeros that the kernel hands out are not zeros: a hole
 * of a file read with read(), /dev/zero and fresh anonymous memory all come
 * from the kernel's zero page (the last one only with copy-on-write mmap).
 * Each of them is checked for a whole page. Nothing here may need memory that
 * is new to the process, as malloc() does: it would read the damaged zeros.
 */
bool kernel_zeros_damaged(void)
{
    static char buf[4096];
    const size_t pg = getpagesize();
    bool ok = true;
    char *anon;
    int fd, rc;

    DEVSHELL_CMD_ASSERT(pg <= sizeof(buf));
    printf("The zeros of the kernel:\n");

    fd = fm_sparse(fm_probe, 1);
    rc = pread(fd, buf, pg, 0);
    DEVSHELL_CMD_ASSERT(rc == (int)pg);
    ok = fm_all_zeros("read() of a hole", buf, pg) && ok;
    fm_remove(fd, fm_probe);

    if ((fd = open("/dev/zero", O_RDONLY)) >= 0) {
        rc = read(fd, buf, pg);
        DEVSHELL_CMD_ASSERT(rc == (int)pg);
        ok = fm_all_zeros("read() of /dev/zero", buf, pg) && ok;
        close(fd);
    }

    anon = mmap(NULL,
                pg,
                PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS,
                -1,
                0);

    DEVSHELL_CMD_ASSERT(anon != MAP_FAILED);
    ok = fm_all_zeros("new anonymous memory", anon, pg) && ok;
    munmap(anon, pg);
    return !ok;
}

/*
 * Puts zeros back where a kernel that maps its zero page writable for a hole
 * of a file let them be overwritten: through such a hole. On a kernel that
 * does not, this writes zeros in a new file and changes nothing else.
 */
void kernel_zeros_restore(void)
{
    const size_t pg = getpagesize();
    char *map;
    int fd;

    printf("Restore the zeros of the kernel\n");
    fd = fm_sparse(fm_probe, 1);
    map = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);

    fm_read_byte(map);
    memset(map, 0, pg);
    munmap(map, pg);
    fm_remove(fd, fm_probe);
    DEVSHELL_CMD_ASSERT(!kernel_zeros_damaged());
}

/*
 * A page past the end of the file when it was mapped, then written by write():
 * a read through the mapping shows those bytes, and a write through another
 * mapping goes to that same block.
 */
int cmd_fmmap8(int argc, char **argv)
{
    const size_t pg = getpagesize();
    char *map1, *map2, *buf;
    bool failed = false;
    int fd, rc;
    char c;

    fd = fm_create(fm_file, "A", 1);
    map1 = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    map2 = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map1 != MAP_FAILED && map2 != MAP_FAILED);

    printf("write() a second page to the file, past the mapped end\n");
    buf = malloc(pg);
    DEVSHELL_CMD_ASSERT(buf != NULL);
    memset(buf, 'B', pg);
    rc = pwrite(fd, buf, pg, pg);
    DEVSHELL_CMD_ASSERT(rc == (int)pg);

    printf("Read the second page through the first mapping\n");
    c = fm_read_byte(map1 + pg + 100);
    printf("    got: 0x%02x, expected: 0x%02x ('B')\n", c, 'B');
    failed = failed || c != 'B';

    printf("Write the second page through the second mapping\n");
    fm_write_byte(map2 + pg + 10, 'X');

    printf("The write went to the block of the file\n");
    memset(buf, 0, 4);
    rc = pread(fd, buf, 3, pg + 9);
    DEVSHELL_CMD_ASSERT(rc == 3);
    printf("    file: '%.3s', expected: 'BXB'\n", buf);
    failed = failed || memcmp(buf, "BXB", 3);

    c = fm_read_byte(map1 + pg + 10);
    printf("    first mapping: '%c', expected: 'X'\n", c);
    failed = failed || c != 'X';

    free(buf);
    munmap(map2, 2 * pg);
    munmap(map1, 2 * pg);
    fm_remove(fd, fm_file);
    return failed;
}

/*
 * A read-only mapping of a file open for reading and writing is read-only: a
 * write through it is a SIGSEGV and leaves the file as it was.
 */
int cmd_fmmap9(int argc, char **argv)
{
    const size_t pg = getpagesize();
    char buf[4] = {0};
    int fd, rc, sig_rc;
    char *map;

    fd = fm_create(fm_file, "A", 1);
    map = mmap(NULL, pg, PROT_READ, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);
    DEVSHELL_CMD_ASSERT(fm_read_byte(map) == 'A');

    printf("Write through the read-only mapping, in a child\n");
    sig_rc = test_sig(fm_write_poison, map, SIGSEGV, 0, 0);

    rc = pread(fd, buf, 3, 0);
    DEVSHELL_CMD_ASSERT(rc == 3);
    printf("The file starts with: '%.3s', expected: 'AAA'\n", buf);

    munmap(map, pg);
    fm_remove(fd, fm_file);

    return sig_rc || memcmp(buf, "AAA", 3);
}

/*
 * A descriptor open for writing only, mapped readable and writable: a write
 * through the mapping reaches the file. Linux refuses such a mapping with
 * EACCES, and then there is nothing more to check.
 */
int cmd_fmmap10(int argc, char **argv)
{
    const size_t pg = getpagesize();
    char buf[4] = {0};
    int fd, wfd, rc;
    char *map;

    fd = fm_create(fm_file, "A", 1);
    wfd = open(fm_file, O_WRONLY);
    DEVSHELL_CMD_ASSERT(wfd > 0);

    map = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_SHARED, wfd, 0);

    if (map == MAP_FAILED) {
        printf("mmap() refused the mapping: %s\n", strerror(errno));
        DEVSHELL_CMD_ASSERT(errno == EACCES);
        close(wfd);
        fm_remove(fd, fm_file);
        return 0;
    }

    printf("Write through the mapping of the write-only descriptor\n");
    fm_write_byte(map + 10, 'W');

    rc = pread(fd, buf, 3, 9);
    DEVSHELL_CMD_ASSERT(rc == 3);
    printf("The file has: '%.3s', expected: 'AWA'\n", buf);
    DEVSHELL_CMD_ASSERT(!memcmp(buf, "AWA", 3));

    munmap(map, pg);
    close(wfd);
    fm_remove(fd, fm_file);
    return 0;
}

/*
 * A hole read through a writable mapping and then written: the bytes go to
 * the file, and the zeros of the kernel stay zeros.
 */
int cmd_fmmap11(int argc, char **argv)
{
    const size_t pg = getpagesize();
    char buf[sizeof(fm_poison)];
    bool damaged;
    char *map;
    int fd, rc;

    fd = fm_sparse(fm_file, 2);
    map = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);

    printf("Read a hole through the mapping, then write it\n");
    DEVSHELL_CMD_ASSERT(fm_read_byte(map) == 0);
    memcpy(map, fm_poison, sizeof(fm_poison));

    if ((damaged = kernel_zeros_damaged()))
        kernel_zeros_restore();

    DEVSHELL_CMD_ASSERT(!damaged);

    printf("The bytes are in the file\n");
    rc = pread(fd, buf, sizeof(buf), 0);
    DEVSHELL_CMD_ASSERT(rc == sizeof(buf));
    DEVSHELL_CMD_ASSERT(!memcmp(buf, fm_poison, sizeof(fm_poison)));

    munmap(map, 2 * pg);
    fm_remove(fd, fm_file);
    return 0;
}

/* The child of fmmap12: maps the hole read-only, reads it and writes it */
static void fmmap12_child(void *unused)
{
    const size_t pg = getpagesize();
    int fd = open(fm_file, O_RDONLY);
    char *map = mmap(NULL, pg, PROT_READ, MAP_SHARED, fd, 0);

    if (fd < 0 || map == MAP_FAILED || fm_read_byte(map))
        exit(1);

    fm_write_poison(map);
}

/*
 * A hole read through a read-only mapping of a descriptor open read-only: a
 * write through it is a SIGSEGV, and the zeros of the kernel stay zeros.
 */
int cmd_fmmap12(int argc, char **argv)
{
    char buf[sizeof(fm_poison)];
    int fd, rc, sig_rc;
    bool damaged;

    fd = fm_sparse(fm_file, 1);

    printf("In a child: map the hole read-only, read it, write it\n");
    sig_rc = test_sig(fmmap12_child, NULL, SIGSEGV, 0, 0);

    if ((damaged = kernel_zeros_damaged()))
        kernel_zeros_restore();

    DEVSHELL_CMD_ASSERT(!damaged);
    DEVSHELL_CMD_ASSERT(sig_rc == 0);

    printf("The file is still a hole\n");
    rc = pread(fd, buf, sizeof(buf), 0);
    DEVSHELL_CMD_ASSERT(rc == sizeof(buf));
    DEVSHELL_CMD_ASSERT(fm_all_zeros("the file", buf, sizeof(buf)));

    fm_remove(fd, fm_file);
    return 0;
}

/* The child of fmmap13: shows the zeros of a hole, then waits for a block */
static int fmmap13_child(int ready_fd, int go_fd)
{
    const size_t pg = getpagesize();
    char *map;
    int fd;
    char c;

    fd = open(fm_file2, O_RDONLY);
    map = mmap(NULL, pg, PROT_READ, MAP_SHARED, fd, 0);

    if (fd < 0 || map == MAP_FAILED || fm_read_byte(map + 5))
        return 1;

    if (write(ready_fd, "r", 1) != 1 || read(go_fd, &c, 1) != 1)
        return 1;

    c = fm_read_byte(map + 5);
    printf("    child: '%c', expected: 'e'\n", c);
    return c != 'e';
}

/*
 * A hole that several mappings show as zeros becomes a block for all of them:
 * when written through one of them, from the same process, from a child that
 * inherited the mapping and from a process with its own mapping, and when
 * written by write(). After a truncate, the hole is a hole again.
 */
int cmd_fmmap13(int argc, char **argv)
{
    const size_t pg = getpagesize();
    int fd, fd2, rc, wstatus, child;
    int ready_pipe[2], go_pipe[2];
    char *m1, *m2, *m3;
    bool damaged;
    char c;

    fd = fm_sparse(fm_file, 2);
    m1 = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    m2 = mmap(NULL, 2 * pg, PROT_READ, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(m1 != MAP_FAILED && m2 != MAP_FAILED);
    DEVSHELL_CMD_ASSERT(!fm_read_byte(m1) && !fm_read_byte(m2));
    DEVSHELL_CMD_ASSERT(!fm_read_byte(m1 + pg) && !fm_read_byte(m2 + pg));

    printf("Write a hole through one of two mappings\n");
    fm_write_byte(m1 + 1, 'a');
    DEVSHELL_CMD_ASSERT(fm_read_byte(m2 + 1) == 'a');

    printf("Write a hole through a mapping inherited by a child\n");
    rc = test_sig(fm_write_poison, m1 + pg, 0, 0, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(!memcmp(m1 + pg, fm_poison, sizeof(fm_poison)));
    DEVSHELL_CMD_ASSERT(!memcmp(m2 + pg, fm_poison, sizeof(fm_poison)));

    if ((damaged = kernel_zeros_damaged()))
        kernel_zeros_restore();

    DEVSHELL_CMD_ASSERT(!damaged);

    printf("Write a hole that another process maps on its own\n");
    fd2 = fm_sparse(fm_file2, 1);
    rc = pipe(ready_pipe);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = pipe(go_pipe);
    DEVSHELL_CMD_ASSERT(rc == 0);

    if (!(child = fork())) {
        close(ready_pipe[0]);
        close(go_pipe[1]);
        exit(fmmap13_child(ready_pipe[1], go_pipe[0]));
    }

    DEVSHELL_CMD_ASSERT(child > 0);
    close(ready_pipe[1]);
    close(go_pipe[0]);
    rc = read(ready_pipe[0], &c, 1);
    DEVSHELL_CMD_ASSERT(rc == 1);

    m3 = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd2, 0);
    DEVSHELL_CMD_ASSERT(m3 != MAP_FAILED);
    DEVSHELL_CMD_ASSERT(!fm_read_byte(m3 + 5));
    fm_write_byte(m3 + 5, 'e');

    rc = write(go_pipe[1], "g", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    rc = waitpid(child, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == child);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);

    printf("write() a hole that a mapping shows\n");
    rc = ftruncate(fd2, 2 * pg);
    DEVSHELL_CMD_ASSERT(rc == 0);
    munmap(m3, pg);
    m3 = mmap(NULL, 2 * pg, PROT_READ, MAP_SHARED, fd2, 0);
    DEVSHELL_CMD_ASSERT(m3 != MAP_FAILED);
    DEVSHELL_CMD_ASSERT(!fm_read_byte(m3 + pg + 7));
    rc = pwrite(fd2, "c", 1, pg + 7);
    DEVSHELL_CMD_ASSERT(rc == 1);
    DEVSHELL_CMD_ASSERT(fm_read_byte(m3 + pg + 7) == 'c');

    printf("Truncate the file, then make it longer again\n");
    rc = ftruncate(fd, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = test_sig(fm_read_child, m2, SIGBUS, 0, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = ftruncate(fd, 2 * pg);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(!fm_read_byte(m1 + 1) && !fm_read_byte(m2 + 1));
    fm_write_byte(m1 + pg + 1, 'd');
    DEVSHELL_CMD_ASSERT(fm_read_byte(m2 + pg + 1) == 'd');
    DEVSHELL_CMD_ASSERT(!fm_read_byte(m2 + 1));

    if ((damaged = kernel_zeros_damaged()))
        kernel_zeros_restore();

    DEVSHELL_CMD_ASSERT(!damaged);

    close(ready_pipe[0]);
    close(go_pipe[1]);
    munmap(m3, 2 * pg);
    munmap(m2, 2 * pg);
    munmap(m1, 2 * pg);
    fm_remove(fd2, fm_file2);
    fm_remove(fd, fm_file);
    return 0;
}

/*
 * A file with a hole between two blocks, mapped whole and from its second
 * page: every page shows the page of the file at its own offset. A write to
 * the hole through a third, writable mapping is seen through the other two.
 */
int cmd_fmmap14(int argc, char **argv)
{
    const size_t pg = getpagesize();
    char *map, *map2, *map3;
    bool failed = false;
    char got[3], exp[3];
    int fd;

    fd = fm_create(fm_file, "A\0C", 3);

    printf("Map the whole file\n");
    map = mmap(NULL, 3 * pg, PROT_READ, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);

    for (int i = 0; i < 3; i++) {
        got[i] = fm_read_byte(map + i * pg + 1);
        exp[i] = "A\0C"[i];
        printf("    page %d: 0x%02x, expected: 0x%02x\n", i, got[i], exp[i]);
    }

    failed = failed || memcmp(got, exp, 3);

    printf("Map it from its second page\n");
    map2 = mmap(NULL, 2 * pg, PROT_READ, MAP_SHARED, fd, pg);
    DEVSHELL_CMD_ASSERT(map2 != MAP_FAILED);

    for (int i = 0; i < 2; i++) {
        got[i] = fm_read_byte(map2 + i * pg + 1);
        exp[i] = "\0C"[i];
        printf("    page %d: 0x%02x, expected: 0x%02x\n", i, got[i], exp[i]);
    }

    failed = failed || memcmp(got, exp, 2);

    printf("Write the hole through a writable mapping\n");
    map3 = mmap(NULL, 3 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map3 != MAP_FAILED);
    fm_write_byte(map3 + pg + 1, 'B');

    got[0] = fm_read_byte(map + pg + 1);
    got[1] = fm_read_byte(map2 + 1);
    printf("    seen: '%c' and '%c', expected: 'B'\n", got[0], got[1]);
    failed = failed || got[0] != 'B' || got[1] != 'B';

    munmap(map3, 3 * pg);
    munmap(map2, 2 * pg);
    munmap(map,  3 * pg);
    fm_remove(fd, fm_file);
    return failed;
}

/*
 * A shared mapping of a file needs the descriptor open for reading, whatever
 * its protection, and also open for writing if the mapping is writable. Each
 * other combination is refused with EACCES, as on Linux. (The combinations
 * that Tilck does not support, private mappings of a file and protections
 * without PROT_READ, are not tried.)
 */
int cmd_fmmap15(int argc, char **argv)
{
    static const struct {
        int mode;
        int prot;
        int err;
    } cases[] = {
        { O_RDONLY, PROT_READ,              0      },
        { O_RDONLY, PROT_READ | PROT_EXEC,  0      },
        { O_RDONLY, PROT_READ | PROT_WRITE, EACCES },
        { O_WRONLY, PROT_READ,              EACCES },
        { O_WRONLY, PROT_READ | PROT_EXEC,  EACCES },
        { O_WRONLY, PROT_READ | PROT_WRITE, EACCES },
        { O_RDWR,   PROT_READ,              0      },
        { O_RDWR,   PROT_READ | PROT_EXEC,  0      },
        { O_RDWR,   PROT_READ | PROT_WRITE, 0      },
    };

    static const char *const mode_names[] = {
        [O_RDONLY] = "O_RDONLY",
        [O_WRONLY] = "O_WRONLY",
        [O_RDWR]   = "O_RDWR",
    };

    const size_t pg = getpagesize();
    bool failed = false;
    int fd, fd2, err;
    char *map;

    fd = fm_create(fm_file, "A", 1);

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {

        fd2 = open(fm_file, cases[i].mode);
        DEVSHELL_CMD_ASSERT(fd2 > 0);

        map = mmap(NULL, pg, cases[i].prot, MAP_SHARED, fd2, 0);
        err = map == MAP_FAILED ? errno : 0;

        printf("    %-8s prot: %c%c%c: %-17s expected: %s\n",
               mode_names[cases[i].mode],
               cases[i].prot & PROT_READ ? 'r' : '-',
               cases[i].prot & PROT_WRITE ? 'w' : '-',
               cases[i].prot & PROT_EXEC ? 'x' : '-',
               err ? strerror(err) : "mapped",
               cases[i].err ? strerror(cases[i].err) : "mapped");

        failed = failed || err != cases[i].err;

        if (!err) {
            failed = failed || fm_read_byte(map) != 'A';
            munmap(map, pg);
        }

        close(fd2);
    }

    fm_remove(fd, fm_file);
    return failed;
}

/*
 * The child of fm_check_shared_across_fork(): through the mapping inherited
 * from its parent, it waits for the writes of the parent, checks them, and
 * writes its own.
 */
static int fm_shared_child(char *map, int ready_fd, int go_fd)
{
    const size_t pg = getpagesize();
    char c, got[2];

    if (fm_read_byte(map) != 'A' || fm_read_byte(map + pg))
        return 1;

    if (write(ready_fd, "r", 1) != 1 || read(go_fd, &c, 1) != 1)
        return 1;

    got[0] = fm_read_byte(map + 1);
    got[1] = fm_read_byte(map + pg + 1);
    printf("    child: 0x%02x, 0x%02x, expected: 0x%02x, 0x%02x ('p', 'q')\n",
           got[0], got[1], 'p', 'q');

    fm_write_byte(map + 2, 'c');
    fm_write_byte(map + pg + 2, 'd');

    return got[0] != 'p' || got[1] != 'q';
}

/*
 * Checks that the mapping `map` of the first two pages of `fd`, with an 'A' and
 * a zero as their first bytes, stays shared in the child of fork(): the child
 * sees what the parent writes after the fork(), and the parent and the file see
 * what the child writes.
 */
static void fm_check_shared_across_fork(char *map, int fd)
{
    const size_t pg = getpagesize();
    int rc, wstatus, child;
    int ready_pipe[2], go_pipe[2];
    char c, got[2], buf[4];

    rc = pipe(ready_pipe);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = pipe(go_pipe);
    DEVSHELL_CMD_ASSERT(rc == 0);
    fflush(stdout);

    if (!(child = fork())) {
        close(ready_pipe[0]);
        close(go_pipe[1]);
        exit(fm_shared_child(map, ready_pipe[1], go_pipe[0]));
    }

    DEVSHELL_CMD_ASSERT(child > 0);
    close(ready_pipe[1]);
    close(go_pipe[0]);
    rc = read(ready_pipe[0], &c, 1);
    DEVSHELL_CMD_ASSERT(rc == 1);

    printf("The parent writes the two pages\n");
    fm_write_byte(map + 1, 'p');
    fm_write_byte(map + pg + 1, 'q');

    rc = write(go_pipe[1], "g", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    rc = waitpid(child, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == child);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);

    printf("The child wrote the same two pages\n");
    got[0] = fm_read_byte(map + 2);
    got[1] = fm_read_byte(map + pg + 2);
    printf("    parent: 0x%02x, 0x%02x, expected: 0x%02x, 0x%02x ('c', 'd')\n",
           got[0], got[1], 'c', 'd');
    DEVSHELL_CMD_ASSERT(got[0] == 'c' && got[1] == 'd');

    rc = pread(fd, buf, 3, 0);
    DEVSHELL_CMD_ASSERT(rc == 3 && !memcmp(buf, "Apc", 3));
    rc = pread(fd, buf, 3, pg);
    DEVSHELL_CMD_ASSERT(rc == 3 && !memcmp(buf, "\0qd", 3));

    close(ready_pipe[0]);
    close(go_pipe[1]);
}

/* A shared mapping of a file, a page with a block and a hole, across fork() */
int cmd_fmmap16(int argc, char **argv)
{
    const size_t pg = getpagesize();
    char *map;
    int fd;

    fd = fm_create(fm_file, "A\0", 2);
    map = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);
    DEVSHELL_CMD_ASSERT(fm_read_byte(map) == 'A' && !fm_read_byte(map + pg));

    fm_check_shared_across_fork(map, fd);

    munmap(map, 2 * pg);
    fm_remove(fd, fm_file);
    return 0;
}

/* The machine code of a function that returns 42 */
static const unsigned char fm_ret42_code[] = {

#if defined(__i386__) || defined(__x86_64__)

    0xb8, 0x2a, 0x00, 0x00, 0x00,   /* mov $42, %eax */
    0xc3,                           /* ret */

#elif defined(__riscv)

    0x13, 0x05, 0xa0, 0x02,         /* addi a0, zero, 42 */
    0x67, 0x80, 0x00, 0x00,         /* jalr zero, 0(ra) */

#else
    #error fmmap17 has no machine code for this architecture
#endif
};

/* The child of fmmap17: calls the function at `code`, which returns 42 */
static void fmmap17_call(void *code)
{
    int (*ret42)(void);

    memcpy(&ret42, &code, sizeof(code));

#if defined(__riscv)
    asm volatile ("fence.i" ::: "memory");
#endif

    exit(ret42() != 42);
}

/*
 * The code of a function, written to a page that a file gets after it was
 * mapped readable and executable: a call into the page runs it. The first
 * access to the page is the fetch of an instruction, and the fault handler
 * maps the page, as it does for a read.
 */
int cmd_fmmap17(int argc, char **argv)
{
    const size_t pg = getpagesize();
    char *map;
    int fd, rc;

    fd = fm_create(fm_file, "A", 1);
    map = mmap(NULL, 2 * pg, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);

    printf("write() a function to a second page of the file\n");
    rc = pwrite(fd, fm_ret42_code, sizeof(fm_ret42_code), pg);
    DEVSHELL_CMD_ASSERT(rc == sizeof(fm_ret42_code));

    printf("Call it through the mapping, in a child\n");
    rc = test_sig(fmmap17_call, map + pg, 0, 0, 0);

    munmap(map, 2 * pg);
    fm_remove(fd, fm_file);
    return rc;
}

/*
 * A mapping of /dev/fb0 across fork(): its pages are memory of the device,
 * which the kernel does not allocate and does not count the uses of. The
 * console on the screen is paused meanwhile. Skipped without a framebuffer, as
 * in text mode or under the test runner's QEMU, which has no display.
 */
int cmd_fmmap18(int argc, char **argv)
{
    const size_t pg = getpagesize();
    char saved[2][3];
    char *map;
    int fd, ttyfd;

    if ((fd = open("/dev/fb0", O_RDWR)) < 0) {
        printf("No /dev/fb0: skipping the test\n");
        return 0;
    }

    ttyfd = open("/dev/tty0", O_RDWR);     /* the console on the screen */

    if (ttyfd >= 0)
        ioctl(ttyfd, KDSETMODE, KD_GRAPHICS);

    map = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);
    memcpy(saved[0], map, 3);
    memcpy(saved[1], map + pg, 3);
    fm_write_byte(map, 'A');
    fm_write_byte(map + pg, 0);

    fm_check_shared_across_fork(map, fd);

    memcpy(map, saved[0], 3);
    memcpy(map + pg, saved[1], 3);
    munmap(map, 2 * pg);

    if (ttyfd >= 0) {
        ioctl(ttyfd, KDSETMODE, KD_TEXT);
        close(ttyfd);
    }

    close(fd);
    return 0;
}

/*
 * A mapping of /dev/fb0 does not reach past the end of the framebuffer, where
 * the memory is not of the device. EINVAL, as on Linux with a framebuffer that
 * the driver maps as it is, like the one of vesafb. (There, a mapping at an
 * offset that ends in the framebuffer works too: Tilck supports no offset.)
 * Skipped without a framebuffer.
 */
int cmd_fmmap20(int argc, char **argv)
{
    const size_t pg = getpagesize();
    struct fb_fix_screeninfo fix;
    bool failed = false;
    int fd, rc, err;
    size_t whole;
    char *map;

    if ((fd = open("/dev/fb0", O_RDWR)) < 0) {
        printf("No /dev/fb0: skipping the test\n");
        return 0;
    }

    rc = ioctl(fd, FBIOGET_FSCREENINFO, &fix);
    DEVSHELL_CMD_ASSERT(rc == 0);
    whole = (fix.smem_len + pg - 1) / pg * pg;
    printf("Framebuffer: %u bytes\n", fix.smem_len);

    const struct {
        size_t len;
        size_t off;
        int err;
    } cases[] = {
        { whole,      0,          0      },
        { whole + 1,  0,          EINVAL },
        { whole + pg, 0,          EINVAL },
        { 2 * whole,  0,          EINVAL },
        { whole,      pg,         EINVAL },
        { 2 * pg,     whole - pg, EINVAL },
        { pg,         whole,      EINVAL },
    };

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {

        map = mmap(NULL, cases[i].len, PROT_READ, MAP_SHARED, fd, cases[i].off);
        err = map == MAP_FAILED ? errno : 0;

        printf("    %8zu bytes at %8zu: %s, expected: %s\n",
               cases[i].len, cases[i].off,
               err ? strerror(err) : "mapped",
               cases[i].err ? strerror(cases[i].err) : "mapped");

        failed = failed || err != cases[i].err;

        if (!err)
            munmap(map, cases[i].len);
    }

    close(fd);
    return failed;
}

/*
 * Creates a process with vfork(), which calls `func`, if any, and then exits or
 * calls execve(), and waits for its end. What it writes to `*map` stays, as it
 * uses the memory of its parent.
 */
static void
fm_vfork_and_wait(void (*func)(char **), char **map, bool exec)
{
    int rc, pid, wstatus;

    fflush(stdout);

    if (!(pid = vfork())) {

        if (func)
            func(map);

        if (exec)
            execl(get_devshell_path(), "devshell", "-h", NULL);

        _exit(exec);
    }

    DEVSHELL_CMD_ASSERT(pid > 0);
    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
}

/* The child of fmmap21: leaves its mapping of the file to its exit */
static void fmmap21_child(void *unused)
{
    const size_t pg = getpagesize();
    char *map;
    int fd;

    fd = open(fm_file, O_RDWR);
    DEVSHELL_CMD_ASSERT(fd > 0);
    map = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);

    printf("vfork() a process that exits, then write to a hole\n");
    fm_vfork_and_wait(NULL, NULL, false);
    fm_write_byte(map, 'p');

    printf("vfork() a process that calls execve(), then write to a hole\n");
    fm_vfork_and_wait(NULL, NULL, true);
    fm_write_byte(map + pg, 'q');
}

/*
 * The mapping of a file, after a vfork() by the process that has it: it still
 * gives a block to a hole, and it ends with the process that has it.
 */
int cmd_fmmap21(int argc, char **argv)
{
    const size_t pg = getpagesize();
    char got[2];
    int fd, rc;

    fd = fm_sparse(fm_file, 2);
    rc = test_sig(fmmap21_child, NULL, 0, 0, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = pread(fd, &got[0], 1, 0);
    DEVSHELL_CMD_ASSERT(rc == 1);
    rc = pread(fd, &got[1], 1, pg);
    DEVSHELL_CMD_ASSERT(rc == 1);

    printf("The file has: '%c', '%c', expected: 'p', 'q'\n", got[0], got[1]);
    fm_remove(fd, fm_file);

    return got[0] != 'p' || got[1] != 'q';
}

/* In a vforked process: maps two pages of the file and writes to the first */
static void fmmap22_map(char **map)
{
    int fd;

    fd = open(fm_file, O_RDWR);
    DEVSHELL_CMD_ASSERT(fd > 0);
    *map = mmap(NULL,
                2 * getpagesize(),
                PROT_READ | PROT_WRITE,
                MAP_SHARED,
                fd,
                0);
    DEVSHELL_CMD_ASSERT(*map != MAP_FAILED);
    fm_write_byte(*map, 'v');
}

/* In a vforked process: un-maps the page in the middle of a mapping of three */
static void fmmap22_unmap_middle(char **map)
{
    int rc;

    rc = munmap(*map + getpagesize(), getpagesize());
    DEVSHELL_CMD_ASSERT(rc == 0);
}

static void fmmap22_check_byte(int fd, off_t off, char expected)
{
    char got;
    int rc;

    rc = pread(fd, &got, 1, off);
    DEVSHELL_CMD_ASSERT(rc == 1 && got == expected);
}

/* The child of fmmap22, which is the parent of the vforked processes */
static void fmmap22_child(void *exec)
{
    const size_t pg = getpagesize();
    char *map = NULL;
    int fd, rc;

    fd = open(fm_file, O_RDWR);
    DEVSHELL_CMD_ASSERT(fd > 0);

    /* The descriptor was the child's, but the mapping is of the parent now */
    printf("The vforked process maps the file\n");
    fm_vfork_and_wait(fmmap22_map, &map, exec != NULL);
    fmmap22_check_byte(fd, 0, 'v');
    DEVSHELL_CMD_ASSERT(fm_read_byte(map) == 'v');
    fm_write_byte(map + pg, 'u');
    fmmap22_check_byte(fd, pg, 'u');
    rc = munmap(map, 2 * pg);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = ftruncate(fd, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = ftruncate(fd, 3 * pg);
    DEVSHELL_CMD_ASSERT(rc == 0);

    printf("The vforked process un-maps a part of a mapping of its parent\n");
    map = mmap(NULL, 3 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);
    fm_vfork_and_wait(fmmap22_unmap_middle, &map, exec != NULL);

    rc = test_sig(fm_read_child, map + pg, SIGSEGV, 0, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);
    fm_write_byte(map + 2 * pg, 'w');
    fmmap22_check_byte(fd, 2 * pg, 'w');

    rc = ftruncate(fd, pg);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = test_sig(fm_read_child, map + 2 * pg, SIGBUS, 0, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

/*
 * The mappings that a vforked process makes, or changes, are in the address
 * space of its parent, which goes on using it, and ends, after the process
 * that made them is gone.
 */
int cmd_fmmap22(int argc, char **argv)
{
    int fd, rc;

    for (int exec = 0; exec < 2; exec++) {

        printf("- vfork(), then %s\n", exec ? "execve()" : "_exit()");
        fd = fm_sparse(fm_file, 3);
        rc = test_sig(fmmap22_child, exec ? &fd : NULL, 0, 0, 0);
        DEVSHELL_CMD_ASSERT(rc == 0);
        fm_remove(fd, fm_file);
    }

    return 0;
}

#define FMMAP23_LEN     (12 * MB) /* more than one page table, on every arch */

static void fmmap23_child(void *fd_ref)
{
    const int fd = *(int *)fd_ref;
    char *map, *map2;
    int rc;

    map = mmap(NULL, FMMAP23_LEN, PROT_READ, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);
    map2 = mmap(NULL, FMMAP23_LEN, PROT_READ, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map2 != MAP_FAILED);
    DEVSHELL_CMD_ASSERT(fm_read_byte(map) == 'a');

    printf("- unmap one page in the middle\n");
    rc = munmap(map + 8 * MB, PAGE_SIZE);
    DEVSHELL_CMD_ASSERT(rc == 0);

    printf("- unmap the last 2 MB\n");
    rc = munmap(map + FMMAP23_LEN - 2 * MB, 2 * MB);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(fm_read_byte(map) == 'a');

    printf("- unmap a whole mapping that nobody has used\n");
    rc = munmap(map2, FMMAP23_LEN);
    DEVSHELL_CMD_ASSERT(rc == 0);

    printf("- exit with the rest of the other one\n");
    _exit(0);
}

/*
 * A mapping much longer than its file, unmapped in part and then at the exit:
 * where nobody could read or write, there's no page and no page table either.
 */
int cmd_fmmap23(int argc, char **argv)
{
    int fd = fm_create(fm_file, "a", 1);
    const int rc = test_sig(fmmap23_child, &fd, 0, 0, 0);

    DEVSHELL_CMD_ASSERT(rc == 0);
    fm_remove(fd, fm_file);
    return 0;
}

/* A mapping of the program of this process: on Tilck, that's a file on FAT */
static void fmmap24_program(void)
{
    const size_t pg = getpagesize();
    char *map;
    int fd;

    fd = open(get_devshell_path(), O_RDONLY);
    DEVSHELL_CMD_ASSERT(fd > 0);
    map = mmap(NULL, 2 * pg, PROT_READ, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);
    close(fd);

    DEVSHELL_CMD_ASSERT(!memcmp(map, "\177ELF", 4));
    munmap(map, pg);
    fm_read_byte(map + pg);
    munmap(map + pg, pg);
}

/*
 * A mapping goes on after the close() of the descriptor that it was made with:
 * it reads and writes the file, for a child too, and it gives blocks to the
 * holes and to what the file grows into. The same for each part of it, when
 * there's a hole in the middle, and when the file has no name anymore.
 */
int cmd_fmmap24(int argc, char **argv)
{
    const size_t pg = getpagesize();
    int fd, rc;
    char *map;

    printf("The file of this program\n");
    fmmap24_program();

    printf("A file with holes\n");
    fd = fm_create(fm_file, "A\0B\0", 4);
    map = mmap(NULL, 5 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);
    close(fd);
    rc = fcntl(fd, F_GETFD);
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == EBADF);

    /* Another open file, to see what gets there */
    fd = open(fm_file, O_RDWR);
    DEVSHELL_CMD_ASSERT(fd > 0);
    DEVSHELL_CMD_ASSERT(fm_read_byte(map) == 'A' && !fm_read_byte(map + pg));
    fm_check_shared_across_fork(map, fd);

    printf("A page that the file did not have\n");
    rc = test_sig(fm_read_child, map + 4 * pg, SIGBUS, 0, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = ftruncate(fd, 5 * pg);
    DEVSHELL_CMD_ASSERT(rc == 0);
    fm_write_byte(map + 4 * pg, 'e');
    fmmap22_check_byte(fd, 4 * pg, 'e');

    printf("munmap() of the page in the middle\n");
    rc = munmap(map + 2 * pg, pg);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = test_sig(fm_read_child, map + 2 * pg, SIGSEGV, 0, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);
    fm_write_byte(map, 'f');
    fmmap22_check_byte(fd, 0, 'f');

    printf("unlink(), then write to a hole\n");
    fm_remove(fd, fm_file);
    fm_write_byte(map + 3 * pg, 'g');

    /* This one could get the memory of the first, if that was gone */
    fd = fm_create(fm_file, "xxxxx", 5);
    DEVSHELL_CMD_ASSERT(fm_read_byte(map) == 'f');
    DEVSHELL_CMD_ASSERT(fm_read_byte(map + 3 * pg) == 'g');
    DEVSHELL_CMD_ASSERT(fm_read_byte(map + 4 * pg) == 'e');

    printf("munmap() of each part\n");
    rc = munmap(map, 2 * pg);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(fm_read_byte(map + 3 * pg) == 'g');
    rc = munmap(map + 3 * pg, 2 * pg);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = test_sig(fm_read_child, map + 3 * pg, SIGSEGV, 0, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);

    fm_remove(fd, fm_file);
    return 0;
}

/* The same for the framebuffer. Skipped if there isn't one */
int cmd_fmmap25(int argc, char **argv)
{
    const size_t pg = getpagesize();
    char *maps[2];
    char saved;
    int fd;

    for (int i = 0; i < 2; i++) {

        if ((fd = open("/dev/fb0", O_RDWR)) < 0) {
            printf("No /dev/fb0: skipping the test\n");
            return 0;
        }

        maps[i] = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        DEVSHELL_CMD_ASSERT(maps[i] != MAP_FAILED);
        close(fd);
    }

    saved = fm_read_byte(maps[0]);
    fm_write_byte(maps[0], ~saved);
    DEVSHELL_CMD_ASSERT(fm_read_byte(maps[1]) == (char)~saved);
    munmap(maps[0], pg);

    fm_write_byte(maps[1], saved);
    DEVSHELL_CMD_ASSERT(fm_read_byte(maps[1]) == saved);
    munmap(maps[1], pg);
    return 0;
}

/*
 * Two processes on one file: in each round, a child cuts it, makes it as long
 * as before and fills the holes, while its parent uses the pages of a mapping.
 * The first pages are never cut.
 */
#define FMMAP26_PAGES          8
#define FMMAP26_KEPT           2
#define FMMAP26_ROUNDS       100

static sigjmp_buf fmmap26_env;

static void fmmap26_sigbus(int sig)
{
    siglongjmp(fmmap26_env, 1);
}

/* What fills the n-th page in a round: it's never 0, and it tells the page */
static char fmmap26_fill(int n, int round)
{
    return n + FMMAP26_PAGES * (1 + round % 8);
}

/* After each step, it's the turn of the parent: it uses all the pages once */
static void fmmap26_child(int fd)
{
    const size_t pg = getpagesize();
    static char buf[4096];
    int rc;

    DEVSHELL_CMD_ASSERT(pg <= sizeof(buf));

    for (int r = 1; r <= FMMAP26_ROUNDS; r++) {

        rc = ftruncate(fd, FMMAP26_KEPT * pg);
        DEVSHELL_CMD_ASSERT(rc == 0);
        sched_yield();

        rc = ftruncate(fd, FMMAP26_PAGES * pg);
        DEVSHELL_CMD_ASSERT(rc == 0);
        sched_yield();

        for (int n = FMMAP26_KEPT; n < FMMAP26_PAGES; n++) {
            memset(buf, fmmap26_fill(n, r), pg);
            rc = pwrite(fd, buf, pg, n * pg);
            DEVSHELL_CMD_ASSERT(rc == (int)pg);
            sched_yield();
        }
    }
}

/*
 * Reads a byte of the n-th page, after a write next to it, if `write` is true.
 * Returns -1 if that is a SIGBUS.
 */
static int fmmap26_use_page(char *map, int n, bool write)
{
    char *const p = map + n * getpagesize() + 100;

    if (sigsetjmp(fmmap26_env, 1))
        return -1;

    if (write)
        fm_write_byte(p + 1, 'w');

    return fm_read_byte(p);
}

/*
 * A page that the child cuts shows its own bytes, of any round, or the zeros of
 * a hole, or it's a SIGBUS. The others don't change. At the end, all the pages
 * show what the file has.
 */
int cmd_fmmap26(int argc, char **argv)
{
    const size_t pg = getpagesize();
    int turns = 0, sigbus = 0, zeros = 0;
    int fd, pid, rc, wstatus, val;
    char *map, fill[FMMAP26_PAGES];
    bool ok;

    for (int n = 0; n < FMMAP26_PAGES; n++)
        fill[n] = fmmap26_fill(n, 0);

    fd = fm_create(fm_file, fill, FMMAP26_PAGES);
    map = mmap(NULL,
               FMMAP26_PAGES * pg,
               PROT_READ | PROT_WRITE,
               MAP_SHARED,
               fd,
               0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);
    signal(SIGBUS, fmmap26_sigbus);

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        fmmap26_child(fd);
        exit(0);
    }

    while (!(rc = waitpid(pid, &wstatus, WNOHANG))) {

        for (int n = 0; n < FMMAP26_PAGES; n++) {

            val = fmmap26_use_page(map, n, (turns + n) % 2);
            sigbus += val < 0;
            zeros += val == 0;

            if (n < FMMAP26_KEPT)
                ok = val == fill[n];
            else
                ok = val <= 0 || val % FMMAP26_PAGES == n;

            if (!ok)
                printf("Page %d, turn %d: %d\n", n, turns, val);

            DEVSHELL_CMD_ASSERT(ok);
        }

        turns++;
        sched_yield();
    }

    DEVSHELL_CMD_ASSERT(rc == pid && wstatus == 0);
    printf("Turns: %d, SIGBUS: %d, zeros: %d\n", turns, sigbus, zeros);

    for (int n = FMMAP26_KEPT; n < FMMAP26_PAGES; n++) {
        val = fmmap26_use_page(map, n, false);
        DEVSHELL_CMD_ASSERT(val == fmmap26_fill(n, FMMAP26_ROUNDS));
    }

    fm_remove(fd, fm_file);
    return 0;
}

/*
 * Page faults that wait
 *
 * Each page fault on a mapping of /dev/slowmap waits in the kernel, until
 * another process lets it go on. The device exists just for these tests: see
 * tests/self/se_devfs.c. In each of them, a child has the page faults, and its
 * parent decides when each one ends.
 */

/* The pages of the device: the bytes of each one are its number, from 1 */
#define SLOWMAP_PAGES                    128

static int slowmap_fd;
static volatile int slowmap_handled;     /* times that the handler has run */
static char *slowmap_sig_page;           /* the page where the signal comes */

/* As cmd_selftest(), but it returns the error */
static int slowmap_run_selftest(const char *name)
{
    return sysenter_call3(TILCK_CMD_SYSCALL,
                          TILCK_CMD_RUN_SELFTEST,
                          name,
                          NULL);
}

/* True if the device cannot exist: on Linux, or with no selftests */
bool slowmap_skip(void)
{
    if (!running_on_tilck()) {
        not_on_tilck_message();
        return true;
    }

    /* A kernel that has selftests looks at the name first: EFAULT */
    if (slowmap_run_selftest(NULL) == -EINVAL) {
        printf("[SKIP]: this kernel has no selftests\n");
        return true;
    }

    return false;
}

/* Opens the device and maps all of it, with one more page after its end */
char *slowmap_open(int prot)
{
    char *map;
    int rc;

    rc = slowmap_run_selftest("slowmap_dev");
    DEVSHELL_CMD_ASSERT(rc == 0);

    slowmap_fd = open("/dev/slowmap", O_RDWR);
    DEVSHELL_CMD_ASSERT(slowmap_fd > 0);

    map = mmap(NULL,
               (SLOWMAP_PAGES + 1) * getpagesize(),
               prot,
               MAP_SHARED,
               slowmap_fd,
               0);

    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);
    return map;
}

static int slowmap_fork(void (*func)(char *), char *map)
{
    int pid;

    fflush(stdout);
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        func(map);
        exit(0);
    }

    return pid;
}

/* Waits until one more wait has begun: a page fault, if it's not said */
void slowmap_wait(void)
{
    char c;
    int rc;

    rc = read(slowmap_fd, &c, 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
}

/* Lets one of them go on */
void slowmap_go(void)
{
    int rc;

    rc = write(slowmap_fd, "", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
}

/* Waits for the end of a child, that is an exit with `code` or a signal */
static void slowmap_wait_child(int pid, int sig, int code)
{
    int rc, wstatus;

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid);

    printf("    signal: %d, exit code: %d, expected: %d, %d\n",
           WTERMSIG(wstatus), WEXITSTATUS(wstatus), sig, code);

    DEVSHELL_CMD_ASSERT(WTERMSIG(wstatus) == sig);
    DEVSHELL_CMD_ASSERT(WEXITSTATUS(wstatus) == code);
}

/* Reads all the pages, with no system call until the end */
static void slowmap_many_child(char *map)
{
    const size_t pg = getpagesize();
    int wrong = 0;

    for (int i = 0; i < SLOWMAP_PAGES; i++) {
        if (fm_read_byte(map + i * pg) != (char)(i + 1))
            wrong++;
    }

    exit(wrong != 0);
}

/*
 * Many page faults in a row that wait, without a system call in the middle:
 * each one finds the kernel stack empty, or they would overflow it. While one
 * waits, another process has page faults of its own, of both kinds: a page to
 * copy on write, and a page of a file.
 */
int cmd_slowmap_many(int argc, char **argv)
{
    const size_t pg = getpagesize();
    const size_t len = SLOWMAP_PAGES * pg;
    char *map, *file, *anon;
    int fd, pid;

    if (slowmap_skip())
        return 0;

    map = slowmap_open(PROT_READ);
    fd = fm_sparse(fm_file, SLOWMAP_PAGES);
    file = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(file != MAP_FAILED);
    anon = mmap(NULL,
                len,
                PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS,
                -1,
                0);
    DEVSHELL_CMD_ASSERT(anon != MAP_FAILED);

    pid = slowmap_fork(slowmap_many_child, map);

    for (int i = 0; i < SLOWMAP_PAGES; i++) {
        slowmap_wait();
        fm_write_byte(anon + i * pg, 'a');
        fm_write_byte(file + i * pg, 'f');
        slowmap_go();
    }

    slowmap_wait_child(pid, 0, 0);

    for (int i = 0; i < SLOWMAP_PAGES; i++) {
        DEVSHELL_CMD_ASSERT(fm_read_byte(anon + i * pg) == 'a');
        DEVSHELL_CMD_ASSERT(fm_read_byte(file + i * pg) == 'f');
    }

    fm_remove(fd, fm_file);
    return 0;
}

/*
 * The page is there when the handler runs. If it were not, there would be one
 * more page fault, and nobody lets that one go on.
 */
static void slowmap_handler(int sig)
{
    DEVSHELL_CMD_ASSERT(fm_read_byte(slowmap_sig_page) == 1);
    slowmap_handled++;
}

static void slowmap_sig_child(char *map)
{
    slowmap_sig_page = map;
    sigh_install(SIGUSR1, slowmap_handler);
    DEVSHELL_CMD_ASSERT(fm_read_byte(map) == 1);
    exit(slowmap_handled);
}

/* A signal that comes while a page fault waits has its effect after that */
int cmd_slowmap_sig(int argc, char **argv)
{
    int pid, rc, wstatus;
    char *map;

    if (slowmap_skip())
        return 0;

    map = slowmap_open(PROT_READ);

    printf("A signal with a handler, which runs once\n");
    pid = slowmap_fork(slowmap_sig_child, map);
    slowmap_wait();
    kill(pid, SIGUSR1);
    slowmap_go();
    slowmap_wait_child(pid, 0, 1);

    printf("SIGKILL\n");
    pid = slowmap_fork(slowmap_sig_child, map);
    slowmap_wait();
    kill(pid, SIGKILL);
    slowmap_go();
    slowmap_wait_child(pid, SIGKILL, 0);

    printf("SIGSTOP, and SIGCONT after the end of the page fault\n");
    pid = slowmap_fork(slowmap_sig_child, map);
    slowmap_wait();
    kill(pid, SIGSTOP);
    rc = waitpid(pid, &wstatus, WUNTRACED);
    DEVSHELL_CMD_ASSERT(rc == pid && WIFSTOPPED(wstatus));
    slowmap_go();

    /* If it didn't stop, this is enough to get to its end */
    usleep(10 * 1000);
    rc = waitpid(pid, &wstatus, WNOHANG | WUNTRACED);
    DEVSHELL_CMD_ASSERT(rc == 0);

    kill(pid, SIGCONT);
    slowmap_wait_child(pid, 0, 0);
    return 0;
}

static int slowmap_file_fd;              /* the file of the system calls */

/* Reads from the file to a page, and writes to it what another page has */
static void slowmap_rw_child(char *map)
{
    const size_t pg = getpagesize();
    int rc;

    rc = read(slowmap_file_fd, map + 1, 3);
    DEVSHELL_CMD_ASSERT(rc == 3);
    DEVSHELL_CMD_ASSERT(!memcmp(map, "\1new\1", 5));

    rc = write(slowmap_file_fd, map + pg, 3);
    DEVSHELL_CMD_ASSERT(rc == 3);
}

/*
 * The buffer of read() and write() in a page that is not there yet. The system
 * call waits for it before it locks anything: another process can use the same
 * open file in the meanwhile.
 */
int cmd_slowmap_rw(int argc, char **argv)
{
    char *map, buf[7];
    int pid, rc;

    if (slowmap_skip())
        return 0;

    map = slowmap_open(PROT_READ | PROT_WRITE);
    slowmap_file_fd = fm_create(fm_file, "A", 1);
    pid = slowmap_fork(slowmap_rw_child, map);

    printf("read()\n");
    slowmap_wait();
    rc = pwrite(slowmap_file_fd, "new", 3, 0);
    DEVSHELL_CMD_ASSERT(rc == 3);
    rc = lseek(slowmap_file_fd, 0, SEEK_SET);
    DEVSHELL_CMD_ASSERT(rc == 0);
    slowmap_go();

    printf("write()\n");
    slowmap_wait();
    rc = lseek(slowmap_file_fd, 0, SEEK_CUR);
    DEVSHELL_CMD_ASSERT(rc == 3);
    slowmap_go();
    slowmap_wait_child(pid, 0, 0);

    rc = pread(slowmap_file_fd, buf, sizeof(buf), 0);
    DEVSHELL_CMD_ASSERT(rc == sizeof(buf));
    DEVSHELL_CMD_ASSERT(!memcmp(buf, "new\2\2\2A", sizeof(buf)));
    fm_remove(slowmap_file_fd, fm_file);
    return 0;
}

static void slowmap_read_child(char *addr)
{
    fm_read_byte(addr);
}

static void slowmap_efault_child(char *addr)
{
    const int rc = write(slowmap_file_fd, addr, 1);
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == EFAULT);
}

/*
 * A page that the device does not have, when it has already waited for it. Then
 * a write that the mapping does not allow, to a page that is not there: that
 * does not even get to the device.
 */
int cmd_slowmap_err(int argc, char **argv)
{
    char *map, *end;
    int pid, rc;

    if (slowmap_skip())
        return 0;

    map = slowmap_open(PROT_READ);
    end = map + SLOWMAP_PAGES * getpagesize();

    printf("After the end of the device\n");
    pid = slowmap_fork(slowmap_read_child, end);
    slowmap_wait();
    slowmap_go();
    slowmap_wait_child(pid, SIGBUS, 0);

    printf("The same, in a system call\n");
    slowmap_file_fd = fm_create(fm_file, "A", 1);
    pid = slowmap_fork(slowmap_efault_child, end);
    slowmap_wait();
    slowmap_go();
    slowmap_wait_child(pid, 0, 0);
    fm_remove(slowmap_file_fd, fm_file);

    printf("A write to a read-only mapping\n");
    rc = test_sig(fm_write_poison, map, SIGSEGV, 0, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/*
 * slowmap_exit: a process leaves its address space, at its end or because it
 * runs another program, and it stops two times in the middle of that. It has
 * two files mapped, and /dev/slowunmap between the two. At the first stop, the
 * first file is not mapped anymore, and the second one still is. At the second
 * stop, all the memory is gone, and the files are about to be closed.
 */
#define SLOWEXIT_MEM                (4 * MB)
#define SLOWEXIT_PAGES                     4
#define SLOWEXIT_CODE                      7

static const char *const slowexit_paths[] = {
    "/tmp/slowexit1", "/tmp/slowexit2"
};

static void slowexit_map(const char *path, int prot)
{
    const size_t len = SLOWEXIT_PAGES * getpagesize();
    const int fd = open(path, O_RDWR);
    char *map;

    DEVSHELL_CMD_ASSERT(fd > 0);
    map = mmap(NULL, len, prot, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);
    close(fd);
}

static void slowexit_child(bool exec)
{
    char *argv[] = { "devshell", "-c", "execve2", "run", NULL };
    char *mem;

    slowexit_map(slowexit_paths[0], PROT_READ | PROT_WRITE);
    slowexit_map("/dev/slowunmap", PROT_READ);
    slowexit_map(slowexit_paths[1], PROT_READ | PROT_WRITE);

    mem = mmap(NULL,
               SLOWEXIT_MEM,
               PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS,
               -1,
               0);
    DEVSHELL_CMD_ASSERT(mem != MAP_FAILED);
    memset(mem, 'm', SLOWEXIT_MEM);

    if (exec)
        execve(get_devshell_path(), argv, shell_env);

    _exit(SLOWEXIT_CODE);
}

/* Empties a file, makes it as long as before, fills it and checks all of it */
static void slowexit_change_file(int fd, char fill)
{
    const size_t pg = getpagesize();
    char buf[64];
    int rc;

    rc = ftruncate(fd, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = ftruncate(fd, SLOWEXIT_PAGES * pg);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < SLOWEXIT_PAGES; i++) {

        memset(buf, fill + i, sizeof(buf));
        rc = pwrite(fd, buf, sizeof(buf), i * pg);
        DEVSHELL_CMD_ASSERT(rc == sizeof(buf));
    }

    for (int i = 0; i < SLOWEXIT_PAGES; i++) {

        rc = pread(fd, buf, sizeof(buf), i * pg);
        DEVSHELL_CMD_ASSERT(rc == sizeof(buf));

        for (int j = 0; j < sizeof(buf); j++)
            DEVSHELL_CMD_ASSERT(buf[j] == fill + i);

        rc = pread(fd, buf, 1, i * pg + sizeof(buf));
        DEVSHELL_CMD_ASSERT(rc == 1 && !buf[0]);
    }
}

/* For its parent the child is still there, it has not ended nor stopped */
static void slowexit_check_alive(int pid)
{
    const int rc = waitpid(pid, NULL, WNOHANG | WUNTRACED);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

/* A process that is ending is out of the reach of any signal */
static void slowexit_send_signals(int pid)
{
    static const int sigs[] = { SIGTERM, SIGSTOP, SIGCONT, SIGKILL };
    int rc;

    for (int i = 0; i < ARRAY_SIZE(sigs); i++) {
        rc = kill(pid, sigs[i]);
        DEVSHELL_CMD_ASSERT(rc == 0);
        slowexit_check_alive(pid);
    }
}

static void slowexit_run(bool exec)
{
    long mem[2];
    bool has_mem = false;
    int fds[2], pid;

    printf("%s\n", exec ? "execve()" : "_exit()");

    for (int i = 0; i < 2; i++)
        fds[i] = fm_create(slowexit_paths[i], "ab\0\0", SLOWEXIT_PAGES);

    fflush(stdout);
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid)
        slowexit_child(exec);

    for (int stop = 0; stop < 2; stop++) {

        slowmap_wait();
        slowexit_check_alive(pid);

        if (!exec)
            slowexit_send_signals(pid);

        has_mem = get_kernel_used_mem(&mem[stop]);

        for (int i = 0; i < 2; i++)
            slowexit_change_file(fds[i], 'A' + 10 * stop);

        slowmap_go();
    }

    slowmap_wait_child(pid, 0, exec ? 0 : SLOWEXIT_CODE);

    if (has_mem) {
        printf("    freed between the two: %ld bytes\n", mem[0] - mem[1]);
        DEVSHELL_CMD_ASSERT(mem[0] - mem[1] >= (long)SLOWEXIT_MEM);
    }

    for (int i = 0; i < 2; i++)
        fm_remove(fds[i], slowexit_paths[i]);
}

/*
 * While a process leaves its address space, the others go on: they change the
 * files that it maps, and they find it alive until the end. Its memory is free
 * before its files are closed.
 */
int cmd_slowmap_exit(int argc, char **argv)
{
    if (slowmap_skip())
        return 0;

    slowmap_open(PROT_READ);
    slowexit_run(false);
    slowexit_run(true);
    return 0;
}

/* A process that calls vfork(), and waits for its child until the end of it */
static void slowexec_parent(int fd)
{
    char *argv[] = { "devshell", "-c", "execve2", "run", NULL };
    int rc, pid, wstatus;

    if (!(pid = vfork())) {

        /* The last close is in the execve(), and it waits */
        if (open("/dev/slowunmap", O_RDONLY | O_CLOEXEC) >= 0)
            execve(get_devshell_path(), argv, shell_env);

        _exit(1);
    }

    /* We go on */
    rc = write(fd, &pid, sizeof(pid));
    DEVSHELL_CMD_ASSERT(rc == sizeof(pid));

    rc = waitpid(pid, &wstatus, WUNTRACED);
    DEVSHELL_CMD_ASSERT(rc == pid && WIFSTOPPED(wstatus));
    rc = kill(pid, SIGCONT);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid && wstatus == 0);
    exit(0);
}

/*
 * After a vfork(), the parent goes on when the child has its own memory for the
 * new program. What is left of the execve() is of the child alone: also if it
 * takes a while, and if a signal stops the child there.
 */
int cmd_slowmap_exec(int argc, char **argv)
{
    struct pollfd pfd = { .events = POLLIN };
    int rc, pid, child, fds[2];

    if (slowmap_skip())
        return 0;

    slowmap_open(PROT_READ);
    rc = pipe(fds);
    DEVSHELL_CMD_ASSERT(rc == 0);
    fflush(stdout);
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid)
        slowexec_parent(fds[1]);

    printf("The child is in the middle of its execve()\n");
    slowmap_wait();
    pfd.fd = fds[0];
    rc = poll(&pfd, 1, 1000);
    printf("    the parent goes on: %d, expected: 1\n", rc);
    DEVSHELL_CMD_ASSERT(rc == 1);
    rc = read(fds[0], &child, sizeof(child));
    DEVSHELL_CMD_ASSERT(rc == sizeof(child) && child > 0);

    printf("It stops there, and then it continues\n");
    rc = kill(child, SIGSTOP);
    DEVSHELL_CMD_ASSERT(rc == 0);
    slowmap_go();
    slowmap_wait_child(pid, 0, 0);
    close(fds[0]);
    close(fds[1]);
    return 0;
}

/*
 * slowmap_fork: a process is stopped in the middle of a fork(), and its two
 * files change. The mapping of the first one has been copied already, the other
 * one has not, and no page of the child is there yet.
 */
#define SLOWFORK_PAGES                     8

static const char *const slowfork_paths[] = {
    "/tmp/slowfork1", "/tmp/slowfork2"
};

static int slowfork_fds[2];
static char *slowfork_maps[2];

/* Each page is the one that a read() gives, and it's not there after the end */
static void slowfork_check_file(int i, int pipe_fd, char writer)
{
    const size_t pg = getpagesize();
    const int fd = slowfork_fds[i];
    static char buf[4096];
    struct stat st;
    char *page;
    int rc;

    rc = fstat(fd, &st);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int n = 0; n < SLOWFORK_PAGES; n++) {

        page = slowfork_maps[i] + n * pg;

        if (n >= st.st_size / pg) {
            rc = write(pipe_fd, page, 1);
            DEVSHELL_CMD_ASSERT(rc < 0 && errno == EFAULT);
            continue;
        }

        rc = pread(fd, buf, pg, n * pg);
        DEVSHELL_CMD_ASSERT(rc == (int)pg);
        DEVSHELL_CMD_ASSERT(!memcmp(page, buf, pg));

        fm_write_byte(page + 1, writer);
        fmmap22_check_byte(fd, n * pg + 1, writer);
    }
}

static void slowfork_parent(void)
{
    const size_t len = SLOWFORK_PAGES * getpagesize();
    const int dev = open("/dev/slowfork", O_RDONLY);
    int rc, pid, wstatus, fds[2];
    void *map;

    DEVSHELL_CMD_ASSERT(dev > 0);
    rc = pipe(fds);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < 2; i++) {

        map = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED,
                   slowfork_fds[i], 0);
        DEVSHELL_CMD_ASSERT(map != MAP_FAILED);
        slowfork_maps[i] = map;

        /* The mappings are copied in this order */
        if (!i) {
            map = mmap(NULL, len, PROT_READ, MAP_SHARED, dev, 0);
            DEVSHELL_CMD_ASSERT(map != MAP_FAILED);
        }
    }

    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid) {
        slowfork_check_file(0, fds[1], 'c');
        slowfork_check_file(1, fds[1], 'c');
        _exit(0);
    }

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid && wstatus == 0);
    slowfork_check_file(0, fds[1], 'p');
    slowfork_check_file(1, fds[1], 'p');
    _exit(0);
}

/* Cuts the file, makes it grow and fills some of its holes, old and new */
static void slowfork_change_file(int fd)
{
    const size_t pg = getpagesize();
    int rc;

    rc = ftruncate(fd, 2 * pg);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = ftruncate(fd, 6 * pg);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int n = 1; n < 6; n += 2) {
        rc = pwrite(fd, "new", 3, n * pg);
        DEVSHELL_CMD_ASSERT(rc == 3);
    }
}

static void slowfork_family(void *unused)
{
    int rc, pid, wstatus;

    for (int i = 0; i < 2; i++) {
        slowfork_fds[i] =
            fm_create(slowfork_paths[i], "a\0cd\0fgh", SLOWFORK_PAGES);
    }

    fflush(stdout);
    pid = fork();
    DEVSHELL_CMD_ASSERT(pid >= 0);

    if (!pid)
        slowfork_parent();

    slowmap_wait();
    slowfork_change_file(slowfork_fds[0]);
    slowfork_change_file(slowfork_fds[1]);
    slowmap_go();

    rc = waitpid(pid, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == pid && wstatus == 0);

    for (int i = 0; i < 2; i++)
        fm_remove(slowfork_fds[i], slowfork_paths[i]);
}

/*
 * A file that changes in the middle of a fork() changes for the child too, and
 * none of the pages that it has lost is still somewhere.
 */
int cmd_slowmap_fork(int argc, char **argv)
{
    if (slowmap_skip())
        return 0;

    slowmap_open(PROT_READ);
    check_mem_given_back(&slowfork_family);
    return 0;
}

static void fmmap27_fail_next_page(void)
{
    const int rc = sysenter_call2(TILCK_CMD_SYSCALL,
                                  TILCK_CMD_CALL_FUNC_0,
                                  "test_fail_next_page");

    DEVSHELL_CMD_ASSERT(rc == 0);
}

static void fmmap27_write_child(void *map)
{
    fm_write_byte(map, 'a');           /* the stack is ours, after this */
    fmmap27_fail_next_page();
    fm_write_byte((char *)map + getpagesize(), 'b');
}

/*
 * A write to a hole of a mapped file, when there is no memory for its block. It
 * kills the process, as the write to a page to copy does, and a system call
 * fails. The hole is still there, and with some memory it can be written.
 */
int cmd_fmmap27(int argc, char **argv)
{
    const size_t pg = getpagesize();
    int fd, rc, fds[2];
    long used_mem;
    char *map;

    /* The second one tells if the functions of the kernel can be called */
    if (!DEBUG_CHECKS || !get_kernel_used_mem(&used_mem)) {
        printf("The kernel's allocations cannot fail here: test skipped\n");
        return 0;
    }

    fd = fm_sparse(fm_file, 2);
    map = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);
    rc = test_sig(fmmap27_write_child, map, SIGKILL, 0, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = pipe(fds);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = write(fds[1], "c", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    fmmap27_fail_next_page();
    rc = read(fds[0], map + pg, 1);
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == ENOMEM);
    DEVSHELL_CMD_ASSERT(fm_read_byte(map) == 'a');
    DEVSHELL_CMD_ASSERT(fm_read_byte(map + pg) == 0);

    rc = read(fds[0], map + pg, 1);
    DEVSHELL_CMD_ASSERT(rc == 1);
    DEVSHELL_CMD_ASSERT(fm_read_byte(map + pg) == 'c');

    close(fds[0]);
    close(fds[1]);
    fm_remove(fd, fm_file);
    return 0;
}
