/* SPDX-License-Identifier: BSD-2-Clause */

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <functional>
#include <iostream>
#include <random>
#include <utility>

#include "vfs_test.h"
#include "mocking.h"

extern "C" {
    #include <tilck/kernel/kmalloc.h>
    #include <tilck/kernel/kmalloc_debug.h>
    #include <tilck/kernel/process_int.h>
    #include <tilck/kernel/fs/flock.h>
}

using namespace std;
using namespace testing;

class vfs_fat32 : public vfs_test_base {

protected:

    struct mnt_fs *fat_fs;
    size_t fatpart_size;

    void SetUp() override {

        vfs_test_base::SetUp();

        const char *buf = load_once_file(TEST_FATPART_FILE, &fatpart_size);
        fat_fs = fat_mount_ramdisk((void *) buf, fatpart_size, 0);
        ASSERT_TRUE(fat_fs != NULL);

        mp_init(fat_fs);
    }

    void TearDown() override {

        fat_umount_ramdisk(fat_fs);
        vfs_test_base::TearDown();
    }
};

TEST_F(vfs_fat32, read_content_of_longname_file)
{
    int r;
    char data[128] = {0};

    const char *file_path =
        "/testdir/This_is_a_file_with_a_veeeery_long_name.txt";

    fs_handle h = NULL;
    r = vfs_open(file_path, &h, 0, O_RDONLY);
    ASSERT_TRUE(r == 0);
    ASSERT_TRUE(h != NULL);
    ssize_t res = vfs_read(h, data, sizeof(data));
    vfs_close(h);

    EXPECT_GT(res, 0);
    ASSERT_STREQ("Content of file with a long name\n", data);
}

TEST_F(vfs_fat32, fseek)
{
    random_device rdev;
    const auto seed = rdev();
    default_random_engine engine(seed);
    lognormal_distribution<> dist(4.0, 3);
    off_t linux_lseek;
    off_t tilck_fseek;
    off_t linux_pos;
    off_t tilck_pos;

    cout << "[ INFO     ] random seed: " << seed << endl;

    int r;
    const char *fatpart_file_path = "/bigfile";
    const char *real_file_path = PROJ_BUILD_DIR "/test_sysroot/bigfile";

    int fd = open(real_file_path, O_RDONLY);

    size_t file_size = lseek(fd, 0, SEEK_END);

    fs_handle h = NULL;
    r = vfs_open(fatpart_file_path, &h, 0, O_RDONLY);
    ASSERT_TRUE(r == 0);
    ASSERT_TRUE(h != NULL);

    char buf_tilck[64];
    char buf_linux[64];

    linux_lseek = lseek(fd, file_size / 2, SEEK_SET);
    tilck_fseek = vfs_seek(h, file_size / 2, SEEK_SET);
    ASSERT_EQ(linux_lseek, tilck_fseek);

    off_t last_pos = lseek(fd, 0, SEEK_CUR);

    linux_pos = last_pos;
    tilck_pos = vfs_seek(h, 0, SEEK_CUR);
    ASSERT_EQ(linux_pos, tilck_pos);

    (void)last_pos;

    const int iters = 10000;

    for (int i = 0; i < iters; i++) {

        int saved_errno = 0;

        /* random file offset where to seek */
        off_t offset = (off_t) ( dist(engine) - dist(engine)/1.3 );

        linux_lseek = lseek(fd, offset, SEEK_CUR);

        if (linux_lseek < 0)
            saved_errno = errno;

        tilck_fseek = vfs_seek(h, offset, SEEK_CUR);

        linux_pos = lseek(fd, 0, SEEK_CUR);
        tilck_pos = vfs_seek(h, 0, SEEK_CUR);

        if (linux_lseek < 0) {

            /*
             * Linux syscalls return -ERRNO_VALUE in case something goes wrong,
             * while the glibc wrappers return -1 and set errno. Since we're
             * testing the value returned by the syscall in Tilck, we need to
             * revert that.
             */
            linux_lseek = -saved_errno;
        }

        ASSERT_EQ(tilck_fseek, linux_lseek)
            << "Offset: " << offset << endl
            << "Curr pos (glibc): " << linux_pos << endl
            << "Curr pos (tilck):  " << tilck_pos << endl;

        ASSERT_EQ(tilck_pos, linux_pos);

        memset(buf_linux, 0, sizeof(buf_linux));
        memset(buf_tilck, 0, sizeof(buf_tilck));

        ssize_t linux_read = read(fd, buf_linux, sizeof(buf_linux));
        ssize_t tilck_read = vfs_read(h, buf_tilck, sizeof(buf_tilck));

        ASSERT_EQ(tilck_read, linux_read);

        linux_pos = lseek(fd, 0, SEEK_CUR);
        tilck_pos = vfs_seek(h, 0, SEEK_CUR);

        ASSERT_EQ(tilck_pos, linux_pos);

        if (memcmp(buf_tilck, buf_linux, sizeof(buf_linux)) != 0) {

            cout << "Buffers differ. " << endl;
            cout << "Last offset: " << offset << endl;
            cout << "Curr pos: " << linux_pos << endl;
            cout << "read ret: " << linux_read << endl;

            test_dump_buf(buf_linux, "Linux buf:  ", 0, sizeof(buf_linux));
            test_dump_buf(buf_linux, "Tilck buf:  ", 0, sizeof(buf_linux));
            FAIL() << "memcmp failed";
        }

        last_pos = linux_pos;
    }

    vfs_close(h);
    close(fd);
}

