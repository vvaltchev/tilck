/* SPDX-License-Identifier: BSD-2-Clause */

#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include "mocking.h"
#include "kernel_init_funcs.h"

extern "C" {
    #include <tilck_gen_headers/config_mm.h>
    #include <tilck/kernel/errno.h>
    #include <tilck/kernel/process.h>
    #include <tilck/kernel/process_int.h>
    #include <tilck/kernel/process_mm.h>
    #include <tilck/kernel/sched.h>
    #include <tilck/kernel/paging.h>
    #include <tilck/kernel/syscalls.h>
    #include <tilck/kernel/fs/vfs.h>
    #include <kernel/kmalloc/kmalloc_heap_struct.h> // kmalloc private header
    #include <sys/mman.h>

    void set_map_page_limit(int pages);
}

using namespace std;
using namespace testing;

/*
 * Counts the sections of one preempt_lock, and checks that each one begins
 * with the preemption enabled: so, that it's not a part of a longer one.
 */
class sections_counter : public KernelSingleton {
public:

    struct preempt_lock *lock = nullptr;
    int sections = 0;
    int inside_another = 0;

    void debug_preempt_lock_acquired(struct preempt_lock *l) override {

        if (l == lock && l->count == 1) {

            sections++;

            /* Here, the preemption is disabled just by `l` itself */
            if (get_preempt_disable_count() != 1)
                inside_another++;
        }

        KernelSingleton::debug_preempt_lock_acquired(l);
    }
};

/* A process with an empty heap, as the current one */
class process_mm : public Test {
public:

    const ulong pg = PAGE_SIZE;
    char *const heap = (char *)(256 * MB);

    process pi = {};
    task ti = {};
    task *prev = nullptr;
    int saved_count = 0;

    void SetUp() override {

        init_kmalloc_for_tests();

        ti.tid = 100;
        ti.pi = &pi;
        pi.pid = 100;
        pi.mi = alloc_mappings_info(nullptr);
        ASSERT_NE(pi.mi, nullptr);

        pi.mi->brk_region = new_user_mapping(pi.mi,
                                             USER_MAPPING_HEAP,
                                             nullptr,
                                             heap,
                                             0,
                                             0,
                                             PROT_READ | PROT_WRITE);

        ASSERT_NE(pi.mi->brk_region, nullptr);

        prev = get_curr_task();
        set_curr_task(&ti);
        saved_count = get_preempt_disable_count();
        force_enable_preemption();         /* a task's context */
    }

    void TearDown() override {

        while (get_preempt_disable_count() < saved_count)
            disable_preemption();

        set_map_page_limit(-1);
        set_curr_task(prev);
        free_mappings_info(pi.mi);
    }

    bool mapped(void *va) {
        ulong pa;
        return !get_mapping2(nullptr, va, &pa);
    }

    size_t heap_len() {
        return pi.mi->brk_region->len;
    }

    /* As kmutex_is_curr_task_holding_lock(), which only debug builds have */
    bool layout_locked() {
        return pi.mi->layout_lock.owner_task == &ti;
    }
};

/*
 * brk() maps each page in a section of its own, and one more makes the region
 * longer: between two of them, anybody can run.
 */
TEST_F(process_mm, brk_grows_one_page_for_each_section)
{
    sections_counter counter;

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    counter.lock = &pi.mi->aspace_lock;

    ASSERT_EQ(sys_brk(heap + 8 * pg), heap + 8 * pg);
    EXPECT_EQ(counter.sections, 8 + 1);
    EXPECT_EQ(counter.inside_another, 0);
    EXPECT_TRUE(is_preemption_enabled());
    EXPECT_FALSE(layout_locked());
    EXPECT_EQ(heap_len(), 8 * pg);

    for (int i = 0; i < 8; i++)
        EXPECT_TRUE(mapped(heap + i * pg)) << "page " << i;

    EXPECT_FALSE(mapped(heap + 8 * pg));
}

