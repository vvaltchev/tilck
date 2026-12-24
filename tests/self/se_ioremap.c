/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/utils.h>

#include <tilck/kernel/hal.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/paging_hw.h>
#include <tilck/kernel/self_tests.h>

#ifdef __riscv    /* the other architectures have no ioremap() */

/*
 * Maps the memory of a device, [paddr, paddr + size), checks that all of it is
 * mapped, un-maps it, and checks that none of it is. Returns its address.
 */
static void *ioremap_and_unmap(ulong paddr, size_t size)
{
    pdir_t *const pdir = get_kernel_pdir();
    char *const va = ioremap(paddr, size);
    ulong pa;

    VERIFY(va != NULL);

    for (size_t off = 0; off < size; off++) {
        VERIFY(get_mapping2(pdir, va + off, &pa) == 0);
        VERIFY(pa == paddr + off);
    }

    iounmap(va, size);

    for (size_t off = 0; off < size; off++)
        VERIFY(get_mapping2(pdir, va + off, &pa) < 0);

    return va;
}

/*
 * iounmap() removes the pages that ioremap() mapped, also when they are fewer
 * than the ones in the range reserved for them, and gives the range back: the
 * next ioremap() of the same size gets it.
 */
void selftest_ioremap(void)
{
    static const struct {
        ulong offset;    /* of the first byte, in its page */
        size_t size;
    } cases[] = {
        { 0,     0x100         },
        { 0,     PAGE_SIZE     },
        { 0xf80, 0x100         },
        { 0,     3 * PAGE_SIZE },
        { 0,     4 * PAGE_SIZE },
        { 0x10,  4 * PAGE_SIZE },
    };

    /* The test does not access this memory: no matter what is there */
    const ulong base = LIN_VA_TO_PA(LINEAR_MAPPING_END) + LINEAR_MAPPING_SIZE;

    for (u32 i = 0; i < ARRAY_SIZE(cases); i++) {

        const ulong paddr = base + cases[i].offset;
        const size_t size = cases[i].size;
        void *const va = ioremap_and_unmap(paddr, size);

        printk("ioremap(%p, %zu): %p\n", TO_PTR(paddr), size, va);
        VERIFY(ioremap_and_unmap(paddr, size) == va);
    }

    se_regular_end();
}

REGISTER_SELF_TEST(ioremap, se_short, &selftest_ioremap)

#endif /* __riscv */