/* pread() at any offset, among the reads, compared with the same on the host */
TEST_F(vfs_fat32, pread)
{
    const char *real_file_path = PROJ_BUILD_DIR "/test_sysroot/bigfile";
    const int fd = open(real_file_path, O_RDONLY);
    ASSERT_GE(fd, 0);

    random_device rdev;
    const auto seed = rdev();
    default_random_engine engine(seed);
    const offt fsize = lseek(fd, 0, SEEK_END);
    uniform_int_distribution<offt> off_dist(0, fsize + 1000);
    uniform_int_distribution<size_t> len_dist(0, 3000);
    vector<char> buf(3000), real(3000);
    fs_handle h = NULL;

    cout << "[ INFO     ] random seed: " << seed << endl;
    ASSERT_EQ(lseek(fd, 0, SEEK_SET), 0);
    ASSERT_EQ(vfs_open("/bigfile", &h, 0, O_RDONLY), 0);

    for (int i = 0; i < 2000; i++) {

        const offt off = off_dist(engine);
        const size_t len = len_dist(engine);
        const ssize_t expected = pread(fd, real.data(), len, off);

        ASSERT_EQ(vfs_pread(h, buf.data(), len, off), expected) << off;

        if (expected > 0) {
            ASSERT_EQ(memcmp(buf.data(), real.data(), expected), 0) << off;
        }

        /* The position of the handle does not move, and its reads go on */
        const ssize_t n = read(fd, real.data(), 400);

        ASSERT_EQ(vfs_read(h, buf.data(), 400), n);
        ASSERT_EQ(memcmp(buf.data(), real.data(), n), 0);
        ASSERT_EQ(vfs_seek(h, 0, SEEK_CUR), lseek(fd, 0, SEEK_CUR));
    }

    vfs_close(h);

    /* As on Linux, not on a directory */
    ASSERT_EQ(vfs_open("/testdir", &h, 0, O_RDONLY), 0);
    EXPECT_EQ(vfs_pread(h, buf.data(), 10, 0), -EISDIR);
    vfs_close(h);
    close(fd);
}

/*
 * A pread() has no lock, and a read() of another task can be in the middle of
 * its work: here, it has already changed the cluster in the handle, but not yet
 * its number. The pread() must not look there.
 */
TEST_F(vfs_fat32, pread_while_a_read_moves_the_handle)
{
    vector<char> first(200), other(200), buf(200);
    struct fatfs_handle *fh;
    fs_handle h = NULL;
    u32 clu;

    ASSERT_EQ(vfs_open("/bigfile", &h, 0, O_RDONLY), 0);
    fh = static_cast<struct fatfs_handle *>(h);

    ASSERT_EQ(vfs_read(h, first.data(), 200), 200);
    ASSERT_EQ(vfs_seek(h, 64 * KB, SEEK_SET), 64 * KB);
    ASSERT_EQ(vfs_read(h, other.data(), 200), 200);
    ASSERT_NE(first, other);

    clu = fh->chain.clu;
    ASSERT_GT(fh->chain.idx, 0u);
    fh->chain.idx = 0;

    ASSERT_EQ(vfs_pread(h, buf.data(), 200, 0), 200);
    EXPECT_EQ(buf, first);
    EXPECT_EQ(fh->chain.clu, clu);
    EXPECT_EQ(fh->chain.idx, 0u);
    vfs_close(h);
}

class vfs_ramfs : public vfs_test_base {

protected:
    struct mnt_fs *mnt_fs;

    void SetUp() override {

        vfs_test_base::SetUp();

        mnt_fs = ramfs_create();
        ASSERT_TRUE(mnt_fs != NULL);
        mp_init(mnt_fs);
    }

    void TearDown() override {

        // TODO: destroy ramfs
        vfs_test_base::TearDown();
    }

    /* Custom test helper functions */
    void create_file(const char *path, const string &text);
    void test_pread_pwrite_seek(bool fseek);
};

void vfs_ramfs::create_file(const char *path, const string &text)
{
    const ssize_t len = (ssize_t)text.size();
    fs_handle h;

    ASSERT_EQ(vfs_open(path, &h, O_CREAT | O_RDWR, 0644), 0);
    ASSERT_EQ(vfs_write(h, (void *)text.data(), text.size()), len);
    vfs_close(h);
}

