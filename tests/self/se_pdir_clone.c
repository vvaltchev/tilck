/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_global.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/utils.h>

#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/self_tests.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/paging_hw.h>
#include <tilck/kernel/pageframe.h>
#include <tilck/kernel/fault_resumable.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/kmalloc_debug.h>

#if defined(__i386__) || defined(__riscv)

/*
 * The user pages of the page directory that these tests clone: in three page
 * tables and, on riscv64, below two entries of its top level. The first page
 * is the zero page, the second one is shared, the others are private. On i386,
 * pdir_clone() copies the first page table, for its shared page, and makes the
 * new page directory use the same other two.
 */
static const struct {

    ulong vaddr;
    u32 pages;

} clone_test_areas[] =
{
    { .vaddr = 0x08000000, .pages = 3 },
    { .vaddr = 0x08400000, .pages = 5 },
    { .vaddr = 0x48000000, .pages = 3 },
};

typedef pdir_t *(*pdir_clone_func)(pdir_t *pdir);

/* The shared page. This is its file, with a reference of its own to the page */
static void *clone_test_file_page;

/* What each 32-bit word of the n-th page contains */
static u32 clone_test_page_val(u32 n)
{
    return n ? 0xabcd0000 + n : 0;
}

static pdir_t *clone_test_create_pdir(void)
{
    pdir_t *const pdir = pdir_clone(get_kernel_pdir());
    ulong pa;
    u32 n = 0;

    VERIFY(pdir != NULL);

    for (u32 i = 0; i < ARRAY_SIZE(clone_test_areas); i++) {
        for (u32 j = 0; j < clone_test_areas[i].pages; j++, n++) {

            void *const va = TO_PTR(clone_test_areas[i].vaddr + j * PAGE_SIZE);
            u32 fl = PAGING_FL_RWUS;

            pa = 0;

            if (n == 0) {
                VERIFY(map_zero_page(pdir, va, PAGING_FL_RWUS) == 0);
                continue;
            }

            if (n == 1) {

                VERIFY((clone_test_file_page = kmalloc(PAGE_SIZE)) != NULL);
                pa = LIN_VA_TO_PA(clone_test_file_page);
                pf_ref_count_inc(pa);
                fl |= PAGING_FL_SHARED;

            } else {

                fl |= PAGING_FL_DO_ALLOC;
            }

            VERIFY(map_page(pdir, va, pa, fl) == 0);
            VERIFY(get_mapping2(pdir, va, &pa) == 0);
            memset32(PA_TO_LIN_VA(pa), clone_test_page_val(n), PAGE_SIZE / 4);
        }
    }

    return pdir;
}

/* Nobody maps the shared page anymore: only its file has it, and frees it */
static void clone_test_free_file_page(void)
{
    VERIFY(pf_ref_count_dec(LIN_VA_TO_PA(clone_test_file_page)) == 0);
    kfree2(clone_test_file_page, PAGE_SIZE);
}

/* Checks that each page is there, writable for its process, and unchanged */
static void clone_test_check_pdir(pdir_t *pdir)
{
    enum page_state state;
    ulong pa;
    u32 n = 0;

    for (u32 i = 0; i < ARRAY_SIZE(clone_test_areas); i++) {
        for (u32 j = 0; j < clone_test_areas[i].pages; j++, n++) {

            void *const va = TO_PTR(clone_test_areas[i].vaddr + j * PAGE_SIZE);
            const u32 *words;

            state = get_page_state(pdir, va);
            VERIFY(state == PAGE_STATE_RW || state == PAGE_STATE_COW);

            VERIFY(get_mapping2(pdir, va, &pa) == 0);
            words = PA_TO_LIN_VA(pa);

            for (u32 k = 0; k < PAGE_SIZE / 4; k++)
                VERIFY(words[k] == clone_test_page_val(n));
        }
    }
}

static size_t clone_test_get_used_mem(void)
{
    struct debug_kmalloc_heap_info hi;
    size_t used = 0;

    for (int i = 0; debug_kmalloc_get_heap_info(i, &hi); i++)
        used += hi.mem_allocated;

    return used;
}

