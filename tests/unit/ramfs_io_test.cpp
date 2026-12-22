/* SPDX-License-Identifier: BSD-2-Clause */

#include <vector>
#include <fcntl.h>

#include "vfs_test.h"
#include "mocking.h"

extern "C" {
    #include <tilck/common/page_size.h>
    #include <tilck/kernel/io_cursor.h>

    /* Fault-injection knob of the arch_user_copy() fake (asm_fake_funcs.c). */
    void set_user_copy_fault(ulong lo, ulong hi, int fault_after);

    extern void *base_va;
}

using namespace std;

/*
 * The upfront walk inspects the page tables of a real process: here, there is
 * none. The walk is checked by its own tests; these ones check what ramfs does
 * with a user cursor, so the walk lets everything through.
 */
class NoWalk : public KernelSingleton {
public:

    int user_prepare_range(void *va, size_t len, bool write) override {
        return 0;
    }
};

/*
 * "User" memory for the cursors. A pointer is user memory when it is below
 * BASE_VA, which in the unit tests is the start of the kernel's test heap,
 * allocated at run time: the test binary's own static data lies below it.
 */
alignas(PAGE_SIZE) static char ubuf[4 * PAGE_SIZE];
alignas(PAGE_SIZE) static char ubuf2[4 * PAGE_SIZE];

class ramfs_io : public vfs_test_base {

protected:

    struct mnt_fs *mnt_fs;
    NoWalk no_walk;
    fs_handle h = nullptr;

    void SetUp() override {

        vfs_test_base::SetUp();

        if ((ulong)ubuf2 + sizeof(ubuf2) > (ulong)base_va ||
            (ulong)ubuf + sizeof(ubuf) > (ulong)base_va)
        {
            GTEST_SKIP() << "static data above BASE_VA on this host";
        }

        mnt_fs = ramfs_create();
        ASSERT_TRUE(mnt_fs != nullptr);
        mp_init(mnt_fs);

        ASSERT_EQ(vfs_open("/f", &h, O_CREAT | O_RDWR, 0644), 0);
        set_user_copy_fault(0, 0, -1);
    }

    void TearDown() override {

        set_user_copy_fault(0, 0, -1);

        if (h)
            vfs_close(h);

        vfs_test_base::TearDown();
    }

    /* Writes `len` bytes of `fill` at `off`, through a kernel cursor */
    void kwrite(offt off, char fill, size_t len) {
        vector<char> v(len, fill);
        ASSERT_EQ(vfs_pwrite(h, v.data(), len, off), (ssize_t)len);
    }

    /* The whole file, through a kernel cursor */
    vector<char> contents() {
        struct k_stat64 st;
        vector<char> v;

        EXPECT_EQ(vfs_fstat64(h, &st), 0);
        v.resize((size_t)st.st_size);

        if (!v.empty()) {
            EXPECT_EQ(vfs_pread(h, v.data(), v.size(), 0), (ssize_t)v.size());
        }

        return v;
    }

    offt pos() {
        return vfs_seek(h, 0, SEEK_CUR);
    }

    long long blocks() {
        struct k_stat64 st;
        EXPECT_EQ(vfs_fstat64(h, &st), 0);
        return (long long)st.st_blocks / (PAGE_SIZE / 512);
    }
};

static void fill_pattern(char *buf, size_t len, char base)
{
    for (size_t i = 0; i < len; i++)
        buf[i] = (char)(base + i % 23);
}