TEST_F(vfs_ramfs, create_and_unlink_file)
{
    static const char my_data[] = "hello world";

    fs_handle h;
    int rc;
    char buf[32];

    rc = vfs_open("/file1", &h, O_CREAT | O_RDWR, 0644);
    ASSERT_EQ(rc, 0);

    rc = vfs_write(h, (void *)my_data, sizeof(my_data));
    ASSERT_EQ(rc, (int)sizeof(my_data));

    vfs_close(h);

    rc = vfs_open("/file1", &h, O_RDWR, 0644);
    ASSERT_EQ(rc, 0);

    rc = vfs_read(h, buf, sizeof(buf));
    ASSERT_EQ(rc, (int)sizeof(my_data));

    ASSERT_STREQ(buf, my_data);
    vfs_close(h);

    rc = vfs_unlink("/file1");
    ASSERT_EQ(rc, 0);

    rc = vfs_open("/file1", &h, O_RDWR, 0);
    ASSERT_EQ(rc, -ENOENT);
}

/* open(O_CREAT) through a symlink to a name missing on another file system */
TEST_F(vfs_ramfs, create_through_symlink_on_other_fs)
{
    struct mnt_fs *other_fs = ramfs_create();
    struct k_stat64 st;
    fs_handle h;

    ASSERT_TRUE(other_fs != nullptr);
    ASSERT_EQ(vfs_mkdir("/mnt", 0755), 0);
    ASSERT_EQ(mp_add(other_fs, "/mnt"), 0);
    ASSERT_EQ(vfs_symlink("/mnt/new", "/s"), 0);

    ASSERT_EQ(vfs_open("/s", &h, O_CREAT | O_EXCL | O_RDWR, 0644), -EEXIST);
    ASSERT_EQ(vfs_open("/s", &h, O_CREAT | O_RDWR, 0644), 0);
    ASSERT_TRUE(get_fs(h) == other_fs);
    vfs_close(h);

    ASSERT_EQ(vfs_stat64("/s", &st, false), 0);
    ASSERT_TRUE(S_ISLNK(st.st_mode));

    ASSERT_EQ(vfs_stat64("/mnt/new", &st, false), 0);
    ASSERT_TRUE(S_ISREG(st.st_mode));

    ASSERT_EQ(vfs_stat64("/mnt/s", &st, false), -ENOENT);
    ASSERT_EQ(vfs_unlink("/mnt/new"), 0);
    ASSERT_EQ(vfs_unlink("/s"), 0);
}

/* A mount that fails, for any reason, does not keep the host fs retained */
TEST_F(vfs_ramfs, failed_mount_releases_host_fs)
{
    struct mnt_fs *const fs1 = ramfs_create();
    struct mnt_fs *const fs2 = ramfs_create();
    struct mnt_fs *const fs3 = ramfs_create();
    int root_refs, fs1_refs;
    fs_handle h;

    ASSERT_TRUE(fs1 && fs2 && fs3);
    ASSERT_EQ(vfs_mkdir("/a", 0755), 0);
    ASSERT_EQ(vfs_mkdir("/b", 0755), 0);
    ASSERT_EQ(vfs_open("/f", &h, O_CREAT | O_RDWR, 0644), 0);
    vfs_close(h);

    ASSERT_EQ(mp_add(fs1, "/a"), 0);
    root_refs = get_ref_count(mnt_fs);

    ASSERT_EQ(mp_add(fs2, "/missing"), -ENOTDIR);
    EXPECT_EQ(get_ref_count(mnt_fs), root_refs);

    ASSERT_EQ(mp_add(fs2, "/f"), -ENOTDIR);
    EXPECT_EQ(get_ref_count(mnt_fs), root_refs);

    /* fs1 is mounted already */
    ASSERT_EQ(mp_add(fs1, "/b"), -EPERM);
    EXPECT_EQ(get_ref_count(mnt_fs), root_refs);

    /* "/a" leads to the root of fs1: the first mount there makes it busy */
    ASSERT_EQ(mp_add(fs2, "/a"), 0);
    fs1_refs = get_ref_count(fs1);

    ASSERT_EQ(mp_add(fs3, "/a"), -EBUSY);
    EXPECT_EQ(get_ref_count(fs1), fs1_refs);
    EXPECT_EQ(get_ref_count(mnt_fs), root_refs);
}

static size_t kernel_heaps_used_mem()
{
    struct debug_kmalloc_heap_info hi;
    size_t tot = 0;

    for (int i = 0; i < KMALLOC_HEAPS_COUNT; i++) {
        if (debug_kmalloc_get_heap_info(i, &hi))
            tot += hi.mem_allocated;
    }

    return tot;
}

/* The inode of a symlink with more names, and its target, go with the last */
TEST_F(vfs_ramfs, hard_links_to_symlink_leak_nothing)
{
    const string target(200, 'x');
    size_t used_mem = 0;

    for (int i = 0; i < 1000; i++) {

        ASSERT_EQ(vfs_symlink(target.c_str(), "/s1"), 0);
        ASSERT_EQ(vfs_link("/s1", "/s2"), 0);
        ASSERT_EQ(vfs_unlink(i % 2 ? "/s1" : "/s2"), 0);
        ASSERT_EQ(vfs_unlink(i % 2 ? "/s2" : "/s1"), 0);

        if (!i)
            used_mem = kernel_heaps_used_mem();
    }

    ASSERT_GT(used_mem, 0u);
    ASSERT_EQ(kernel_heaps_used_mem(), used_mem);
}

