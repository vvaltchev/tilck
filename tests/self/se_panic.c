/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/string_util.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/self_tests.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/paging_hw.h>
#include <tilck/kernel/dbg.h>
#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/term.h>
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

#if defined(__i386__)

static void read_random_addresses(void *unused)
{
    const ulong pdir = world_get_kernel_pdir();
    u32 x = 0x12345678;
    int done = 0;
    u32 val;

    for (int i = 0; i < 200 * 1000; i++) {

        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;

        if (dbg_read(pdir, x, &val, sizeof(val)))
            done++;
    }

    dbg_printf("Reads at random addresses that succeeded: %d\n", done);
}

static void cause_fault(void *unused)
{
    u32 *volatile ptr = TO_PTR(0x10); /* the compiler must not see that */
    dbg_printf("Not reached: %u\n", *ptr);
}

static void cause_double_fault(void *unused)
{
    asmVolatile("mov $0x1000, %esp; push %eax");
}

static void cause_panic(void *unused)
{
    panic("Not shown: it's in the report");
}

/* What is not in a guard ends the report: also when the guard is garbage */
static void cause_fault_with_no_guard(void *unused)
{
    extern ulong world_guard_esp;

    world_guard_esp = 0xdead0000;
    cause_fault(NULL);
}

/* One more part of the report: is the small world as strong as it has to be? */
static void check_small_world(void *unused)
{
    static const struct {
        void (*func)(void *);
        int result;
    } checks[] = {
        { &read_random_addresses,    0                               },
        { &cause_fault,              GUARD_FAULT(FAULT_PAGE_FAULT)   },
        { &cause_double_fault,       GUARD_FAULT(FAULT_DOUBLE_FAULT) },
        { &cause_double_fault,       GUARD_FAULT(FAULT_DOUBLE_FAULT) },
        { &cause_panic,              GUARD_PANIC                     },
        { &cause_fault,              GUARD_FAULT(FAULT_PAGE_FAULT)   },
    };

    for (int i = 0; i < ARRAY_SIZE(checks); i++) {

        const int res = world_guard(checks[i].func, NULL);

        if (res != checks[i].result) {
            dbg_printf("Small world: check %d FAILED: %#x\n", i, res);
            return;
        }
    }

    dbg_printf("Small world: OK\n");
}

static void set_test_part(void)
{
    panic_report_set_test_part(&check_small_world);
}

#else

static void set_test_part(void)
{
    /* Only i386 has the small world, for now */
}

#endif

static NORETURN NO_INLINE void panic_after_damage(void)
{
    set_test_part();
    panic("after the damage [%s][%d]", "a string", -123);
}

static NORETURN NO_INLINE void panic_after_damage_bad_str(void)
{
    set_test_part();
    panic("after the damage [%s][%d]", (char *)TO_PTR(1234), -123);
}

static void break_curr_task(void)
{
    extern struct task *__current;

    disable_interrupts_forced();
    __current = TO_PTR(0xdead0000);
}

void selftest_panic_task(void)
{
    break_curr_task();
    panic_after_damage();
}
REGISTER_SELF_TEST(panic_task, se_manual, &selftest_panic_task)

void selftest_panic_task_str(void)
{
    break_curr_task();
    panic_after_damage_bad_str();
}
REGISTER_SELF_TEST(panic_task_str, se_manual, &selftest_panic_task_str)

void selftest_panic_term(void)
{
    extern term *__curr_term;
    extern const struct term_interface *__curr_term_intf;

    disable_interrupts_forced();
    __curr_term = TO_PTR(0x1234);
    __curr_term_intf = TO_PTR(0x5678);
    panic_after_damage();
}
REGISTER_SELF_TEST(panic_term, se_manual, &selftest_panic_term)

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

/* Of the page directory, only the stack and the kernel's image are left */
void selftest_panic_pdir(void)
{
    u32 *const pdir = (void *)get_curr_pdir();
    const u32 stack_idx = get_stack_ptr() / (4 * MB);
    const u32 image_idx = KERNEL_VADDR / (4 * MB);

    disable_interrupts_forced();

    for (u32 i = 0; i < 1024; i++) {
        if (i != stack_idx && i != image_idx && i != image_idx + 1)
            pdir[i] = 0;
    }

    write_cr3(read_cr3());
    panic_after_damage();
}
REGISTER_SELF_TEST(panic_pdir, se_manual, &selftest_panic_pdir)

/* There is room just for the arguments and for the return address */
void selftest_panic_stack_full(void)
{
    const ulong stack_begin = (ulong)get_curr_task()->kernel_stack;

    set_test_part();
    disable_interrupts_forced();
    asmVolatile("mov %0, %%esp\n\t"
                "push %1\n\t"
                "push %2\n\t"
                "call panic"
                : /* no output */
                : "r" (stack_begin + 12), "r" (-123), "r" ("at the end: %d"));
}
REGISTER_SELF_TEST(panic_stack_full, se_manual, &selftest_panic_stack_full)

/* A failed ASSERT uses no stack: not a word of this one can be written */
void selftest_panic_no_stack(void)
{
    set_test_part();
    disable_interrupts_forced();
    asmVolatile("mov $0x1000, %esp");
    VERIFY(read_cr3() == 0);
}
REGISTER_SELF_TEST(panic_no_stack, se_manual, &selftest_panic_no_stack)

void selftest_panic_no_guard(void)
{
    panic_report_set_test_part(&cause_fault_with_no_guard);
    panic("the report will not get to its end");
}
REGISTER_SELF_TEST(panic_no_guard, se_manual, &selftest_panic_no_guard)

/* The pointer for a `%s` can be wrong, or go to the stack of the kernel */
void selftest_panic_strings(void)
{
    char buf[] = "on the stack";

    set_test_part();
    panic("strings: [%s][%lld][%s][%*d][%s]",
          (char *)TO_PTR(1234), 1234567890123ll, buf, 5, 42, "last");
}
REGISTER_SELF_TEST(panic_strings, se_manual, &selftest_panic_strings)

void selftest_panic_frame_ptr(void)
{
    asmVolatile("mov %0, %%ebp\n\t"
                "call *%1"
                : /* no output */
                : "r" (0xfe000000), "r" (&panic_after_damage));
}
REGISTER_SELF_TEST(panic_frame_ptr, se_manual, &selftest_panic_frame_ptr)

/* No panic here: a backtrace has to stop where it cannot read */
void selftest_bad_backtrace(void)
{
    dump_stacktrace(TO_PTR(0xfe000000), NULL);
    se_regular_end();
}
REGISTER_SELF_TEST(bad_backtrace, se_short, &selftest_bad_backtrace)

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