TEST_F(ramfs_io, read_stops_short_on_a_fault)
{
    struct io_cursor c;
    vector<char> data(3 * PAGE_SIZE);

    fill_pattern(data.data(), data.size(), 'a');
    ASSERT_EQ(vfs_write(h, data.data(), data.size()), (ssize_t)data.size());
    ASSERT_EQ(vfs_seek(h, 0, SEEK_SET), 0);

    /* The caller's buffer: its second page is "unmapped" */
    memset(ubuf, '.', sizeof(ubuf));
    set_user_copy_fault((ulong)ubuf + PAGE_SIZE, (ulong)ubuf + 2*PAGE_SIZE, 0);
    io_cursor_user(&c, ubuf + 100, 3 * PAGE_SIZE - 100);

    /* What reached the caller is returned, and only that is consumed */
    EXPECT_EQ(vfs_read_io(h, &c), (ssize_t)PAGE_SIZE - 100);
    EXPECT_EQ(c.err, -EFAULT);
    EXPECT_EQ(pos(), (offt)PAGE_SIZE - 100);
    EXPECT_EQ(memcmp(ubuf + 100, data.data(), PAGE_SIZE - 100), 0);
    EXPECT_EQ(ubuf[PAGE_SIZE], '.');

    /* Nothing reached the caller: the copy's error, nothing consumed */
    set_user_copy_fault((ulong)ubuf, (ulong)ubuf + PAGE_SIZE, 0);
    io_cursor_user(&c, ubuf, 16);
    EXPECT_EQ(vfs_read_io(h, &c), -EFAULT);
    EXPECT_EQ(pos(), (offt)PAGE_SIZE - 100);
}

TEST_F(ramfs_io, write_to_new_blocks_stops_short_on_a_fault)
{
    struct io_cursor c;
    vector<char> v;

    fill_pattern(ubuf, sizeof(ubuf), 'A');
    set_user_copy_fault((ulong)ubuf + PAGE_SIZE, (ulong)ubuf + 2*PAGE_SIZE, 0);

    /* An empty file: page 0 arrives, page 1 does not */
    io_cursor_user(&c, ubuf, 3 * PAGE_SIZE);
    EXPECT_EQ(vfs_write_io(h, &c), (ssize_t)PAGE_SIZE);
    EXPECT_EQ(c.err, -EFAULT);
    EXPECT_EQ(pos(), (offt)PAGE_SIZE);

    /* The file holds exactly the bytes written, in one block */
    v = contents();
    ASSERT_EQ(v.size(), (size_t)PAGE_SIZE);
    EXPECT_EQ(memcmp(v.data(), ubuf, PAGE_SIZE), 0);
    EXPECT_EQ(blocks(), 1);

    /* Nothing arrives: the copy's error, the file does not change */
    io_cursor_user(&c, ubuf + PAGE_SIZE, 100);
    EXPECT_EQ(vfs_write_io(h, &c), -EFAULT);
    EXPECT_EQ(contents().size(), (size_t)PAGE_SIZE);
    EXPECT_EQ(blocks(), 1);
}

TEST_F(ramfs_io, write_into_a_hole_stops_short_on_a_fault)
{
    struct io_cursor c;
    vector<char> v;

    /* Data in page 0 and in page 3: pages 1 and 2 are a hole */
    kwrite(0, 'x', PAGE_SIZE);
    kwrite(3 * PAGE_SIZE, 'y', PAGE_SIZE);
    ASSERT_EQ(blocks(), 2);

    /* From the middle of page 0 into the hole: only page 0's part arrives */
    fill_pattern(ubuf, sizeof(ubuf), 'A');
    set_user_copy_fault((ulong)ubuf + PAGE_SIZE, (ulong)ubuf + 2*PAGE_SIZE, 0);
    io_cursor_user(&c, ubuf, 2 * PAGE_SIZE);
    EXPECT_EQ(vfs_pwrite_io(h, &c, PAGE_SIZE / 2), (ssize_t)PAGE_SIZE);

    v = contents();
    ASSERT_EQ(v.size(), (size_t)4 * PAGE_SIZE);
    EXPECT_EQ(v[PAGE_SIZE / 2 - 1], 'x');
    EXPECT_EQ(memcmp(v.data() + PAGE_SIZE / 2, ubuf, PAGE_SIZE), 0);

    /* The rest of the hole still reads as zeros, with no block for it */
    for (size_t i = 3 * PAGE_SIZE / 2; i < 3 * PAGE_SIZE; i++)
        ASSERT_EQ(v[i], 0) << "at " << i;

    EXPECT_EQ(v[3 * PAGE_SIZE], 'y');
    EXPECT_EQ(blocks(), 3);
}