/*
 * Makes each allocation of `clone` fail in turn, until it succeeds. Returns the
 * number of times it failed.
 */
static u32 clone_test_fail_each_alloc(pdir_t *pdir, pdir_clone_func clone)
{
    const size_t used_mem = clone_test_get_used_mem();
    pdir_t *new_pdir;
    u32 count = 0;

    while (true) {

        debug_kmalloc_inject_fail_after(count);

        if ((new_pdir = clone(pdir)))
            break;

        clone_test_check_pdir(pdir);
        VERIFY(clone_test_get_used_mem() == used_mem);
        count++;
    }

    /* The failure is still armed, for the first allocation after the clone */
    VERIFY(kmalloc(PAGE_SIZE) == NULL);

    clone_test_check_pdir(new_pdir);
    pdir_destroy(new_pdir);
    clone_test_check_pdir(pdir);
    VERIFY(clone_test_get_used_mem() == used_mem);
    return count;
}

/*
 * A fork() that runs out of memory while it clones the page directory of the
 * parent, at any point, leaves the parent as it was and no memory allocated.
 *
 * With the interrupts disabled, as nothing else must allocate memory: neither
 * take the failure meant for the clone, nor change the amount in use.
 */
void selftest_pdir_clone_oom(void)
{
    size_t used_mem;
    pdir_t *pdir;
    u32 cow, deep;
    ulong var;

    if (!DEBUG_CHECKS) {
        printk("pdir_clone_oom: needs DEBUG_CHECKS=1 for kmalloc failures\n");
        se_regular_end();
        return;
    }

    disable_preemption();
    disable_interrupts(&var);
    {
        used_mem = clone_test_get_used_mem();
        pdir = clone_test_create_pdir();

        cow = clone_test_fail_each_alloc(pdir, &pdir_clone);
        deep = clone_test_fail_each_alloc(pdir, &pdir_deep_clone);

        pdir_destroy(pdir);
        clone_test_free_file_page();
        VERIFY(clone_test_get_used_mem() == used_mem);
    }
    enable_interrupts(&var);
    enable_preemption();

    printk("pdir_clone(): %u failures\n", cow);
    printk("pdir_deep_clone(): %u failures\n", deep);
    se_regular_end();
}

REGISTER_SELF_TEST(pdir_clone_oom, se_short, &selftest_pdir_clone_oom)

/* Clones a page directory that maps the page of a device at `paddr` */
static void clone_test_dev_page(ulong paddr)
{
    static const pdir_clone_func funcs[] = { &pdir_clone, &pdir_deep_clone };

    void *const va = TO_PTR(clone_test_areas[0].vaddr);
    const u32 fl = PAGING_FL_RWUS | PAGING_FL_SHARED;
    pdir_t *pdir, *new_pdir;
    ulong pa;

    pdir = pdir_clone(get_kernel_pdir());
    VERIFY(pdir != NULL);
    VERIFY(map_page(pdir, va, paddr, fl) == 0);

    for (u32 i = 0; i < ARRAY_SIZE(funcs); i++) {

        disable_preemption();
        {
            new_pdir = funcs[i](pdir);
        }
        enable_preemption();

        VERIFY(new_pdir != NULL);
        VERIFY(get_page_state(pdir, va) == PAGE_STATE_RW);
        VERIFY(get_page_state(new_pdir, va) == PAGE_STATE_RW);
        VERIFY(get_mapping2(new_pdir, va, &pa) == 0);
        VERIFY(pa == paddr);
        pdir_destroy(new_pdir);
    }

    pdir_destroy(pdir);
}

/*
 * The memory of a device, like a framebuffer, has no ref-counts: the clone of a
 * page directory maps its pages too, shared and writable, and the destruction
 * of a page directory does not free them.
 *
 * The memory with ref-counts is the one of the linear mapping: the addresses
 * here are far past it, whatever is there. The test does not access them.
 */
