/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/hal.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/irq_lock.h>
#include <tilck/kernel/process.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/signal.h>
#include <tilck/kernel/user.h>
#include <tilck/kernel/syscalls.h>

#include "gdt_int.h"
#include "double_fault.h"

/*
 * The CPU reads an entry of this table when a segment register is loaded with
 * its selector and when a program asks about the selector, which it can do at
 * any time: with `lsl`, `lar`, `verr` and `verw`. There are two kinds of
 * entries, each with its own rule:
 *
 *  - The ones of the kernel, which has there also the two segments of user mode
 *    that every program has. We write them at boot, before the CPU uses the
 *    table, and never after that. Only the CPU changes them then: it sets the
 *    accessed bit of a segment and the busy bit of a TSS.
 *
 *  - The ones of the current user task: its thread areas and the LDT of its
 *    process. Here there is just a copy, for the CPU: each task has its own
 *    ones, always with the same numbers, and the switch to a task writes them.
 *
 *    Who writes them: gdt_load_user_entries(), with the preemption disabled. It
 *    is called by the switch to a user task and, when the current task changes
 *    its own areas, by set_thread_area(). Nobody else.
 *
 *    Who makes the CPU read them: the program itself, or the kernel on its way
 *    back to user mode, when it loads the segments that the program had. In
 *    both cases the current task is the one that they belong to.
 *
 *    That's why there is no lock. An interrupt handler uses only the segments
 *    of the kernel. If it comes in the middle of a write, the code that it goes
 *    back to has the segments of the kernel too. If it comes in user mode,
 *    nobody is writing: the entries can change before the return only if
 *    another task runs, and then the switch back to this one writes them again.
 */
static struct gdt_entry gdt[GDT_ENTRIES_COUNT] ALIGNED_AT(8);

/*
 * Tilck doesn't use i386's tasks because they don't exist in many
 * architectures. Therefore, we have just need a two tss entries: one generic
 * and one dedicated for the double-fault handling.
 *
 * NOTE: TSS entries do not require to be aligned at page boundary, but they
 * should not cross page boundaries.
 *
 * From Intel's System Programming Guide: <<
 *    Avoid placing a page boundary in the part of the TSS that the processor
 *    reads during a task switch (the first 104 bytes). The processor may not
 *    correctly perform address translations if a boundary occurs in this area.
 *    During a task switch, the processor reads and writes into the first 104
 *    bytes of each TSS (using contiguous physical addresses beginning with the
 *    physical address of the first byte of the TSS). So, after TSS access
 *    begins, if part of the 104 bytes is not physically contiguous, the
 *    processor will access incorrect information without generating a
 *    page-fault exception.
 * >>
 */

struct tss_entry tss_array[2] ALIGNED_AT(PAGE_SIZE);

/*
 * Guards the stack that the CPU uses when it enters the kernel from user mode.
 * It's written in two places, that have to agree: `esp0` in the main TSS, for
 * the interrupts, the faults and `int 0x80`, and an MSR, for sysenter. Without
 * the lock, an interrupt between the two writes could end with a switch to
 * another task, which writes both. Then, the first task would go on later and
 * write just the second one.
 */
static struct irq_lock tss_lock = STATIC_IRQ_LOCK(LRANK_IRQ_LEAF);

static void
gdt_set_entry(struct gdt_entry *e,
              ulong base,
              ulong limit,
              u8 access,
              u8 flags)
{
    /*
     * This function is supposed to be used only for gdt_entry elements NOT in
     * gdt (like &gdt[3]). Usually, `e` is just pointer to variable on the stack
     * later copied to the GDT as a whole.
     */

    ASSERT(!IN_RANGE(e, gdt, gdt + ARRAY_SIZE(gdt)));

    ASSERT(limit <= GDT_LIMIT_MAX); /* limit is only 20 bits */
    ASSERT(flags <= 0xf); /* flags is 4 bits */

    e->base_low = (base & 0xffff);
    e->base_middle = (base >> 16) & 0xff;
    e->base_high = (base >> 24) & 0xff;

    e->limit_low = (limit & 0xffff);
    e->limit_high = (limit >> 16) & 0x0f;

    e->access = access;
    e->flags = flags & 0xf;
}

static u64 gdt_entry_to_u64(const struct gdt_entry *e)
{
    u64 val;
    memcpy(&val, e, sizeof(val));
    return val;
}

/* Write an entry of the kernel, at boot: see the rules above */
void
gdt_set_kernel_entry(u32 n, ulong base, ulong limit, u8 access, u8 flags)
{
    struct gdt_entry e;

    ASSERT(!are_interrupts_enabled());
    ASSERT(n < ARRAY_SIZE(gdt));

    gdt_set_entry(&e, base, limit, access, flags);
    gdt[n] = e;
}

