/* SPDX-License-Identifier: BSD-2-Clause */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <errno.h>
#include <stdlib.h>
#include <fcntl.h>
#include <time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/resource.h>
#include <dirent.h>

#include "devshell.h"
#include "sysenter.h"
#include "test_common.h"

static char pagebuf[4096];

void create_test_file1(void)
{
    int fd, rc;

    fd = open("/tmp/test1", O_CREAT | O_WRONLY, 0644);
    DEVSHELL_CMD_ASSERT(fd > 0);

    printf("writing 'a'...\n");
    memset(pagebuf, 'a', 3 * KB);
    rc = write(fd, pagebuf, 3 * KB);
    DEVSHELL_CMD_ASSERT(rc == 3 * KB);

    printf("writing 'b'...\n");
    memset(pagebuf, 'b', 3 * KB);
    rc = write(fd, pagebuf, 3 * KB);
    DEVSHELL_CMD_ASSERT(rc == 3 * KB);

    printf("writing 'c'...\n");
    memset(pagebuf, 'c', 3 * KB);
    rc = write(fd, pagebuf, 3 * KB);
    DEVSHELL_CMD_ASSERT(rc == 3 * KB);

    close(fd);
}

void write_on_test_file1(void)
{
    int fd, rc;
    off_t off;
    char buf[32] = "hello world";

    fd = open("/tmp/test1", O_WRONLY);
    DEVSHELL_CMD_ASSERT(fd > 0);

    rc = write(fd, buf, 32);
    DEVSHELL_CMD_ASSERT(rc == 32);

    off = lseek(fd, 4096, SEEK_SET);
    DEVSHELL_CMD_ASSERT(off == 4096);

    rc = write(fd, "XXX", 3);
    DEVSHELL_CMD_ASSERT(rc == 3);

    close(fd);
}

static void read_past_end(void)
{
    int rc, fd;
    off_t off;
    char buf[32] = { [0 ... 30] = 'a', [31] = 0 };

    fd = open("/tmp/test1", O_RDONLY);
    DEVSHELL_CMD_ASSERT(fd > 0);

    off = lseek(fd, 64 * KB, SEEK_SET);
    printf("off: %d\n", (int)off);

    rc = read(fd, buf, sizeof(buf));
    DEVSHELL_CMD_ASSERT(rc == 0);
    printf("buf: '%s'\n", buf);
    close(fd);
}

/*
 * Generic create file/write/read/seek test
 */
int cmd_fs1(int argc, char **argv)
{
    create_test_file1();
    write_on_test_file1();
    read_past_end();
    // TODO: add a function here to check how EXACTLY the file should look like
    unlink("/tmp/test1");
    return 0;
}

/*
 * Test creat() [indirectly O_TRUNC] and open(O_CREAT + O_EXCL).
 */
int cmd_fs2(int argc, char **argv)
{
    int fd, rc;
    char buf[32];
    struct stat statbuf;

    fd = creat("/tmp/test2", 0644);
    DEVSHELL_CMD_ASSERT(fd > 0);

    rc = write(fd, "test\n", 5);
    DEVSHELL_CMD_ASSERT(rc == 5);
    close(fd);

    /*
     * Being creat(path, mode) equivalent to:
     *    open(path, O_CREAT|O_WRONLY|O_TRUNC, mode)
     * we expect creat() to succeed even if the file already exists.
     */

    rc = creat("/tmp/test2", 0644);
    DEVSHELL_CMD_ASSERT(rc > 0);
    close(rc);

    /*
     * Now, since creat() implies O_TRUNC, we have to check that the file has
     * been actually truncated.
     */

    fd = open("/tmp/test2", O_RDONLY);
    DEVSHELL_CMD_ASSERT(fd > 0);
    rc = read(fd, buf, sizeof(buf));
    DEVSHELL_CMD_ASSERT(rc == 0);
    close(fd);

    rc = stat("/tmp/test2", &statbuf);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(statbuf.st_size == 0);
    DEVSHELL_CMD_ASSERT(statbuf.st_blocks == 0);

    /* Instead, this open() call using O_EXCL is expected to FAIL */
    rc = open("/tmp/test2", O_CREAT | O_EXCL | O_WRONLY, 0644);

    DEVSHELL_CMD_ASSERT(rc < 0);
    DEVSHELL_CMD_ASSERT(errno == EEXIST);

    unlink("/tmp/test2");
    return 0;
}

/*
 * Test a corner case for RAMFS: remove the next dentry while reading the
 * contents of a directory with getdents64().
 */
int cmd_fs3(int argc, char **argv)
{
    struct linux_dirent64 *de;
    char dentsbuf[192];
    int fd, rc;
    int last_n;
    DIR *d;
    int off = 0;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    rc = mkdir("/tmp/r", 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < 20; i++)
        create_test_file("/tmp/r", i);

    d = opendir("/tmp/r");
    DEVSHELL_CMD_ASSERT(d != NULL);

    fd = dirfd(d);
    rc = getdents64(fd, (void *)dentsbuf, sizeof(dentsbuf));
    DEVSHELL_CMD_ASSERT(rc > 0);

    printf("getdents64: %d\n", rc);

    for (de = (void *) dentsbuf, off = 0; off < rc; off += de->d_reclen) {
        de = (void *)(dentsbuf + off);
        // printf("entry: '%s'\n", de->d_name);
    }

    last_n = atoi(de->d_name + 5); /* skip "test_" */
    printf("last entry: '%s' (%d)\n", de->d_name, last_n);

    /*
     * The next elem, at least on Tilck's ramfs, will be "test_${last_n+1}"
     * because the getdents64 keep the creation order. Remove that elem.
     */

    printf("Remove the next entry: test_%03d\n", last_n + 1);
    remove_test_file_expecting_success("/tmp/r", last_n + 1);

    /*
     * Now, if this special case has been handled correctly, we should continue
     * from last_n + 2.
     */

    rc = getdents64(fd, (void *)dentsbuf, sizeof(dentsbuf));
    DEVSHELL_CMD_ASSERT(rc > 0);

    printf("getdents64: %d\n", rc);

    if (getenv("TILCK")) {

        /*
         * Tilck's RAMFS keep the creation order: that's why we can reason about
         * which dentry will the next one. In general, that's not possible.
         */

        de = (void *) dentsbuf;
        printf("Next entry: '%s'\n", de->d_name);
        DEVSHELL_CMD_ASSERT(atoi(de->d_name + 5) == last_n + 2);
        printf("The next dentry was last_n + 2 as expected\n");
    }

    rc = closedir(d);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < 20; i++) {

        if (i != last_n+1) {

            remove_test_file_expecting_success("/tmp/r", i);

        } else {

            rc = remove_test_file("/tmp/r", i);
            DEVSHELL_CMD_ASSERT(rc < 0);
            DEVSHELL_CMD_ASSERT(errno == ENOENT);
        }
    }

    rc = rmdir("/tmp/r");
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

static void
fs4_aux_read_dents(DIR *d,        /* dir handle */
                   long *dposs,   /* array of positions */
                   int s,         /* start index */
                   int n,         /* if >= 0, #elems, otherwise, all of them */
                   int j,         /* if >= 0, index of element to check name */
                   const char *v, /* if j >= 0, check name[j] == v */
                   bool cdots)    /* check that '.' and '..' exist */
{
    struct dirent *de;

    for (int i = s; n >= 0 ? (i < s + n) : 1; i++) {

        if (telldir(d) != dposs[i]) {
            printf("telldir != dposs for i = %d\n", i);
            printf("telldir: %ld\n", telldir(d));
            printf("dposs:   %ld\n", dposs[i]);
            exit(1);
        }

        de = readdir(d);

        if (n >= 0)
            DEVSHELL_CMD_ASSERT(de != NULL);
        else if (!de)
            break;

        // printf("dposs[%3d]: %11ld, entry: %s\n", i, dposs[i], de->d_name);

        if (cdots) {
            if (i == 0)
                DEVSHELL_CMD_ASSERT(strcmp(de->d_name, ".") == 0);

            if (i == 1)
                DEVSHELL_CMD_ASSERT(strcmp(de->d_name, "..") == 0);
        }

        if (j >= 0 && i == j)
            DEVSHELL_CMD_ASSERT(strcmp(de->d_name, v) == 0);
    }
}

static void
generic_fs_dir_seek_test(DIR *d,
                         const int n_files,
                         const int seek_n,
                         const int seek_n2,
                         bool cdots)
{
    const size_t max_entries = n_files + 3; /* n + "." + ".." + end (!de) */
    char saved_entry_name[256];
    long dposs[max_entries];
    struct dirent *de;

    DEVSHELL_CMD_ASSERT(seek_n < n_files);
    DEVSHELL_CMD_ASSERT(seek_n2 < n_files);

    printf("Reading dir entries...\n");

    for (u32 i = 0; i < max_entries; i++) {

        dposs[i] = telldir(d);
        de = readdir(d);

        if (!de) {
            printf("Done (%d dirents)\n", i);

            if (cdots)
                DEVSHELL_CMD_ASSERT(i >= n_files+2);

            break;
        }

        if (i == seek_n)
            strcpy(saved_entry_name, de->d_name);

        // printf("dposs[%3d]: %11ld, entry: %s\n", i, dposs[i], de->d_name);
    }

    printf("seek to the position of entry #%d: %ld\n", seek_n, dposs[seek_n]);
    seekdir(d, dposs[seek_n]);

    fs4_aux_read_dents(d, dposs, seek_n, -1, seek_n, saved_entry_name, cdots);

    printf("seek to the position of entry #%d: %ld\n", seek_n2, dposs[seek_n2]);
    seekdir(d, dposs[seek_n2]);

    fs4_aux_read_dents(d, dposs, seek_n2, 4, -1, NULL, cdots);

    seekdir(d, 0);
    printf("seek to the position of entry #0: 0\n");
    DEVSHELL_CMD_ASSERT(telldir(d) == 0);

    fs4_aux_read_dents(d, dposs, 0, 4, -1, NULL, cdots);

    printf("Do rewinddir()...\n");
    rewinddir(d);
    DEVSHELL_CMD_ASSERT(telldir(d) == 0);

    fs4_aux_read_dents(d, dposs, 0, 4, -1, NULL, cdots);
    printf("Everything looks good\n");
}