void selftest_pdir_clone_dev(void)
{
    clone_test_dev_page(LIN_VA_TO_PA(LINEAR_MAPPING_END) + LINEAR_MAPPING_SIZE);

    if (NBITS == 64) {

        /* 4 GB above a page with a ref-count: the same lower 32 bits */
        const ulong ram_paddr = LIN_VA_TO_PA(get_kernel_pdir());

        clone_test_dev_page(ram_paddr + (ulong)(4096ull * MB));
    }

    se_regular_end();
}

REGISTER_SELF_TEST(pdir_clone_dev, se_short, &selftest_pdir_clone_dev)

/* More pages than what the TLB forgets one by one: see struct tlb_batch */
#define CLONE_TLB_VADDR                          0x08440000
#define CLONE_TLB_PAGES             (TLB_BATCH_MAX_PAGES + 4)

static u32 clone_test_first_word(pdir_t *pdir, ulong vaddr)
{
    ulong pa;
    VERIFY(get_mapping2(pdir, TO_PTR(vaddr), &pa) == 0);
    return *(u32 *)PA_TO_LIN_VA(pa);
}

/* Writes `val` where the CPU can, with what it knows of the page tables */
static void clone_test_write(ulong vaddr, u32 val)
{
    *(volatile u32 *)TO_PTR(vaddr) = val;
}

/*
 * The CPU knows that the pages of `pdir` are writable, in the area that begins
 * at `vaddr`. Right after the clone, it must not know that anymore: otherwise,
 * a write would change the page of the clone as well.
 */
static void clone_test_tlb(pdir_t *pdir, ulong vaddr, u32 pages)
{
    pdir_t *new_pdir;

    /* After this one, only the pages that we write to are writable again */
    VERIFY((new_pdir = pdir_clone(pdir)) != NULL);
    pdir_destroy(new_pdir);

    /*
     * The first time, each write is a fault, and the CPU can forget all the
     * other pages there. The second time, it learns that they are writable.
     */
    for (u32 i = 0; i < 2 * pages; i++)
        clone_test_write(vaddr + (i % pages) * PAGE_SIZE, 1000 + i % pages);

    VERIFY((new_pdir = pdir_clone(pdir)) != NULL);

    for (u32 i = 0; i < pages; i++)
        clone_test_write(vaddr + i * PAGE_SIZE, 2000 + i);

    for (u32 i = 0; i < pages; i++) {
        const ulong va = vaddr + i * PAGE_SIZE;
        VERIFY(clone_test_first_word(new_pdir, va) == 1000 + i);
        VERIFY(clone_test_first_word(pdir, va) == 2000 + i);
    }

    pdir_destroy(new_pdir);
}

/*
 * After the clone of the page directory in use, there is no write to a page
 * that is not copied before: neither with few pages, nor with many of them, nor
 * when they are in a page table that the clone shares, on i386.
 *
 * It looks at the CPU right after pdir_clone(), as it's enough that somebody
 * flushes the TLB for another reason, later in a fork(), to hide a mistake.
 */
void selftest_pdir_clone_tlb(void)
{
    pdir_t *const saved_pdir = get_curr_pdir();
    const u32 fl = PAGING_FL_RWUS | PAGING_FL_DO_ALLOC;
    pdir_t *pdir;
    ulong var;

    disable_preemption();
    disable_interrupts(&var);
    {
        pdir = clone_test_create_pdir();

        for (u32 i = 0; i < CLONE_TLB_PAGES; i++) {
            void *const va = TO_PTR(CLONE_TLB_VADDR + i * PAGE_SIZE);
            VERIFY(map_page(pdir, va, 0, fl) == 0);
        }

        set_curr_pdir(pdir);

        /* The private page that is in the same table as the shared one */
        clone_test_tlb(pdir, clone_test_areas[0].vaddr + 2 * PAGE_SIZE, 1);

        /* A few pages, and then many of them */
        clone_test_tlb(pdir, clone_test_areas[2].vaddr, 3);
        clone_test_tlb(pdir, CLONE_TLB_VADDR, CLONE_TLB_PAGES);

        set_curr_pdir(saved_pdir);
        pdir_destroy(pdir);
        clone_test_free_file_page();
    }
    enable_interrupts(&var);
    enable_preemption();
    se_regular_end();
}

