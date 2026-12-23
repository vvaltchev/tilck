/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_global.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/utils.h>

#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/self_tests.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/kmalloc_debug.h>

#if defined(__i386__) || defined(__riscv)

/*
 * The user pages of the page directory that these tests clone: in three page
 * tables and, on riscv64, below two entries of its top level. The first page
 * is the zero page, the second one is shared, the others are private.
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
            u32 fl = PAGING_FL_RWUS | PAGING_FL_DO_ALLOC;

            if (n == 0) {
                VERIFY(map_zero_page(pdir, va, PAGING_FL_RWUS) == 0);
                continue;
            }

            if (n == 1)
                fl |= PAGING_FL_SHARED;

            VERIFY(map_page(pdir, va, 0, fl) == 0);
            VERIFY(get_mapping2(pdir, va, &pa) == 0);
            memset32(PA_TO_LIN_VA(pa), clone_test_page_val(n), PAGE_SIZE / 4);
        }
    }

    return pdir;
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

#endif /* defined(__i386__) || defined(__riscv) */
