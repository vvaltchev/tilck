/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * The caller's buffer of read() and write(): before the file is called, the
 * kernel walks the pages of the buffer once. An unmapped address fails there,
 * before anything changed; an absent page of a file mapping is populated
 * there; a copy-on-write page is left to the copy.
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
#include <sys/uio.h>

#include "devshell.h"
#include "test_common.h"

static const char iobuf_file[] = "/tmp/iobuf_file";
static const char iobuf_src[] = "/tmp/iobuf_src";
static const char iobuf_dst[] = "/tmp/iobuf_dst";
static const char iobuf_data[] = "the bytes that read() and write() move";

static int iobuf_create(const char *path, const char *data, size_t len)
{
    int fd, rc;

    fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(fd > 0);

    rc = write(fd, data, len);
    DEVSHELL_CMD_ASSERT(rc == (int)len);

    rc = lseek(fd, 0, SEEK_SET);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return fd;
}

/* Checks the size and the contents of the file open as `fd` */
static void iobuf_check_file(int fd, const char *exp, size_t len)
{
    char buf[128];
    struct stat st;
    int rc;

    rc = fstat(fd, &st);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(st.st_size == (off_t)len);

    rc = pread(fd, buf, sizeof(buf), 0);
    DEVSHELL_CMD_ASSERT(rc == (int)len);
    DEVSHELL_CMD_ASSERT(!memcmp(buf, exp, len));
}

/* A bad address fails before the file changes, or before data is consumed */
int cmd_iobuf1(int argc, char **argv)
{
    const size_t pg = getpagesize();
    struct iovec iov[2];
    char buf[64];
    char *page, *bad;
    int fd, rc, pfd[2];

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    /* A page followed by an unmapped one */
    page = mmap(NULL,
                2 * pg,
                PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS,
                -1,
                0);

    DEVSHELL_CMD_ASSERT(page != MAP_FAILED);
    rc = munmap(page + pg, pg);
    DEVSHELL_CMD_ASSERT(rc == 0);
    memset(page, 'x', pg);
    bad = page + pg;

    fd = iobuf_create(iobuf_file, "0123456789", 10);
    rc = lseek(fd, 10, SEEK_SET);
    DEVSHELL_CMD_ASSERT(rc == 10);

    printf("write() of a buffer that runs into an unmapped page\n");
    errno = 0;
    rc = write(fd, bad - 100, 200);
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == EFAULT);
    iobuf_check_file(fd, "0123456789", 10);

    printf("writev() whose second segment is unmapped\n");
    iov[0] = (struct iovec) { .iov_base = page, .iov_len = 4 };
    iov[1] = (struct iovec) { .iov_base = bad, .iov_len = 4 };
    errno = 0;
    rc = writev(fd, iov, 2);
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == EFAULT);
    iobuf_check_file(fd, "0123456789", 10);

    printf("pwrite() of an unmapped buffer\n");
    errno = 0;
    rc = pwrite(fd, bad, 4, 0);
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == EFAULT);
    iobuf_check_file(fd, "0123456789", 10);

    printf("read() into a bad buffer does not move the file position\n");
    rc = lseek(fd, 0, SEEK_SET);
    DEVSHELL_CMD_ASSERT(rc == 0);
    errno = 0;
    rc = read(fd, bad - 4, 8);
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == EFAULT);
    rc = lseek(fd, 0, SEEK_CUR);
    DEVSHELL_CMD_ASSERT(rc == 0);

    printf("read() of a pipe into a bad buffer leaves the data in the pipe\n");
    rc = pipe(pfd);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = write(pfd[1], "hello", 5);
    DEVSHELL_CMD_ASSERT(rc == 5);

    errno = 0;
    rc = read(pfd[0], bad, 5);
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == EFAULT);

    rc = read(pfd[0], buf, sizeof(buf));
    DEVSHELL_CMD_ASSERT(rc == 5);
    DEVSHELL_CMD_ASSERT(!memcmp(buf, "hello", 5));

    close(pfd[0]);
    close(pfd[1]);
    close(fd);
    munmap(page, pg);
    rc = unlink(iobuf_file);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/*
 * A buffer in a page of a file mapping that was never touched works for
 * read() and for write(): the page is populated before the transfer.
 */
