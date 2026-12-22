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
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/mman.h>

#include "devshell.h"
#include "test_common.h"

static const char fm_file[] = "/tmp/fmmap_file";
static const char fm_poison[] = "zeros that are not zeros";

static char fm_read_byte(const char *p)
{
    return *(const volatile char *)p;
}

static void fm_write_byte(char *p, char c)
{
    *(volatile char *)p = c;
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