/* A symlink() that fails, for any reason, leaves nothing allocated */
TEST_F(vfs_ramfs, failed_symlink_leaks_nothing)
{
    const string target(200, 'x');
    const string too_long_name = "/" + string(250, 'n');
    const size_t used_mem = debug_kmalloc_get_used_mem();
    int rc, failures = 0;

    rc = vfs_symlink(target.c_str(), too_long_name.c_str());
    EXPECT_EQ(rc, -ENAMETOOLONG);
    EXPECT_EQ(debug_kmalloc_get_used_mem(), used_mem);

    if (!DEBUG_CHECKS)
        return; /* the allocations cannot be made to fail */

    /* Each allocation of symlink() fails in turn, until it succeeds */
    while (true) {

        debug_kmalloc_inject_fail(failures, 0 /* min_size */);

        if (!(rc = vfs_symlink(target.c_str(), "/s")))
            break;

        EXPECT_EQ(rc, -ENOSPC);
        EXPECT_EQ(debug_kmalloc_get_used_mem(), used_mem);
        failures++;
    }

    /* The failure is still armed, for the first allocation from now on */
    ASSERT_TRUE(kmalloc(1) == nullptr);

    /* The inode, its target and the entry */
    ASSERT_EQ(failures, 3);
    ASSERT_EQ(vfs_unlink("/s"), 0);
    ASSERT_EQ(debug_kmalloc_get_used_mem(), used_mem);
}

/* The same for mkdir(), which has added two entries to the new directory */
TEST_F(vfs_ramfs, failed_mkdir_leaks_nothing)
{
    const string too_long_name = "/" + string(250, 'n');
    const size_t used_mem = debug_kmalloc_get_used_mem();
    struct k_stat64 st;
    int rc, failures = 0;

    ASSERT_EQ(vfs_stat64("/", &st, true), 0);
    const auto root_nlink = st.st_nlink;

    rc = vfs_mkdir(too_long_name.c_str(), 0755);
    EXPECT_EQ(rc, -ENAMETOOLONG);
    EXPECT_EQ(debug_kmalloc_get_used_mem(), used_mem);

    ASSERT_EQ(vfs_stat64("/", &st, true), 0);
    EXPECT_EQ(st.st_nlink, root_nlink);

    if (!DEBUG_CHECKS)
        return; /* the allocations cannot be made to fail */

    /* Each allocation of mkdir() fails in turn, until it succeeds */
    while (true) {

        debug_kmalloc_inject_fail(failures, 0 /* min_size */);

        if (!(rc = vfs_mkdir("/d", 0755)))
            break;

        EXPECT_EQ(rc, -ENOSPC);
        EXPECT_EQ(debug_kmalloc_get_used_mem(), used_mem);

        ASSERT_EQ(vfs_stat64("/", &st, true), 0);
        EXPECT_EQ(st.st_nlink, root_nlink);
        failures++;
    }

    /* The failure is still armed, for the first allocation from now on */
    ASSERT_TRUE(kmalloc(1) == nullptr);

    /* The inode, its "." and "..", and the entry */
    ASSERT_EQ(failures, 4);
    ASSERT_EQ(vfs_rmdir("/d"), 0);
    ASSERT_EQ(debug_kmalloc_get_used_mem(), used_mem);
}

/*
 * Another task runs, once, as soon as `fs` is not locked anymore by who had it
 * locked in shared mode: that's what rename() and link() do between their two
 * paths.
 */
class task_after_shunlock {

    static task_after_shunlock *instance;

    struct mnt_fs *const fs;
    const struct fs_ops *const orig_ops;
    struct fs_ops ops;

    static void shunlock(struct mnt_fs *locked_fs) {

        instance->orig_ops->fs_shunlock(locked_fs);

        if (instance->other)
            exchange(instance->other, nullptr)();
    }

public:

    function<void()> other;

    explicit task_after_shunlock(struct mnt_fs *ramfs)
        : fs(ramfs), orig_ops(fs->fsops), ops(*orig_ops)
    {
        instance = this;
        ops.fs_shunlock = &shunlock;
        fs->fsops = &ops;
    }

    ~task_after_shunlock() {
        fs->fsops = orig_ops;
        instance = nullptr;
    }
};

task_after_shunlock *task_after_shunlock::instance;

/*
 * The last name of a file goes away while rename() or link() is between its two
 * paths. The file goes away with it, with its data, whatever happens next.
 */