TEST_F(ramfs_io, overwrite_stops_short_on_a_fault)
{
    struct io_cursor c;
    vector<char> v;

    kwrite(0, 'x', 3 * PAGE_SIZE);
    fill_pattern(ubuf, sizeof(ubuf), 'A');
    set_user_copy_fault((ulong)ubuf + PAGE_SIZE, (ulong)ubuf + 2*PAGE_SIZE, 0);

    io_cursor_user(&c, ubuf, 3 * PAGE_SIZE);
    EXPECT_EQ(vfs_pwrite_io(h, &c, 0), (ssize_t)PAGE_SIZE);

    v = contents();
    ASSERT_EQ(v.size(), (size_t)3 * PAGE_SIZE);
    EXPECT_EQ(memcmp(v.data(), ubuf, PAGE_SIZE), 0);

    for (size_t i = PAGE_SIZE; i < v.size(); i++)
        ASSERT_EQ(v[i], 'x') << "at " << i;
}

TEST_F(ramfs_io, sparse_read)
{
    struct io_cursor c;
    const size_t len = 4 * PAGE_SIZE;

    kwrite(10, 'x', 20);
    kwrite(3 * PAGE_SIZE + 5, 'y', 7);

    /* Into user memory: the hole is written with io_write_zero() */
    memset(ubuf, '.', sizeof(ubuf));
    io_cursor_user(&c, ubuf, sizeof(ubuf));
    ASSERT_EQ(vfs_pread_io(h, &c, 0), (ssize_t)(3 * PAGE_SIZE + 12));

    for (size_t i = 0; i < 3 * PAGE_SIZE + 12; i++) {

        char exp = 0;

        if (i >= 10 && i < 30)
            exp = 'x';
        else if (i >= 3 * PAGE_SIZE + 5)
            exp = 'y';

        ASSERT_EQ(ubuf[i], exp) << "at " << i;
    }

    EXPECT_EQ(ubuf[3 * PAGE_SIZE + 12], '.');

    /* Into kernel memory: the same bytes */
    {
        vector<char> k(len, '.');
        ASSERT_EQ(vfs_pread(h, k.data(), len, 0), (ssize_t)(3*PAGE_SIZE + 12));
        EXPECT_EQ(memcmp(k.data(), ubuf, 3 * PAGE_SIZE + 12), 0);
    }
}

TEST_F(ramfs_io, vectored_like_single)
{
    const size_t tot = 5 + 4097 + 300 + 2000;
    struct iovec wsegs[] = {
        { ubuf, 5 },
        { nullptr, 0 },
        { ubuf + 5, 4097 },
        { ubuf + 5 + 4097, 300 },
        { ubuf + 5 + 4097 + 300, 2000 },
    };
    struct iovec rsegs[] = {
        { ubuf2 + 3 * PAGE_SIZE, 1 },
        { ubuf2, 3000 },
        { ubuf2 + 2 * PAGE_SIZE, tot - 3001 },
    };
    struct io_cursor c;
    vector<char> single(tot);

    fill_pattern(ubuf, sizeof(ubuf), 'A');

    /* One vectored write is one pass: all the bytes, in order */
    ASSERT_EQ(io_cursor_user_segs(&c, wsegs, ARRAY_SIZE(wsegs)), 0);
    EXPECT_EQ(vfs_write_io(h, &c), (ssize_t)tot);
    EXPECT_EQ(pos(), (offt)tot);

    /* The same bytes as a single write of the whole buffer */
    ASSERT_EQ(vfs_pread(h, single.data(), tot, 0), (ssize_t)tot);
    EXPECT_EQ(memcmp(single.data(), ubuf, tot), 0);

    /* A vectored read with other segments gets the same bytes back */
    memset(ubuf2, '.', sizeof(ubuf2));
    ASSERT_EQ(io_cursor_user_segs(&c, rsegs, ARRAY_SIZE(rsegs)), 0);
    EXPECT_EQ(vfs_pread_io(h, &c, 0), (ssize_t)tot);
    EXPECT_EQ(ubuf2[3 * PAGE_SIZE], ubuf[0]);
    EXPECT_EQ(memcmp(ubuf2, ubuf + 1, 3000), 0);
    EXPECT_EQ(memcmp(ubuf2 + 2 * PAGE_SIZE, ubuf + 3001, tot - 3001), 0);
}
