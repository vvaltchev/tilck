/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/string_util.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/self_tests.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/irq.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/kmalloc_debug.h>

/*
 * Special selftest that cannot be run by the system test runner.
 * It has to be run manually.
 */
void selftest_panic(void)
{
    printk("[panic selftest] I'll panic now\n");
    panic("test panic [str: '%s'][num: %d]", "test string", -123);
}
REGISTER_SELF_TEST(panic, se_manual, &selftest_panic)

void selftest_panic2(void)
{
    printk("[panic selftest] I'll panic with bad pointers\n");
    panic("test panic [str: '%s'][num: %d]", (char *)TO_PTR(1234), -123);
}
REGISTER_SELF_TEST(panic2, se_manual, &selftest_panic2)

void selftest_panic3(void)
{
    printk("[panic selftest] I'll panic due to a kernel page fault\n");
    printk("unreadable string: %s", (char *)TO_PTR(1234));
}
REGISTER_SELF_TEST(panic3, se_manual, &selftest_panic3)


/* This works as expected when the KRN_STACK_ISOLATION is enabled */
void selftest_so1(void)
{
    char buf[16];

    /*
     * Hack needed to avoid the compiler detecting that we're accessing the
     * array out-of-bounds, which is generally a terrible bug. But here we're
     * looking exactly for this.
     */
    char *volatile ptr = buf;

    printk("Causing intentionally a stack overflow: expect panic\n");
    memset(ptr, 'x', KERNEL_STACK_SIZE);
}
REGISTER_SELF_TEST(so1, se_manual, &selftest_so1)

/* This works as expected when the KRN_STACK_ISOLATION is enabled */
void selftest_so2(void)
{
    char buf[16];

    /*
     * Hack needed to avoid the compiler detecting that we're accessing the
     * array below bounds, which is generally a terrible bug. But here we're
     * looking exactly for this.
     */
    char *volatile ptr = buf;

    printk("Causing intentionally a stack underflow: expect panic\n");
    memset(ptr - KERNEL_STACK_SIZE, 'y', KERNEL_STACK_SIZE);
}
REGISTER_SELF_TEST(so2, se_manual, &selftest_so2)

static void NO_INLINE do_cause_double_fault(void)
{
    char buf[KERNEL_STACK_SIZE];
    memset(buf, 'z', KERNEL_STACK_SIZE);

    /* Somebody reads the buffer: a release build must not remove it */
    asmVolatile("" : : "r" (buf) : "memory");
}

void selftest_so3(void)
{
    printk("Causing intentionally a double fault: expect panic\n");
    do_cause_double_fault();
}

REGISTER_SELF_TEST(so3, se_manual, &selftest_so3)

/*
 * The tests below break a part of the kernel on purpose and then call panic():
 * the report has to come anyway. Who looks at it is the runner of the panic
 * tests: see tests/panic.
 *
 * The interrupts are disabled before the damage: their handlers need what we
 * are going to break, and what is tested here is panic().
 */

static NORETURN NO_INLINE void panic_after_damage(void)
{
    panic("after the damage [%s][%d]", "a string", -123);
}

/* In the middle of a drawing, and of a printk() */
void selftest_panic_locks(void)
{
    preempt_lock_acquire(&drawing_lock);
    printk_begin_drawing();
    disable_preemption();
    disable_interrupts_forced();
    panic_after_damage();
}
REGISTER_SELF_TEST(panic_locks, se_manual, &selftest_panic_locks)

/* The metadata of the first heap is at its beginning */
void selftest_panic_heap(void)
{
    struct debug_kmalloc_heap_info info;

    debug_kmalloc_get_heap_info(0, &info);
    disable_interrupts_forced();
    memset(TO_PTR(info.vaddr), 0xaa, PAGE_SIZE);
    panic_after_damage();
}
REGISTER_SELF_TEST(panic_heap, se_manual, &selftest_panic_heap)

/* A hang with the interrupts disabled: it ends with the NMI of the runner */
void selftest_panic_nmi(void)
{
    disable_interrupts_forced();
    printk("Waiting for an NMI\n");
    while (true) { }
}
REGISTER_SELF_TEST(panic_nmi, se_manual, &selftest_panic_nmi)

#if defined(__i386__)

struct x86_table_reg {
    u16 limit;
    ulong base;
} PACKED;

void selftest_panic_idt(void)
{
    struct x86_table_reg r;

    disable_interrupts_forced();
    asmVolatile("sidt %0" : "=m" (r));
    bzero(TO_PTR(r.base), r.limit + 1u);
    panic_after_damage();
}
REGISTER_SELF_TEST(panic_idt, se_manual, &selftest_panic_idt)

void selftest_panic_gdt(void)
{
    struct x86_table_reg r;

    disable_interrupts_forced();
    asmVolatile("sgdt %0" : "=m" (r));
    bzero(TO_PTR(r.base), r.limit + 1u);
    panic_after_damage();
}
REGISTER_SELF_TEST(panic_gdt, se_manual, &selftest_panic_gdt)

void selftest_panic_frame_ptr(void)
{
    asmVolatile("mov %0, %%ebp\n\t"
                "call *%1"
                : /* no output */
                : "r" (0xfe000000), "r" (&panic_after_damage));
}
REGISTER_SELF_TEST(panic_frame_ptr, se_manual, &selftest_panic_frame_ptr)

static enum irq_action panic_irq_handler(void *unused)
{
    panic_after_damage();
}

DEFINE_IRQ_HANDLER_NODE(panic_irq_node, &panic_irq_handler, NULL)

/* With an interrupt that nobody else uses, raised by software */
void selftest_panic_irq(void)
{
    irq_install_handler(X86_PC_SOUND_IRQ, &panic_irq_node);
    asmVolatile("int %0" : : "i" (32 + X86_PC_SOUND_IRQ));
}
REGISTER_SELF_TEST(panic_irq, se_manual, &selftest_panic_irq)

#endif /* defined(__i386__) */
