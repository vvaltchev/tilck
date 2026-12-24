/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_mm.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/utils.h>

#include <tilck/kernel/hal.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/self_tests.h>

struct vmem_block {
    void *ptr;
    size_t size;
};

static struct vmem_block vmem_blocks[128];

/* Reserves all that is left of the hi vmem. Returns the number of blocks */
static u32 reserve_all_hi_vmem(void)
{
    u32 n = 0;

    for (size_t sz = HI_VMEM_SIZE; sz >= PAGE_SIZE; sz /= 2) {

        void *ptr;

        while ((ptr = hi_vmem_reserve(sz))) {
            VERIFY(n < ARRAY_SIZE(vmem_blocks));
            vmem_blocks[n++] = (struct vmem_block) { .ptr = ptr, .size = sz };
        }
    }

    return n;
}

/*
 * vmalloc() uses the hi vmem when kmalloc() fails. If there is no room there
 * either, it fails too, and it must not have mapped anything: in particular,
 * at address zero.
 */
void selftest_vmalloc_no_vmem(void)
{
    ulong unused_pa;
    void *ptr;
    u32 n;

    if (!DEBUG_CHECKS) {
        printk("vmalloc_no_vmem: needs DEBUG_CHECKS=1\n");
        se_regular_end();
        return;
    }

    /* Nobody else must need the hi vmem while there is none left */
    disable_preemption();
    {
        n = reserve_all_hi_vmem();
        debug_kmalloc_inject_fail_next();
        ptr = vmalloc(4 * PAGE_SIZE);

        for (u32 i = 0; i < n; i++)
            hi_vmem_release(vmem_blocks[i].ptr, vmem_blocks[i].size);
    }
    enable_preemption();

    printk("blocks of hi vmem reserved: %u, vmalloc(): %p\n", n, ptr);
    VERIFY(n > 0);
    VERIFY(!ptr);
    VERIFY(get_mapping2(get_kernel_pdir(), NULL, &unused_pa) < 0);

    /* With the hi vmem back, the same allocation works */
    debug_kmalloc_inject_fail_next();
    ptr = vmalloc(4 * PAGE_SIZE);
    VERIFY((ulong)ptr >= HI_VMEM_START);
    vfree2(ptr, 4 * PAGE_SIZE);
    se_regular_end();
}

REGISTER_SELF_TEST(vmalloc_no_vmem, se_short, &selftest_vmalloc_no_vmem)