TEST_F(vfs_ramfs, rename_or_link_of_a_file_just_unlinked_leaks_nothing)
{
    const struct {
        int (*func)(const char *, const char *);
        const char *newpath;
        int rc;
    } cases[] = {
        { &vfs_rename, "/new",         -ENOENT },
        { &vfs_rename, "/missing/new", -ENOENT },
        { &vfs_rename, "/mnt/new",     -EXDEV  },
        { &vfs_link,   "/new",         -ENOENT },
        { &vfs_link,   "/missing/new", -ENOENT },
        { &vfs_link,   "/mnt/new",     -EXDEV  },
    };

    const string data(3 * PAGE_SIZE, 'x');
    struct mnt_fs *const other_fs = ramfs_create();
    task_after_shunlock task(mnt_fs);
    fs_handle h;

    ASSERT_TRUE(other_fs != nullptr);
    ASSERT_EQ(vfs_mkdir("/mnt", 0755), 0);
    ASSERT_EQ(mp_add(other_fs, "/mnt"), 0);

    for (const auto &c : cases) {

        const size_t used_mem = debug_kmalloc_get_used_mem();

        ASSERT_EQ(vfs_mkdir("/d", 0755), 0);
        ASSERT_EQ(vfs_open("/d/f", &h, O_CREAT | O_RDWR, 0644), 0);
        ASSERT_EQ(vfs_write(h, (void *)data.data(), data.size()),
                  (ssize_t)data.size());
        vfs_close(h);

        /* The directory is in use, instead: it's there until the end */
        task.other = []() {
            EXPECT_EQ(vfs_unlink("/d/f"), 0);
            EXPECT_EQ(vfs_rmdir("/d"), -EBUSY);
        };

        EXPECT_EQ(c.func("/d/f", c.newpath), c.rc) << c.newpath;
        EXPECT_FALSE(task.other);
        EXPECT_EQ(vfs_rmdir("/d"), 0);
        EXPECT_EQ(debug_kmalloc_get_used_mem(), used_mem) << c.newpath;
    }
}

/*
 * The old path of link() leads to a directory, that goes away in the same
 * moment, and a file takes its name. It's not what the path leads to: with a
 * slash at its end, that's only a directory, and link() has refused it already.
 */
TEST_F(vfs_ramfs, link_of_a_directory_just_replaced_by_a_file)
{
    task_after_shunlock task(mnt_fs);
    struct k_stat64 st;
    fs_handle h;

    ASSERT_EQ(vfs_mkdir("/a", 0755), 0);

    task.other = [&]() {
        EXPECT_EQ(vfs_rmdir("/a"), 0);
        EXPECT_EQ(vfs_open("/a", &h, O_CREAT | O_RDWR, 0644), 0);
        vfs_close(h);
    };

    EXPECT_EQ(vfs_link("/a/", "/b"), -EPERM);
    EXPECT_FALSE(task.other);
    EXPECT_EQ(vfs_stat64("/b", &st, false), -ENOENT);
}

/*
 * Another file takes the name of the old one while rename() or link() is
 * between its two paths. The name is there the whole time, so they cannot fail:
 * they work on the new file. The old one goes away.
 */
TEST_F(vfs_ramfs, rename_or_link_of_a_file_just_replaced)
{
    int (*const funcs[])(const char *, const char *) = {
        &vfs_rename, &vfs_link,
    };

    task_after_shunlock task(mnt_fs);
    char buf[4] = {0};
    fs_handle h;

    for (const auto &func : funcs) {

        const size_t used_mem = debug_kmalloc_get_used_mem();

        create_file("/a", "old");
        create_file("/other", "new");
        task.other = []() { EXPECT_EQ(vfs_rename("/other", "/a"), 0); };

        ASSERT_EQ(func("/a", "/b"), 0);
        EXPECT_FALSE(task.other);

        ASSERT_EQ(vfs_open("/b", &h, O_RDONLY, 0), 0);
        EXPECT_EQ(vfs_read(h, buf, 3), 3);
        EXPECT_STREQ(buf, "new");
        vfs_close(h);

        EXPECT_EQ(vfs_unlink("/a"), func == &vfs_link ? 0 : -ENOENT);
        EXPECT_EQ(vfs_unlink("/b"), 0);
        EXPECT_EQ(debug_kmalloc_get_used_mem(), used_mem);
    }
}

/*
 * The same, when the new file is not of the type of the old one. What rename()
 * and link() can do with a file depends on its type: the new one counts.
 */
TEST_F(vfs_ramfs, rename_or_link_of_a_file_just_replaced_by_another_type)
{
    const struct {
        int (*func)(const char *, const char *);
        bool dir_first;         /* a file takes the place of a directory */
        const char *oldpath;
        const char *newpath;
        int rc;
    } cases[] = {
        { &vfs_rename, false, "/a",  "/new",  0        },
        { &vfs_rename, false, "/a/", "/new",  0        },
        { &vfs_rename, false, "/a",  "/file", -ENOTDIR },
        { &vfs_rename, false, "/a",  "/a/x",  -EINVAL  },
        { &vfs_link,   false, "/a",  "/new",  -EPERM   },
        { &vfs_rename, true,  "/a",  "/new",  0        },
        { &vfs_rename, true,  "/a/", "/new",  -ENOTDIR },
        { &vfs_rename, true,  "/a",  "/dir",  -EISDIR  },
    };

    const auto remove = [](const char *path) {
        return vfs_unlink(path) ? vfs_rmdir(path) : 0;
    };

    const size_t used_mem = debug_kmalloc_get_used_mem();
    task_after_shunlock task(mnt_fs);
    struct k_stat64 st;

    for (const auto &c : cases) {

        SCOPED_TRACE(string(c.oldpath) + " -> " + c.newpath);

        create_file("/file", "abc");
        create_file(c.dir_first ? "/other" : "/a", "abc");
        ASSERT_EQ(vfs_mkdir("/dir", 0755), 0);
        ASSERT_EQ(vfs_mkdir(c.dir_first ? "/a" : "/other", 0755), 0);

        task.other = [&]() {
            EXPECT_EQ(remove("/a"), 0);
            EXPECT_EQ(vfs_rename("/other", "/a"), 0);
        };

        EXPECT_EQ(c.func(c.oldpath, c.newpath), c.rc);
        EXPECT_FALSE(task.other);

        /* The new file has the new name, if that worked, or else the old one */
        ASSERT_EQ(vfs_stat64(c.rc ? "/a" : "/new", &st, false), 0);
        EXPECT_EQ(!!S_ISDIR(st.st_mode), !c.dir_first);
        EXPECT_EQ(remove(c.rc ? "/new" : "/a"), -ENOENT);

        EXPECT_EQ(remove(c.rc ? "/a" : "/new"), 0);
        EXPECT_EQ(remove("/file"), 0);
        EXPECT_EQ(remove("/dir"), 0);
        EXPECT_EQ(debug_kmalloc_get_used_mem(), used_mem);
    }
}