/*
 * Test telldir(), seekdir() and rewinddir() on RAMFS.
 */
int cmd_fs4(int argc, char **argv)
{
    const int n_files = 100;
    int rc;
    DIR *d;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    /* preparing the test environment */
    rc = mkdir("/tmp/r", 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < n_files; i++)
        create_test_file("/tmp/r", i);

    d = opendir("/tmp/r");
    DEVSHELL_CMD_ASSERT(d != NULL);

    /* ---------------- actual test's code --------------------- */

    generic_fs_dir_seek_test(d, n_files, 90, 4, true);

    /* ---------------- clean up the test environment ----------- */
    rc = closedir(d);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < n_files; i++)
        remove_test_file_expecting_success("/tmp/r", i);

    rc = rmdir("/tmp/r");
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/*
 * Test telldir(), seekdir() and rewinddir() on FAT32
 */
int cmd_fs5(int argc, char **argv)
{
    const int n_files = 100;
    DIR *d;
    int rc;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    if (!FAT_TEST_DIR) {
        printf(PFX "[SKIP] because FAT_TEST_DIR == 0\n");
        return 0;
    }

    d = opendir("/tdir");
    DEVSHELL_CMD_ASSERT(d != NULL);

    generic_fs_dir_seek_test(d, n_files, 90, 4, true);

    rc = closedir(d);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/*
 * Test telldir(), seekdir() and rewinddir() on DEVFS
 */
int cmd_fs6(int argc, char **argv)
{
    DIR *d;
    int rc;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    d = opendir("/dev");
    DEVSHELL_CMD_ASSERT(d != NULL);

    /* How many files there are depends on the drivers: 20 is enough for all */
    generic_fs_dir_seek_test(d, 20, 5, 2, false);

    rc = closedir(d);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/*
 * Lists `path`, reading as many entries as `size` bytes can have at a time.
 * Returns 1 if "." and ".." are not there once each, both as directories.
 */
static int dots1_check(const char *path, size_t size)
{
    char buf[512] ALIGNED_AT(8);
    int fd, rc, dot = 0, dotdot = 0, others = 0;
    struct linux_dirent64 *de;
    struct stat st;

    DEVSHELL_CMD_ASSERT(size <= sizeof(buf));
    fd = open(path, O_RDONLY | O_DIRECTORY);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    rc = fstat(fd, &st);
    DEVSHELL_CMD_ASSERT(rc == 0);

    while ((rc = getdents64(fd, (void *)buf, size)) > 0) {

        for (int off = 0; off < rc; off += de->d_reclen) {

            de = (void *)(buf + off);

            if (!strcmp(de->d_name, "."))
                dot += de->d_type == DT_DIR && de->d_ino == st.st_ino;
            else if (!strcmp(de->d_name, ".."))
                dotdot += de->d_type == DT_DIR;
            else
                others++;
        }
    }

    DEVSHELL_CMD_ASSERT(rc == 0);
    close(fd);

    printf("%s: \".\": %d, \"..\": %d, others: %d\n",
           path, dot, dotdot, others);

    return dot != 1 || dotdot != 1;
}

/* Any directory lists "." and "..", also the root of a file system */
int cmd_dots1(int argc, char **argv)
{
    int wrong = 0;

    wrong += dots1_check("/", 512);
    wrong += dots1_check("/tmp", 512);
    wrong += dots1_check("/dev", 512);
    wrong += dots1_check("/dev", 48); /* one or two entries at a time */

    if (running_on_tilck()) {
        wrong += dots1_check("/initrd", 512);
        wrong += dots1_check("/initrd/bin", 512);
        wrong += dots1_check("/syst", 512);
        wrong += dots1_check("/syst/kernel", 512);
    }

    return wrong != 0;
}

#define DIRSEEK1_DIR "/tmp/dirseek1"

/*
 * One getdents64() with a buffer of `size` bytes: returns how many entries it
 * gave, and sets in `seen` the bit N for each one named "test_N".
 */
static int dirseek1_read(int fd, size_t size, u32 *seen)
{
    static char buf[32 * KB];
    struct linux_dirent64 *de;
    int rc, count = 0;

    DEVSHELL_CMD_ASSERT(size <= sizeof(buf));
    rc = getdents64(fd, (void *)buf, size);
    DEVSHELL_CMD_ASSERT(rc >= 0);

    for (int off = 0; off < rc; off += de->d_reclen) {

        de = (void *)(buf + off);
        count++;

        if (!strncmp(de->d_name, "test_", 5))
            *seen |= 1u << atoi(de->d_name + 5);
    }

    return count;
}

/* The same for all the entries from the position of `fd` to the end */
static int dirseek1_read_all(int fd, u32 *seen)
{
    int rc, count = 0;

    while ((rc = dirseek1_read(fd, 32 * KB, seen)))
        count += rc;

    return count;
}

/* Returns 1 if the result, where -1 stands for -errno, is not `exp` */
static int dirseek1_seek(int fd, off_t off, int whence, off_t exp)
{
    static const char *const names[] = { "SEEK_SET", "SEEK_CUR", "SEEK_END" };
    off_t res = lseek(fd, off, whence);

    if (res < 0)
        res = -errno;

    if (res == exp)
        return 0;

    printf("    lseek(%lld, %s): %lld, expected: %lld\n",
           (long long)off, names[whence], (long long)res, (long long)exp);
    return 1;
}

static int dirseek1_check_count(const char *what, int count, int exp)
{
    if (count == exp)
        return 0;

    printf("    entries %s: %d, expected: %d\n", what, count, exp);
    return 1;
}

static int dirseek1_check_dir(const char *path)
{
    const off_t far = 0x7fffffff;
    int fd, tot, first, rest, wrong = 0;
    off_t pos;
    u32 seen = 0;

    printf("Directory %s\n", path);
    fd = open(path, O_RDONLY | O_DIRECTORY);
    DEVSHELL_CMD_ASSERT(fd >= 0);

    wrong += dirseek1_seek(fd, 0, SEEK_CUR, 0);
    wrong += dirseek1_seek(fd, 1, SEEK_CUR, 1);
    wrong += dirseek1_seek(fd, -1, SEEK_CUR, 0);
    wrong += dirseek1_seek(fd, -1, SEEK_CUR, -EINVAL);
    wrong += dirseek1_seek(fd, -1, SEEK_SET, -EINVAL);

    tot = dirseek1_read_all(fd, &seen);
    DEVSHELL_CMD_ASSERT(tot > 2);

    /* After the first entries: the position there is an opaque value */
    wrong += dirseek1_seek(fd, 0, SEEK_SET, 0);
    first = dirseek1_read(fd, 64, &seen);
    DEVSHELL_CMD_ASSERT(first > 0 && first < tot);

    pos = lseek(fd, 0, SEEK_CUR);
    rest = dirseek1_read_all(fd, &seen);
    wrong += dirseek1_check_count("after SEEK_CUR", first + rest, tot);

    wrong += dirseek1_seek(fd, pos, SEEK_SET, pos);
    rest = dirseek1_read_all(fd, &seen);
    wrong += dirseek1_check_count("after SEEK_SET", first + rest, tot);

    /* Past the last entry, and back */
    wrong += dirseek1_seek(fd, far, SEEK_SET, far);
    wrong += dirseek1_seek(fd, 0, SEEK_CUR, far);
    rest = dirseek1_read_all(fd, &seen);
    wrong += dirseek1_check_count("past the end", rest, 0);

    wrong += dirseek1_seek(fd, 0, SEEK_SET, 0);
    rest = dirseek1_read_all(fd, &seen);
    wrong += dirseek1_check_count("from the start", rest, tot);

    close(fd);
    return wrong;
}

/*
 * SEEK_CUR with an offset of 0 does not move, also after the removal of an
 * entry already read: the next read() gives all the others, each one once.
 */
static int dirseek1_check_removed_entry(int n_files)
{
    const u32 all = (1u << n_files) - 1;
    u32 before = 0, after = 0;
    int fd, removed = 0;

    fd = open(DIRSEEK1_DIR, O_RDONLY | O_DIRECTORY);
    DEVSHELL_CMD_ASSERT(fd >= 0);

    dirseek1_read(fd, 192, &before);
    DEVSHELL_CMD_ASSERT(before && before != all);

    while (!(before & (1u << removed)))
        removed++;

    remove_test_file_expecting_success(DIRSEEK1_DIR, removed);
    DEVSHELL_CMD_ASSERT(lseek(fd, 0, SEEK_CUR) != 0);
    dirseek1_read_all(fd, &after);
    close(fd);

    create_test_file(DIRSEEK1_DIR, removed);
    printf("Entry %d removed: read %#x before, %#x after, expected: %#x\n",
           removed, before, after, all & ~before);

    return after != (all & ~before);
}

/*
 * lseek() on a directory: SEEK_CUR works as on a file, and a position past the
 * last entry is a good one, where there is nothing to read. As on Linux.
 */
int cmd_dirseek1(int argc, char **argv)
{
    const int n_files = 16;
    int rc, wrong = 0;

    rc = mkdir(DIRSEEK1_DIR, 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < n_files; i++)
        create_test_file(DIRSEEK1_DIR, i);

    wrong += dirseek1_check_dir(DIRSEEK1_DIR);
    wrong += dirseek1_check_removed_entry(n_files);
    wrong += dirseek1_check_dir("/dev");

    if (running_on_tilck()) {
        wrong += dirseek1_check_dir("/syst/kernel");
        wrong += dirseek1_check_dir("/initrd");
        wrong += dirseek1_check_dir("/initrd/bin");
    } else {
        wrong += dirseek1_check_dir("/sys/kernel");
    }

    for (int i = 0; i < n_files; i++)
        remove_test_file_expecting_success(DIRSEEK1_DIR, i);

    rc = rmdir(DIRSEEK1_DIR);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return wrong != 0;
}

#define SEEK1_FILE "/tmp/seek1"

/* Returns the number of the wrong results */
static int seek1_check(const char *path)
{
    off_t max = INT64_MAX;
    struct stat st;
    int fd, rc, wrong = 0;

    printf("%s\n", path);
    fd = open(path, O_RDONLY);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    rc = fstat(fd, &st);
    DEVSHELL_CMD_ASSERT(rc == 0);

    if (running_on_tilck() && lseek(fd, max, SEEK_SET) < 0)
        max = INT32_MAX;     /* the kernel's offsets have 32 bits */

    wrong += dirseek1_seek(fd, max, SEEK_SET, max);
    wrong += dirseek1_seek(fd, 1, SEEK_CUR, -EINVAL);
    wrong += dirseek1_seek(fd, max, SEEK_CUR, -EINVAL);
    wrong += dirseek1_seek(fd, 0, SEEK_CUR, max);
    wrong += dirseek1_seek(fd, -max, SEEK_CUR, 0);

    wrong += dirseek1_seek(fd, 1, SEEK_CUR, 1);
    wrong += dirseek1_seek(fd, max, SEEK_CUR, -EINVAL);
    wrong += dirseek1_seek(fd, -max - 1, SEEK_CUR, -EINVAL);
    wrong += dirseek1_seek(fd, max - 1, SEEK_CUR, max);

    if (S_ISREG(st.st_mode)) {
        DEVSHELL_CMD_ASSERT(st.st_size > 0);
        wrong += dirseek1_seek(fd, 1, SEEK_SET, 1);
        wrong += dirseek1_seek(fd, max, SEEK_END, -EINVAL);
        wrong += dirseek1_seek(fd, -max - 1, SEEK_END, -EINVAL);
        wrong += dirseek1_seek(fd, 0, SEEK_CUR, 1);
    }

    close(fd);
    return wrong;
}

/*
 * A position that would be greater than the greatest one is an invalid offset,
 * as a negative one is, and the seek does not move. As on Linux.
 */
int cmd_seek1(int argc, char **argv)
{
    int fd, rc, wrong = 0;

    fd = open(SEEK1_FILE, O_CREAT | O_WRONLY, 0644);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    rc = write(fd, "0123456789", 10);
    DEVSHELL_CMD_ASSERT(rc == 10);
    close(fd);

    wrong += seek1_check(SEEK1_FILE);
    wrong += seek1_check("/tmp");
    wrong += seek1_check("/dev");

    if (running_on_tilck()) {
        wrong += seek1_check("/initrd/bin/init");
        wrong += seek1_check("/initrd/bin");
        wrong += seek1_check("/syst/kernel/timer_hz");
        wrong += seek1_check("/syst/kernel");
    } else {
        wrong += seek1_check("/sys/kernel");
        wrong += seek1_check("/sys/kernel/uevent_seqnum");
    }

    rc = unlink(SEEK1_FILE);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return wrong != 0;
}

/* Returns 1 if the result, or -errno, is not `exp` */
static int seek2_check(int fd, long off, int whence, long exp)
{
    long res = syscall(SYS_lseek, (long)fd, off, (long)whence);

    if (res < 0)
        res = -errno;

    if (res == exp)
        return 0;

    printf("lseek(%ld, %d): %ld, expected: %ld\n", off, whence, res, exp);
    return 1;
}

/*
 * The system call lseek() itself. On i386 that's the old one, with offsets of
 * 32 bits, that the C library does not use: it has _llseek() for that.
 */
int cmd_seek2(int argc, char **argv)
{
    const long max = INT32_MAX;
    int fd, rc, wrong = 0;
    off_t pos;

    fd = open(SEEK1_FILE, O_CREAT | O_WRONLY, 0644);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    rc = write(fd, "0123456789", 10);
    DEVSHELL_CMD_ASSERT(rc == 10);

    wrong += seek2_check(fd, 3, SEEK_SET, 3);
    wrong += seek2_check(fd, 2, SEEK_CUR, 5);
    wrong += seek2_check(fd, -4, SEEK_CUR, 1);
    wrong += seek2_check(fd, 0, SEEK_END, 10);
    wrong += seek2_check(fd, -1, SEEK_END, 9);
    wrong += seek2_check(fd, -1, SEEK_SET, -EINVAL);
    wrong += seek2_check(fd, -11, SEEK_END, -EINVAL);
    wrong += seek2_check(fd, 0, 7, -EINVAL);
    wrong += seek2_check(fd, 0, SEEK_CUR, 9);
    wrong += seek2_check(fd, max, SEEK_SET, max);
    wrong += seek2_check(-1, 0, SEEK_CUR, -EBADF);

    pos = lseek(fd, (off_t)max + 1, SEEK_SET);

    if (sizeof(long) == 4 && pos > 0 && running_on_tilck()) {

        /* A good position, that a result of 32 bits cannot tell */
        wrong += seek2_check(fd, 0, SEEK_CUR, -EOVERFLOW);
        wrong += seek2_check(fd, max, SEEK_CUR, -EOVERFLOW);
        pos = lseek(fd, 0, SEEK_CUR);
        DEVSHELL_CMD_ASSERT(pos == 2 * (off_t)max + 1);
        wrong += seek2_check(fd, 0, SEEK_SET, 0);
    }

    close(fd);
    rc = unlink(SEEK1_FILE);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return wrong != 0;
}

/*
 * Write a single byte at an offset not aligned to the page size, inside a
 * hole: the rest of the page has to read back as zeros.
 */
int cmd_fs8(int argc, char **argv)
{
    const int off = 5000;
    int fd, rc;
    char buf[8 * KB];
    struct stat statbuf;

    fd = open("/tmp/test_hole", O_CREAT | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(fd > 0);

    rc = lseek(fd, off, SEEK_SET);
    DEVSHELL_CMD_ASSERT(rc == off);

    rc = write(fd, "x", 1);
    DEVSHELL_CMD_ASSERT(rc == 1);

    rc = fstat(fd, &statbuf);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(statbuf.st_size == off + 1);

    rc = lseek(fd, 0, SEEK_SET);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = read(fd, buf, sizeof(buf));
    DEVSHELL_CMD_ASSERT(rc == off + 1);

    for (int i = 0; i < off; i++)
        DEVSHELL_CMD_ASSERT(buf[i] == 0);

    DEVSHELL_CMD_ASSERT(buf[off] == 'x');

    close(fd);
    rc = unlink("/tmp/test_hole");
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/*
 * Only "abc" is left to read from `fd`: readv() into a 64-byte buffer must
 * return 3 and leave the rest of the buffer as it was.
 */
static void
fs9_check_short_readv(int fd)
{
    char buf[64];
    struct iovec iov = { .iov_base = buf, .iov_len = sizeof(buf) };
    int rc;

    memset(buf, 'X', sizeof(buf));
    rc = readv(fd, &iov, 1);
    DEVSHELL_CMD_ASSERT(rc == 3);
    DEVSHELL_CMD_ASSERT(memcmp(buf, "abc", 3) == 0);

    for (size_t i = 3; i < sizeof(buf); i++)
        DEVSHELL_CMD_ASSERT(buf[i] == 'X');
}

/*
 * Test readv() returning less than requested: on a ramfs file (ramfs has its
 * own readv) and on a pipe (generic readv in the VFS). The kernel reads into a
 * per-task buffer before copying to user space: a first write() of 64 'Y'
 * fills it, so that copying more than what was read would bring the 'Y' in.
 */
int cmd_fs9(int argc, char **argv)
{
    char buf[64];
    int fd, rc, pipefd[2];

    memset(buf, 'Y', sizeof(buf));

    fd = open("/tmp/test_readv", O_CREAT | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(fd > 0);

    rc = write(fd, buf, sizeof(buf));
    DEVSHELL_CMD_ASSERT(rc == sizeof(buf));

    rc = ftruncate(fd, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = lseek(fd, 0, SEEK_SET);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = write(fd, "abc", 3);
    DEVSHELL_CMD_ASSERT(rc == 3);

    rc = lseek(fd, 0, SEEK_SET);
    DEVSHELL_CMD_ASSERT(rc == 0);

    printf("readv() on a ramfs file\n");
    fs9_check_short_readv(fd);
    close(fd);

    rc = unlink("/tmp/test_readv");
    DEVSHELL_CMD_ASSERT(rc == 0);

    printf("readv() on a pipe\n");
    rc = pipe(pipefd);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = write(pipefd[1], buf, sizeof(buf));
    DEVSHELL_CMD_ASSERT(rc == sizeof(buf));

    rc = read(pipefd[0], buf, sizeof(buf));
    DEVSHELL_CMD_ASSERT(rc == sizeof(buf));

    rc = write(pipefd[1], "abc", 3);
    DEVSHELL_CMD_ASSERT(rc == 3);

    fs9_check_short_readv(pipefd[0]);
    close(pipefd[0]);
    close(pipefd[1]);
    return 0;
}

/*
 * Record locks, owned by a process or by an open file description (OFD), are
 * not supported: fcntl() must say so, not pretend to lock.
 */
int cmd_fs10(int argc, char **argv)
{
    const int lock_cmds[] =
    {
        F_GETLK, F_SETLK, F_SETLKW,
        F_OFD_GETLK, F_OFD_SETLK, F_OFD_SETLKW,
    };

    struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
    int fd, rc;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    fd = open("/tmp/test_locks", O_CREAT | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(fd > 0);

    for (int i = 0; i < ARRAY_SIZE(lock_cmds); i++) {
        rc = fcntl(fd, lock_cmds[i], &fl);
        DEVSHELL_CMD_ASSERT(rc < 0);
        DEVSHELL_CMD_ASSERT(errno == ENOLCK);
    }

#ifdef SYS_fcntl64

    /*
     * On 32-bit archs, fcntl64() also has the lock commands with a 32-bit
     * off_t in struct flock: 5, 6 and 7. libc does not name them.
     */
    for (int cmd = 5; cmd <= 7; cmd++) {
        rc = syscall(SYS_fcntl64, fd, cmd, &fl);
        DEVSHELL_CMD_ASSERT(rc < 0);
        DEVSHELL_CMD_ASSERT(errno == ENOLCK);
    }

#endif

    close(fd);
    rc = unlink("/tmp/test_locks");
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/*
 * A path component too long for any directory entry cannot name a file: the
 * lookup has to find nothing, not overrun a buffer sized for the entries.
 */
int cmd_fs11(int argc, char **argv)
{
    char path[MAX_PATH] = "/tmp/";
    struct stat st;
    int rc;

    memset(path + 5, 'x', 250);

    rc = stat(path, &st);
    DEVSHELL_CMD_ASSERT(rc < 0);
    DEVSHELL_CMD_ASSERT(errno == ENOENT);

    /* The same in sysfs, mounted at /syst on Tilck */
    memcpy(path, "/syst/", 6);

    rc = stat(path, &st);
    DEVSHELL_CMD_ASSERT(rc < 0);
    DEVSHELL_CMD_ASSERT(errno == ENOENT);
    return 0;
}

/*
 * The bytes a truncate() cuts off a file are gone: extending the file again,
 * with truncate() or with a write() past its end, has to show zeros there.
 */
int cmd_fs12(int argc, char **argv)
{
    const char *path = "/tmp/fs12";
    char buf[100];
    int fd, rc;

    fd = open(path, O_CREAT | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(fd > 0);

    memset(buf, 'a', sizeof(buf));
    rc = write(fd, buf, sizeof(buf));
    DEVSHELL_CMD_ASSERT(rc == sizeof(buf));

    rc = ftruncate(fd, 50);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = ftruncate(fd, 80);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = pwrite(fd, "b", 1, 90);
    DEVSHELL_CMD_ASSERT(rc == 1);

    rc = pread(fd, buf, sizeof(buf), 0);
    DEVSHELL_CMD_ASSERT(rc == 91);

    for (int i = 0; i < 50; i++)
        DEVSHELL_CMD_ASSERT(buf[i] == 'a');

    for (int i = 50; i < 90; i++)
        DEVSHELL_CMD_ASSERT(buf[i] == 0);

    DEVSHELL_CMD_ASSERT(buf[90] == 'b');
    close(fd);

    rc = unlink(path);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

static blkcnt_t
fs13_blocks(int fd)
{
    struct stat st;
    int rc;

    rc = fstat(fd, &st);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return st.st_blocks;
}

/*
 * A truncate() frees the pages of a file past its new end, and st_blocks
 * counts, in 512-byte units, the pages left: in a file with holes too.
 */
int cmd_fs13(int argc, char **argv)
{
    const char *path = "/tmp/fs13";
    const blkcnt_t page_blocks = sizeof(pagebuf) / 512;
    int fd, rc;

    fd = open(path, O_CREAT | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(fd > 0);

    memset(pagebuf, 'a', sizeof(pagebuf));

    for (int i = 0; i < 3; i++) {
        rc = write(fd, pagebuf, sizeof(pagebuf));
        DEVSHELL_CMD_ASSERT(rc == sizeof(pagebuf));
    }

    DEVSHELL_CMD_ASSERT(fs13_blocks(fd) == 3 * page_blocks);

    /* The new end inside the second page: two pages are left */
    rc = ftruncate(fd, sizeof(pagebuf) + 1);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(fs13_blocks(fd) == 2 * page_blocks);

    /* A page past a hole, then a truncate inside the hole */
    rc = pwrite(fd, "x", 1, 5 * sizeof(pagebuf));
    DEVSHELL_CMD_ASSERT(rc == 1);
    DEVSHELL_CMD_ASSERT(fs13_blocks(fd) == 3 * page_blocks);

    rc = ftruncate(fd, 3 * sizeof(pagebuf));
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(fs13_blocks(fd) == 2 * page_blocks);

    rc = ftruncate(fd, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(fs13_blocks(fd) == 0);
    close(fd);

    rc = unlink(path);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/*
 * fcntl(F_SETFL) takes O_DIRECT, as open() does: Tilck has no cache for it to
 * bypass. On Tilck, it refuses O_ASYNC, as open() does, because there is no
 * SIGIO, and O_DIRECT on a pipe, as pipe2() does, because the packet mode it
 * means there is not supported: as a whole, changing no flag.
 */
int cmd_fs14(int argc, char **argv)
{
    const char *path = "/tmp/fs14";
    int fd, rc, pipefd[2];

    fd = open(path, O_CREAT | O_RDWR, 0644);
    DEVSHELL_CMD_ASSERT(fd > 0);

    rc = fcntl(fd, F_SETFL, O_DIRECT);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(fcntl(fd, F_GETFL) & O_DIRECT);

    rc = fcntl(fd, F_SETFL, 0);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(!(fcntl(fd, F_GETFL) & O_DIRECT));

    if (running_on_tilck()) {

        rc = fcntl(fd, F_SETFL, O_ASYNC | O_NONBLOCK);
        DEVSHELL_CMD_ASSERT(rc < 0);
        DEVSHELL_CMD_ASSERT(errno == EINVAL);
        DEVSHELL_CMD_ASSERT(!(fcntl(fd, F_GETFL) & (O_ASYNC | O_NONBLOCK)));

        rc = pipe(pipefd);
        DEVSHELL_CMD_ASSERT(rc == 0);

        rc = fcntl(pipefd[1], F_SETFL, O_DIRECT | O_NONBLOCK);
        DEVSHELL_CMD_ASSERT(rc < 0);
        DEVSHELL_CMD_ASSERT(errno == EINVAL);
        DEVSHELL_CMD_ASSERT(!(fcntl(pipefd[1], F_GETFL) & O_NONBLOCK));

        close(pipefd[0]);
        close(pipefd[1]);
    }

    close(fd);
    rc = unlink(path);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/*
 * mkdir() with a name too long for an entry of the file system, but not for a
 * path: on Tilck, ramfs finds out only when the new directory exists already,
 * with its own two entries. It fails, leaving the parent as it was.
 */
int cmd_fs15(int argc, char **argv)
{
    const char *const parent = "/tmp/fs15";
    const int name_len = running_on_tilck() ? 240 : 256;
    char path[300];
    struct stat st;
    int len, rc;

    rc = mkdir(parent, 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    len = snprintf(path, sizeof(path), "%s/", parent);
    memset(path + len, 'n', name_len);
    path[len + name_len] = 0;

    for (int i = 0; i < 3; i++) {

        rc = mkdir(path, 0755);
        DEVSHELL_CMD_ASSERT(rc < 0);
        DEVSHELL_CMD_ASSERT(errno == ENAMETOOLONG);

        rc = stat(parent, &st);
        DEVSHELL_CMD_ASSERT(rc == 0);
        printf("links of the parent: %d, expected: 2\n", (int)st.st_nlink);
        DEVSHELL_CMD_ASSERT(st.st_nlink == 2);
    }

    rc = rmdir(parent);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/* `exp` is the handle that fcntl() returns, or the error it fails with: -err */
static void
dupfd1_check(int arg, int exp)
{
    static const int cmds[2] = { F_DUPFD, F_DUPFD_CLOEXEC };
    int rc, res;

    for (int i = 0; i < ARRAY_SIZE(cmds); i++) {

        rc = fcntl(0, cmds[i], arg);
        res = rc < 0 ? -errno : rc;

        printf("    fcntl(0, %s, %d): %d, expected: %d\n",
               i ? "F_DUPFD_CLOEXEC" : "F_DUPFD", arg, res, exp);

        DEVSHELL_CMD_ASSERT(res == exp);

        if (rc >= 0)
            close(rc);
    }
}

static void
dupfd1_check_invalid_args(int last)
{
    dupfd1_check(last + 1, -EINVAL);
    dupfd1_check(INT_MAX, -EINVAL);
    dupfd1_check(-1, -EINVAL);
    dupfd1_check(-(1 << 28), -EINVAL);
    dupfd1_check(INT_MIN, -EINVAL);
}

/*
 * The argument of fcntl(F_DUPFD) and F_DUPFD_CLOEXEC is the lowest number that
 * the new handle can have. When no handle can have that number, they fail with
 * EINVAL; when all the handles from that number on are in use, with EMFILE.
 */
int cmd_dupfd1(int argc, char **argv)
{
    const struct rlimit rlim = { .rlim_cur = 16, .rlim_max = 16 };
    int fd, rc, first, last;

    if (!running_on_tilck()) {
        /* Tilck has no such limit: its table of handles is always that small */
        rc = setrlimit(RLIMIT_NOFILE, &rlim);
        DEVSHELL_CMD_ASSERT(rc == 0);
    }

    first = dup(0);
    DEVSHELL_CMD_ASSERT(first > 0);

    for (last = first; (fd = dup(0)) >= 0; last = fd) { }

    DEVSHELL_CMD_ASSERT(errno == EMFILE);
    DEVSHELL_CMD_ASSERT(last > first);

    printf("All the handles are in use, up to %d\n", last);
    dupfd1_check(0, -EMFILE);
    dupfd1_check(last, -EMFILE);
    dupfd1_check_invalid_args(last);

    close(first);
    printf("The handle %d is free\n", first);
    dupfd1_check(0, first);
    dupfd1_check(first + 1, -EMFILE);
    dupfd1_check_invalid_args(last);

    close(last);
    printf("The handle %d is free too\n", last);
    dupfd1_check(0, first);
    dupfd1_check(first + 1, last);
    dupfd1_check(last, last);
    dupfd1_check_invalid_args(last);

    for (fd = first + 1; fd < last; fd++)
        close(fd);

    return 0;
}

/* fcntl() of libc sets FD_CLOEXEC itself on what F_DUPFD_CLOEXEC returns */
static int
raw_fcntl(int fd, int cmd, long arg)
{
#ifdef SYS_fcntl64
    return syscall(SYS_fcntl64, fd, cmd, arg);
#else
    return syscall(SYS_fcntl, fd, cmd, arg);
#endif
}

static void
dupfd2_check(int fd, int cmd, int arg, int exp_flags)
{
    int new_fd, flags;

    new_fd = raw_fcntl(fd, cmd, arg);
    DEVSHELL_CMD_ASSERT(new_fd >= arg);

    flags = raw_fcntl(new_fd, F_GETFD, 0);
    printf("fcntl(%d, %d, %d): %d, with the flags: %d, expected: %d\n",
           fd, cmd, arg, new_fd, flags, exp_flags);

    DEVSHELL_CMD_ASSERT(flags == exp_flags);
    close(new_fd);
}

/*
 * The system call itself sets FD_CLOEXEC on the handle that F_DUPFD_CLOEXEC
 * returns, whatever its number is, and F_DUPFD never does.
 */
int cmd_dupfd2(int argc, char **argv)
{
    int fd, saved_stdin;

    fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    DEVSHELL_CMD_ASSERT(fd > 0);

    dupfd2_check(fd, F_DUPFD_CLOEXEC, 0,  FD_CLOEXEC);
    dupfd2_check(fd, F_DUPFD_CLOEXEC, 10, FD_CLOEXEC);
    dupfd2_check(fd, F_DUPFD,         10, 0);

    saved_stdin = dup(0);
    DEVSHELL_CMD_ASSERT(saved_stdin > 0);
    close(0);

    dupfd2_check(fd, F_DUPFD_CLOEXEC, 0,  FD_CLOEXEC);
    dupfd2_check(fd, F_DUPFD,         0,  0);

    DEVSHELL_CMD_ASSERT(dup(saved_stdin) == 0);
    close(saved_stdin);
    close(fd);
    return 0;
}

static void
dup1_check(const char *what, int fd, int rc, int exp)
{
    const int res = rc < 0 ? -errno : rc;

    printf("%s, fd %d: %d, expected: %d\n", what, fd, res, exp);
    DEVSHELL_CMD_ASSERT(res == exp);
}

/*
 * dup2() of a handle onto itself does nothing and returns it, if it is open.
 * dup3() fails with EINVAL instead: with the raw system call, as the dup3() of
 * libc might not make it at all.
 */
int cmd_dup1(int argc, char **argv)
{
    int fd;

    fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    DEVSHELL_CMD_ASSERT(fd > 0);

    printf("An open handle\n");
    dup1_check("dup2()", fd, dup2(fd, fd), fd);
    dup1_check("dup3()", fd, syscall(SYS_dup3, fd, fd, 0), -EINVAL);

    /* It is still there, with its flags */
    DEVSHELL_CMD_ASSERT(raw_fcntl(fd, F_GETFD, 0) == FD_CLOEXEC);
    close(fd);

    /* The one that dup() would return, too */
    printf("A closed handle\n");
    dup1_check("dup()",  fd, dup(fd), -EBADF);
    dup1_check("dup2()", fd, dup2(fd, fd), -EBADF);
    dup1_check("dup3()", fd, syscall(SYS_dup3, fd, fd, 0), -EINVAL);

    printf("Not a handle\n");
    dup1_check("dup2()", -1, dup2(-1, -1), -EBADF);
    dup1_check("dup3()", -1, syscall(SYS_dup3, -1, -1, 0), -EINVAL);
    return 0;
}

static void
fcntl1_expect_failure(int fd, int cmd, int err)
{
    int rc;

    errno = 0;
    rc = fcntl(fd, cmd, 0);
    printf("fcntl(%d, %d, 0): %d, errno: %d, expected: -1, %d\n",
           fd, cmd, rc, errno, err);

    DEVSHELL_CMD_ASSERT(rc == -1);
    DEVSHELL_CMD_ASSERT(errno == err);
}

/*
 * A command that fcntl() does not know fails with EINVAL. On Tilck, that is
 * also the case of the commands of Linux that it does not implement: the
 * callers must not take them for done.
 */
int cmd_fcntl1(int argc, char **argv)
{
    static const int not_on_tilck[] = {
        F_SETOWN, F_GETOWN_EX, F_SETSIG, F_GETSIG, F_SETLEASE, F_GETLEASE,
        F_NOTIFY, F_SETPIPE_SZ, F_GETPIPE_SZ, F_ADD_SEALS, F_GET_SEALS,
    };

    int rc, pipefd[2];

    rc = pipe(pipefd);
    DEVSHELL_CMD_ASSERT(rc == 0);

    fcntl1_expect_failure(pipefd[0], 9999, EINVAL);
    fcntl1_expect_failure(pipefd[0], -1, EINVAL);

    if (running_on_tilck()) {
        for (int i = 0; i < ARRAY_SIZE(not_on_tilck); i++)
            fcntl1_expect_failure(pipefd[0], not_on_tilck[i], EINVAL);
    }

    close(pipefd[0]);
    close(pipefd[1]);
    fcntl1_expect_failure(pipefd[0], 9999, EBADF);
    return 0;
}

/*
 * FD_CLOEXEC is the only flag of a handle: F_SETFD takes any value, and only
 * that bit of it is what F_GETFD returns.
 */
int cmd_fcntl2(int argc, char **argv)
{
    static const int values[] = {
        0, FD_CLOEXEC, 2, 3, 0xffff, 0xfffe, 0x10001, O_CLOEXEC, -1, -2,
    };

    int fd, rc, got, exp, wrong = 0;

    fd = open("/dev/null", O_RDONLY);
    DEVSHELL_CMD_ASSERT(fd > 0);

    for (int i = 0; i < ARRAY_SIZE(values); i++) {

        rc = raw_fcntl(fd, F_SETFD, values[i]);
        DEVSHELL_CMD_ASSERT(rc == 0);

        got = raw_fcntl(fd, F_GETFD, 0);
        exp = values[i] & FD_CLOEXEC;
        printf("F_SETFD %#x: F_GETFD %#x, expected: %#x\n",
               values[i], got, exp);

        if (got != exp)
            wrong++;
    }

    close(fd);
    return wrong != 0;
}

static void
rename1_check_file(const char *path)
{
    char buf[8];
    struct stat st;
    int fd, rc;

    rc = stat(path, &st);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(st.st_nlink == 2);

    fd = open(path, O_RDONLY);
    DEVSHELL_CMD_ASSERT(fd > 0);

    rc = read(fd, buf, sizeof(buf));
    DEVSHELL_CMD_ASSERT(rc == 4);
    DEVSHELL_CMD_ASSERT(memcmp(buf, "data", 4) == 0);
    close(fd);
}

/*
 * rename() of a file onto itself, or onto another hard link of the same file,
 * does nothing and succeeds.
 */
int cmd_rename1(int argc, char **argv)
{
    int fd, rc;

    fd = open("/tmp/rn1_a", O_CREAT | O_WRONLY, 0644);
    DEVSHELL_CMD_ASSERT(fd > 0);

    rc = write(fd, "data", 4);
    DEVSHELL_CMD_ASSERT(rc == 4);
    close(fd);

    rc = link("/tmp/rn1_a", "/tmp/rn1_b");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = rename("/tmp/rn1_a", "/tmp/rn1_a");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = rename("/tmp/rn1_a", "/tmp/rn1_b");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rename1_check_file("/tmp/rn1_a");
    rename1_check_file("/tmp/rn1_b");

    rc = unlink("/tmp/rn1_a");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = unlink("/tmp/rn1_b");
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/*
 * Move a directory to another parent: its ".." has to follow it, and the link
 * counts of the old and the new parent have to change accordingly.
 */
int cmd_rename2(int argc, char **argv)
{
    struct stat st_a, st_b, st_dotdot;
    int rc;

    rc = mkdir("/tmp/rn2_a", 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = mkdir("/tmp/rn2_a/d", 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = mkdir("/tmp/rn2_b", 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = rename("/tmp/rn2_a/d", "/tmp/rn2_b/d");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = stat("/tmp/rn2_a", &st_a);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(st_a.st_nlink == 2);

    rc = stat("/tmp/rn2_b", &st_b);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(st_b.st_nlink == 3);

    rc = stat("/tmp/rn2_b/d/..", &st_dotdot);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(st_dotdot.st_ino == st_b.st_ino);

    rc = rmdir("/tmp/rn2_b/d");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = rmdir("/tmp/rn2_b");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = rmdir("/tmp/rn2_a");
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/*
 * A directory cannot be moved inside itself, nor inside one of its
 * descendants: rename() fails with EINVAL and changes nothing.
 */
int cmd_rename3(int argc, char **argv)
{
    struct stat st;
    int rc;

    rc = mkdir("/tmp/rn3", 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = mkdir("/tmp/rn3/d", 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = rename("/tmp/rn3", "/tmp/rn3/x");
    DEVSHELL_CMD_ASSERT(rc < 0);
    DEVSHELL_CMD_ASSERT(errno == EINVAL);

    rc = rename("/tmp/rn3", "/tmp/rn3/d/x");
    DEVSHELL_CMD_ASSERT(rc < 0);
    DEVSHELL_CMD_ASSERT(errno == EINVAL);

    rc = rename("/tmp/rn3", "/tmp/rn3/d");
    DEVSHELL_CMD_ASSERT(rc < 0);
    DEVSHELL_CMD_ASSERT(errno == EINVAL);

    rc = stat("/tmp/rn3/d", &st);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = rmdir("/tmp/rn3/d");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = rmdir("/tmp/rn3");
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/*
 * rename() onto an existing directory named with trailing slashes replaces
 * that directory, which keeps its name without the slashes.
 */
int cmd_rename4(int argc, char **argv)
{
    struct stat st;
    int rc;

    rc = mkdir("/tmp/rn4_src", 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = mkdir("/tmp/rn4_dst", 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = rename("/tmp/rn4_src", "/tmp/rn4_dst//");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = stat("/tmp/rn4_dst", &st);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(S_ISDIR(st.st_mode));

    rc = stat("/tmp/rn4_src", &st);
    DEVSHELL_CMD_ASSERT(rc < 0);
    DEVSHELL_CMD_ASSERT(errno == ENOENT);

    rc = rmdir("/tmp/rn4_dst");
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/*
 * rename() can replace a directory only with a directory, and a non-directory
 * only with a non-directory: otherwise, it fails and changes nothing.
 */
int cmd_rename5(int argc, char **argv)
{
    char buf[8];
    struct stat st;
    int fd, rc;

    rc = mkdir("/tmp/rn5_dir", 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    fd = open("/tmp/rn5_file", O_CREAT | O_WRONLY, 0644);
    DEVSHELL_CMD_ASSERT(fd > 0);

    rc = write(fd, "data", 4);
    DEVSHELL_CMD_ASSERT(rc == 4);
    close(fd);

    rc = rename("/tmp/rn5_dir", "/tmp/rn5_file");
    DEVSHELL_CMD_ASSERT(rc < 0);
    DEVSHELL_CMD_ASSERT(errno == ENOTDIR);

    rc = rename("/tmp/rn5_file", "/tmp/rn5_dir");
    DEVSHELL_CMD_ASSERT(rc < 0);
    DEVSHELL_CMD_ASSERT(errno == EISDIR);

    rc = stat("/tmp/rn5_dir", &st);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(S_ISDIR(st.st_mode));

    fd = open("/tmp/rn5_file", O_RDONLY);
    DEVSHELL_CMD_ASSERT(fd > 0);

    rc = read(fd, buf, sizeof(buf));
    DEVSHELL_CMD_ASSERT(rc == 4);
    DEVSHELL_CMD_ASSERT(memcmp(buf, "data", 4) == 0);
    close(fd);

    rc = unlink("/tmp/rn5_file");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = rmdir("/tmp/rn5_dir");
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/*
 * rename() of a path whose last component is "." or "..", or onto such a path,
 * fails with EBUSY, as on Linux, and changes nothing.
 */
int cmd_rename6(int argc, char **argv)
{
    struct stat st;
    int rc;

    rc = mkdir("/tmp/rn6", 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = mkdir("/tmp/rn6/d", 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = mkdir("/tmp/rn6/d/sub", 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = mkdir("/tmp/rn6/e", 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = rename("/tmp/rn6/d/.", "/tmp/rn6/x");
    DEVSHELL_CMD_ASSERT(rc < 0);
    DEVSHELL_CMD_ASSERT(errno == EBUSY);

    rc = rename("/tmp/rn6/d/sub/..", "/tmp/rn6/x");
    DEVSHELL_CMD_ASSERT(rc < 0);
    DEVSHELL_CMD_ASSERT(errno == EBUSY);

    rc = rename("/tmp/rn6/e", "/tmp/rn6/d/sub/.");
    DEVSHELL_CMD_ASSERT(rc < 0);
    DEVSHELL_CMD_ASSERT(errno == EBUSY);

    rc = rename("/tmp/rn6/e", "/tmp/rn6/d/sub/..");
    DEVSHELL_CMD_ASSERT(rc < 0);
    DEVSHELL_CMD_ASSERT(errno == EBUSY);

    rc = stat("/tmp/rn6/x", &st);
    DEVSHELL_CMD_ASSERT(rc < 0);

    rc = rmdir("/tmp/rn6/e");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = rmdir("/tmp/rn6/d/sub");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = rmdir("/tmp/rn6/d");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = rmdir("/tmp/rn6");
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

/* rename() of the root of a file system, or onto it, fails with EBUSY */
int cmd_rename7(int argc, char **argv)
{
    int rc;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    rc = mkdir("/tmp/rn7", 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = rename("/", "/tmp/rn7/x");
    DEVSHELL_CMD_ASSERT(rc < 0);
    DEVSHELL_CMD_ASSERT(errno == EBUSY);

    rc = rename("/tmp/rn7", "/");
    DEVSHELL_CMD_ASSERT(rc < 0);
    DEVSHELL_CMD_ASSERT(errno == EBUSY);

    rc = rmdir("/tmp/rn7");
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

static void
rename8_expect_failure(const char *oldpath, const char *newpath, int err)
{
    int rc;

    printf("rename(\"%s\", \"%s\")\n", oldpath, newpath);
    rc = rename(oldpath, newpath);
    DEVSHELL_CMD_ASSERT(rc < 0);
    DEVSHELL_CMD_ASSERT(errno == err);
}

/*
 * A mount point named from the file system it is mounted on, like /dev, is in
 * use: rename() neither moves it nor replaces it, and fails with EBUSY, as on
 * Linux, once the types of the two paths match. With a path on a third file
 * system, it fails with EXDEV.
 */
int cmd_rename8(int argc, char **argv)
{
    struct stat st;
    int fd, rc;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    rc = mkdir("/tmp/rn8_d", 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    fd = open("/tmp/rn8_f", O_CREAT | O_WRONLY, 0644);
    DEVSHELL_CMD_ASSERT(fd > 0);
    close(fd);

    rename8_expect_failure("/dev",       "/tmp/rn8_x",    EBUSY);
    rename8_expect_failure("/dev/",      "/tmp/rn8_x",    EBUSY);
    rename8_expect_failure("/dev",       "/tmp/rn8_d",    EBUSY);
    rename8_expect_failure("/tmp/rn8_d", "/dev",          EBUSY);
    rename8_expect_failure("/dev",       "/tmp/rn8_f",    ENOTDIR);
    rename8_expect_failure("/tmp/rn8_f", "/dev",          EISDIR);
    rename8_expect_failure("/dev",       "/initrd/rn8_x", EXDEV);

    rc = stat("/dev", &st);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(S_ISDIR(st.st_mode));

    rc = stat("/tmp/rn8_x", &st);
    DEVSHELL_CMD_ASSERT(rc < 0);

    rc = unlink("/tmp/rn8_f");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = rmdir("/tmp/rn8_d");
    DEVSHELL_CMD_ASSERT(rc == 0);
    return 0;
}

#define INITRD_X    "/initrd/rn9_x"       /* nothing      */
#define INITRD_F    "/initrd/bin/init"    /* a file       */
#define INITRD_D    "/initrd/etc"         /* a directory  */

/*
 * rename() and link() where a path is a mount point, or is in a file system
 * other than the root one: as measured on Linux, with a tmpfs on "/", one on
 * "/dev" and a read-only one on "/initrd", in a mount namespace.
 */
static const struct {

    const char *oldpath;
    const char *newpath;
    int rename_res;         /* 0 or the errno */
    int link_res;           /* 0 or the errno */

} rename9_cases[] = {

    { "/dev",        "/dev",            0,       EEXIST  },
    { "/dev",        "/dev/",           0,       EEXIST  },
    { "/dev/",       "/dev",            0,       EEXIST  },
    { "/dev",        "/dev/.",          EXDEV,   EEXIST  },
    { "/dev",        "/dev/rn9_x",      EXDEV,   EPERM   },
    { "/dev",        "/dev/rn9_x/",     EXDEV,   ENOENT  },
    { "/dev",        "/dev/null",       EXDEV,   EEXIST  },
    { "/dev",        "/",               EBUSY,   EEXIST  },
    { "/dev",        "/initrd",         EBUSY,   EEXIST  },
    { "/dev",        "/initrd/rn9_x",   EXDEV,   EROFS   },
    { "/dev",        "/tmp/rn9_x",      EBUSY,   EXDEV   },
    { "/dev",        "/tmp/rn9_d",      EBUSY,   EEXIST  },
    { "/dev/.",      "/dev",            EXDEV,   EEXIST  },
    { "/dev/.",      "/dev/rn9_x",      EBUSY,   EPERM   },
    { "/dev/null",   "/dev",            EXDEV,   EEXIST  },
    { "/dev/null",   "/tmp/rn9_x",      EXDEV,   EXDEV   },
    { "/",           "/dev",            EBUSY,   EEXIST  },
    { "/initrd",     "/initrd",         0,       EEXIST  },
    { "/initrd",     "/initrd/rn9_x",   EXDEV,   EROFS   },
    { "/tmp/rn9_f",  "/dev",            EISDIR,  EEXIST  },
    { "/tmp/rn9_f",  "/dev/",           ENOTDIR, EEXIST  },
    { "/tmp/rn9_f",  "/dev/.",          EXDEV,   EEXIST  },
    { "/tmp/rn9_f",  "/dev/rn9_x",      EXDEV,   EXDEV   },
    { "/tmp/rn9_f",  "/dev/rn9_x/",     EXDEV,   ENOENT  },
    { "/tmp/rn9_f",  "/dev/null",       EXDEV,   EEXIST  },
    { "/tmp/rn9_f",  "/initrd/rn9_x",   EXDEV,   EROFS   },
    { "/tmp/rn9_d",  "/dev",            EBUSY,   EEXIST  },
    { "/tmp/rn9_d",  "/dev/rn9_x",      EXDEV,   EXDEV   },
    { "/tmp/rn9_d",  "/tmp/rn9_f",      ENOTDIR, EEXIST  },

    /* The ".." of the root of a mounted fs is in that fs, not in the host */
    { "/dev/..",     "/tmp/rn9_x",      EXDEV,   EPERM   },
    { "/dev/../",    "/tmp/rn9_x",      EXDEV,   EPERM   },
    { "/dev/..",     "/dev",            EXDEV,   EEXIST  },
    { "/dev/..",     "/initrd/..",      EXDEV,   EEXIST  },
    { "/dev/..",     "/dev/rn9_x",      EBUSY,   EXDEV   },
    { "/dev/..",     "/dev/null",       EBUSY,   EEXIST  },
    { "/dev/..",     "/dev/..",         EBUSY,   EEXIST  },
    { "/dev/../..",  "/tmp/rn9_x",      EBUSY,   EPERM   },
    { "/dev/../..",  "/dev/rn9_x",      EXDEV,   EXDEV   },
    { "/dev/null",   "/dev/..",         EBUSY,   EEXIST  },
    { "/tmp/rn9_f",  "/dev/..",         EXDEV,   EEXIST  },
    { "/tmp/rn9_f",  "/dev/../..",      EBUSY,   EEXIST  },

    /* No old path: for rename(), the errors of the new path come first */
    { "/tmp/rn9_x",  "/tmp/rn9_y",      ENOENT,  ENOENT  },
    { "/tmp/rn9_x",  "/tmp/rn9_f",      ENOENT,  ENOENT  },
    { "/tmp/rn9_x",  "/tmp/rn9_f/y",    ENOTDIR, ENOENT  },
    { "/tmp/rn9_x",  "/tmp/.",          EBUSY,   ENOENT  },
    { "/tmp/rn9_x",  "/dev",            ENOENT,  ENOENT  },
    { "/tmp/rn9_x",  "/dev/..",         EXDEV,   ENOENT  },
    { "/tmp/rn9_x",  "/dev/rn9_x",      EXDEV,   ENOENT  },
    { "/tmp/rn9_x",  "/dev/null",       EXDEV,   ENOENT  },
    { "/tmp/rn9_x",  "/initrd/rn9_x",   EXDEV,   ENOENT  },
    { "/dev/rn9_x",  "/dev/rn9_x",      ENOENT,  ENOENT  },
    { "/dev/rn9_x",  "/dev/..",         EBUSY,   ENOENT  },
    { "/dev/rn9_x",  "/dev",            EXDEV,   ENOENT  },
    { "/dev/rn9_x",  "/tmp/rn9_x",      EXDEV,   ENOENT  },

    /* "/" is in use: for rename(), that comes before the missing old path */
    { "/tmp/rn9_x",  "/",               EBUSY,   ENOENT  },
    { "/tmp/rn9_x/", "/",               EBUSY,   ENOENT  },
    { "/rn9_x",      "/",               EBUSY,   ENOENT  },
    { "/dev/rn9_x",  "/",               EXDEV,   ENOENT  },
    { "/tmp/rn9_f",  "/",               EBUSY,   EEXIST  },
    { "/tmp/rn9_d",  "//",              EBUSY,   EEXIST  },
    { "/",           "/",               EBUSY,   EEXIST  },
    { "/",           "/tmp/rn9_x",      EBUSY,   EPERM   },
    { "/",           "/initrd/rn9_x",   EXDEV,   EROFS   },

    /* In a read-only fs, only EXDEV and EBUSY come before EROFS */
    { INITRD_X,      "/initrd/rn9_y",   EROFS,   ENOENT  },
    { INITRD_X,      INITRD_X,          EROFS,   ENOENT  },
    { INITRD_X "/",  "/initrd/rn9_y",   EROFS,   ENOENT  },
    { INITRD_X,      INITRD_D,          EROFS,   ENOENT  },
    { INITRD_X,      INITRD_F,          EROFS,   ENOENT  },
    { INITRD_X,      INITRD_F "/y",     ENOTDIR, ENOENT  },
    { INITRD_X,      "/initrd/.",       EBUSY,   ENOENT  },
    { INITRD_X,      "/initrd",         EXDEV,   ENOENT  },
    { INITRD_F,      INITRD_X,          EROFS,   EROFS   },
    { INITRD_F,      INITRD_F,          EROFS,   EEXIST  },
    { INITRD_F,      INITRD_D,          EROFS,   EEXIST  },
    { INITRD_F "/",  INITRD_X,          EROFS,   ENOTDIR },
    { INITRD_F,      INITRD_X "/",      EROFS,   ENOENT  },
    { INITRD_F,      INITRD_D "/.",     EBUSY,   EEXIST  },
    { INITRD_F,      "/tmp/rn9_x",      EXDEV,   EXDEV   },
    { INITRD_D,      INITRD_X,          EROFS,   EROFS   },
    { INITRD_D,      INITRD_F,          EROFS,   EEXIST  },
    { INITRD_D,      INITRD_D "/x",     EROFS,   EROFS   },
    { INITRD_D "/.", INITRD_X,          EBUSY,   EROFS   },

    /* Twice the same file, in a fs that has no rename operation on Tilck */
    { "/dev/null",   "/dev/null",       0,       EEXIST  },
    { "/dev/null",   "/dev//./null",    0,       EEXIST  },
    { "/dev/null/",  "/dev/null",       ENOTDIR, ENOTDIR },
    { "/dev/null",   "/dev/null/",      ENOTDIR, EEXIST  },
    { "/dev/null",   "/dev/rn9_x/",     ENOTDIR, ENOENT  },
};

static int
rename9_check(const char *op, int i, int rc, int exp_res)
{
    const int res = rc < 0 ? errno : 0;

    if (res == exp_res)
        return 0;

    printf("%s(\"%s\", \"%s\"): %d (%s), expected %d (%s)\n",
           op, rename9_cases[i].oldpath, rename9_cases[i].newpath,
           res, strerror(res), exp_res, strerror(exp_res));

    return 1;
}

/*
 * rename() compares the file systems of the two entries: that of a mount point
 * is its host. For link(), a new path that exists is an error before that.
 */
int cmd_rename9(int argc, char **argv)
{
    int fd, rc, failures = 0;

    if (!running_on_tilck()) {
        not_on_tilck_message();
        return 0;
    }

    rc = mkdir("/tmp/rn9_d", 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    fd = open("/tmp/rn9_f", O_CREAT | O_WRONLY, 0644);
    DEVSHELL_CMD_ASSERT(fd > 0);
    close(fd);

    for (int i = 0; i < ARRAY_SIZE(rename9_cases); i++) {

        rc = rename(rename9_cases[i].oldpath, rename9_cases[i].newpath);
        failures += rename9_check("rename", i, rc, rename9_cases[i].rename_res);

        rc = link(rename9_cases[i].oldpath, rename9_cases[i].newpath);
        failures += rename9_check("link", i, rc, rename9_cases[i].link_res);
    }

    rc = unlink("/tmp/rn9_f");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = rmdir("/tmp/rn9_d");
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(failures == 0);
    return 0;
}

#define OD1_DIR "/tmp/opendir1"

static const int opendir1_flags[4] = {
    O_RDONLY | O_DIRECTORY,
    O_WRONLY | O_DIRECTORY,
    O_RDONLY | O_DIRECTORY | O_NOFOLLOW,
    O_RDONLY | O_DIRECTORY | O_CREAT,
};

/*
 * open() with O_DIRECTORY and the flags above, on a path in OD1_DIR: "f" is a
 * file, "d" a directory, "sf" and "sd" are symlinks to them, "sx" a dangling
 * one and "x" does not exist. The results are those of Linux, 0 or the errno.
 */
static const struct {

    const char *name;
    int res[4];

} opendir1_cases[] = {

    /*              RDONLY   WRONLY   NOFOLLOW  CREAT  */
    { "x",        { ENOENT,  ENOENT,  ENOENT,   EINVAL } },
    { "x/",       { ENOENT,  ENOENT,  ENOENT,   EINVAL } },
    { "x/y",      { ENOENT,  ENOENT,  ENOENT,   EINVAL } },
    { "f",        { ENOTDIR, ENOTDIR, ENOTDIR,  EINVAL } },
    { "f/",       { ENOTDIR, ENOTDIR, ENOTDIR,  EINVAL } },
    { "f/y",      { ENOTDIR, ENOTDIR, ENOTDIR,  EINVAL } },
    { "d",        { 0,       EISDIR,  0,        EINVAL } },
    { "d/",       { 0,       EISDIR,  0,        EINVAL } },
    { "d/y",      { ENOENT,  ENOENT,  ENOENT,   EINVAL } },
    { "sf",       { ENOTDIR, ENOTDIR, ENOTDIR,  EINVAL } },
    { "sd",       { 0,       EISDIR,  ENOTDIR,  EINVAL } },
    { "sd/",      { 0,       EISDIR,  0,        EINVAL } },
    { "sx",       { ENOENT,  ENOENT,  ENOTDIR,  EINVAL } },
    { "sx/",      { ENOENT,  ENOENT,  ENOENT,   EINVAL } },
};

/* open() with O_DIRECTORY, on what exists and on what does not */
int cmd_opendir1(int argc, char **argv)
{
    int fd, rc, res, failures = 0;
    char path[64];

    rc = mkdir(OD1_DIR, 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = mkdir(OD1_DIR "/d", 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    fd = open(OD1_DIR "/f", O_CREAT | O_WRONLY, 0644);
    DEVSHELL_CMD_ASSERT(fd > 0);
    close(fd);

    rc = symlink("f", OD1_DIR "/sf");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = symlink("d", OD1_DIR "/sd");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = symlink("x", OD1_DIR "/sx");
    DEVSHELL_CMD_ASSERT(rc == 0);

    for (int i = 0; i < ARRAY_SIZE(opendir1_cases); i++) {

        snprintf(path, sizeof(path), OD1_DIR "/%s", opendir1_cases[i].name);

        for (int j = 0; j < ARRAY_SIZE(opendir1_flags); j++) {

            const int exp_res = opendir1_cases[i].res[j];

            fd = open(path, opendir1_flags[j], 0755);
            res = fd < 0 ? errno : 0;

            if (fd >= 0)
                close(fd);

            if (res == exp_res)
                continue;

            printf("open(\"%s\", %#x): %d (%s), expected %d (%s)\n",
                   path, opendir1_flags[j], res, strerror(res),
                   exp_res, strerror(exp_res));

            failures++;
        }
    }

    rc = unlink(OD1_DIR "/sx");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = unlink(OD1_DIR "/sd");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = unlink(OD1_DIR "/sf");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = unlink(OD1_DIR "/f");
    DEVSHELL_CMD_ASSERT(rc == 0);

    rc = rmdir(OD1_DIR "/d");
    DEVSHELL_CMD_ASSERT(rc == 0);

    /* Nothing else is there: no call created anything */
    rc = rmdir(OD1_DIR);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(failures == 0);
    return 0;
}

#define OD2_DIR "/tmp/opendir2"

/* open() of a directory that exists: the results are those of Linux */
static const struct {

    int flags;
    int res;                /* 0 or the errno */

} opendir2_cases[] = {

    { O_RDONLY,                       0      },
    { O_RDONLY | O_NOFOLLOW,          0      },
    { O_RDONLY | O_TRUNC,             EISDIR },
    { O_WRONLY,                       EISDIR },
    { O_WRONLY | O_TRUNC,             EISDIR },
    { O_RDWR,                         EISDIR },
    { O_RDONLY | O_CREAT,             EISDIR },
    { O_RDONLY | O_CREAT | O_TRUNC,   EISDIR },
    { O_WRONLY | O_CREAT,             EISDIR },
    { O_WRONLY | O_CREAT | O_TRUNC,   EISDIR },
    { O_RDWR   | O_CREAT,             EISDIR },
    { O_RDONLY | O_CREAT | O_EXCL,    EEXIST },
    { O_WRONLY | O_CREAT | O_EXCL,    EEXIST },
};

/* Returns the number of the wrong results */
static int
opendir2_check(const char *path)
{
    int fd, res, failures = 0;

    for (int i = 0; i < ARRAY_SIZE(opendir2_cases); i++) {

        fd = open(path, opendir2_cases[i].flags, 0644);
        res = fd < 0 ? errno : 0;

        if (fd >= 0)
            close(fd);

        if (res == opendir2_cases[i].res)
            continue;

        printf("open(\"%s\", %#x): %d (%s), expected %d (%s)\n",
               path, opendir2_cases[i].flags, res, strerror(res),
               opendir2_cases[i].res, strerror(opendir2_cases[i].res));

        failures++;
    }

    return failures;
}

/*
 * A directory can be opened only for reading, and not with O_CREAT: on any file
 * system, also a read-only one, and whatever its permission bits are.
 */
int cmd_opendir2(int argc, char **argv)
{
    int rc, failures = 0;

    rc = mkdir(OD2_DIR, 0755);
    DEVSHELL_CMD_ASSERT(rc == 0);

    failures += opendir2_check(OD2_DIR);
    failures += opendir2_check(OD2_DIR "/.");

    /* The slashes after "." and "..", unlike those after a name, are nothing */
    failures += opendir2_check(OD2_DIR "/./");
    failures += opendir2_check(OD2_DIR "/..//");
    failures += opendir2_check("/");
    failures += opendir2_check("//");
    failures += opendir2_check("/.");
    failures += opendir2_check("/../");

    rc = chmod(OD2_DIR, 0555);
    DEVSHELL_CMD_ASSERT(rc == 0);

    failures += opendir2_check(OD2_DIR);
    failures += opendir2_check("/dev");
    failures += opendir2_check("/dev/.");

    if (running_on_tilck()) {
        /* The FAT partition, which is read-only */
        failures += opendir2_check("/initrd");
        failures += opendir2_check("/initrd/etc");
    }

    rc = rmdir(OD2_DIR);
    DEVSHELL_CMD_ASSERT(rc == 0);
    DEVSHELL_CMD_ASSERT(failures == 0);
    return 0;
}

#define GETFL1_FILE   "/tmp/getfl1"

/* open() with the flags `fl`: returns 1 if F_GETFL doesn't give `exp` then */
static int
getfl1_check(const char *path, int fl, int exp)
{
    int fd, res;

    fd = open(path, fl, 0644);
    DEVSHELL_CMD_ASSERT(fd >= 0);
    res = fcntl(fd, F_GETFL);
    close(fd);

    exp |= O_LARGEFILE; /* the C library adds it to the flags of any open() */

    if (res == exp)
        return 0;

    printf("open(\"%s\", %#o): F_GETFL: %#o, expected: %#o\n",
           path, fl, res, exp);
    return 1;
}

/*
 * F_GETFL returns the flags of the open file, and not the ones that were just
 * for the opening, nor the one that is of the descriptor, nor unknown ones.
 */
int cmd_getfl1(int argc, char **argv)
{
    static const int kept[] = {
        O_RDONLY, O_WRONLY, O_RDWR, O_APPEND, O_NONBLOCK, O_DSYNC, O_SYNC,
        O_DIRECT, O_NOFOLLOW, O_NOATIME,
    };

    static const int dropped[] = {
        O_CREAT | O_EXCL, O_CREAT, O_EXCL, O_NOCTTY, O_TRUNC, O_CLOEXEC,
        1 << 23, 1 << 30,
    };

    const int many = O_NOCTTY | O_CLOEXEC;
    int rc, wrong = 0;

    /* The first of them creates the file */
    for (int i = 0; i < ARRAY_SIZE(dropped); i++)
        wrong += getfl1_check(GETFL1_FILE, O_RDWR | dropped[i], O_RDWR);

    for (int i = 0; i < ARRAY_SIZE(kept); i++)
        wrong += getfl1_check(GETFL1_FILE, kept[i], kept[i]);

    wrong += getfl1_check("/tmp", O_DIRECTORY | O_CLOEXEC, O_DIRECTORY);
    wrong += getfl1_check("/dev/null", O_WRONLY | many, O_WRONLY);
    wrong += getfl1_check("/dev/null", O_NONBLOCK | many, O_NONBLOCK);

    rc = unlink(GETFL1_FILE);
    DEVSHELL_CMD_ASSERT(rc == 0);
    return wrong != 0;
}