/*
 * Write an entry of the current user task, if it's not there already. Returns
 * true if it has changed.
 */
static ALWAYS_INLINE bool gdt_load_user_entry(u32 n, u64 val)
{
    u64 *const entry = (void *)&gdt[n];

    if (*entry == val)
        return false;

    *entry = val;
    return true;
}

static void gdt_load_ldt_entry(struct process *pi)
{
    const arch_proc_members_t *const arch = get_proc_arch_fields(pi);
    struct gdt_entry e;
    u64 val = 0;

    if (UNLIKELY(arch->ldt != NULL)) {

        gdt_set_entry(&e,
                      (ulong)arch->ldt,
                      arch->ldt_size * sizeof(struct gdt_entry) - 1,
                      GDT_DESC_TYPE_LDT,
                      GDT_GRAN_BYTE | GDT_32BIT);

        val = gdt_entry_to_u64(&e);
    }

    /*
     * The CPU keeps what it has read there: if it changes, load it again. With
     * no LDT before and no LDT now, nothing is loaded. That's right only as the
     * boot has loaded the null one: see init_segmentation().
     */
    if (UNLIKELY(gdt_load_user_entry(GDT_IDX_LDT, val)))
        load_ldt(val ? GDT_IDX_LDT : GDT_IDX_NULL, 0);
}

/*
 * Write in the GDT the entries of `ti`, that is or is going to be the current
 * task: see the rules above. In the common case, nothing changes: a task has
 * often the same areas of the one that was there before, or none as that one.
 */
void gdt_load_user_entries(struct task *ti)
{
    const u64 *const areas = get_task_arch_fields(ti)->thread_areas;

    ASSERT(!is_preemption_enabled());
    ASSERT(!is_kernel_thread(ti));

    for (u32 i = 0; i < THREAD_AREAS_COUNT; i++)
        gdt_load_user_entry(GDT_IDX_THREAD_AREAS + i, areas[i]);

    gdt_load_ldt_entry(ti->pi);
}

void set_kernel_stack(ulong stack)
{
    irq_lock_acquire(&tss_lock);
    {
        /* Kernel stack segment = data seg */
        tss_array[TSS_MAIN].ss0 = X86_KERNEL_DATA_SEL;
        tss_array[TSS_MAIN].esp0 = stack;
        wrmsr(MSR_IA32_SYSENTER_ESP, stack);
    }
    irq_lock_release(&tss_lock);
}

/* The operand format expected by the `lgdt` instruction. */
struct gdt_ptr_desc {

    u16 size_minus_one;
    struct gdt_entry *gdt_vaddr;

} PACKED;

static void load_gdt(void)
{
    struct gdt_ptr_desc gdt_ptr;

    ASSERT(!are_interrupts_enabled());

    gdt_ptr = (struct gdt_ptr_desc) {
        .size_minus_one = (u16)(sizeof(gdt) - 1),
        .gdt_vaddr = gdt,
    };

    asmVolatile("lgdt (%0)"
                : /* no output */
                : "q" (&gdt_ptr)
                : "memory");
}

/*
 * Load the segments of the kernel in all the registers. A new GDT does not
 * change them: they still have the selectors of the boot loader, or of the
 * firmware. Those can be others than ours, and the return from an exception
 * would look for them in our GDT.
 */
static void load_kernel_segments(void)
{
    asmVolatile("ljmp %0, $1f\n\t"
                "1:\n\t"
                "movw %w1, %%ds\n\t"
                "movw %w1, %%es\n\t"
                "movw %w1, %%fs\n\t"
                "movw %w1, %%gs\n\t"
                "movw %w1, %%ss\n\t"
                : /* no output */
                : "i" (X86_KERNEL_CODE_SEL), "r" (X86_KERNEL_DATA_SEL)
                : "memory");
}

void load_tss(u32 entry_index_in_gdt, u32 dpl)
{
    ASSERT(!are_interrupts_enabled());
    ASSERT(dpl <= 3); /* descriptor privilege level [0..3] */

    /*
     * Inline assembly comments: here we need to use %w0 instead of %0
     * beacuse 'ltr' requires a 16-bit register, like AX. That's what does
     * the 'w' modifier [https://gcc.gnu.org/onlinedocs/gcc/Extended-Asm.html].
     */

    asmVolatile("ltr %w0"
                : /* no output */
                : "q" (X86_SELECTOR(entry_index_in_gdt, TABLE_GDT, dpl))
                : "memory");
}