/* The same when it un-maps them, after the region got shorter */
TEST_F(process_mm, brk_shrinks_one_page_for_each_section)
{
    sections_counter counter;

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    ASSERT_EQ(sys_brk(heap + 8 * pg), heap + 8 * pg);
    counter.lock = &pi.mi->aspace_lock;

    ASSERT_EQ(sys_brk(heap + 3 * pg), heap + 3 * pg);
    EXPECT_EQ(counter.sections, 1 + 5);
    EXPECT_EQ(counter.inside_another, 0);
    EXPECT_TRUE(is_preemption_enabled());
    EXPECT_EQ(heap_len(), 3 * pg);

    for (int i = 0; i < 8; i++)
        EXPECT_EQ(mapped(heap + i * pg), i < 3) << "page " << i;
}

/* With no memory for all the pages, the break stops at the last one mapped */
TEST_F(process_mm, brk_stops_where_the_memory_ends)
{
    set_map_page_limit(5);

    ASSERT_EQ(sys_brk(heap + 8 * pg), heap + 5 * pg);
    EXPECT_EQ(sys_brk(nullptr), heap + 5 * pg);
    EXPECT_EQ(heap_len(), 5 * pg);
    EXPECT_TRUE(mapped(heap + 4 * pg));
    EXPECT_FALSE(mapped(heap + 5 * pg));
    EXPECT_TRUE(is_preemption_enabled());
    EXPECT_FALSE(layout_locked());
}

/* A page already there, above the break: the break doesn't move at all */
TEST_F(process_mm, brk_does_not_grow_over_a_mapped_page)
{
    ASSERT_EQ(map_page(nullptr, heap + 6 * pg, 16 * pg, 0), 0);

    ASSERT_EQ(sys_brk(heap + 8 * pg), heap);
    EXPECT_EQ(heap_len(), 0u);
    EXPECT_FALSE(mapped(heap));

    unmap_page(nullptr, heap + 6 * pg, false);
}

/* The same process, for mmap() of anonymous memory: it has none yet */
class process_mm_mmap : public process_mm {
public:

    const ulong area = USER_MMAP_BEGIN;      /* the first mapping goes here */

    void SetUp() override {

        process_mm::SetUp();

        /* It zeroes the pages at their user address: nothing is there, here */
        if (MMAP_NO_COW)
            GTEST_SKIP() << "With MMAP_NO_COW, mmap() writes to user memory";
    }

    ulong mmap_anon(size_t len, int prot = PROT_READ | PROT_WRITE) {
        const int flags = MAP_ANONYMOUS | MAP_PRIVATE;
        return (ulong)sys_mmap(nullptr, len, prot, flags, -1, 0);
    }

    /* munmap(), that leaves no lock in any case */
    int munmap_range(ulong va, size_t len) {

        const int rc = sys_munmap((void *)va, len);

        EXPECT_TRUE(is_preemption_enabled());
        EXPECT_FALSE(layout_locked());
        return rc;
    }

    void expect_pages(ulong va, int count, enum page_state state) {

        for (int i = 0; i < count; i++) {
            EXPECT_EQ(get_page_state(nullptr, (void *)(va + i * pg)), state)
                << "page " << i << " from " << (void *)va;
        }
    }

    /* The address and the length of what mmap() added to the list */
    vector<pair<ulong, size_t>> mmaps() {

        vector<pair<ulong, size_t>> res;
        struct user_mapping *um;

        list_for_each_ro(um, &pi.mi->mappings, pi_node) {
            if (um->type == USER_MAPPING_MMAP)
                res.emplace_back(um->vaddr, um->len);
        }

        return res;
    }
};

/*
 * mmap() takes the addresses and adds the mapping in one section, then it maps
 * each page in a section of its own.
 */
TEST_F(process_mm_mmap, mmap_maps_one_page_for_each_section)
{
    sections_counter counter;

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    counter.lock = &pi.mi->aspace_lock;

    ASSERT_EQ(mmap_anon(8 * pg), area);
    EXPECT_EQ(counter.sections, 1 + 8);
    EXPECT_EQ(counter.inside_another, 0);
    EXPECT_TRUE(is_preemption_enabled());
    EXPECT_FALSE(layout_locked());

    EXPECT_THAT(mmaps(), ElementsAre(Pair(area, 8 * pg)));
    expect_pages(area, 8, PAGE_STATE_COW);
    expect_pages(area + 8 * pg, 1, PAGE_STATE_ABSENT);
}

