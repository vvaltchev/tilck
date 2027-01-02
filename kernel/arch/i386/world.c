/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * The small world where a panic makes its report: see dbg.h.
 *
 * All that the CPU uses there is ours, and it's rebuilt from constants each
 * time: the GDT, the IDT, the TSSs and the page directory. So, nothing that has
 * happened before can have damaged it.
 */

#include <tilck_gen_headers/config_debug.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/string_util.h>

#include <tilck/kernel/dbg.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/kernel_image.h>

#include "gdt_int.h"
#include "idt_int.h"
#include "paging_int.h"
#include "world_int.h"

#define BIG_PAGE_SIZE                 (1ul << BIG_PAGE_SHIFT)
#define TEXT_SCREEN_PADDR             0xb8000

/* The framebuffer is where programs usually are: here, there are none */
#define WORLD_FB_VADDR                0x40000000

/* The selectors of the kernel's segments are the same: 1 and 2 */
#define WORLD_GDT_IDX_MAIN_TSS        3
#define WORLD_GDT_IDX_DF_TSS          4
#define WORLD_GDT_ENTRIES             5

/* The CPU loads and stores the position of the GDT and of the IDT like that */
struct table_desc {
    u16 size_minus_one;
    void *vaddr;
} PACKED;

char world_stack[WORLD_STACK_SIZE] ALIGNED_AT(16);
ulong world_guard_esp;

/* See the note on tss_array in gdt.c: the two TSSs cannot cross a page */
static struct tss_entry main_tss ALIGNED_AT(128);
static struct tss_entry df_tss ALIGNED_AT(128);
static struct gdt_entry world_gdt[WORLD_GDT_ENTRIES] ALIGNED_AT(8);
static struct idt_entry world_idt[32] ALIGNED_AT(8);
static struct x86_pdir world_pdir ALIGNED_AT(PAGE_SIZE);
static char df_stack[2 * KB] ALIGNED_AT(16);

/* What the CPU was using before */
static struct table_desc kernel_gdt_desc;
static struct table_desc kernel_idt_desc;
static u16 kernel_tr;
static ulong kernel_cr3;

/* In world_asm.S */
extern char world_fault_entries[];
void world_nmi_entry(void);

/* Called by the CPU, or by world_asm.S */
NORETURN void world_fault(const ulong *stack);
NORETURN void world_double_fault(void);

static void map_big_pages(ulong vaddr, ulong paddr, size_t size)
{
    for (size_t off = 0; off < size; off += BIG_PAGE_SIZE) {
        world_pdir.entries[(vaddr + off) >> BIG_PAGE_SHIFT].raw =
            (paddr + off) | PG_PRESENT_BIT | PG_RW_BIT | PG_4MB_BIT;
    }
}

static void build_page_dir(const struct dbg_framebuffer *fb)
{
    bzero(&world_pdir, sizeof(world_pdir));

    /*
     * The RAM and the image of the kernel, both where they always are. Nothing
     * of ours reads or writes where there is no RAM: that has to be a fault.
     */
    for (ulong pa = 0; pa < LINEAR_MAPPING_SIZE; pa += BIG_PAGE_SIZE) {
        if (dbg_has_ram(pa, BIG_PAGE_SIZE))
            map_big_pages(BASE_VA + pa, pa, BIG_PAGE_SIZE);
    }

    map_big_pages(KERNEL_BASE_VA, 0, KERNEL_VA_TO_PA(kimg_end));

    if (fb) {
        const ulong off = fb->paddr % BIG_PAGE_SIZE;
        map_big_pages(WORLD_FB_VADDR,
                      fb->paddr - off,
                      off + fb->pitch * fb->height);
    }
}

static void build_idt(void)
{
    for (ulong i = 0; i < ARRAY_SIZE(world_idt); i++) {

        ulong handler = (ulong)world_fault_entries + i * 8;

        if (i == FAULT_NMI)
            handler = (ulong)&world_nmi_entry;

        world_idt[i] = (struct idt_entry) {
            .offset_low = LO_BITS(handler, 16, u16),
            .selector = X86_KERNEL_CODE_SEL,
            .flags = IDT_FLAG_PRESENT | IDT_FLAG_INT_GATE | IDT_FLAG_DPL0,
            .offset_high = SHR_BITS(handler, 16, u16),
        };
    }

    world_idt[FAULT_DOUBLE_FAULT] = (struct idt_entry) {
        .selector = X86_SELECTOR(WORLD_GDT_IDX_DF_TSS, TABLE_GDT, 0),
        .flags = IDT_FLAG_PRESENT | IDT_FLAG_TASK_GATE | IDT_FLAG_DPL0,
    };
}

static void
set_gdt_entry(int n, ulong base, ulong limit, u8 access, u8 flags)
{
    world_gdt[n] = (struct gdt_entry) {
        .limit_low = LO_BITS(limit, 16, u16),
        .base_low = LO_BITS(base, 16, u16),
        .base_middle = LO_BITS(base >> 16, 8, u8),
        .access = access,
        .limit_high = LO_BITS(limit >> 16, 4, u8),
        .flags = LO_BITS(flags, 4, u8),
        .base_high = LO_BITS(base >> 24, 8, u8),
    };
}

