/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/utils.h>
#include <tilck/common/printk.h>
#include <tilck/common/arch/generic_x86/cpu_features.h>

#include <tilck/kernel/hal.h>
#include <tilck/kernel/irq_lock.h>
#include <tilck/kernel/paging.h>

#define MTRR_DEF_TYPE_MTRR_ENABLED (1u << 11)
#define MTRR_PHYS_MASK_VALID       (1u << 11)

/*
 * Guards the MTRRs: the registers that say how each range of memory is cached.
 * No interrupt handler uses them, but all the code that runs depends on them.
 * During a change the caches are off and no MTRR has effect: so, as the Intel
 * manual says, nothing else can run until the end.
 */
static struct irq_lock mtrr_lock = STATIC_IRQ_LOCK(LRANK_IRQ_LEAF);

static void enable_mtrr_int(void)
{
    u64 mtrr_dt = rdmsr(MSR_IA32_MTRR_DEF_TYPE);
    mtrr_dt |= MTRR_DEF_TYPE_MTRR_ENABLED;
    wrmsr(MSR_IA32_MTRR_DEF_TYPE, mtrr_dt);
}

static void disable_mtrr_int(void)
{
    u64 mtrr_dt = rdmsr(MSR_IA32_MTRR_DEF_TYPE);
    mtrr_dt &= ~MTRR_DEF_TYPE_MTRR_ENABLED;
    wrmsr(MSR_IA32_MTRR_DEF_TYPE, mtrr_dt);
}

void enable_mtrr(void)
{
    irq_lock_acquire(&mtrr_lock);
    {
        if (!(rdmsr(MSR_IA32_MTRR_DEF_TYPE) & MTRR_DEF_TYPE_MTRR_ENABLED))
            enable_mtrr_int();
    }
    irq_lock_release(&mtrr_lock);
    printk("CPU: MTRR enabled\n");
}

u32 get_var_mttrs_count(void)
{
    if (!x86_cpu_features.edx1.mtrr)
        return 0;

    return rdmsr(MSR_IA32_MTRRCAP) & 255;
}

static int get_free_mtrr(void)
{
    u32 selected = 0;
    u32 var_mtrr_count = get_var_mttrs_count();

    ASSERT(irq_lock_is_held(&mtrr_lock));

    for (u32 i = 0; i < var_mtrr_count; i++, selected++) {

        u64 mask_reg = rdmsr(MSR_MTRRphysBase0 + 2 * i + 1);
        bool used = !!(mask_reg & MTRR_DEF_TYPE_MTRR_ENABLED);

        if (!used)
            return (int)selected;
    }

    return -1;
}

static void cache_disable(ulong *saved_cr0)
{
    ulong cr0 = read_cr0();

    *saved_cr0 = cr0;

    cr0 |= CR0_CD;

    /*
     * Clear the NW (not write-through) bit in order to set caching
     * in "No-fill Cache Mode", where the memory coherency is maintained.
     */
    cr0 &= ~CR0_NW;

    write_cr0(cr0);
}

static void cache_enable(ulong *saved_cr0)
{
    write_cr0(*saved_cr0);
}

struct mtrr_change_ctx {

    ulong cr4;
    ulong cr0;
};

/*
 * As described in:
 * Intel's System Programming Guide (Vol. 3A), Section 11.11.7.2
 */
static void pre_mtrr_change(struct mtrr_change_ctx *ctx)
{
    irq_lock_acquire(&mtrr_lock);

    /* Save CR4 */
    ctx->cr4 = read_cr4();

    cache_disable(&ctx->cr0);

    /* Flush all the WB entries in the cache and invalidate the rest */
    write_back_and_invl_cache();

    /* Flush all TLB entries by re-loading CR3 */
    write_cr3(read_cr3());

    disable_mtrr_int();
}

/*
 * As described in:
 * Intel's System Programming Guide (Vol. 3A), Section 11.11.7.2
 */
static void post_mtrr_change(struct mtrr_change_ctx *ctx)
{
    /* Flush all the WB entries in the cache and invalidate the rest */
    write_back_and_invl_cache();

    /* Flush all TLB entries by re-loading CR3 */
    write_cr3(read_cr3());

    enable_mtrr_int();

    cache_enable(&ctx->cr0);

    /* Restore CR4 */
    write_cr4(ctx->cr4);

    irq_lock_release(&mtrr_lock);
}

void set_mtrr(u32 num, u64 paddr, u32 pow2size, u8 mem_type)
{
    struct mtrr_change_ctx ctx;

    ASSERT(num < get_var_mttrs_count());
    ASSERT(pow2size > 0);
    ASSERT(roundup_next_power_of_2(pow2size) == pow2size);
    ASSERT(pow2_round_up_at64(paddr, pow2size) == paddr);
    ASSERT(x86_cpu_features.edx1.mtrr);

    pre_mtrr_change(&ctx);
    {
        u64 mask64 = ~((u64)pow2size - 1);
        u64 physBaseVal = ((u64)paddr & PAGE_MASK) | mem_type;
        u64 physMaskVal;

        physMaskVal = mask64 & ((1ull << x86_cpu_features.phys_addr_bits) - 1);
        physMaskVal |= MTRR_PHYS_MASK_VALID;

        wrmsr(MSR_MTRRphysBase0 + 2 * num, physBaseVal);
        wrmsr(MSR_MTRRphysBase0 + 2 * num + 1, physMaskVal);
    }
    post_mtrr_change(&ctx);
}

/*
 * As set_mtrr(), for the first MTRR that is free. Returns its number, or -1 if
 * all of them are in use.
 */
int set_free_mtrr(u64 paddr, u32 pow2size, u8 mem_type)
{
    int num;

    irq_lock_acquire(&mtrr_lock);
    {
        num = get_free_mtrr();

        if (num >= 0)
            set_mtrr((u32)num, paddr, pow2size, mem_type);
    }
    irq_lock_release(&mtrr_lock);
    return num;
}

void reset_mtrr(u32 num)
{
    struct mtrr_change_ctx ctx;
    ASSERT(num < get_var_mttrs_count());

    pre_mtrr_change(&ctx);
    {
        wrmsr(MSR_MTRRphysBase0 + 2 * num + 1, 0);
        wrmsr(MSR_MTRRphysBase0 + 2 * num, 0);
    }
    post_mtrr_change(&ctx);
}
