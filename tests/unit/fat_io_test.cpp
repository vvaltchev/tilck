/* SPDX-License-Identifier: BSD-2-Clause */

#include <vector>
#include <fcntl.h>
#include <unistd.h>

#include "vfs_test.h"
#include "user_io_test.h"

extern "C" {
    #include <tilck/common/page_size.h>
}

using namespace std;

/* "User" memory for the cursor: see user_io_test.h */
alignas(PAGE_SIZE) static char fat_ubuf[3 * PAGE_SIZE];

class fat_io : public vfs_test_base {

protected:

    struct mnt_fs *fat_fs = nullptr;
    NoWalk no_walk;
    vector<char> real;

    void SetUp() override {

        size_t fatpart_size;
        const char *buf;
        int fd;

        vfs_test_base::SetUp();

        if (!is_test_user_mem(fat_ubuf, sizeof(fat_ubuf)))
            GTEST_SKIP() << "static data above BASE_VA on this host";

        buf = load_once_file(TEST_FATPART_FILE, &fatpart_size);
        fat_fs = fat_mount_ramdisk((void *) buf, fatpart_size, 0);
        ASSERT_TRUE(fat_fs != nullptr);
        mp_init(fat_fs);

        /* The same file, on the host, to compare with */
        fd = open(PROJ_BUILD_DIR "/test_sysroot/bigfile", O_RDONLY);
        ASSERT_GE(fd, 0);
        real.resize(16 * PAGE_SIZE);
        real.resize((size_t)read(fd, real.data(), real.size()));
        close(fd);
        ASSERT_GE(real.size(), (size_t)8 * PAGE_SIZE);

        set_user_copy_fault(0, 0, -1);
    }

    void TearDown() override {

        set_user_copy_fault(0, 0, -1);

        if (fat_fs)
            fat_umount_ramdisk(fat_fs);

        vfs_test_base::TearDown();
    }
};

TEST_F(fat_io, read_stops_short_on_a_fault)
{
    struct io_cursor c;
    fs_handle h = nullptr;
    vector<char> rest(PAGE_SIZE);
    const size_t first = PAGE_SIZE - 100;

    ASSERT_EQ(vfs_open("/bigfile", &h, 0, O_RDONLY), 0);

    /*
     * The caller's buffer starts 100 bytes into a page, and its next page is
     * "unmapped": the read stops in the middle of a cluster.
     */
    memset(fat_ubuf, '.', sizeof(fat_ubuf));
    set_user_copy_fault((ulong)fat_ubuf + PAGE_SIZE,
                        (ulong)fat_ubuf + 2 * PAGE_SIZE,
                        0);

    io_cursor_user(&c, fat_ubuf + 100, 2 * PAGE_SIZE);
    EXPECT_EQ(vfs_read_io(h, &c), (ssize_t)first);
    EXPECT_EQ(c.err, -EFAULT);
    EXPECT_EQ(memcmp(fat_ubuf + 100, real.data(), first), 0);
    EXPECT_EQ(vfs_seek(h, 0, SEEK_CUR), (offt)first);

    /* The next read goes on from there, in the right cluster */
    set_user_copy_fault(0, 0, -1);
    ASSERT_EQ(vfs_read(h, rest.data(), rest.size()), (ssize_t)rest.size());
    EXPECT_EQ(memcmp(rest.data(), real.data() + first, rest.size()), 0);

    /* A read that moves nothing returns the copy's error, and stays put */
    set_user_copy_fault((ulong)fat_ubuf, (ulong)fat_ubuf + PAGE_SIZE, 0);
    io_cursor_user(&c, fat_ubuf, 10);
    EXPECT_EQ(vfs_read_io(h, &c), -EFAULT);
    EXPECT_EQ(vfs_seek(h, 0, SEEK_CUR), (offt)(first + rest.size()));

    vfs_close(h);
}

TEST_F(fat_io, read_into_user_memory_across_clusters)
{
    struct io_cursor c;
    fs_handle h = nullptr;

    ASSERT_EQ(vfs_open("/bigfile", &h, 0, O_RDONLY), 0);
    ASSERT_EQ(vfs_seek(h, 1000, SEEK_SET), 1000);

    io_cursor_user(&c, fat_ubuf, sizeof(fat_ubuf));
    EXPECT_EQ(vfs_read_io(h, &c), (ssize_t)sizeof(fat_ubuf));
    EXPECT_EQ(memcmp(fat_ubuf, real.data() + 1000, sizeof(fat_ubuf)), 0);

    vfs_close(h);
}