/* The CPU writes in both: this is also how to make them good again */
static void build_gdt_and_tss(void)
{
    const u8 code = GDT_ACC_REG | GDT_ACCESS_RW | GDT_ACCESS_EX;
    const u8 data = GDT_ACC_REG | GDT_ACCESS_RW;
    const u8 seg_flags = GDT_GRAN_4KB | GDT_32BIT;
    const ulong df_stack_top = (ulong)df_stack + sizeof(df_stack) - 16;

    set_gdt_entry(GDT_IDX_NULL, 0, 0, 0, 0);
    set_gdt_entry(GDT_IDX_KERNEL_CODE, 0, GDT_LIMIT_MAX, code, seg_flags);
    set_gdt_entry(GDT_IDX_KERNEL_DATA, 0, GDT_LIMIT_MAX, data, seg_flags);

    set_gdt_entry(WORLD_GDT_IDX_MAIN_TSS,
                  (ulong)&main_tss,
                  sizeof(main_tss) - 1,
                  GDT_DESC_TYPE_TSS,
                  GDT_32BIT);

    set_gdt_entry(WORLD_GDT_IDX_DF_TSS,
                  (ulong)&df_tss,
                  sizeof(df_tss) - 1,
                  GDT_DESC_TYPE_TSS,
                  GDT_32BIT);

    /* Here, the CPU saves the registers when there is a double fault */
    main_tss = (struct tss_entry) {
        .iomap_base = sizeof(main_tss),
    };

    /* And from here it loads the ones of its handler */
    df_tss = (struct tss_entry) {
        .cr3 = KERNEL_VA_TO_PA(&world_pdir),
        .eip = (ulong)&world_double_fault,
        .eflags = 0x2,
        .esp = df_stack_top,
        .cs = X86_KERNEL_CODE_SEL,
        .ss = X86_KERNEL_DATA_SEL,
        .ds = X86_KERNEL_DATA_SEL,
        .es = X86_KERNEL_DATA_SEL,
        .fs = X86_KERNEL_DATA_SEL,
        .gs = X86_KERNEL_DATA_SEL,
        .iomap_base = sizeof(df_tss),
    };
}

static void load_gdt_desc(const struct table_desc *desc)
{
    asmVolatile("lgdt %0" : : "m" (*desc) : "memory");
    load_kernel_segments();
}

static void load_tr(u16 selector)
{
    asmVolatile("ltr %0" : : "r" (selector) : "memory");
}

static void load_world_gdt_and_tss(void)
{
    const struct table_desc desc = { sizeof(world_gdt) - 1, world_gdt };

    build_gdt_and_tss();

    /* With this flag, set by a double fault, IRET is a switch of task */
    set_eflags(get_eflags() & ~(ulong)EFLAGS_NT);
    load_gdt_desc(&desc);
    load_tr(X86_SELECTOR(WORLD_GDT_IDX_MAIN_TSS, TABLE_GDT, 0));
}

/* With another CR3, the CPU forgets its TLB, but not the global pages */
static void load_page_dir(ulong cr3)
{
    const ulong cr4 = read_cr4();

    write_cr3(cr3);
    write_cr4(cr4 & ~(ulong)CR4_PGE);
    write_cr4(cr4);
}

void world_enter(void)
{
    const struct dbg_framebuffer *const fb = dbg_get_framebuffer();
    char *fb_vaddr = NULL;

    asmVolatile("sgdt %0" : "=m" (kernel_gdt_desc));
    asmVolatile("sidt %0" : "=m" (kernel_idt_desc));
    asmVolatile("str %0" : "=r" (kernel_tr));
    kernel_cr3 = read_cr3();

    dbg_check_ram_map();
    build_page_dir(fb);
    build_idt();

    load_world_gdt_and_tss();
    load_idt(world_idt, ARRAY_SIZE(world_idt));
    load_page_dir(KERNEL_VA_TO_PA(&world_pdir));

    if (fb)
        fb_vaddr = TO_PTR(WORLD_FB_VADDR + fb->paddr % BIG_PAGE_SIZE);

    dbg_writer_init(fb_vaddr, PA_TO_LIN_VA(TEXT_SCREEN_PADDR));
}

void world_leave(void)
{
    struct gdt_entry *const gdt = kernel_gdt_desc.vaddr;

    load_page_dir(kernel_cr3);
    load_gdt_desc(&kernel_gdt_desc);
    asmVolatile("lidt %0" : : "m" (kernel_idt_desc) : "memory");

    /* No TSS yet, in the first part of the boot */
    if (kernel_tr) {

        /* It's busy since the kernel has loaded it: then, LTR is a fault */
        gdt[kernel_tr >> 3].access = GDT_DESC_TYPE_TSS;
        load_tr(kernel_tr);
    }
}

/* CR3 has some flags too, in the bits that the address doesn't need */
ulong world_get_kernel_pdir(void)
{
    return kernel_cr3 & PAGE_MASK;
}

#if KERNEL_PANIC_DEBUGGER