/* Where, in the close of a file, another task can run: see task_in_a_close */
enum close_point {

    CLOSE_FIRST_LOCK,     /* the close is about to take its first lock      */
    CLOSE_INODE_RELEASED, /* it has released the inode, with no lock at all */
    CLOSE_HANDLE_FREE,    /* it's done with the inode, and frees the handle */
};

/*
 * Another task runs, once, in the middle of the close of `h`, at the given
 * point. If the close doesn't have that point, the task doesn't run. It's
 * another thread of the same process: what the task that closes holds, or is
 * about to acquire, is not its own.
 */
class task_in_a_close : public KernelSingleton {

    static task_in_a_close *instance;

    struct mnt_fs *const fs;
    const struct fs_ops *const orig_ops;
    struct fs_ops ops;
    const fs_handle h;
    const close_point point;

    void at(close_point curr) {

        struct task *const closing = get_curr_task();
        struct task ti;

        if (!other || curr != point)
            return;

        memset((void *)&ti, 0, sizeof(ti));
        ti.tid = closing->tid + 1;
        ti.pi = closing->pi;
        ti.misc_buf = closing->misc_buf; /* the close does not use it */

        set_curr_task(&ti);
        exchange(other, nullptr)();
        set_curr_task(closing);
    }

    static int release_inode(struct mnt_fs *inode_fs, vfs_inode_ptr_t i) {
        const int rc = instance->orig_ops->release_inode(inode_fs, i);
        instance->at(CLOSE_INODE_RELEASED);
        return rc;
    }

public:

    function<void()> other;

    task_in_a_close(struct mnt_fs *ramfs, fs_handle handle, close_point p)
        : fs(ramfs), orig_ops(fs->fsops), ops(*orig_ops), h(handle), point(p)
    {
        instance = this;
        ops.release_inode = &release_inode;
        fs->fsops = &ops;
    }

    ~task_in_a_close() {
        fs->fsops = orig_ops;
        instance = nullptr;
    }

    void kmutex_lock(struct kmutex *m) override {
        at(CLOSE_FIRST_LOCK);
        KernelSingleton::kmutex_lock(m);
    }

    void general_kfree(void *ptr, size_t *size, u32 flags) override {

        if (ptr == h)
            at(CLOSE_HANDLE_FREE);

        KernelSingleton::general_kfree(ptr, size, flags);
    }
};

task_in_a_close *task_in_a_close::instance;

/*
 * A file loses its last name while the last of its handles is being closed. At
 * any point that happens, just one of the two tasks destroys the inode. The
 * same is true for a directory, but nobody can remove it while it's open.
 */
TEST_F(vfs_ramfs, last_close_and_last_name_removed_at_the_same_time)
{
    const struct {
        const char *what;
        int open_flags;
        int (*remove)();
    } cases[] = {
        { "unlink", O_CREAT | O_RDWR, []() { return vfs_unlink("/a"); }       },
        { "rename", O_CREAT | O_RDWR, []() { return vfs_rename("/b", "/a"); } },
        { "rmdir",  O_RDONLY,         []() { return vfs_rmdir("/a"); }        },
    };

    for (const auto &c : cases) {
        for (int p = CLOSE_FIRST_LOCK; p <= CLOSE_HANDLE_FREE; p++) {

            SCOPED_TRACE(string(c.what) + " at point " + to_string(p));

            const bool is_dir = !(c.open_flags & O_CREAT);
            const size_t used_mem = debug_kmalloc_get_used_mem();
            fs_handle h;
            int rc = 1;

            create_file("/b", "abc");

            if (is_dir)
                ASSERT_EQ(vfs_mkdir("/a", 0755), 0);
            else
                create_file("/a", "abc");

            ASSERT_EQ(vfs_open("/a", &h, c.open_flags, 0644), 0);

            {
                task_in_a_close task(mnt_fs, h, (close_point)p);
                task.other = [&]() { rc = c.remove(); };
                vfs_close(h);
            }

            /* The other task did not run, or the directory was still open */
            if (rc == 1 || (is_dir && rc == -EBUSY))
                rc = c.remove();

            /* Just one of the two is left: rename() gave "/b" the other name */
            EXPECT_EQ(rc, 0);
            EXPECT_NE(!vfs_unlink("/a"), !vfs_unlink("/b"));
            EXPECT_EQ(debug_kmalloc_get_used_mem(), used_mem);
        }
    }
}