REGISTER_SELF_TEST(pdir_clone_tlb, se_short, &selftest_pdir_clone_tlb)

#ifdef __i386__

/* The page tables that map private pages only: see clone_test_areas */
#define SHARED_PT_VA1                                    0x08400000
#define SHARED_PT_VA2                                    0x48000000

/* What the tests write there: not the value of a page */
#define SHARED_PT_VAL                                    0x12345678

static enum page_state clone_test_state(pdir_t *pdir, ulong vaddr)
{
    return get_page_state(pdir, TO_PTR(vaddr));
}

static int clone_test_own_ptable(pdir_t *pdir, ulong vaddr)
{
    return make_ptables_private(pdir, TO_PTR(vaddr), PAGE_SIZE);
}

/* The memory that is in use now and was not when it was `*used`: update it */
static size_t clone_test_new_mem(size_t *used)
{
    const size_t prev = *used;
    *used = clone_test_get_used_mem();
    return *used - prev;
}

/*
 * pdir_clone() copies no page table with private pages only. Each of the page
 * directories that use one gets a copy when it needs a table of its own, except
 * for the last one, which keeps the original, and nothing is left at the end.
 */
void selftest_shared_ptables(void)
{
    pdir_t *a, *b, *c;
    size_t start, used;
    ulong var;

    disable_preemption();
    disable_interrupts(&var);
    {
        start = clone_test_get_used_mem();
        a = clone_test_create_pdir();
        used = clone_test_get_used_mem();
        VERIFY(clone_test_state(a, SHARED_PT_VA1) == PAGE_STATE_RW);

        /* The new page directory and the only table with a shared page */
        VERIFY((b = pdir_clone(a)) != NULL);
        VERIFY(clone_test_new_mem(&used) == 2 * PAGE_SIZE);
        VERIFY((c = pdir_clone(b)) != NULL);
        VERIFY(clone_test_new_mem(&used) == 2 * PAGE_SIZE);

        VERIFY(clone_test_state(a, SHARED_PT_VA1) == PAGE_STATE_COW);
        VERIFY(clone_test_state(b, SHARED_PT_VA1) == PAGE_STATE_COW);
        VERIFY(clone_test_state(c, SHARED_PT_VA1) == PAGE_STATE_COW);

        /* The second one of three: a copy, only once and for that table only */
        VERIFY(clone_test_own_ptable(b, SHARED_PT_VA1) == 0);
        VERIFY(clone_test_new_mem(&used) == PAGE_SIZE);
        VERIFY(clone_test_own_ptable(b, SHARED_PT_VA1) == 0);
        VERIFY(clone_test_new_mem(&used) == 0);

        /* The first one: another copy. The third one is the last: no copy */
        VERIFY(clone_test_own_ptable(a, SHARED_PT_VA1) == 0);
        VERIFY(clone_test_new_mem(&used) == PAGE_SIZE);
        VERIFY(clone_test_own_ptable(c, SHARED_PT_VA1) == 0);
        VERIFY(clone_test_new_mem(&used) == 0);

        clone_test_check_pdir(a);
        clone_test_check_pdir(b);
        clone_test_check_pdir(c);

        /* The other table has two users less: the last one keeps it */
        pdir_destroy(a);
        clone_test_check_pdir(b);
        pdir_destroy(c);
        clone_test_check_pdir(b);

        used = clone_test_get_used_mem();
        VERIFY(clone_test_own_ptable(b, SHARED_PT_VA2) == 0);
        VERIFY(clone_test_new_mem(&used) == 0);

        /* Its pages were never copied, nor marked as CoW: they are writable */
        VERIFY(clone_test_state(b, SHARED_PT_VA2) == PAGE_STATE_RW);
        clone_test_check_pdir(b);

        pdir_destroy(b);
        clone_test_free_file_page();
        VERIFY(clone_test_get_used_mem() == start);
    }
    enable_interrupts(&var);
    enable_preemption();
    se_regular_end();
}

