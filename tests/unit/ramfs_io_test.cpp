/* SPDX-License-Identifier: BSD-2-Clause */

#include <algorithm>
#include <functional>
#include <memory>
#include <vector>
#include <fcntl.h>
#include <sys/mman.h>
#include <gmock/gmock.h>

#include "vfs_test.h"
#include "user_io_test.h"

extern "C" {
    #include <tilck_gen_headers/config_mm.h>
    #include <tilck/common/page_size.h>
    #include <tilck/kernel/kmalloc_debug.h>
    #include <tilck/kernel/paging.h>
    #include <tilck/kernel/process_int.h>
    #include <tilck/kernel/process_mm.h>
    #include <tilck/kernel/syscalls.h>
    #include <tilck/kernel/fs/flock.h>

    void set_map_page_limit(int pages);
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

        pi.mi = alloc_mappings_info(nullptr);
        EXPECT_NE(pi.mi, nullptr);

        um = new_user_mapping(pi.mi,
                              USER_MAPPING_MMAP,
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
    int fault_rc(size_t n, bool write) {
        return vfs_handle_fault(um, va(n), write);
    }

    /* The same: tells if the page can be used now */
    bool fault(size_t n, bool write) {
        return !fault_rc(n, write);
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
        EXPECT_EQ(m.fault_rc(3, false), -ENXIO);
        EXPECT_EQ(m.fault_rc(3, true), -ENXIO);
        EXPECT_EQ(m.shown(3), 0u);
        EXPECT_EQ(blocks(), 2);
    }
}

/* With no memory the handler fails, and what the page shows does not change */
TEST_F(ramfs_mmap, fault_with_no_memory)
{
    int rc, failures = 0;

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    {
        ramfs_mapper absent(h, 128 * MB, 1, rw_prot);
        set_file_pages(1);
        ramfs_mapper m(h, 64 * MB, 1, rw_prot);

        /* A write to a hole: no memory for the block, or for its page */
        while (true) {

            debug_kmalloc_inject_fail(failures, 0 /* min_size */);

            if (!(rc = m.fault_rc(0, true)))
                break;

            ASSERT_EQ(rc, -ENOMEM);
            EXPECT_EQ(m.shown(0), zero_pa);
            EXPECT_EQ(blocks(), 0);
            failures++;
        }

        /* It's still armed: this takes the failure */
        EXPECT_EQ(kmalloc(1), nullptr);
        EXPECT_EQ(failures, 2);
        EXPECT_EQ(blocks(), 1);

        /* A page that is not there: no memory for its page table */
        set_map_page_limit(0);
        EXPECT_EQ(absent.fault_rc(0, true), -ENOMEM);
        EXPECT_EQ(absent.shown(0), 0u);
        set_map_page_limit(-1);
        EXPECT_EQ(absent.fault_rc(0, true), 0);
        EXPECT_EQ(absent.shown(0), m.shown(0));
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

/*
 * Calls `at_point` at the beginning and at the end of each piece of code that
 * runs with the preemption enabled, with how many times that has happened
 * before: what it does there is what the other tasks could do. The beginning is
 * when the preemption gets enabled, and the end is when a lock disables it. It
 * counts the sections of the lock of a file as well.
 */
class preemption_points : public KernelSingleton {

    bool others_run = false;

    void run_others() {

        if (is_preemption_enabled() && !others_run) {
            others_run = true;
            at_point(count++);
            others_run = false;
        }
    }

public:

    function<void(int)> at_point;
    int count = 0;
    int file_sections = 0;

    void enable_preemption() override {
        KernelSingleton::enable_preemption();
        run_others();
    }

    void debug_preempt_lock_acquired(struct preempt_lock *l) override {

        if (l->rank == LRANK_FILE_BLOCKS && !others_run)
            file_sections++;

        /* As if `l` was not acquired yet */
        l->count--;
        enable_preemption_nosched();
        run_others();
        disable_preemption();
        l->count++;

        KernelSingleton::debug_preempt_lock_acquired(l);
    }
};

/* As long as it's there, the preemption is enabled: it's a task's context */
struct with_preemption {

    const int saved_count = get_preempt_disable_count();

    with_preemption() {
        force_enable_preemption();
    }

    ~with_preemption() {
        while (get_preempt_disable_count() < saved_count)
            disable_preemption();
    }
};

/*
 * Runs `other` in the middle of a look at a tree, after the first node, if the
 * preemption is enabled there: so, if another task can run.
 */
class preempted_lookup : public KernelSingleton {

    static preempted_lookup *instance;
    cmpfun_ptr real_cmp = nullptr;

    static long cmp(const void *obj, const void *value) {

        const long rc = instance->real_cmp(obj, value);

        if (is_preemption_enabled() && instance->other)
            exchange(instance->other, nullptr)();

        return rc;
    }

public:

    function<void()> other;

    preempted_lookup() {
        instance = this;
    }

    void *
    bintree_find_internal(void *root,
                          const void *value,
                          cmpfun_ptr func,
                          long off) override
    {
        real_cmp = func;
        return KernelSingleton::bintree_find_internal(root, value, &cmp, off);
    }
};

preempted_lookup *preempted_lookup::instance;

/*
 * A read() looks for the block of the second page. Meanwhile, a page fault of
 * another process gives a block to the third one: the root of the tree was the
 * first block, and it becomes the second one. The data has to be found anyway.
 */
TEST_F(ramfs_mmap, read_while_a_page_fault_adds_a_block)
{
    vector<char> data(PAGE_SIZE);

    kwrite(0, 'a', PAGE_SIZE);
    kwrite(PAGE_SIZE, 'b', PAGE_SIZE);
    set_file_pages(3);

    {
        ramfs_mapper m(h, 64 * MB, 3, rw_prot);
        preempted_lookup lookup;
        with_preemption task_context;

        lookup.other = [&] { EXPECT_TRUE(m.fault(2, true)); };
        EXPECT_EQ(vfs_pread(h, data.data(), PAGE_SIZE, PAGE_SIZE),
                  (ssize_t)PAGE_SIZE);
    }

    EXPECT_EQ(count(data.begin(), data.end(), 'b'), (ssize_t)PAGE_SIZE);
}

/*
 * Counts how many times what a page fault sees, as told by `look`, changes out
 * of the sections of the lock of a file.
 */
class unlocked_changes : public KernelSingleton {

    const function<bool()> look;
    bool last = false;
    bool looking = false;
    bool in_section = false;

public:

    int count = 0;

    unlocked_changes(const function<bool()> &f) : look(f) {
        check();
        count = 0;
    }

    void check() {

        bool curr;

        if (looking)
            return;

        looking = true;
        curr = look();
        looking = false;

        count += curr != last && !in_section;
        last = curr;
    }

    void debug_preempt_lock_acquired(struct preempt_lock *l) override {

        if (!looking && l->rank == LRANK_FILE_BLOCKS) {
            check();
            in_section = true;
        }

        KernelSingleton::debug_preempt_lock_acquired(l);
    }

    void enable_preemption() override {

        KernelSingleton::enable_preemption();

        if (!looking && is_preemption_enabled()) {
            check();
            in_section = false;
        }
    }
};

/*
 * The size of a file changes with the lock of its blocks held, the only one
 * that a page fault acquires. On i386 the size is two words: otherwise, a page
 * fault could find just one of them changed.
 */
TEST_F(ramfs_mmap, size_changes_with_the_lock_of_the_blocks)
{
    const struct {
        const char *what;
        size_t old_pages;
        function<void()> change;
    } cases[] = {
        { "write",    1, [&] { kwrite(PAGE_SIZE, 'b', 1); } },
        { "truncate", 1, [&] { set_file_pages(2); }         },
        { "truncate", 2, [&] { set_file_pages(1); }         },
    };

    ulong va = 64 * MB;

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    for (const auto &c : cases) {

        SCOPED_TRACE(string(c.what) + " from " + to_string(c.old_pages));
        set_file_pages(c.old_pages);

        /* Another address for each case: nobody un-maps these pages */
        va += MB;
        ramfs_mapper m(h, va, 2, PROT_READ);
        with_preemption task_context;
        unlocked_changes watcher([&] { return m.fault(1, false); });

        c.change();
        watcher.check();
        EXPECT_EQ(watcher.count, 0);
    }
}

/*
 * A process that maps the file with mmap(), the current one, and another one
 * that changes the file while the first un-maps it. The file has a block, then
 * a hole, and so on. The last pages of the mapping are after its end.
 */
class ramfs_unmap : public ramfs_mmap {

protected:

    static constexpr size_t file_pages = 8;
    static constexpr size_t map_pages = 10;
    const ulong area = USER_MMAP_BEGIN;

    pdir_t *const pdir = (pdir_t *)0x1000;      /* never accessed */

    struct process pi = {};
    struct task ti = {};
    struct task *other = nullptr;
    unique_ptr<ramfs_mapper> reader;       /* it always maps all the file */
    int saved_count = 0;

    /* What the other process does: each one changes what some pages show */
    const vector<pair<const char *, function<void()>>> changes = {
        { "cut",  [this] { set_file_pages(4); } },
        { "grow", [this] { set_file_pages(map_pages); } },
        { "fill", [this] {
            for (size_t n = 1; n < file_pages; n += 2)
                kwrite(n * PAGE_SIZE, 'f', 1);
        } },
    };

    void SetUp() override {

        ramfs_mmap::SetUp();

        if (IsSkipped())
            return;

        reader = make_unique<ramfs_mapper>(h, 64 * MB, map_pages, PROT_READ);
        ti.tid = pi.pid = 100;
        ti.pi = &pi;
        pi.handles[0] = h;
        other = get_curr_task();
        set_curr_task(&ti);
        saved_count = get_preempt_disable_count();
        force_enable_preemption();         /* a task's context */
    }

    void TearDown() override {

        if (reader) {

            while (get_preempt_disable_count() < saved_count)
                disable_preemption();

            set_curr_task(other);
            reader.reset();
        }

        ramfs_mmap::TearDown();
    }

    void *va(size_t n) {
        return (void *)(area + n * PAGE_SIZE);
    }

    /* The physical page that the process sees at the n-th page, or 0 */
    ulong shown(size_t n) {
        ulong pa;
        return get_mapping2(nullptr, va(n), &pa) ? 0 : pa;
    }

    size_t shown_pages() {

        size_t res = 0;

        for (size_t n = 0; n < map_pages; n++)
            res += shown(n) != 0;

        return res;
    }

    /* The one that the file has there now, or 0 after its end */
    ulong in_file(size_t n) {
        return reader->fault(n, false) ? reader->shown(n) : 0;
    }

    void start() {

        set_file_pages(0);
        set_file_pages(file_pages);

        for (size_t n = 0; n < file_pages; n += 2)
            kwrite(n * PAGE_SIZE, 'b', 1);

        pi.pdir = pdir;
        pi.mi = alloc_mappings_info(pdir);
        ASSERT_NE(pi.mi, nullptr);
        ASSERT_EQ((ulong)sys_mmap(nullptr,
                                  map_pages * PAGE_SIZE,
                                  rw_prot,
                                  MAP_SHARED,
                                  0,
                                  0), area);
    }

    /*
     * Runs `change` as the other process. After that, each page of the mapping
     * is the one that the file has, or it's not there. No page appears: who
     * un-maps them has been there already, or never will.
     */
    void change_file(const function<void()> &change) {

        bool was_shown[map_pages];

        for (size_t n = 0; n < map_pages; n++)
            was_shown[n] = shown(n) != 0;

        set_curr_task(other);
        change();
        set_curr_task(&ti);

        for (size_t n = 0; n < map_pages; n++) {
            if (shown(n)) {
                EXPECT_TRUE(was_shown[n]) << "page " << n;
                EXPECT_EQ(shown(n), in_file(n)) << "page " << n;
            }
        }
    }

    /*
     * Runs `unmap`, which takes away the pages in [first, end), once for each
     * point where it can be preempted, with `change` there. Then, once more
     * with no change: in that case, it has `file_sections` sections of the lock
     * of the file.
     */
    void
    change_at_each_point(size_t first,
                         size_t end,
                         int file_sections,
                         const function<void()> &change,
                         const function<void()> &unmap)
    {
        bool changed = true;

        for (int stop = 0; changed; stop++) {

            SCOPED_TRACE("The other one runs at the point " + to_string(stop));
            changed = false;
            ASSERT_NO_FATAL_FAILURE(start());

            {
                preemption_points points;
                size_t left = shown_pages();

                points.at_point = [&](int count) {

                    /* At most one page since the last time */
                    EXPECT_LE(left - shown_pages(), 1u);

                    if (count == stop) {
                        changed = true;
                        change_file(change);
                    }

                    left = shown_pages();
                };

                unmap();

                if (DEBUG_CHECKS && !changed) {
                    EXPECT_EQ(points.file_sections, file_sections);
                }
            }

            EXPECT_TRUE(is_preemption_enabled());

            if (!pi.mi) {

                /* The process has no address space anymore */
                EXPECT_EQ(shown_pages(), 0u);
                change_file([this] { set_file_pages(0); });
                continue;
            }

            EXPECT_EQ(pi.mi->layout_lock.owner_task, nullptr);

            /* What is left works, and the file knows it */
            for (size_t n = 0; n < map_pages; n++) {

                const bool unmapped = n >= first && n < end;
                const int no_page = unmapped ? -EFAULT : -ENXIO;
                const ulong exp = unmapped ? 0 : in_file(n);

                EXPECT_TRUE(!shown(n) || shown(n) == exp) << "page " << n;
                EXPECT_EQ(user_load_file_page((ulong)va(n), false),
                          exp ? 0 : no_page) << "page " << n;
                EXPECT_EQ(shown(n), exp) << "page " << n;
            }

            change_file([this] { set_file_pages(0); });
            destroy_address_space(pi.mi);
        }
    }
};

/*
 * munmap() can be preempted after each page, and before and after it changes
 * what the file looks at. In each of those points another process changes the
 * file, and no page is left behind.
 */
TEST_F(ramfs_unmap, file_changes_during_munmap)
{
    const struct {
        size_t first, end;
        int file_sections;
    } parts[] = {
        { 0, map_pages, 1 },           /* all: the file forgets the mapping */
        { 0, 6,         0 },           /* the beginning */
        { 3, map_pages, 0 },           /* the end */
        { 2, 7,         1 },           /* inside: the file gets another one */
    };

    for (const auto &p : parts) {
        for (const auto &[name, change] : changes) {

            SCOPED_TRACE(string(name) + " during munmap() of [" +
                         to_string(p.first) + ", " + to_string(p.end) + ")");

            change_at_each_point(p.first, p.end, p.file_sections, change, [&] {
                const size_t len = (p.end - p.first) * PAGE_SIZE;
                EXPECT_EQ(sys_munmap(va(p.first), len), 0);
            });
        }
    }
}

/*
 * The same for a process that ends with the file still mapped: it has left its
 * address space already. The mapping leaves the file after its last page, and
 * that is done once more when the mapping is freed.
 */
TEST_F(ramfs_unmap, file_changes_during_the_end_of_a_process)
{
    for (const auto &[name, change] : changes) {

        SCOPED_TRACE(name);
        change_at_each_point(0, map_pages, 2, change, [this] {
            struct mappings_info *const mi = pi.mi;
            pi.mi = nullptr;
            destroy_address_space(mi);
        });
    }
}

/*
 * The process calls fork(), and the other one changes the file while the
 * address space is copied. At the end, each page of the child is the same as
 * the one of its parent, which is the one that the file has, and the file knows
 * them both.
 */
TEST_F(ramfs_unmap, file_changes_during_a_fork)
{
    const auto shown_by = [&](struct mappings_info *mi, size_t n) {
        ulong pa;
        return get_mapping2(mi->pdir, va(n), &pa) ? 0 : pa;
    };

    for (const auto &[name, change] : changes) {

        bool changed = true;

        for (int stop = 0; changed; stop++) {

            SCOPED_TRACE(string(name) + " at the point " + to_string(stop));
            struct mappings_info *child;
            changed = false;
            ASSERT_NO_FATAL_FAILURE(start());

            {
                preemption_points points;

                points.at_point = [&](int count) {
                    if (count == stop) {
                        changed = true;
                        change_file(change);
                    }
                };

                kmutex_lock(&pi.mi->layout_lock);
                child = duplicate_address_space(pi.mi);
                kmutex_unlock(&pi.mi->layout_lock);
            }

            ASSERT_NE(child, nullptr);
            EXPECT_GT(shown_pages(), 0u);

            for (size_t n = 0; n < map_pages; n++) {
                EXPECT_EQ(shown_by(child, n), shown(n)) << "page " << n;
                EXPECT_TRUE(!shown(n) || shown(n) == in_file(n));
            }

            change_file([this] { set_file_pages(0); });
            EXPECT_EQ(shown_pages(), 0u);

            for (size_t n = 0; n < map_pages; n++)
                EXPECT_EQ(shown_by(child, n), 0u) << "page " << n;

            destroy_address_space(child);
            destroy_address_space(pi.mi);
        }
    }
}

/*
 * The process runs a program whose file is in ramfs. Its address space is as
 * the loader makes it: it has the file open and locked, and the pages of the
 * program are the ones of the file.
 */
class ramfs_program : public ramfs_unmap {

protected:

    static constexpr const char *path = "/prog";
    static constexpr size_t prog_pages = 6;
    const ulong prog_area = 128 * MB;

    void SetUp() override {

        ramfs_unmap::SetUp();

        if (!IsSkipped())
            make_file();
    }

    /* Runs `func` as another process */
    void as_other(const function<void()> &func) {
        set_curr_task(other);
        func();
        set_curr_task(&ti);
    }

    void make_file() {

        vector<char> v(prog_pages * PAGE_SIZE, 'p');

        as_other([&] {
            fs_handle f;
            ASSERT_EQ(vfs_open(path, &f, O_CREAT | O_WRONLY, 0755), 0);
            ASSERT_EQ(vfs_write(f, v.data(), v.size()), (ssize_t)v.size());
            vfs_close(f);
        });
    }

    /* Tells if another process can open the file of the program to write */
    bool can_be_written() {

        bool res = false;

        as_other([&] {
            fs_handle f;
            const int rc = vfs_open(path, &f, O_WRONLY, 0);

            if (!rc)
                vfs_close(f);
            else
                EXPECT_EQ(rc, -ETXTBSY);

            res = !rc;
        });

        return res;
    }

    /* See open_elf_file(), in the loader. The caller is another process */
    void open_program() {

        struct fs_handle_base *hb;
        fs_handle exe;

        ASSERT_EQ(vfs_open_exec(path, &exe), 0);
        hb = (struct fs_handle_base *)exe;
        ASSERT_EQ(acquire_subsys_flock_h(exe, SUBSYS_PROCMGNT, &hb->lf), 0);
        pi.mi->exe = exe;
    }

    struct user_mapping *add_segment() {
        return new_user_mapping(pi.mi,
                                USER_MAPPING_PROG,
                                pi.mi->exe,
                                (void *)prog_area,
                                prog_pages * PAGE_SIZE,
                                0,
                                PROT_READ | PROT_EXEC);
    }

    /* The physical pages of the program that the process sees */
    vector<ulong> prog_shown() {

        vector<ulong> res;
        ulong pa;

        for (size_t n = 0; n < prog_pages; n++) {
            if (!get_mapping2(nullptr, (void *)(prog_area + n*PAGE_SIZE), &pa))
                res.push_back(pa);
        }

        return res;
    }
};

/*
 * The end of an address space: what can be seen where it can be preempted, when
 * its page directory is destroyed and when some memory is given back.
 */
class watched_end : public preemption_points {
public:

    function<void()> on_pdir_destroy;
    function<void(void *)> on_kfree;
    int pdir_destroy_calls = 0;

    void pdir_destroy(pdir_t *pdir) override {
        on_pdir_destroy();
        pdir_destroy_calls++;
        preemption_points::pdir_destroy(pdir);
    }

    void general_kfree(void *ptr, size_t *size, u32 flags) override {
        on_kfree(ptr);
        preemption_points::general_kfree(ptr, size, flags);
    }
};

/*
 * As long as a page of a program is mapped, nobody can change its file, and the
 * file doesn't give the page back, also when it has no name anymore. The pages
 * stay there for pdir_destroy(), after the munmap() of all the other files.
 */
TEST_F(ramfs_program, file_does_not_change_until_the_pages_are_gone)
{
    for (const bool removed : { false, true }) {

        SCOPED_TRACE(removed ? "The file is removed" : "The file has a name");
        struct user_mapping *um;

        ASSERT_NO_FATAL_FAILURE(start());
        ASSERT_NO_FATAL_FAILURE(as_other([&] { open_program(); }));
        ASSERT_TRUE((um = add_segment()) != nullptr);
        ASSERT_EQ(vfs_mmap(um, pdir, 0), 0);
        ASSERT_EQ(prog_shown().size(), prog_pages);

        if (removed)
            as_other([&] { ASSERT_EQ(vfs_unlink(path), 0); });

        {
            watched_end w;

            w.at_point = [&](int) {
                if (!removed && !prog_shown().empty()) {
                    EXPECT_FALSE(can_be_written());
                }
            };

            w.on_pdir_destroy = [&] {
                EXPECT_EQ(shown_pages(), 0u);
                EXPECT_EQ(prog_shown().size(), prog_pages);
            };

            w.on_kfree = [&](void *ptr) {
                EXPECT_THAT(prog_shown(), Not(Contains(LIN_VA_TO_PA(ptr))));
            };

            destroy_address_space(exchange(pi.mi, nullptr));
            EXPECT_EQ(w.pdir_destroy_calls, 1);
            EXPECT_GT(w.count, 0);
        }

        EXPECT_TRUE(prog_shown().empty());

        if (!removed) {
            EXPECT_TRUE(can_be_written());
        }
    }
}

/*
 * The loader can fail at any step, and then it throws away what it has made so
 * far: the file is not busy anymore, and no memory is left.
 */
TEST_F(ramfs_program, address_space_that_is_half_built)
{
    struct user_mapping *um;

    const vector<pair<const char *, function<void()>>> steps = {

        { "the file of the program", [&] {
            as_other([&] { open_program(); });
            EXPECT_FALSE(can_be_written());
        } },

        { "a segment that is not mapped yet", [&] {
            ASSERT_TRUE((um = add_segment()) != nullptr);
        } },

        { "a segment with no memory for all of its pages", [&] {
            set_map_page_limit(prog_pages / 2);
            EXPECT_EQ(vfs_mmap(um, pdir, 0), -ENOMEM);
            set_map_page_limit(-1);
        } },

        { "a whole segment", [&] {
            EXPECT_EQ(vfs_mmap(um, pdir, 0), 0);
            EXPECT_EQ(prog_shown().size(), prog_pages);
        } },

        { "the stack", [&] {
            ASSERT_TRUE(new_user_mapping(pi.mi, USER_MAPPING_STACK, nullptr,
                                         (void *)(256 * MB), PAGE_SIZE, 0,
                                         PROT_READ | PROT_WRITE) != nullptr);
        } },
    };

    for (size_t count = 0; count <= steps.size(); count++) {

        const size_t used_mem = debug_kmalloc_get_used_mem();
        SCOPED_TRACE(count ? steps[count - 1].first : "nothing");

        pi.mi = alloc_mappings_info(pdir);
        ASSERT_NE(pi.mi, nullptr);

        for (size_t i = 0; i < count; i++)
            ASSERT_NO_FATAL_FAILURE(steps[i].second());

        destroy_address_space(exchange(pi.mi, nullptr));
        EXPECT_TRUE(prog_shown().empty());
        EXPECT_TRUE(can_be_written());
        EXPECT_EQ(debug_kmalloc_get_used_mem(), used_mem);
    }
}