/* If it cannot be written, each page becomes read-only in one more section */
TEST_F(process_mm_mmap, mmap_read_only_has_one_more_section_for_each_page)
{
    sections_counter counter;

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    counter.lock = &pi.mi->aspace_lock;

    ASSERT_EQ(mmap_anon(8 * pg, PROT_READ), area);
    EXPECT_EQ(counter.sections, 1 + 8 + 8);
    EXPECT_EQ(counter.inside_another, 0);
    EXPECT_TRUE(is_preemption_enabled());

    /* Not even at their first write, as the copy-on-write ones */
    expect_pages(area, 8, PAGE_STATE_RO);
}

/* With no memory for all the pages, nothing is left: not even the addresses */
TEST_F(process_mm_mmap, mmap_leaves_nothing_when_the_memory_ends)
{
    set_map_page_limit(5);

    ASSERT_EQ(mmap_anon(8 * pg), (ulong)-ENOMEM);
    EXPECT_TRUE(is_preemption_enabled());
    EXPECT_FALSE(layout_locked());
    EXPECT_THAT(mmaps(), IsEmpty());
    expect_pages(area, 8, PAGE_STATE_ABSENT);

    set_map_page_limit(-1);
    ASSERT_EQ(mmap_anon(8 * pg), area);
}

/* munmap() of a whole mapping: its addresses can be used again */
TEST_F(process_mm_mmap, munmap_of_a_whole_mapping)
{
    ASSERT_EQ(mmap_anon(8 * pg), area);
    ASSERT_EQ(mmap_anon(8 * pg), area + 8 * pg);

    ASSERT_EQ(sys_munmap((void *)area, 8 * pg), 0);
    EXPECT_TRUE(is_preemption_enabled());
    EXPECT_FALSE(layout_locked());
    EXPECT_THAT(mmaps(), ElementsAre(Pair(area + 8 * pg, 8 * pg)));
    expect_pages(area, 8, PAGE_STATE_ABSENT);
    expect_pages(area + 8 * pg, 8, PAGE_STATE_COW);

    ASSERT_EQ(mmap_anon(8 * pg), area);
}

/* munmap() in the middle: a mapping for each side, and a hole to use again */
TEST_F(process_mm_mmap, munmap_in_the_middle_of_a_mapping)
{
    ASSERT_EQ(mmap_anon(8 * pg), area);
    ASSERT_EQ(sys_munmap((void *)(area + 2 * pg), 2 * pg), 0);

    EXPECT_THAT(mmaps(), ElementsAre(Pair(area, 2 * pg),
                                     Pair(area + 4 * pg, 4 * pg)));

    expect_pages(area, 2, PAGE_STATE_COW);
    expect_pages(area + 2 * pg, 2, PAGE_STATE_ABSENT);
    expect_pages(area + 4 * pg, 4, PAGE_STATE_COW);

    ASSERT_EQ(mmap_anon(2 * pg), area + 2 * pg);
}

/*
 * munmap() un-maps each page in a section of its own. For each mapping, there
 * is one more for its addresses, one for its bounds, if it gets shorter, and
 * one for the bounds of its first half, if it has to be split in two.
 */
TEST_F(process_mm_mmap, munmap_unmaps_one_page_for_each_section)
{
    /* Two mappings, [0, 8) and [10, 18), with a gap in the middle */
    const struct {
        int first, end;                    /* the pages to un-map */
        int sections;
        vector<pair<int, int>> left;       /* the first page and the length */
    } cases[] = {
        { 0, 8,  8 + 1,      { { 10, 8 }                     } }, /* one */
        { 0, 3,  3 + 2,      { { 3, 5 }, { 10, 8 }           } }, /* begin */
        { 5, 8,  3 + 2,      { { 0, 5 }, { 10, 8 }           } }, /* end */
        { 2, 5,  3 + 3,      { { 0, 2 }, { 5, 3 }, { 10, 8 } } }, /* inside */
        { 5, 13, 2 * (3+2),  { { 0, 5 }, { 13, 5 }           } }, /* of both */
        { 0, 18, 2 * (8+1),  {                               } }, /* both */
    };

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    for (const auto &c : cases) {

        vector<pair<ulong, size_t>> left;
        sections_counter counter;

        SCOPED_TRACE("[" + to_string(c.first) + ", " + to_string(c.end) + ")");
        ASSERT_EQ(mmap_anon(18 * pg), area);
        ASSERT_EQ(munmap_range(area + 8 * pg, 2 * pg), 0);

        counter.lock = &pi.mi->aspace_lock;
        ASSERT_EQ(munmap_range(area + c.first * pg, (c.end - c.first) * pg), 0);
        EXPECT_EQ(counter.sections, c.sections);
        EXPECT_EQ(counter.inside_another, 0);

        for (const auto &[first, count] : c.left) {
            left.emplace_back(area + first * pg, count * pg);
            expect_pages(area + first * pg, count, PAGE_STATE_COW);
        }

        EXPECT_THAT(mmaps(), UnorderedElementsAreArray(left));
        expect_pages(area + c.first * pg, c.end - c.first, PAGE_STATE_ABSENT);

        if (!c.left.empty()) {
            ASSERT_EQ(munmap_range(area, 18 * pg), 0);
        }
    }
}

