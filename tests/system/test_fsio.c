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
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/fb.h>
#include <linux/kd.h>

#include "devshell.h"
#include "test_common.h"

#define FSIO_GB                  ((off_t)1 << 30)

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

/*
 * A read and a write of 64 KB, each in one call: more than the 12 KB of the
 * old bounce buffer, as much as the kernel moves in one call.
 */
int cmd_fsio1(int argc, char **argv)
{
    const size_t len = 64 * 1024;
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

static int fsio_read_all(const char *path, char *buf, size_t len, size_t piece)
{
    int fd, rc, tot = 0;

    fd = open(path, O_RDONLY);
    DEVSHELL_CMD_ASSERT(fd > 0);

    while ((size_t)tot < len) {

        rc = read(fd, buf + tot, MIN(piece, len - (size_t)tot));
        DEVSHELL_CMD_ASSERT(rc >= 0);

        if (!rc)
            break;

        tot += rc;
    }

    close(fd);
    return tot;
}

/*
 * An immutable file of sysfs reads the same in one call as in pieces of 100
 * bytes. Not every build has the file: then this part is skipped, while any
 * other failure to open it is still one.
 */
static void
fsio_immutable_file(const char *path, char *buf, char *buf2, size_t len)
{
    int fd, n, n2;

    printf("An immutable file: %s\n", path);
    fd = open(path, O_RDONLY);

    if (fd < 0 && errno == ENOENT) {
        printf("No %s in this build: skipping the immutable file\n", path);
        return;
    }

    DEVSHELL_CMD_ASSERT(fd > 0);
    n = fsio_read_all(path, buf, len, 100);
    n2 = read(fd, buf2, len);
    close(fd);

    printf("%d bytes in pieces of 100, %d bytes in one read()\n", n, n2);
    DEVSHELL_CMD_ASSERT(n > 0 && (size_t)n < len);
    DEVSHELL_CMD_ASSERT(n2 == n);
    DEVSHELL_CMD_ASSERT(!memcmp(buf, buf2, (size_t)n));
}

/*
 * Files of sysfs: a one-shot value is read whole and once, and an immutable
 * file reads the same in one call as in small pieces. The immutable file,
 * /syst/tracing/metadata, needs the tracing module, which the `minimal`
 * build leaves out.
 */
int cmd_fsio4(int argc, char **argv)
{
    const size_t len = 256 * 1024;
    char *buf, *buf2;
    int fd, rc;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    buf = malloc(len);
    buf2 = malloc(len);
    DEVSHELL_CMD_ASSERT(buf && buf2);

    printf("A one-shot value: /syst/config/arch\n");
    fd = open("/syst/config/arch", O_RDONLY);
    DEVSHELL_CMD_ASSERT(fd > 0);
    rc = read(fd, buf, 64);
    DEVSHELL_CMD_ASSERT(rc > 1 && buf[rc - 1] == '\n');
    rc = read(fd, buf, 64);
    DEVSHELL_CMD_ASSERT(rc == 0);
    close(fd);

    fsio_immutable_file("/syst/tracing/metadata", buf, buf2, len);
    free(buf2);
    free(buf);
    return 0;
}

/*
 * A call moves at most 64 KB: a larger read(), write() or pread() returns
 * exactly 64 KB, and a readv() or writev() whose segments total more returns
 * 64 KB and leaves the rest of its segments untouched. A readv() of exactly
 * 64 KB is complete.
 */
int cmd_fsio5(int argc, char **argv)
{
    const size_t cap = 64 * 1024;
    const size_t len = cap + 1000;
    const size_t seg = 40000;
    struct iovec iov[2];
    struct stat st;
    char *buf, *buf2;
    int fd, rc;

    buf = malloc(2 * seg);
    buf2 = malloc(2 * seg);
    DEVSHELL_CMD_ASSERT(buf && buf2);
    fsio_fill(buf, 2 * seg, 'a');
    fd = fsio_open();

    printf("write() of %zu bytes\n", len);
    rc = write(fd, buf, len);
    DEVSHELL_CMD_ASSERT(rc == (int)cap);
    rc = fstat(fd, &st);
    DEVSHELL_CMD_ASSERT(rc == 0 && st.st_size == (off_t)cap);

    printf("read() and pread() of %zu bytes\n", len);
    rc = pwrite(fd, buf, 2 * seg, 0);
    DEVSHELL_CMD_ASSERT(rc == (int)cap);
    rc = pwrite(fd, buf + cap, 2 * seg - cap, cap);
    DEVSHELL_CMD_ASSERT(rc == (int)(2 * seg - cap));
    rc = lseek(fd, 0, SEEK_SET);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = read(fd, buf2, len);
    DEVSHELL_CMD_ASSERT(rc == (int)cap);
    DEVSHELL_CMD_ASSERT(!memcmp(buf, buf2, cap));
    rc = lseek(fd, 0, SEEK_CUR);
    DEVSHELL_CMD_ASSERT(rc == (int)cap);
    rc = pread(fd, buf2, len, 100);
    DEVSHELL_CMD_ASSERT(rc == (int)cap);
    DEVSHELL_CMD_ASSERT(!memcmp(buf + 100, buf2, cap));

    printf("writev() of two segments of %zu bytes\n", seg);
    rc = ftruncate(fd, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = lseek(fd, 0, SEEK_SET);
    DEVSHELL_CMD_ASSERT(rc == 0);
    iov[0] = (struct iovec) { .iov_base = buf, .iov_len = seg };
    iov[1] = (struct iovec) { .iov_base = buf + seg, .iov_len = seg };
    rc = writev(fd, iov, 2);
    DEVSHELL_CMD_ASSERT(rc == (int)cap);
    rc = fstat(fd, &st);
    DEVSHELL_CMD_ASSERT(rc == 0 && st.st_size == (off_t)cap);

    printf("readv() into two segments of %zu bytes\n", seg);
    rc = pwrite(fd, buf + cap, 2 * seg - cap, cap);
    DEVSHELL_CMD_ASSERT(rc == (int)(2 * seg - cap));
    rc = lseek(fd, 0, SEEK_SET);
    DEVSHELL_CMD_ASSERT(rc == 0);
    memset(buf2, '.', 2 * seg);
    iov[0] = (struct iovec) { .iov_base = buf2, .iov_len = seg };
    iov[1] = (struct iovec) { .iov_base = buf2 + seg, .iov_len = seg };
    rc = readv(fd, iov, 2);
    DEVSHELL_CMD_ASSERT(rc == (int)cap);
    DEVSHELL_CMD_ASSERT(!memcmp(buf, buf2, cap));

    for (size_t i = cap; i < 2 * seg; i++)
        DEVSHELL_CMD_ASSERT(buf2[i] == '.');

    printf("readv() of exactly 64 KB\n");
    rc = lseek(fd, 0, SEEK_SET);
    DEVSHELL_CMD_ASSERT(rc == 0);
    memset(buf2, '.', 2 * seg);
    iov[1].iov_len = cap - seg;
    rc = readv(fd, iov, 2);
    DEVSHELL_CMD_ASSERT(rc == (int)cap);
    DEVSHELL_CMD_ASSERT(!memcmp(buf, buf2, cap));

    fsio_close(fd);
    free(buf2);
    free(buf);
    return 0;
}

/*
 * /dev/fb0 is a file of raw memory (VFS_SPFL_RAW_MEMORY): a read() or a
 * write() of the whole framebuffer, more than 64 KB, is complete in one call,
 * and so are a readv() and a writev() of two segments. The console on the
 * screen is paused meanwhile, and the framebuffer gets its contents back,
 * wherever the test runs from (the serial console too). Skipped without a
 * framebuffer larger than 64 KB, as in text mode or under the test runner's
 * QEMU, which has no display.
 */
int cmd_fsio6(int argc, char **argv)
{
    const size_t cap = 64 * 1024;
    struct fb_fix_screeninfo fix;
    struct iovec iov[2];
    char *saved, *buf, *buf2;
    int rc_w = -1, rc_rv = -1, rc_wv = -1;
    int fd, ttyfd, rc;
    bool same = false;
    size_t len;

    if ((fd = open("/dev/fb0", O_RDWR)) < 0) {
        printf("No /dev/fb0: skipping the test\n");
        return 0;
    }

    rc = ioctl(fd, FBIOGET_FSCREENINFO, &fix);
    DEVSHELL_CMD_ASSERT(rc == 0);
    len = fix.smem_len;

    if (len <= cap) {
        printf("A framebuffer of %zu bytes: skipping the test\n", len);
        close(fd);
        return 0;
    }

    saved = malloc(len);
    buf = malloc(len);
    buf2 = malloc(len);
    DEVSHELL_CMD_ASSERT(saved && buf && buf2);
    fsio_fill(buf, len, 'a');
    memset(buf2, 0, len);

    printf("read(), write(), readv() and writev() of %zu bytes\n", len);
    ttyfd = open("/dev/tty0", O_RDWR);     /* the console on the screen */

    if (ttyfd >= 0)
        ioctl(ttyfd, KDSETMODE, KD_GRAPHICS);

    rc = read(fd, saved, len);

    if (rc == (int)len) {

        rc_w = pwrite(fd, buf, len, 0);

        lseek(fd, 0, SEEK_SET);
        iov[0] = (struct iovec) { .iov_base = buf2, .iov_len = len / 2 };
        iov[1] = (struct iovec) { .iov_base = buf2 + len / 2,
                                  .iov_len = len - len / 2 };
        rc_rv = readv(fd, iov, 2);
        same = !memcmp(buf, buf2, len);

        /* The framebuffer gets its contents back */
        lseek(fd, 0, SEEK_SET);
        iov[0] = (struct iovec) { .iov_base = saved, .iov_len = len / 2 };
        iov[1] = (struct iovec) { .iov_base = saved + len / 2,
                                  .iov_len = len - len / 2 };
        rc_wv = writev(fd, iov, 2);
    }

    if (ttyfd >= 0) {
        ioctl(ttyfd, KDSETMODE, KD_TEXT);
        close(ttyfd);
    }

    close(fd);
    DEVSHELL_CMD_ASSERT(rc == (int)len);
    DEVSHELL_CMD_ASSERT(rc_w == (int)len);
    DEVSHELL_CMD_ASSERT(rc_rv == (int)len);
    DEVSHELL_CMD_ASSERT(same);
    DEVSHELL_CMD_ASSERT(rc_wv == (int)len);
    free(buf2);
    free(buf);
    free(saved);
    return 0;
}

/*
 * One lseek() on /dev/fb0 to `off` bytes from its end, and a read() and a
 * write() of 16 bytes there. The write() puts back what the read() got.
 */
static bool
fsio7_check_pos(int fd, off_t end, int off, int exp_read, int exp_werr)
{
    const off_t exp_pos = end + off;
    int rc_r, rc_w, werr;
    char buf[16] = {0};
    off_t pos;

    pos = lseek(fd, exp_pos, SEEK_SET);
    rc_r = read(fd, buf, sizeof(buf));

    lseek(fd, exp_pos, SEEK_SET);
    rc_w = write(fd, buf, sizeof(buf));
    werr = rc_w < 0 ? errno : 0;

    printf("    lseek(end%+d): %s, read(): %d, write(): %d (%s)\n",
           off, pos == exp_pos ? "ok" : "wrong", rc_r, rc_w,
           werr ? strerror(werr) : "ok");

    return pos == exp_pos && rc_r == exp_read && werr == exp_werr &&
           rc_w == (exp_werr ? -1 : exp_read);
}

/*
 * lseek() on /dev/fb0, with the results of Linux. With SEEK_END, the offset
 * counts from zero, wherever the position is: the size of a device file is
 * zero, as stat() says. A position past the end of the framebuffer is fine, but
 * there's nothing to read there, and no room to write: ENOSPC at the end, EFBIG
 * past it. Skipped without a framebuffer.
 */
int cmd_fsio7(int argc, char **argv)
{
    static const struct {
        off_t off;
        off_t res;
    } cases[] = {
        {    0,   0 },
        {  100, 100 },
        { -100,  -1 },
    };

    struct fb_fix_screeninfo fix;
    bool failed = false;
    struct stat st;
    off_t pos;
    int fd, rc;

    if ((fd = open("/dev/fb0", O_RDWR)) < 0) {
        printf("No /dev/fb0: skipping the test\n");
        return 0;
    }

    rc = fstat(fd, &st);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(st.st_size == 0);

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {

        pos = lseek(fd, 1000, SEEK_SET);
        DEVSHELL_CMD_ASSERT(pos == 1000);

        errno = 0;
        pos = lseek(fd, cases[i].off, SEEK_END);

        printf("    lseek(%4ld, SEEK_END): %4ld (%s), expected: %4ld\n",
               (long)cases[i].off, (long)pos, strerror(errno),
               (long)cases[i].res);

        failed = failed || pos != cases[i].res;
        failed = failed || (pos < 0 && errno != EINVAL);
    }

    rc = ioctl(fd, FBIOGET_FSCREENINFO, &fix);
    DEVSHELL_CMD_ASSERT(rc == 0);

    failed = !fsio7_check_pos(fd, fix.smem_len,   -4, 4, 0)      || failed;
    failed = !fsio7_check_pos(fd, fix.smem_len,    0, 0, ENOSPC) || failed;
    failed = !fsio7_check_pos(fd, fix.smem_len,    1, 0, EFBIG)  || failed;
    failed = !fsio7_check_pos(fd, fix.smem_len, 1000, 0, EFBIG)  || failed;

    close(fd);
    return failed;
}

/* A regular file and what is in it, for the tests of lseek() */
struct fsio_seek_file {
    int fd;
    off_t size;
    char *data;
};

static void fsio_seek_file_init(struct fsio_seek_file *f, int fd)
{
    struct stat st;
    off_t tot = 0;
    int rc;

    rc = fstat(fd, &st);
    DEVSHELL_CMD_ASSERT(rc == 0);

    f->fd = fd;
    f->size = st.st_size;
    f->data = malloc(st.st_size);
    DEVSHELL_CMD_ASSERT(f->data != NULL);

    while (tot < f->size) {
        rc = read(fd, f->data + tot, f->size - tot);
        DEVSHELL_CMD_ASSERT(rc > 0);
        tot += rc;
    }
}

/*
 * One lseek() from the position `start`. To a negative position, it fails with
 * EINVAL and the position does not change; any other is fine, also past the end
 * of the file. The next read() starts from the position. All as on Linux.
 */
static bool
fsio_check_seek(struct fsio_seek_file *f, off_t start, off_t off, int whence)
{
    static const char *const names[] = {
        [SEEK_SET] = "SEEK_SET",
        [SEEK_CUR] = "SEEK_CUR",
        [SEEK_END] = "SEEK_END",
    };

    const off_t bases[] = {
        [SEEK_SET] = 0,
        [SEEK_CUR] = start,
        [SEEK_END] = f->size,
    };

    const off_t base = bases[whence];
    const bool fails = base + off < 0;
    const off_t exp_res = fails ? -1 : base + off;
    const off_t exp_pos = fails ? start : base + off;
    const int exp_err = fails ? EINVAL : 0;
    const int exp_rc = exp_pos < f->size ? MIN(16, f->size - exp_pos) : 0;
    char buf[16];
    off_t res, pos;
    int rc, err;

    pos = lseek(f->fd, start, SEEK_SET);
    DEVSHELL_CMD_ASSERT(pos == start);

    res = lseek(f->fd, off, whence);
    err = res < 0 ? errno : 0;
    pos = lseek(f->fd, 0, SEEK_CUR);
    rc = read(f->fd, buf, sizeof(buf));

    if (res == exp_res && err == exp_err && pos == exp_pos && rc == exp_rc)
        if (!rc || !memcmp(buf, f->data + pos, rc))
            return true;

    printf("    from %lld, lseek(%lld, %s): %lld (%s), then position: %lld, "
           "read(): %d\n", (long long)start, (long long)off, names[whence],
           (long long)res, err ? strerror(err) : "ok", (long long)pos, rc);

    printf("        expected: %lld (%s), then position: %lld, read(): %d\n",
           (long long)exp_res, exp_err ? strerror(exp_err) : "ok",
           (long long)exp_pos, exp_rc);

    return false;
}

/* lseek() on the regular file `fd`, from several positions to several others */
static bool fsio_check_seeks(int fd)
{
    static const int whences[] = { SEEK_SET, SEEK_CUR, SEEK_END };
    struct fsio_seek_file f;
    int n = 0, wrong = 0;

    fsio_seek_file_init(&f, fd);

    const off_t starts[] = { 0, 10, f.size - 10, f.size, f.size + 100 };
    const off_t offs[] = {
        -f.size - 101, -f.size, -10, -1, 0, 1, 10, f.size, f.size + 10
    };

    for (int w = 0; w < ARRAY_SIZE(whences); w++) {
        for (int s = 0; s < ARRAY_SIZE(starts); s++) {
            for (int o = 0; o < ARRAY_SIZE(offs); o++, n++) {
                if (!fsio_check_seek(&f, starts[s], offs[o], whences[w]))
                    wrong++;
            }
        }
    }

    printf("File of %lld bytes: %d seeks, %d wrong\n",
           (long long)f.size, n, wrong);

    free(f.data);
    return !wrong;
}

/* lseek() on a file of a FAT file system. On Linux, on the program itself */
int cmd_fsio8(int argc, char **argv)
{
    const char *const path =
        running_on_tilck() ? DEVSHELL_PATH : "/proc/self/exe";

    int fd = open(path, O_RDONLY);
    bool ok;

    DEVSHELL_CMD_ASSERT(fd >= 0);
    ok = fsio_check_seeks(fd);
    close(fd);
    return !ok;
}

/* The same on a file of ramfs, of two pages */
int cmd_fsio9(int argc, char **argv)
{
    char buf[5000];
    int fd, rc;
    bool ok;

    fsio_fill(buf, sizeof(buf), 'a');
    fd = fsio_open();
    rc = write(fd, buf, sizeof(buf));
    DEVSHELL_CMD_ASSERT(rc == sizeof(buf));

    rc = lseek(fd, 0, SEEK_SET);
    DEVSHELL_CMD_ASSERT(rc == 0);
    ok = fsio_check_seeks(fd);
    fsio_close(fd);
    return !ok;
}

/* Returns 1 if a call on the file did not give what it had to */
static int fsio10_check(const char *what, off_t res, off_t exp)
{
    if (res == exp)
        return 0;

    printf("    %s: %lld, expected: %lld\n",
           what, (long long)res, (long long)exp);
    return 1;
}

/*
 * A text property of sysfs is a regular file, as on Linux: the size of the
 * file is the most that it can have, not the length of the text. It can be read
 * in pieces, and from any position; past the text, there is nothing to read.
 */
int cmd_fsio10(int argc, char **argv)
{
    const char *const path =
        running_on_tilck()
            ? "/syst/config/arch"
            : "/sys/devices/system/cpu/possible";

    char text[4096], buf[4096];
    struct stat st;
    int fd, rc, len, wrong = 0;

    fd = open(path, O_RDONLY);
    DEVSHELL_CMD_ASSERT(fd >= 0);

    len = read(fd, text, sizeof(text));
    printf("%s: %d bytes\n", path, len);
    DEVSHELL_CMD_ASSERT(len > 2 && text[len - 1] == '\n');
    wrong += fsio10_check("SEEK_CUR", lseek(fd, 0, SEEK_CUR), len);
    wrong += fsio10_check("read() at the end", read(fd, buf, sizeof(buf)), 0);

    printf("One byte at a time\n");
    rc = fsio_read_all(path, buf, sizeof(buf), 1);
    wrong += fsio10_check("bytes read", rc, len);
    wrong += fsio10_check("memcmp()", !!memcmp(buf, text, len), 0);

    printf("From each position\n");

    for (int i = 0; i <= len; i++) {
        wrong += fsio10_check("SEEK_SET", lseek(fd, i, SEEK_SET), i);
        rc = read(fd, buf, sizeof(buf));
        wrong += fsio10_check("read()", rc, len - i);
        wrong += fsio10_check("memcmp()", !!memcmp(buf, text+i, len-i), 0);
    }

    printf("From the end of the file\n");
    rc = fstat(fd, &st);
    DEVSHELL_CMD_ASSERT(rc == 0);

    if (st.st_size < len) {
        printf("    size: %lld\n", (long long)st.st_size);
        wrong++;
    }

    wrong += fsio10_check("SEEK_END", lseek(fd, 0, SEEK_END), st.st_size);
    wrong += fsio10_check("read()", read(fd, buf, sizeof(buf)), 0);
    wrong += fsio10_check("SEEK_SET", lseek(fd, 10000, SEEK_SET), 10000);
    wrong += fsio10_check("read()", read(fd, buf, sizeof(buf)), 0);

    close(fd);
    return wrong != 0;
}

/* The greatest position in a file: a kernel can have offsets of 32 bits */
static off_t fsio_get_max_pos(int fd)
{
    const off_t max = lseek(fd, INT64_MAX, SEEK_SET);
    const off_t rc = lseek(fd, 0, SEEK_SET);

    DEVSHELL_CMD_ASSERT(rc == 0);
    return max < 0 ? INT32_MAX : max;
}

/* Returns 1 if the file doesn't have 16 times the character `c` at `off` */
static int fsio_check_chars(int fd, off_t off, char c)
{
    char buf[16], exp[16];
    int rc;

    memset(exp, c, sizeof(exp));
    rc = pread(fd, buf, sizeof(buf), off);

    if (rc == sizeof(buf) && !memcmp(buf, exp, sizeof(buf)))
        return 0;

    printf("    at %lld: pread() = %d, first char: %d, expected: %d\n",
           (long long)off, rc, buf[0], c);
    return 1;
}

static void fsio_write_chars(int fd, off_t off, char c)
{
    char buf[16];
    int rc;

    memset(buf, c, sizeof(buf));
    rc = pwrite(fd, buf, sizeof(buf), off);
    DEVSHELL_CMD_ASSERT(rc == sizeof(buf));
}

/* Positions that differ in the upper 32 bits, or just in the 31st of them */
static const off_t fsio11_offs[] =
{
    3 * FSIO_GB,
    0,
    4 * FSIO_GB,
    1 * FSIO_GB,
    4 * FSIO_GB + 8192,
    2 * FSIO_GB,
    1024 * FSIO_GB,
    8192,
};

/*
 * A sparse file with data at positions far from each other: each write stays
 * where it was made, and what a truncate() removes does not come back.
 */
int cmd_fsio11(int argc, char **argv)
{
    const off_t new_size = 2 * FSIO_GB + 4096;
    const off_t old_size = 1024 * FSIO_GB + 4096;
    int fd, rc, wrong = 0;
    struct stat st;

    fd = fsio_open();

    if (fsio_get_max_pos(fd) < old_size) {
        printf(STR_SKIP "The kernel has offsets of 32 bits\n");
        fsio_close(fd);
        return 0;
    }

    printf("Write in %d pages, and read them back\n", ARRAY_SIZE(fsio11_offs));

    for (int i = 0; i < ARRAY_SIZE(fsio11_offs); i++)
        fsio_write_chars(fd, fsio11_offs[i], 'a' + i);

    for (int i = 0; i < ARRAY_SIZE(fsio11_offs); i++)
        wrong += fsio_check_chars(fd, fsio11_offs[i], 'a' + i);

    rc = fstat(fd, &st);
    DEVSHELL_CMD_ASSERT(rc == 0);
    wrong += fsio10_check("blocks", st.st_blocks, 8 * ARRAY_SIZE(fsio11_offs));

    printf("Truncate the file to 2 GB + 4 KB, and extend it again\n");
    rc = ftruncate(fd, new_size);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = ftruncate(fd, old_size);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < ARRAY_SIZE(fsio11_offs); i++) {
        const off_t off = fsio11_offs[i];
        wrong += fsio_check_chars(fd, off, off < new_size ? 'a' + i : 0);
    }

    fsio_close(fd);
    return wrong != 0;
}

/* A mapping of the first page of a file does not show the one at 4 GB */
int cmd_fsio12(int argc, char **argv)
{
    int fd, rc, wrong = 0;
    volatile char *map;

    fd = fsio_open();

    if (fsio_get_max_pos(fd) < 5 * FSIO_GB) {
        printf(STR_SKIP "The kernel has offsets of 32 bits\n");
        fsio_close(fd);
        return 0;
    }

    rc = ftruncate(fd, 5 * FSIO_GB);
    DEVSHELL_CMD_ASSERT(rc == 0);
    map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    DEVSHELL_CMD_ASSERT(map != MAP_FAILED);

    /* A hole: the mapping shows the zero page, until there is a block */
    wrong += fsio10_check("map, empty file", map[0], 0);
    fsio_write_chars(fd, 4 * FSIO_GB, 'x');
    wrong += fsio10_check("map, after a write at 4 GB", map[0], 0);

    map[0] = 'y';
    wrong += fsio_check_chars(fd, 4 * FSIO_GB, 'x');
    fsio_write_chars(fd, 0, 'z');
    wrong += fsio10_check("map, after a write at 0", map[0], 'z');

    rc = munmap((void *)map, 4096);
    DEVSHELL_CMD_ASSERT(rc == 0);
    fsio_close(fd);
    return wrong != 0;
}

/* The result of a call, or -errno */
static off_t fsio_res(off_t rc)
{
    return rc < 0 ? -errno : rc;
}

#define CHECK(call, exp)     wrong += fsio10_check(#call, fsio_res(call), (exp))

/*
 * A read() or a write() that would go past the greatest position of a file
 * moves nothing, neither the bytes that are before it. One that ends exactly
 * there is fine.
 */
int cmd_fsio13(int argc, char **argv)
{
    char buf[10] = "0123456789", buf2[10] = {0};
    struct iovec iov[2] = { { buf, 4 }, { buf + 4, 6 } };
    int fd, rc, wrong = 0;
    struct stat st;
    off_t max;

    fd = fsio_open();
    max = fsio_get_max_pos(fd);
    printf("The greatest position is %lld\n", (long long)max);

    CHECK(pwrite(fd, buf, 10, max - 5), -EINVAL);
    CHECK(pwrite(fd, buf, 1, max), -EINVAL);
    CHECK(pwrite(fd, buf, 0, max), 0);
    CHECK(pread(fd, buf2, 10, max - 5), -EINVAL);
    CHECK(pread(fd, buf2, 1, max), -EINVAL);
    CHECK(pread(fd, buf2, 0, max), 0);

    CHECK(lseek(fd, max - 5, SEEK_SET), max - 5);
    CHECK(write(fd, buf, 10), -EINVAL);
    CHECK(writev(fd, iov, 2), -EINVAL);
    CHECK(read(fd, buf2, 10), -EINVAL);
    CHECK(lseek(fd, 0, SEEK_CUR), max - 5);
    CHECK(lseek(fd, 0, SEEK_END), 0);

    /* The last bytes that a file can have, with their page */
    CHECK(pwrite(fd, buf, 10, max - 10), 10);
    CHECK(pread(fd, buf2, 10, max - 10), 10);
    CHECK(memcmp(buf, buf2, 10), 0);
    CHECK(lseek(fd, 0, SEEK_END), max);
    CHECK(read(fd, buf2, 0), 0);

    rc = fstat(fd, &st);
    DEVSHELL_CMD_ASSERT(rc == 0);
    wrong += fsio10_check("blocks", st.st_blocks, 8);

    /* O_APPEND: there's no room after the end of the file */
    rc = fcntl(fd, F_SETFL, O_APPEND);
    DEVSHELL_CMD_ASSERT(rc == 0);
    CHECK(lseek(fd, 0, SEEK_SET), 0);
    CHECK(write(fd, buf, 1), -EFBIG);
    CHECK(write(fd, buf, 0), 0);
    CHECK(lseek(fd, 0, SEEK_END), max);

    fsio_close(fd);
    return wrong != 0;
}

/* A terminal: the one of the shell on Tilck, one of its own on Linux */
static int fsio14_open_tty(int flags)
{
    static int master = -1;

    if (running_on_tilck())
        return open("/dev/tty", flags | O_NONBLOCK);

    if (master < 0) {
        master = posix_openpt(O_RDWR | O_NOCTTY);
        DEVSHELL_CMD_ASSERT(master >= 0);
        DEVSHELL_CMD_ASSERT(!unlockpt(master));
    }

    return open(ptsname(master), flags | O_NONBLOCK | O_NOCTTY);
}

/*
 * A file with no position. Only a negative offset comes before that: not the
 * direction the file is open for, nor the length, nor the buffer.
 */
static int fsio14_no_position(const char *name, int fd)
{
    char *const bad = (char *)16;
    char buf[4] = "abc";
    int wrong = 0;

    printf("%s\n", name);
    DEVSHELL_CMD_ASSERT(fd > 0);

    CHECK(pread(fd, buf, 4, 0), -ESPIPE);
    CHECK(pwrite(fd, buf, 4, 0), -ESPIPE);
    CHECK(pread(fd, buf, 4, 5), -ESPIPE);
    CHECK(pwrite(fd, buf, 4, 5), -ESPIPE);
    CHECK(pread(fd, buf, 0, 0), -ESPIPE);
    CHECK(pwrite(fd, buf, 0, 0), -ESPIPE);
    CHECK(pread(fd, bad, 4, 0), -ESPIPE);
    CHECK(pwrite(fd, bad, 4, 0), -ESPIPE);
    CHECK(pread(fd, bad, 4, -1), -EINVAL);
    CHECK(pwrite(fd, bad, 4, -1), -EINVAL);
    CHECK(!!memcmp(buf, "abc", 4), 0);
    return wrong;
}

/* A device that is the same at each position: any offset is good */
static int fsio14_any_position(const char *path, int rd, int wr, int wr_empty)
{
    char *const bad = (char *)16;
    char buf[4] = "abc";
    int fd, wrong = 0;

    printf("%s\n", path);
    fd = open(path, O_RDWR);
    DEVSHELL_CMD_ASSERT(fd > 0);

    CHECK(pwrite(fd, buf, 4, 0), wr);
    CHECK(pwrite(fd, buf, 4, 5), wr);
    CHECK(pwrite(fd, buf, 0, 5), wr_empty);
    CHECK(pwrite(fd, buf, 4, -1), -EINVAL);
    CHECK(pread(fd, buf, 4, -1), -EINVAL);
    CHECK(pread(fd, buf, 0, 5), 0);
    CHECK(pread(fd, bad, 0, 5), 0);
    CHECK(!!memcmp(buf, "abc", 4), 0);
    CHECK(pread(fd, buf, 4, 5), rd);
    CHECK(!!memcmp(buf, rd ? "\0\0\0" : "abc", 4), 0);
    CHECK(lseek(fd, 0, SEEK_CUR), 0);
    close(fd);

    fd = open(path, O_RDONLY);
    DEVSHELL_CMD_ASSERT(fd > 0);
    CHECK(pwrite(fd, buf, 4, 5), -EBADF);
    CHECK(pwrite(fd, buf, 4, -1), -EINVAL);
    close(fd);

    fd = open(path, O_WRONLY);
    DEVSHELL_CMD_ASSERT(fd > 0);
    CHECK(pread(fd, buf, 4, 5), -EBADF);
    CHECK(pread(fd, buf, 4, -1), -EINVAL);
    close(fd);

    /* Not a descriptor anymore */
    CHECK(pread(fd, buf, 4, 5), -EBADF);
    CHECK(pwrite(fd, buf, 4, 5), -EBADF);
    CHECK(pread(fd, buf, 4, -1), -EINVAL);
    CHECK(pwrite(fd, buf, 4, -1), -EINVAL);
    return wrong;
}

/*
 * pread() and pwrite() on what is not a regular file: a pipe and a terminal
 * have no position, while the devices that are always empty, or full, or zero,
 * have all of them.
 */
int cmd_fsio14(int argc, char **argv)
{
    int p[2], fd, rc, wrong = 0;
    char c = 0;

    rc = pipe(p);
    DEVSHELL_CMD_ASSERT(rc == 0);
    rc = write(p[1], "xyz12345", 8);
    DEVSHELL_CMD_ASSERT(rc == 8);

    wrong += fsio14_no_position("pipe, the end to read", p[0]);
    wrong += fsio14_no_position("pipe, the end to write", p[1]);

    printf("The bytes in the pipe are still there\n");
    CHECK(read(p[0], &c, 1), 1);
    CHECK(c, 'x');
    close(p[0]);
    close(p[1]);

    fd = fsio14_open_tty(O_RDWR);
    wrong += fsio14_no_position("terminal", fd);
    close(fd);

    fd = fsio14_open_tty(O_RDONLY);
    wrong += fsio14_no_position("terminal, O_RDONLY", fd);
    close(fd);

    fd = fsio14_open_tty(O_WRONLY);
    wrong += fsio14_no_position("terminal, O_WRONLY", fd);
    close(fd);

    wrong += fsio14_any_position("/dev/null", 0, 4, 0);
    wrong += fsio14_any_position("/dev/zero", 4, 4, 0);
    wrong += fsio14_any_position("/dev/full", 4, -ENOSPC, -ENOSPC);
    return wrong != 0;
}