/* Can the file be run as a program? Returns 0 or the error that execve() has */
static int try_run(const char *path)
{
    struct locked_file *lf;
    fs_handle h;
    int rc;

    EXPECT_EQ(vfs_open_exec(path, &h), 0);

    if (!(rc = acquire_subsys_flock_h(h, SUBSYS_PROCMGNT, &lf)))
        release_subsys_flock(lf);

    vfs_close(h);
    return rc;
}

/*
 * A file is removed while it's open to write, and then it's closed. At any
 * point of that, another task makes a new file, which can have the memory of
 * the old inode. Nobody is writing to the new one, so it can be run.
 */
TEST_F(vfs_ramfs, new_file_is_not_busy_while_a_removed_one_is_closed)
{
    for (int p = CLOSE_FIRST_LOCK; p <= CLOSE_HANDLE_FREE; p++) {

        SCOPED_TRACE("at point " + to_string(p));
        fs_handle h;

        ASSERT_EQ(vfs_open("/a", &h, O_CREAT | O_RDWR, 0755), 0);
        ASSERT_EQ(vfs_unlink("/a"), 0);

        {
            task_in_a_close task(mnt_fs, h, (close_point)p);

            task.other = [&]() {
                create_file("/b", "abc");
                EXPECT_EQ(vfs_chmod("/b", 0755), 0);
                EXPECT_EQ(try_run("/b"), 0);
            };

            vfs_close(h);

            if (task.other)
                continue;                  /* the close has no such point */
        }

        EXPECT_EQ(vfs_unlink("/b"), 0);
    }
}

void vfs_ramfs::test_pread_pwrite_seek(bool fseek)
{
    const off_t data_size = 2 * MB;
    const int iters = 10000;
    const char *const path = "/bigfile_random_data";
    constexpr size_t buf_size = 64;

    random_device rdev;
    const auto seed = rdev();
    default_random_engine engine(seed);
    lognormal_distribution<> off_dist(4.0, 3);
    uniform_int_distribution<uint8_t> data_dist(0, 255);
    uniform_int_distribution<uint8_t> op_dist(0, 1);

    fs_handle h;
    char buf[buf_size] = {0};
    vector<uint8_t> data;
    char *data_buf;
    off_t rc, curr_pos = 0;

    data.reserve(data_size);

    cout << "[ INFO     ] random seed: " << seed << endl;

    for (int i = 0; i < data_size; i++) {
        data.push_back(data_dist(engine));
    }

    ASSERT_EQ(data.size(), (size_t)data_size);
    data_buf = (char *)&data[0];

    rc = vfs_open(path, &h, O_CREAT | O_RDWR, 0644);
    ASSERT_EQ(rc, 0);

    auto clean_up = [&]() {

        if (h) {
            vfs_close(h);

            rc = vfs_unlink(path);
            ASSERT_EQ(rc, 0);

            rc = vfs_open(path, &h, O_RDWR, 0);
            ASSERT_EQ(rc, -ENOENT);
        }
    };

    {
        off_t written = 0;

        while (written < data_size) {

            rc = vfs_write(h, data_buf + written, data_size - written);

            if (rc <= 0) {
                clean_up();
                FAIL() << "initial vfs_write() failed with: " << rc;
            }

            written += rc;
        }
    }

    vfs_close(h);

    rc = vfs_open(path, &h, O_RDWR, 0644);
    ASSERT_EQ(rc, 0);

    for (int i = 0; i < iters; i++) {

        const uint8_t op = op_dist(engine);
        const off_t off = (off_t) ( off_dist(engine) - off_dist(engine)/1.3 );
        const off_t target_pos = off + curr_pos;

        if (target_pos < 0 || target_pos >= data_size) {
            i--;
            continue; /* invalid offset, re-try the iteration */
        }

        const off_t rem = data_size - target_pos;

        if (fseek) {

            /* Change the offset with a seek operation */
            off_t res = vfs_seek(h, off, SEEK_CUR);

            if (res < 0) {
                clean_up();
                FAIL() << "vfs_seek() failed with: " << res;
            }

            if (res != target_pos) {
                clean_up();
                ASSERT_EQ(res, target_pos);
            }

            if ((res = vfs_seek(h, 0, SEEK_CUR)) != target_pos) {
                clean_up();
                FAIL() << "pos(" << res << ") != target_pos("
                       << target_pos << ")";
            }

            if ((res = vfs_seek(h, target_pos, SEEK_SET)) != target_pos) {
                clean_up();
                FAIL() << "pos(" << res << ") != target_pos("
                       << target_pos << ")";
            }

            curr_pos = target_pos;
        }

        if (op == 0) {

            /* read */
            off_t to_read = min((off_t)sizeof(buf), rem);

            if (fseek) {
                rc = vfs_read(h, buf, to_read);
            } else {
                rc = vfs_pread(h, buf, to_read, target_pos);
            }

            if (rc < 0) {
                clean_up();
                FAIL() << "vfs_read() failed with: " << rc;
            }

            if (rc != to_read) {
                clean_up();
                ASSERT_EQ(rc, to_read);
            }

            /* Compare the data in the mem buffer with what we read from VFS */
            if (memcmp(data_buf + target_pos, buf, to_read) != 0) {
                clean_up();
                test_dump_buf(data_buf, "Expected: ", target_pos, to_read);
                test_dump_buf(buf,      "Read:     ", 0, to_read);
                FAIL() << "memcmp failed";
            }

            if (fseek)
                curr_pos += rc;

        } else {

            /* write */
            off_t to_write = min((off_t)sizeof(buf), rem);

            if (fseek) {
                rc = vfs_write(h, buf, to_write);
            } else {
                rc = vfs_pwrite(h, buf, to_write, target_pos);
            }

            if (rc < 0) {
                clean_up();
                FAIL() << "vfs_write() failed with: " << rc;
            }

            if (rc != to_write) {
                clean_up();
                ASSERT_EQ(rc, to_write);
            }

            /* Write the new data on the curr_pos in our mem buffer */
            memmove(data_buf + target_pos, buf, to_write);

            if (fseek)
                curr_pos += rc;
        }
    }

    clean_up();
}