/*
 * The addresses go back to the mmap heap 64 pages at a time, also when nothing
 * is aligned. Then, the heap is the same as if they went back all together.
 */
TEST_F(process_mm_mmap, munmap_gives_back_few_addresses_for_each_section)
{
    const int pages = 302;
    const struct {
        int first, count;                  /* strictly inside the mapping */
        int steps;
    } cases[] = {
        { 1,   64,  1 },
        { 1,   65,  2 },
        { 64,  128, 2 },
        { 3,   190, 3 },
        { 127, 173, 3 },
        { 1,   300, 5 },
    };

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    for (const auto &c : cases) {

        const ulong va = area + c.first * pg;
        size_t len = c.count * pg;
        struct kmalloc_heap *h, *exp;
        sections_counter counter;

        SCOPED_TRACE(to_string(c.count) + " from " + to_string(c.first));
        ASSERT_EQ(mmap_anon(pages * pg), area);
        exp = kmalloc_heap_dup(pi.mi->mmap_heap);
        ASSERT_NE(exp, nullptr);

        disable_preemption();
        {
            per_heap_kfree(exp,
                           (void *)va,
                           &len,
                           KFREE_FL_ALLOW_SPLIT |
                           KFREE_FL_MULTI_STEP  |
                           KFREE_FL_NO_ACTUAL_FREE);
        }
        enable_preemption();

        /* The pages, the bounds of the two halves, and the addresses */
        counter.lock = &pi.mi->aspace_lock;
        ASSERT_EQ(munmap_range(va, len), 0);
        EXPECT_EQ(counter.sections, c.count + 2 + c.steps);
        EXPECT_EQ(counter.inside_another, 0);

        h = pi.mi->mmap_heap;
        EXPECT_EQ(h->mem_allocated, exp->mem_allocated);
        ASSERT_EQ(h->metadata_size, exp->metadata_size);
        EXPECT_FALSE(memcmp(h->metadata_nodes,
                            exp->metadata_nodes,
                            h->metadata_size));

        kmalloc_destroy_heap(exp);
        kfree2(exp, kmalloc_get_heap_struct_size());
        ASSERT_EQ(munmap_range(area, pages * pg), 0);
    }
}

/* Each way to fail: nothing has changed, and nothing is locked */
TEST_F(process_mm_mmap, munmap_errors)
{
    ASSERT_EQ(mmap_anon(8 * pg), area);

    EXPECT_EQ(munmap_range(area, 0), -EINVAL);
    EXPECT_EQ(munmap_range(area + 1, pg), -EINVAL);
    EXPECT_EQ(munmap_range(area - pg, pg), -EINVAL);

    /* No memory for the private page tables, then for the second half */
    set_map_page_limit(0);
    EXPECT_EQ(munmap_range(area, 8 * pg), -ENOMEM);
    set_map_page_limit(-1);

    if (DEBUG_CHECKS) {
        debug_kmalloc_inject_fail(0, 0 /* min_size */);
        EXPECT_EQ(munmap_range(area + 2 * pg, 2 * pg), -ENOMEM);
    }

    EXPECT_THAT(mmaps(), ElementsAre(Pair(area, 8 * pg)));
    expect_pages(area, 8, PAGE_STATE_COW);
    ASSERT_EQ(mmap_anon(8 * pg), area + 8 * pg);
}

/*
 * Checks also the other locks, when they are acquired between two sections, as
 * the one of kmalloc() is: the preemption has to be enabled there.
 */