/* All the entries of the two tables have 8 bytes */
static bool
read_entry(const struct table_desc *desc, u32 idx, void *entry)
{
    const ulong off = idx * 8;
    const ulong vaddr = (ulong)desc->vaddr + off;

    return off + 7 <= desc->size_minus_one &&
           dbg_read(world_get_kernel_pdir(), vaddr, entry, 8);
}

/* The segments of the kernel are as ours, but for what the CPU writes there */
static bool is_kernel_segment_good(u32 idx)
{
    struct gdt_entry ours = world_gdt[idx];
    struct gdt_entry e;

    if (!read_entry(&kernel_gdt_desc, idx, &e))
        return false;

    ours.access |= GDT_ACCESS_ACC;
    e.access |= GDT_ACCESS_ACC;
    return !memcmp(&e, &ours, sizeof(e));
}

static bool is_kernel_tss_good(u32 idx, const struct tss_entry *tss)
{
    const u8 busy = 1 << 1;
    struct gdt_entry e;
    ulong base;

    if (!read_entry(&kernel_gdt_desc, idx, &e))
        return false;

    base = e.base_low | (ulong)e.base_middle << 16 | (ulong)e.base_high << 24;
    return base == (ulong)tss && (e.access & ~busy) == GDT_DESC_TYPE_TSS;
}

static bool
is_kernel_gate_good(u32 idx, ulong handler, u16 selector, u8 type)
{
    struct idt_entry e;

    if (!read_entry(&kernel_idt_desc, idx, &e))
        return false;

    return e.selector == selector               &&
           e.flags == (IDT_FLAG_PRESENT | type) &&
           (e.offset_low | (ulong)e.offset_high << 16) == handler;
}

bool world_can_leave(int irq)
{
    const u16 df_sel = X86_SELECTOR(GDT_IDX_DOUBLE_FAULT_TSS, TABLE_GDT, 0);
    const ulong irq_handler = (ulong)irq_entry_points[irq];

    return is_kernel_segment_good(GDT_IDX_KERNEL_CODE)                     &&
           is_kernel_segment_good(GDT_IDX_KERNEL_DATA)                     &&
           is_kernel_tss_good(GDT_IDX_TSS, &tss_array[TSS_MAIN])           &&
           is_kernel_tss_good(GDT_IDX_DOUBLE_FAULT_TSS,
                              &tss_array[TSS_DOUBLE_FAULT])                &&
           is_kernel_gate_good(FAULT_DOUBLE_FAULT,
                               0,
                               df_sel,
                               IDT_FLAG_TASK_GATE)                         &&
           is_kernel_gate_good(32 + (u32)irq,
                               irq_handler,
                               X86_KERNEL_CODE_SEL,
                               IDT_FLAG_INT_GATE);
}

#endif // #if KERNEL_PANIC_DEBUGGER

/* The address of a guard is good only if it's in our stack */
static bool is_in_guard(void)
{
    const ulong begin = (ulong)world_stack;
    return IN_RANGE(world_guard_esp, begin, begin + WORLD_STACK_SIZE);
}

NORETURN void world_fail(int reason, ulong eip)
{
    static bool already_here;

    if (is_in_guard())
        world_guard_abort(reason);

    /*
     * Maybe it's the screen that we cannot use: so, only the serial port. And
     * if we come back here, not even that.
     */
    if (!already_here) {

        already_here = true;
        dbg_writer_init(NULL, NULL);

        if (reason == GUARD_PANIC)
            dbg_printf("A panic, in the report itself\n");
        else
            dbg_printf("Fault %d at %p, in the report itself\n",
                       GUARD_FAULT_NUM(reason), TO_PTR(eip));
    }

    world_power_off();
}

/* `stack` is what the CPU has pushed, after the number of the fault */
NORETURN void world_fault(const ulong *stack)
{
    const u32 with_err_code = 1u << FAULT_BAD_TSS            |
                              1u << FAULT_SEG_NOT_PRESENT    |
                              1u << FAULT_STACK_FAULT        |
                              1u << FAULT_GENERAL_PROTECTION |
                              1u << FAULT_PAGE_FAULT         |
                              1u << FAULT_ALIGN_FAULT;

    const u32 num = stack[0];
    const ulong eip = stack[with_err_code & (1u << num) ? 2 : 1];

    world_fail(GUARD_FAULT((int)num), eip);
}

/* The CPU comes here through the TSS, on another stack: see build_idt() */
NORETURN void world_double_fault(void)
{
    const ulong eip = main_tss.eip;

    /* The two TSSs are busy now: with them, the next one would be a reset */
    load_world_gdt_and_tss();
    world_fail(GUARD_FAULT(FAULT_DOUBLE_FAULT), eip);
}

/* On a real machine the report stays on the screen. In a VM, turn it off. */
NORETURN void world_power_off(void)
{
    u32 a, b, c, d;

    /* The kernel may have not looked at the CPU's features yet */
    cpuid(1, &a, &b, &c, &d);

    if (DEBUG_QEMU_EXIT_ON_PANIC && (c & (1u << 31)))
        outb(0xf4, 0); /* see debug_qemu_turn_off_machine() */

    while (true)
        halt();
}