REGISTER_SELF_TEST(shared_ptables, se_short, &selftest_shared_ptables)

/* Does a write of the kernel at `vaddr`, in the current pdir, fail? */
static bool clone_test_write_fails(ulong vaddr, u32 val, long *reason)
{
    const u32 r = fault_resumable_call(1 << FAULT_PAGE_FAULT, memcpy, 3,
                                       TO_PTR(vaddr), &val, sizeof(val));

    *reason = r ? get_curr_task()->fault_resume_reason : 0;
    return r != 0;
}

/*
 * A write that needs a copy of a page table fails with -ENOMEM if there is no
 * memory for it, as when there is none for the copy of the page, and succeeds
 * when there is. In no case the other user of the table sees anything.
 */
void selftest_shared_ptable_oom(void)
{
    const ulong va = SHARED_PT_VA1;
    const ulong ro_va = SHARED_PT_VA1 + 16 * PAGE_SIZE;
    const u32 ro_fl = PAGING_FL_US | PAGING_FL_DO_ALLOC | PAGING_FL_ZERO_PG;
    pdir_t *const saved_pdir = get_curr_pdir();
    size_t start, used;
    pdir_t *a, *b;
    long reason;
    u32 val;
    ulong var;

    if (!DEBUG_CHECKS) {
        printk("shared_ptable_oom: needs DEBUG_CHECKS=1 for kmalloc fails\n");
        se_regular_end();
        return;
    }

    disable_preemption();
    disable_interrupts(&var);
    {
        start = clone_test_get_used_mem();
        a = clone_test_create_pdir();
        VERIFY(map_page(a, TO_PTR(ro_va), 0, ro_fl) == 0);
        VERIFY((b = pdir_clone(a)) != NULL);

        used = clone_test_get_used_mem();
        val = clone_test_first_word(a, va);
        set_curr_pdir(a);

        /* No memory for the table: for unmapping there, then for a write */
        debug_kmalloc_inject_fail_next();
        VERIFY(clone_test_own_ptable(a, va) == -ENOMEM);
        VERIFY(clone_test_new_mem(&used) == 0);

        debug_kmalloc_inject_fail_next();
        VERIFY(clone_test_write_fails(va, SHARED_PT_VAL, &reason));
        VERIFY(reason == -ENOMEM);
        VERIFY(clone_test_new_mem(&used) == 0);

        /* A page that is just read-only is a real fault: no copy for it */
        VERIFY(clone_test_state(a, ro_va) == PAGE_STATE_RO);
        VERIFY(clone_test_write_fails(ro_va, SHARED_PT_VAL, &reason));
        VERIFY(reason == 0);
        VERIFY(clone_test_new_mem(&used) == 0);

        /* There is memory for the table, but not for the page */
        debug_kmalloc_inject_fail_after(1);
        VERIFY(clone_test_write_fails(va, SHARED_PT_VAL, &reason));
        VERIFY(reason == -ENOMEM);
        VERIFY(clone_test_new_mem(&used) == PAGE_SIZE);
        VERIFY(clone_test_first_word(a, va) == val);

        /* There is memory for both */
        VERIFY(!clone_test_write_fails(va, SHARED_PT_VAL, &reason));
        VERIFY(clone_test_new_mem(&used) == PAGE_SIZE);
        VERIFY(clone_test_first_word(a, va) == SHARED_PT_VAL);
        VERIFY(clone_test_state(a, va) == PAGE_STATE_RW);

        set_curr_pdir(saved_pdir);
        clone_test_check_pdir(b);
        pdir_destroy(a);
        clone_test_check_pdir(b);
        pdir_destroy(b);
        clone_test_free_file_page();
        VERIFY(clone_test_get_used_mem() == start);
    }
    enable_interrupts(&var);
    enable_preemption();
    se_regular_end();
}

REGISTER_SELF_TEST(shared_ptable_oom, se_short, &selftest_shared_ptable_oom)

#endif /* __i386__ */
#endif /* defined(__i386__) || defined(__riscv) */