class gaps_counter : public sections_counter {
public:

    int locks_in_gaps = 0;
    int not_preemptible = 0;

    void debug_preempt_lock_acquired(struct preempt_lock *l) override {

        if (lock && !preempt_lock_is_held(lock) && l->count == 1) {

            locks_in_gaps++;

            if (get_preempt_disable_count() != 1)
                not_preemptible++;
        }

        sections_counter::debug_preempt_lock_acquired(l);
    }
};

/*
 * No room in the mmap heap: it grows between two sections, the one that finds
 * no addresses and the one that does.
 */
TEST_F(process_mm_mmap, mmap_heap_grows_between_two_sections)
{
    const size_t len = USER_MMAP_MIN_SZ;     /* all of it: one page is used */
    const int pages = USER_MMAP_MIN_SZ / PAGE_SIZE;
    gaps_counter counter;

    if (!DEBUG_CHECKS)
        GTEST_SKIP() << "It needs DEBUG_CHECKS";

    ASSERT_EQ(mmap_anon(pg), area);
    counter.lock = &pi.mi->aspace_lock;

    ASSERT_EQ(mmap_anon(len), area + len);
    EXPECT_EQ(counter.sections, 2 + pages);
    EXPECT_EQ(counter.inside_another, 0);
    EXPECT_GT(counter.locks_in_gaps, 0);     /* the memory for the new heap */
    EXPECT_EQ(counter.not_preemptible, 0);
    EXPECT_THAT(mmaps(), ElementsAre(Pair(area, pg), Pair(area + len, len)));
}

/* What the fault function of a file has found, when it was called */
struct file_fault {

    struct user_mapping *um;
    ulong vaddr;
    bool write;
    bool layout_locked;
    bool aspace_locked;
    bool preemptible;
};

/* The same process, with two mappings of a file that the tests give pages to */
class process_mm_file : public process_mm {

    struct file_ops fops = {};
    struct fs_handle_base file = {};

    static process_mm_file *curr_test;

    static int handle_fault(struct user_mapping *um, void *va, bool write) {

        struct mappings_info *const mi = curr_test->pi.mi;

        curr_test->faults.push_back({
            um,
            (ulong)va,
            write,
            curr_test->layout_locked(),
            preempt_lock_is_held(&mi->aspace_lock),
            is_preemption_enabled()
        });

        return curr_test->file_rc;
    }

public:

    const ulong rw_area = 128 * MB;
    const ulong ro_area = 160 * MB;
    const ulong nowhere = 192 * MB;

    int file_rc = 0;                 /* the answer of the file */
    vector<file_fault> faults;       /* the calls of its fault function */
    struct user_mapping *rw_um = nullptr;

    void SetUp() override {

        process_mm::SetUp();
        curr_test = this;
        fops.handle_fault = &handle_fault;
        file.fops = &fops;
        retain_obj(&file);           /* our reference: nobody closes it */

        rw_um = add_mapping(&file, rw_area, PROT_READ | PROT_WRITE);
        add_mapping(&file, ro_area, PROT_READ);
    }

    struct user_mapping *add_mapping(fs_handle h, ulong va, int prot) {

        struct user_mapping *um = new_user_mapping(pi.mi,
                                                   USER_MAPPING_MMAP,
                                                   h,
                                                   (void *)va,
                                                   4 * pg,
                                                   0,
                                                   prot);
        EXPECT_NE(um, nullptr);
        return um;
    }

    /* user_load_file_page(), that leaves no lock in any case */
    int load(ulong va, bool write) {

        const int rc = user_load_file_page(va, write);

        EXPECT_FALSE(layout_locked());
        EXPECT_TRUE(is_preemption_enabled());
        return rc;
    }

    /* user_prepare_range(), and the addresses that the file was called for */
    int prepare(ulong va, size_t len, bool write, vector<ulong> *called) {

        faults.clear();
        called->clear();

        const int rc = user_prepare_range((void *)va, len, write);

        for (const auto &f : faults)
            called->push_back(f.vaddr);

        EXPECT_FALSE(layout_locked());
        EXPECT_TRUE(is_preemption_enabled());
        return rc;
    }
};

process_mm_file *process_mm_file::curr_test;