void init_segmentation(void)
{
    ASSERT(!are_interrupts_enabled());

    /* Our NULL descriptor */
    gdt_set_kernel_entry(GDT_IDX_NULL, 0, 0, 0, 0);

    /* Kernel code segment */
    gdt_set_kernel_entry(
        GDT_IDX_KERNEL_CODE,
        0,              /* base addr */
        GDT_LIMIT_MAX,  /* full 4-GB segment */
        GDT_ACC_REG | GDT_ACCESS_PL0 | GDT_ACCESS_RW | GDT_ACCESS_EX,
        GDT_GRAN_4KB | GDT_32BIT
    );

    /* Kernel data segment */
    gdt_set_kernel_entry(
        GDT_IDX_KERNEL_DATA,
        0,
        GDT_LIMIT_MAX,
        GDT_ACC_REG | GDT_ACCESS_PL0 | GDT_ACCESS_RW,
        GDT_GRAN_4KB | GDT_32BIT
    );

    /* Usermode code segment */
    gdt_set_kernel_entry(
        GDT_IDX_USER_CODE,
        0,
        GDT_LIMIT_MAX,
        GDT_ACC_REG | GDT_ACCESS_PL3 | GDT_ACCESS_RW | GDT_ACCESS_EX,
        GDT_GRAN_4KB | GDT_32BIT
    );

    /* Usermode data segment */
    gdt_set_kernel_entry(
        GDT_IDX_USER_DATA,
        0,
        GDT_LIMIT_MAX,
        GDT_ACC_REG | GDT_ACCESS_PL3 | GDT_ACCESS_RW,
        GDT_GRAN_4KB | GDT_32BIT
    );

    /* GDT entry for our TSS */
    gdt_set_kernel_entry(
        GDT_IDX_TSS,
        (ulong)&tss_array[TSS_MAIN],  /* TSS addr */
        sizeof(tss_array[TSS_MAIN]),  /* limit: struct TSS size */
        GDT_DESC_TYPE_TSS | GDT_ACCESS_PL0,
        GDT_GRAN_BYTE | GDT_32BIT
    );

    /* Register other special GDT entires */
    register_double_fault_tss_entry();

    /* Load the GDT */
    load_gdt();

    load_kernel_segments();

    /*
     * There is no LDT. After a reset, the CPU has a valid one of 64 KB at the
     * address 0. With a selector of that table, a program would make the CPU
     * read there, and that's a page fault of the kernel.
     */
    load_ldt(GDT_IDX_NULL, 0);

    /* Load the TSS */
    load_tss(GDT_IDX_TSS, 0 /* priv. level */);
}

static void DEBUG_set_thread_area(struct user_desc *d)
{
    printk(NO_PREFIX "set_thread_area(e: %i,\n"
                     "                base: %p,\n"
                     "                lim: %p,\n"
                     "                32-bit: %u,\n",
                     d->entry_number,
                     TO_PTR(d->base_addr),
                     TO_PTR(d->limit),
                     d->seg_32bit);

    printk(NO_PREFIX "                contents: %u,\n"
                     "                re_only: %u,\n"
                     "                lim in pag: %u,\n",
                     d->contents,
                     d->read_exec_only,
                     d->limit_in_pages);

    printk(NO_PREFIX "                seg_not_pres: %u,\n"
                     "                useable: %u)\n",
                     d->seg_not_present,
                     d->useable);
}

/* With an empty descriptor, a program leaves an entry free */
static bool is_user_desc_empty(const struct user_desc *d)
{
    const u32 flags = d->flags & USER_DESC_FLAGS_MASK;

    if (d->base_addr || d->limit)
        return false;

    return !flags || flags == USER_DESC_FLAGS_EMPTY;
}

/*
 * As on Linux, a thread area is a segment for data, of 32 bits, that can be
 * used: to take it away, there is the empty descriptor.
 */
static bool is_user_desc_valid(const struct user_desc *d)
{
    const bool is_code = d->contents >= 2;
    return d->seg_32bit && !is_code && !d->seg_not_present;
}

/* Does a segment register with this value use the entry `n` of the GDT? */
static bool is_gdt_entry_selected(u32 reg, u32 n)
{
    const u32 selector = reg & 0xffff; /* the CPU can leave garbage above it */
    const u32 rpl_mask = 3;            /* any program can choose its level */

    return (selector & ~rpl_mask) == X86_SELECTOR(n, TABLE_GDT, 0);
}

/*
 * The way back to user mode loads the segment registers of the program, and it
 * does that in the kernel: a selector that cannot be loaded is a fault of the
 * kernel. So, the rule is that the ones in `r` can be loaded, always. They were
 * in the registers of the CPU, so they were good, and nobody but the task can
 * change its thread areas. Therefore, it's enough to look at them here, when
 * its entry `n` has become `e`.
 */