int cmd_iobuf2(int argc, char **argv)
{
    const size_t pg = getpagesize();
    const size_t len = sizeof(iobuf_data) - 1;
    char buf[64];
    char *map;
    int map_fd, src_fd, dst_fd, rc;

    /* A file of two pages with no data: the mapping has no page yet */
    map_fd = open(iobuf_file, O_CREAT | O_TRUNC | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(map_fd > 0);
    rc = ftruncate(map_fd, 2 * pg);
    DEVSHELL_CMD_ASSERT(rc == 0);

    map = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, map_fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);

    printf("read() into the first page of the mapping, never touched\n");
    src_fd = iobuf_create(iobuf_src, iobuf_data, len);
    rc = read(src_fd, map + 100, len);
    DEVSHELL_CMD_ASSERT(rc == (int)len);
    DEVSHELL_CMD_ASSERT(!memcmp(map + 100, iobuf_data, len));

    /* The bytes are in the mapped file */
    rc = pread(map_fd, buf, len, 100);
    DEVSHELL_CMD_ASSERT(rc == (int)len);
    DEVSHELL_CMD_ASSERT(!memcmp(buf, iobuf_data, len));

    printf("write() from the second page of the mapping, never touched\n");
    dst_fd = open(iobuf_dst, O_CREAT | O_TRUNC | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(dst_fd > 0);
    rc = write(dst_fd, map + pg + 10, 32);
    DEVSHELL_CMD_ASSERT(rc == 32);

    /* The second page of the file has no data: it reads as zeros */
    memset(buf, 'x', sizeof(buf));
    rc = pread(dst_fd, buf, 32, 0);
    DEVSHELL_CMD_ASSERT(rc == 32);

    for (int i = 0; i < 32; i++)
        DEVSHELL_CMD_ASSERT(buf[i] == 0);

    munmap(map, 2 * pg);
    close(dst_fd);
    close(src_fd);
    close(map_fd);
    rc = unlink(iobuf_dst);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = unlink(iobuf_src);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = unlink(iobuf_file);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/*
 * A read-only destination fails read() before the file is read, and the same
 * pages are fine as the source of a write().
 */
int cmd_iobuf3(int argc, char **argv)
{
    const size_t pg = getpagesize();
    char *map, *data;
    int fd, ro_fd, src_fd, dst_fd, rc;

    /* A file of two pages: data in the first, the second has none */
    data = malloc(pg);
    DEVSHELL_CMD_ASSERT(data != NULL);
    memset(data, 'A', pg);
    fd = iobuf_create(iobuf_file, data, pg);
    rc = ftruncate(fd, 2 * pg);
    DEVSHELL_CMD_ASSERT(rc == 0);
    close(fd);

    ro_fd = open(iobuf_file, O_RDONLY);
    DEVSHELL_CMD_ASSERT(ro_fd > 0);
    map = mmap(NULL, 2 * pg, PROT_READ, MAP_SHARED, ro_fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);

    src_fd = iobuf_create(iobuf_src, "hello", 5);

    printf("read() into a present read-only page\n");
    errno = 0;
    rc = read(src_fd, map, 5);
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == EFAULT);
    DEVSHELL_CMD_ASSERT(map[0] == 'A');
    rc = lseek(src_fd, 0, SEEK_CUR);
    DEVSHELL_CMD_ASSERT(rc == 0);

    printf("read() into an absent page of a read-only mapping\n");
    errno = 0;
    rc = read(src_fd, map + pg, 5);
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == EFAULT);
    rc = lseek(src_fd, 0, SEEK_CUR);
    DEVSHELL_CMD_ASSERT(rc == 0);

    printf("write() from the same read-only page\n");
    dst_fd = open(iobuf_dst, O_CREAT | O_TRUNC | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(dst_fd > 0);
    rc = write(dst_fd, map, 5);
    DEVSHELL_CMD_ASSERT(rc == 5);
    iobuf_check_file(dst_fd, "AAAAA", 5);

    munmap(map, 2 * pg);
    free(data);
    close(dst_fd);
    close(src_fd);
    close(ro_fd);
    rc = unlink(iobuf_dst);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = unlink(iobuf_src);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = unlink(iobuf_file);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

static char iobuf_cow_buf[4096];

/*
 * A copy-on-write destination works: fresh anonymous memory, where every page
 * is the zero page, and a page shared with the parent after fork().
 */
int cmd_iobuf4(int argc, char **argv)
{
    const size_t pg = getpagesize();
    const size_t len = sizeof(iobuf_data) - 1;
    int src_fd, rc, child, wstatus;
    char *anon;

    src_fd = iobuf_create(iobuf_src, iobuf_data, len);

    printf("read() into fresh anonymous memory, across two pages\n");
    anon = mmap(NULL,
                2 * pg,
                PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS,
                -1,
                0);

    DEVSHELL_CMD_ASSERT(anon != MAP_FAILED);
    rc = pread(src_fd, anon + pg - 10, len, 0);
    DEVSHELL_CMD_ASSERT(rc == (int)len);
    DEVSHELL_CMD_ASSERT(!memcmp(anon + pg - 10, iobuf_data, len));

    printf("read() into a page shared with the parent, after fork()\n");
    memset(iobuf_cow_buf, 'P', sizeof(iobuf_cow_buf));
    child = fork();
    DEVSHELL_CMD_ASSERT(child >= 0);

    if (!child) {

        bool ok;

        rc = pread(src_fd, iobuf_cow_buf + 100, len, 0);
        ok = rc == (int)len && !memcmp(iobuf_cow_buf + 100, iobuf_data, len);
        exit(ok ? 0 : 1);
    }

    rc = waitpid(child, &wstatus, 0);
    DEVSHELL_CMD_ASSERT(rc == child);
    DEVSHELL_CMD_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);

    /* The child wrote into its own copy of the page */
    for (size_t i = 0; i < sizeof(iobuf_cow_buf); i++)
        DEVSHELL_CMD_ASSERT(iobuf_cow_buf[i] == 'P');

    munmap(anon, 2 * pg);
    close(src_fd);
    rc = unlink(iobuf_src);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/*
 * readv() and writev() take the same way as read() and write(), so they check
 * as well that the file was opened for reading or for writing.
 */
int cmd_iobuf5(int argc, char **argv)
{
    char buf[16] = {0};
    struct iovec iov[2] = {
        { .iov_base = buf, .iov_len = 4 },
        { .iov_base = buf + 4, .iov_len = 4 },
    };
    int fd, rc;

    fd = iobuf_create(iobuf_file, "0123456789", 10);
    close(fd);

    printf("writev() on a file opened read-only\n");
    fd = open(iobuf_file, O_RDONLY);
    DEVSHELL_CMD_ASSERT(fd > 0);
    errno = 0;
    rc = writev(fd, iov, 2);
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == EBADF);
    iobuf_check_file(fd, "0123456789", 10);
    close(fd);

    printf("readv() on a file opened write-only\n");
    fd = open(iobuf_file, O_WRONLY);
    DEVSHELL_CMD_ASSERT(fd > 0);
    errno = 0;
    rc = readv(fd, iov, 2);
    DEVSHELL_CMD_ASSERT(rc < 0 && errno == EBADF);
    DEVSHELL_CMD_ASSERT(buf[0] == 0);
    close(fd);

    rc = unlink(iobuf_file);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/*
 * A read() into a page of a writable file mapping that shows a hole: the page
 * stays read-only until its first write, and the walk of the buffer lets the
 * file put a block there before the transfer starts.
 */
int cmd_iobuf6(int argc, char **argv)
{
    const size_t pg = getpagesize();
    const size_t len = sizeof(iobuf_data) - 1;
    int map_fd, src_fd, rc, rc2;
    bool damaged;
    char buf[64];
    char *map;

    map_fd = open(iobuf_file, O_CREAT | O_TRUNC | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(map_fd > 0);
    rc = ftruncate(map_fd, pg);
    DEVSHELL_CMD_ASSERT(rc == 0);

    map = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_SHARED, map_fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);

    printf("Read the hole through the mapping: it shows zeros\n");
    DEVSHELL_CMD_ASSERT(*(volatile char *)map == 0);

    printf("read() into the same page\n");
    src_fd = iobuf_create(iobuf_src, iobuf_data, len);
    rc = read(src_fd, map + 100, len);
    rc2 = pread(map_fd, buf, len, 100);

    if ((damaged = kernel_zeros_damaged()))
        kernel_zeros_restore();

    DEVSHELL_CMD_ASSERT(!damaged);
    DEVSHELL_CMD_ASSERT(rc == (int)len);
    DEVSHELL_CMD_ASSERT(!memcmp(map + 100, iobuf_data, len));

    /* The bytes are in the mapped file */
    DEVSHELL_CMD_ASSERT(rc2 == (int)len);
    DEVSHELL_CMD_ASSERT(!memcmp(buf, iobuf_data, len));

    munmap(map, pg);
    close(src_fd);
    close(map_fd);
    rc = unlink(iobuf_src);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = unlink(iobuf_file);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}