/*
 * The file is called with layout_lock held and the preemption enabled: so, it
 * can wait, and the mapping stays there. Nothing at all is done with
 * aspace_lock held, and the search of the mapping neither.
 */
TEST_F(process_mm_file, load_calls_the_file_with_layout_lock_only)
{
    sections_counter counter;

    counter.lock = &pi.mi->aspace_lock;

    ASSERT_EQ(load(rw_area + pg, true), 0);
    ASSERT_EQ(faults.size(), 1u);
    EXPECT_EQ(faults[0].um, rw_um);
    EXPECT_EQ(faults[0].vaddr, rw_area + pg);
    EXPECT_TRUE(faults[0].write);
    EXPECT_TRUE(faults[0].layout_locked);
    EXPECT_FALSE(faults[0].aspace_locked);
    EXPECT_TRUE(faults[0].preemptible);

    /* In a release build nobody counts them */
    EXPECT_EQ(counter.sections, 0);

    ASSERT_EQ(load(ro_area, false), 0);
    ASSERT_EQ(faults.size(), 2u);
    EXPECT_FALSE(faults[1].write);
}

/* Each way to fail. Only for the last one the file is called */
TEST_F(process_mm_file, load_errors)
{
    const ulong anon = nowhere + 16 * MB;

    add_mapping(nullptr, anon, PROT_READ | PROT_WRITE);

    EXPECT_EQ(load(nowhere, false), -EFAULT);
    EXPECT_EQ(load(anon, false), -EFAULT);
    EXPECT_EQ(load(ro_area, true), -EFAULT);

    set_map_page_limit(0);
    EXPECT_EQ(load(rw_area, false), -ENOMEM);
    set_map_page_limit(-1);
    EXPECT_EQ(faults.size(), 0u);

    for (const int rc : { -ENXIO, -ENOMEM }) {
        file_rc = rc;
        faults.clear();
        EXPECT_EQ(load(rw_area, false), rc);
        EXPECT_EQ(faults.size(), 1u);
    }
}

/* For a system call, it's always a bad address, but when the memory is over */
TEST_F(process_mm_file, prepare_range_errors)
{
    const ulong end = rw_area + 4 * pg;
    vector<ulong> called;

    /* After the pages of the mapping, there's nothing */
    EXPECT_EQ(prepare(end - pg, pg + 1, false, &called), -EFAULT);
    EXPECT_THAT(called, ElementsAre(end - pg));

    EXPECT_EQ(prepare(ro_area, 1, true, &called), -EFAULT);
    EXPECT_THAT(called, IsEmpty());

    set_map_page_limit(0);
    EXPECT_EQ(prepare(rw_area, 1, false, &called), -ENOMEM);
    EXPECT_THAT(called, IsEmpty());
    set_map_page_limit(-1);

    /* The first page that the file doesn't have is the end of it */
    file_rc = -ENXIO;
    EXPECT_EQ(prepare(rw_area, 4 * pg, false, &called), -EFAULT);
    EXPECT_THAT(called, ElementsAre(rw_area));

    file_rc = -ENOMEM;
    EXPECT_EQ(prepare(rw_area, 4 * pg, false, &called), -ENOMEM);
    EXPECT_THAT(called, ElementsAre(rw_area));
}

/* The file is called just for the pages that cannot be used as they are */
TEST_F(process_mm_file, prepare_range_calls_the_file_only_if_needed)
{
    const ulong ro_page = rw_area + pg;
    const ulong cow_page = rw_area + 2 * pg;
    const ulong absent_page = rw_area + 3 * pg;
    const size_t count = 1;
    vector<ulong> called;

    ASSERT_EQ(map_page(nullptr, (void *)rw_area, 16 * pg, PAGING_FL_RWUS), 0);
    ASSERT_EQ(map_page(nullptr, (void *)ro_page, 17 * pg, PAGING_FL_US), 0);
    ASSERT_EQ(map_zero_pages(nullptr,
                             (void *)cow_page,
                             count,
                             PAGING_FL_RWUS), count);

    EXPECT_EQ(prepare(rw_area + 5, 4 * pg - 5, false, &called), 0);
    EXPECT_THAT(called, ElementsAre(absent_page));

    EXPECT_EQ(prepare(rw_area + 5, 4 * pg - 5, true, &called), 0);
    EXPECT_THAT(called, ElementsAre(ro_page, absent_page));
}