static void
fix_user_segment_regs(regs_t *r, u32 n, const struct gdt_entry *e)
{
    u32 *const data_regs[] = { &r->ds, &r->es, &r->fs, &r->gs };
    const bool writable = e->p && (e->type & GDT_ACCESS_RW);

    if (!e->p) {
        for (int i = 0; i < ARRAY_SIZE(data_regs); i++) {
            if (is_gdt_entry_selected(*data_regs[i], n))
                *data_regs[i] = 0; /* the null segment: nobody can use it */
        }
    }

    /* The stack cannot be in the null segment, nor in a read-only one */
    if (!writable && is_gdt_entry_selected(r->ss, n)) {
        r->ss = X86_USER_DATA_SEL;
        send_signal(get_curr_tid(), SIGSEGV, SIG_FL_PROCESS | SIG_FL_FAULT);
    }
}

/*
 * A thread area belongs to the task that asks for it: nobody else sees it, and
 * it goes away with the task or with its program. See the rules of the GDT.
 */
int sys_set_thread_area(void *u_regs, void *arg)
{
    struct task *const curr = get_curr_task();
    u64 *const areas = get_task_arch_fields(curr)->thread_areas;
    struct user_desc *const ud = arg;
    struct user_desc dc;
    struct gdt_entry e = {0};
    u32 slot, n;
    int rc;

    if (copy_from_user(&dc, ud, sizeof(struct user_desc)))
        return -EFAULT;

    if (!is_user_desc_empty(&dc)) {

        if (!is_user_desc_valid(&dc))
            return -EINVAL;

        /* A limit has 20 bits: as on Linux, the other ones are ignored */
        gdt_set_entry(&e, dc.base_addr, dc.limit & GDT_LIMIT_MAX, 0, 0);
        e.s = 1;
        e.dpl = 3;
        e.d = dc.seg_32bit;
        e.type |= (dc.contents << 2);
        e.type |= !dc.read_exec_only ? GDT_ACCESS_RW : 0;
        e.g = dc.limit_in_pages;
        e.avl = dc.useable;
        e.p = !dc.seg_not_present;

        /*
         * The CPU sets this bit in the GDT when it loads the segment. If it's
         * there since the beginning, the entry remains equal to our copy, and
         * the switch to this task does not have to write it again.
         */
        e.type |= GDT_ACCESS_ACC;
    }

    if (dc.entry_number == INVALID_ENTRY_NUM) {

        for (slot = 0; slot < THREAD_AREAS_COUNT; slot++) {
            if (!areas[slot])
                break;
        }

        if (slot == THREAD_AREAS_COUNT)
            return -ESRCH;

        /* If we cannot tell the program which entry it has, nothing changes */
        n = GDT_IDX_THREAD_AREAS + slot;
        rc = copy_to_user(&ud->entry_number, &n, sizeof(n));

        if (rc)
            return rc;

    } else {

        slot = dc.entry_number - GDT_IDX_THREAD_AREAS;

        if (slot >= THREAD_AREAS_COUNT)
            return -EINVAL; /* also when the number is too low: it wraps */
    }

    disable_preemption();
    {
        areas[slot] = gdt_entry_to_u64(&e);
        gdt_load_user_entries(curr);
        fix_user_segment_regs(u_regs, GDT_IDX_THREAD_AREAS + slot, &e);
    }
    enable_preemption();
    return 0;
}

void copy_main_tss_on_regs(regs_t *ctx)
{
    *ctx = (regs_t) {
        .kernel_resume_eip   = 0,
        .custom_flags        = 0,
        .gs                  = tss_array[TSS_MAIN].gs,
        .fs                  = tss_array[TSS_MAIN].fs,
        .es                  = tss_array[TSS_MAIN].es,
        .ds                  = tss_array[TSS_MAIN].ds,
        .edi                 = tss_array[TSS_MAIN].edi,
        .esi                 = tss_array[TSS_MAIN].esi,
        .ebp                 = tss_array[TSS_MAIN].ebp,
        .esp                 = tss_array[TSS_MAIN].esp,
        .ebx                 = tss_array[TSS_MAIN].ebx,
        .edx                 = tss_array[TSS_MAIN].edx,
        .ecx                 = tss_array[TSS_MAIN].ecx,
        .eax                 = tss_array[TSS_MAIN].eax,
        .int_num             = 0,
        .err_code            = 0,
        .eip                 = tss_array[TSS_MAIN].eip,
        .cs                  = tss_array[TSS_MAIN].cs,
        .eflags              = tss_array[TSS_MAIN].eflags,
        .useresp             = tss_array[TSS_MAIN].esp,
        .ss                  = tss_array[TSS_MAIN].ss0,
    };
}
