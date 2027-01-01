/* SPDX-License-Identifier: BSD-2-Clause */

#include <vector>
#include <fcntl.h>
#include <sys/mman.h>
#include <gmock/gmock.h>

#include "vfs_test.h"
#include "user_io_test.h"

extern "C" {
    #include <tilck/common/page_size.h>
    #include <tilck/kernel/paging.h>
    #include <tilck/kernel/process_mm.h>
}

using namespace std;
using namespace testing;

/* "User" memory for the cursors: see user_io_test.h */
alignas(PAGE_SIZE) static char ubuf[4 * PAGE_SIZE];
alignas(PAGE_SIZE) static char ubuf2[4 * PAGE_SIZE];

class ramfs_io : public vfs_test_base {

protected:

    struct mnt_fs *mnt_fs;
    NoWalk no_walk;
    fs_handle h = nullptr;

    void SetUp() override {

        vfs_test_base::SetUp();

        if (!is_test_user_mem(ubuf, sizeof(ubuf))   ||
            !is_test_user_mem(ubuf2, sizeof(ubuf2)))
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

/*
 * A process that maps the first pages of the file. The fake page tables are the
 * same for everybody: so, two processes have to use different addresses.
 */
struct ramfs_mapper {

    struct process pi = {};
    struct user_mapping *um = nullptr;

    ramfs_mapper(fs_handle h, ulong va, size_t pages, int prot) {

        pi.mi = alloc_mappings_info();
        EXPECT_NE(pi.mi, nullptr);

        um = new_user_mapping(pi.mi,
                              USER_MAPPING_MMAP,
                              &pi,
                              h,
                              (void *)va,
                              pages * PAGE_SIZE,
                              0,
                              prot);

        EXPECT_NE(um, nullptr);
        EXPECT_EQ(vfs_mmap(um, nullptr, 0), 0);
    }

    ~ramfs_mapper() {
        free_mappings_info(pi.mi);
    }

    void *va(size_t n) {
        return (void *)(um->vaddr + n * PAGE_SIZE);
    }

    /* What the fault handler does, for an access to the n-th page */
    bool fault(size_t n, bool write) {
        return vfs_handle_fault(um, va(n), write);
    }

    /* The physical page that the n-th one shows, or 0 */
    ulong shown(size_t n) {
        ulong pa;
        return get_mapping2(nullptr, va(n), &pa) ? 0 : pa;
    }

    enum page_state state(size_t n) {
        return get_page_state(nullptr, va(n));
    }
};

class ramfs_mmap : public ramfs_io {

protected:

    const ulong zero_pa = KERNEL_VA_TO_PA(&zero_page);
    const int rw_prot = PROT_READ | PROT_WRITE;

    void set_file_pages(size_t n) {
        ASSERT_EQ(vfs_ftruncate(h, (offt)(n * PAGE_SIZE)), 0);
    }

    /* The first byte of a page, as a process reads it through its mapping */
    char first_byte(ulong pa) {
        return *(const char *)PA_TO_LIN_VA(pa);
    }
};

/* A page that is there when the handler runs: since the fault, others ran */
TEST_F(ramfs_mmap, fault_on_a_page_that_is_there)
{
    set_file_pages(2);
    kwrite(PAGE_SIZE, 'b', PAGE_SIZE);

    {
        ramfs_mapper m(h, 64 * MB, 2, rw_prot);
        const ulong block_pa = m.shown(1);
        ulong new_pa;

        /* A hole, read: the zero page stays, and the hole too */
        ASSERT_EQ(m.shown(0), zero_pa);
        ASSERT_TRUE(m.fault(0, false));
        EXPECT_EQ(m.shown(0), zero_pa);
        EXPECT_EQ(m.state(0), PAGE_STATE_RO);
        EXPECT_EQ(blocks(), 1);

        /* A write: a block takes the place of the zero page */
        ASSERT_TRUE(m.fault(0, true));
        new_pa = m.shown(0);
        EXPECT_NE(new_pa, zero_pa);
        EXPECT_NE(new_pa, block_pa);
        EXPECT_EQ(m.state(0), PAGE_STATE_RW);
        EXPECT_EQ(blocks(), 2);

        /* The right block, in both cases: nothing changes */
        for (const bool write : { false, true }) {
            ASSERT_TRUE(m.fault(0, write));
            ASSERT_TRUE(m.fault(1, write));
            EXPECT_EQ(m.shown(0), new_pa);
            EXPECT_EQ(m.shown(1), block_pa);
            EXPECT_EQ(m.state(0), PAGE_STATE_RW);
            EXPECT_EQ(m.state(1), PAGE_STATE_RW);
            EXPECT_EQ(blocks(), 2);
        }
    }
}

/* The pages that the file gets after mmap(), and the ones it doesn't have */
TEST_F(ramfs_mmap, fault_on_a_page_that_is_not_there)
{
    {
        ramfs_mapper m(h, 64 * MB, 4, rw_prot);
        ramfs_mapper ro(h, 128 * MB, 4, PROT_READ);

        kwrite(0, 'a', PAGE_SIZE);
        set_file_pages(3);

        for (size_t n = 0; n < 4; n++)
            ASSERT_EQ(m.shown(n), 0u) << "page " << n;

        ASSERT_TRUE(ro.fault(0, false));
        EXPECT_EQ(first_byte(ro.shown(0)), 'a');
        EXPECT_EQ(ro.state(0), PAGE_STATE_RO);

        ASSERT_TRUE(m.fault(0, false));
        EXPECT_EQ(m.shown(0), ro.shown(0));
        EXPECT_EQ(m.state(0), PAGE_STATE_RW);

        ASSERT_TRUE(m.fault(1, false));
        EXPECT_EQ(m.shown(1), zero_pa);
        EXPECT_EQ(m.state(1), PAGE_STATE_RO);
        EXPECT_EQ(blocks(), 1);

        ASSERT_TRUE(m.fault(2, true));
        EXPECT_NE(m.shown(2), zero_pa);
        EXPECT_EQ(m.state(2), PAGE_STATE_RW);
        EXPECT_EQ(blocks(), 2);

        /* Past the end of the file */
        EXPECT_FALSE(m.fault(3, false));
        EXPECT_FALSE(m.fault(3, true));
        EXPECT_EQ(m.shown(3), 0u);
        EXPECT_EQ(blocks(), 2);
    }
}

/*
 * Records each section of the lock of an address space, and what the page under
 * test shows in all of them when it begins.
 */
class aspace_watcher : public KernelSingleton {
public:

    struct section {

        size_t who;             /* the index of the process */
        vector<ulong> shown;    /* for each of the processes */

        bool operator==(const section &s) const {
            return who == s.who && shown == s.shown;
        }
    };

    vector<ramfs_mapper *> mappers;
    size_t page = 0;
    vector<section> sections;
    bool two_held = false;

    void debug_preempt_lock_acquired(struct preempt_lock *l) override {

        for (size_t i = 0; i < mappers.size(); i++) {

            if (l != &mappers[i]->pi.mi->aspace_lock)
                continue;

            vector<ulong> shown;

            for (size_t j = 0; j < mappers.size(); j++) {

                shown.push_back(mappers[j]->shown(page));

                if (i != j)
                    two_held |=
                        preempt_lock_is_held(&mappers[j]->pi.mi->aspace_lock);
            }

            sections.push_back({ i, shown });
        }

        KernelSingleton::debug_preempt_lock_acquired(l);
    }
};

/*
 * A hole that gets its block: the page changes in one address space at a time,
 * in a section of the lock of that address space. The last one of a page fault
 * is for the page of who had it.
 */
TEST_F(ramfs_mmap, new_block_is_shown_with_the_lock_of_each_address_space)
{
    using section = aspace_watcher::section;

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    set_file_pages(2);

    {
        ramfs_mapper m0(h, 64 * MB, 2, rw_prot);
        ramfs_mapper m1(h, 128 * MB, 2, PROT_READ);
        aspace_watcher watcher;
        ulong pa;

        watcher.mappers = { &m0, &m1 };

        /* By a page fault */
        ASSERT_TRUE(m0.fault(0, true));
        pa = m0.shown(0);
        EXPECT_NE(pa, zero_pa);
        EXPECT_EQ(m1.shown(0), pa);
        EXPECT_EQ(m0.state(0), PAGE_STATE_RW);
        EXPECT_EQ(m1.state(0), PAGE_STATE_RO);
        EXPECT_THAT(watcher.sections,
                    ElementsAre(section { 0, { zero_pa, zero_pa } },
                                section { 1, { pa,      zero_pa } },
                                section { 0, { pa,      pa      } }));

        /* By a write() */
        watcher.sections.clear();
        watcher.page = 1;
        kwrite(PAGE_SIZE, 'w', 1);
        pa = m0.shown(1);
        EXPECT_EQ(first_byte(pa), 'w');
        EXPECT_EQ(m1.shown(1), pa);
        EXPECT_EQ(m0.state(1), PAGE_STATE_RW);
        EXPECT_EQ(m1.state(1), PAGE_STATE_RO);
        EXPECT_THAT(watcher.sections,
                    ElementsAre(section { 0, { zero_pa, zero_pa } },
                                section { 1, { pa,      zero_pa } }));

        EXPECT_FALSE(watcher.two_held);
    }
}