TEST_F(vfs_ramfs, pread_pwrite)
{
    ASSERT_NO_FATAL_FAILURE({ test_pread_pwrite_seek(false); });
}

TEST_F(vfs_ramfs, seek)
{
    ASSERT_NO_FATAL_FAILURE({ test_pread_pwrite_seek(true); });
}

class compute_abs_path_test :
    public TestWithParam<
        tuple<const char *, const char *, const char *>
    >
{ };

TEST_P(compute_abs_path_test, check)
{
    const auto &t = GetParam();
    const char *cwd = get<0>(t);
    const char *path = get<1>(t);
    const char *expected = get<2>(t);

    char output[256];
    int rc = compute_abs_path(path, cwd, output, sizeof(output));

    if (rc < 0)
        FAIL() << "Errno: " << rc;

    ASSERT_STREQ(output, expected);
}

INSTANTIATE_TEST_SUITE_P(

    abs_path,
    compute_abs_path_test,

    Values(
        make_tuple("/", "/a/b/c", "/a/b/c"),
        make_tuple("/", "/a/b/c/", "/a/b/c/"),
        make_tuple("/", "/a/b/c/..", "/a/b"),
        make_tuple("/", "/a/b/c/../", "/a/b/")
    )
);

INSTANTIATE_TEST_SUITE_P(

    rel_path,
    compute_abs_path_test,

    Values(
        make_tuple("/", "a/b/c", "/a/b/c"),
        make_tuple("/", "a/b/c/", "/a/b/c/"),
        make_tuple("/", "a/b/c/..", "/a/b"),
        make_tuple("/", "a/b/c/../", "/a/b/")
    )
);

INSTANTIATE_TEST_SUITE_P(

    rel_dot_slash_path,
    compute_abs_path_test,

    Values(
        make_tuple("/", "./a/b/c", "/a/b/c"),
        make_tuple("/", "./a/b/c/", "/a/b/c/"),
        make_tuple("/", "./a/b/c/..", "/a/b"),
        make_tuple("/", "./a/b/c/../", "/a/b/")
    )
);

INSTANTIATE_TEST_SUITE_P(

    rel_path_cwd_not_root,
    compute_abs_path_test,

    Values(
        make_tuple("/a/b/c/", "a", "/a/b/c/a"),
        make_tuple("/a/b/c/", "a/", "/a/b/c/a/"),
        make_tuple("/a/b/c/", "..", "/a/b"),
        make_tuple("/a/b/c/", "../", "/a/b/"),
        make_tuple("/a/b/c/", "../..", "/a"),
        make_tuple("/a/b/c/", "../../", "/a/"),
        make_tuple("/a/b/c/", "../../.", "/a"),
        make_tuple("/a/b/c/", "../.././", "/a/"),
        make_tuple("/a/b/c/", "../../..", "/"),
        make_tuple("/a/b/c/", "../../../", "/")
    )
);

INSTANTIATE_TEST_SUITE_P(

    try_go_beyond_root,
    compute_abs_path_test,

    Values(
        make_tuple("/a/b/c/", "../../../..", "/"),
        make_tuple("/a/b/c/", "../../../../", "/")
    )
);

INSTANTIATE_TEST_SUITE_P(

    multiple_slashes,
    compute_abs_path_test,

    Values(
        make_tuple("/a/b/c/", "d//e", "/a/b/c/d/e"),
        make_tuple("/a/b/c/", "d///e", "/a/b/c/d/e")
    )
);

INSTANTIATE_TEST_SUITE_P(

    other,
    compute_abs_path_test,

    Values(
        make_tuple("/a/b/c/", ".a", "/a/b/c/.a"),
        make_tuple("/a/b/c/", "..a", "/a/b/c/..a"),
        make_tuple("/", "something..", "/something.."),
        make_tuple("/", "something.", "/something.")
    )
);
