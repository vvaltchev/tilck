/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * Data transfers on a regular file (ramfs): sizes, segments and holes.
 */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <errno.h>
#include <stdlib.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/uio.h>

#include "devshell.h"
#include "test_common.h"

static const char fsio_file[] = "/tmp/fsio_file";

static void fsio_fill(char *buf, size_t len, char base)
{
    for (size_t i = 0; i < len; i++)
        buf[i] = (char)(base + i % 251);
}

static int fsio_open(void)
{
    int fd = open(fsio_file, O_CREAT | O_TRUNC | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(fd > 0);
    return fd;
}

static void fsio_close(int fd)
{
    int rc;

    close(fd);
    rc = unlink(fsio_file);
    DEVSHELL_CMD_ASSERT(rc == 0);
}

/* A read and a write of more than 12 KB, each in one call */
int cmd_fsio1(int argc, char **argv)
{
    const size_t len = 64 * 1024 + 1000;
    char *buf, *buf2;
    int fd, rc;

    buf = malloc(len);
    buf2 = malloc(len);
    DEVSHELL_CMD_ASSERT(buf && buf2);
    fsio_fill(buf, len, 'a');
    fd = fsio_open();

    printf("write() of %zu bytes\n", len);
    rc = write(fd, buf, len);
    DEVSHELL_CMD_ASSERT(rc == (int)len);

    printf("read() of %zu bytes\n", len);
    rc = lseek(fd, 0, SEEK_SET);
    DEVSHELL_CMD_ASSERT(rc == 0);
    memset(buf2, 0, len);
    rc = read(fd, buf2, len);
    DEVSHELL_CMD_ASSERT(rc == (int)len);
    DEVSHELL_CMD_ASSERT(!memcmp(buf, buf2, len));

    printf("pread() of %zu bytes\n", len - 100);
    memset(buf2, 0, len);
    rc = pread(fd, buf2, len - 100, 100);
    DEVSHELL_CMD_ASSERT(rc == (int)len - 100);
    DEVSHELL_CMD_ASSERT(!memcmp(buf + 100, buf2, len - 100));

    fsio_close(fd);
    free(buf2);
    free(buf);
    return 0;
}

/* writev() and readv() move the same bytes as single calls do */
int cmd_fsio2(int argc, char **argv)
{
    const size_t tot = 100 + 20000 + 5000;
    struct iovec iov[4];
    char *buf, *buf2;
    int fd, rc;

    buf = malloc(tot);
    buf2 = malloc(tot);
    DEVSHELL_CMD_ASSERT(buf && buf2);
    fsio_fill(buf, tot, 'A');
    fd = fsio_open();

    printf("writev() of segments of 100, 20000, 0 and 5000 bytes\n");
    iov[0] = (struct iovec) { .iov_base = buf, .iov_len = 100 };
    iov[1] = (struct iovec) { .iov_base = buf + 100, .iov_len = 20000 };
    iov[2] = (struct iovec) { .iov_base = NULL, .iov_len = 0 };
    iov[3] = (struct iovec) { .iov_base = buf + 20100, .iov_len = 5000 };
    rc = writev(fd, iov, 4);
    DEVSHELL_CMD_ASSERT(rc == (int)tot);

    /* The file holds the bytes that one write() of the buffer would put */
    rc = pread(fd, buf2, tot, 0);
    DEVSHELL_CMD_ASSERT(rc == (int)tot);
    DEVSHELL_CMD_ASSERT(!memcmp(buf, buf2, tot));

    printf("readv() of segments of 7, 13000, 0 and %zu bytes\n", tot - 13007);
    memset(buf2, 0, tot);
    rc = lseek(fd, 0, SEEK_SET);
    DEVSHELL_CMD_ASSERT(rc == 0);
    iov[0] = (struct iovec) { .iov_base = buf2, .iov_len = 7 };
    iov[1] = (struct iovec) { .iov_base = buf2 + 7, .iov_len = 13000 };
    iov[2] = (struct iovec) { .iov_base = NULL, .iov_len = 0 };
    iov[3] = (struct iovec) { .iov_base = buf2 + 13007, .iov_len = tot-13007 };
    rc = readv(fd, iov, 4);
    DEVSHELL_CMD_ASSERT(rc == (int)tot);
    DEVSHELL_CMD_ASSERT(!memcmp(buf, buf2, tot));

    fsio_close(fd);
    free(buf2);
    free(buf);
    return 0;
}

/* A read across a hole of a sparse file gets zeros for it, in one call */
int cmd_fsio3(int argc, char **argv)
{
    const size_t size = 3 * 4096 + 104;
    char *buf;
    int fd, rc;

    buf = malloc(size + 64);
    DEVSHELL_CMD_ASSERT(buf != NULL);
    fd = fsio_open();

    rc = pwrite(fd, "head", 4, 0);
    DEVSHELL_CMD_ASSERT(rc == 4);
    rc = pwrite(fd, "tail", 4, size - 4);
    DEVSHELL_CMD_ASSERT(rc == 4);

    printf("read() of a file of %zu bytes with a hole\n", size);
    memset(buf, 'x', size + 64);
    rc = read(fd, buf, size + 64);
    DEVSHELL_CMD_ASSERT(rc == (int)size);
    DEVSHELL_CMD_ASSERT(!memcmp(buf, "head", 4));
    DEVSHELL_CMD_ASSERT(!memcmp(buf + size - 4, "tail", 4));

    for (size_t i = 4; i < size - 4; i++)
        DEVSHELL_CMD_ASSERT(buf[i] == 0);

    DEVSHELL_CMD_ASSERT(buf[size] == 'x');
    fsio_close(fd);
    free(buf);
    return 0;
}
