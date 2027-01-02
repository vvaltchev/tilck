/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * The report of a panic. It's made of parts, each of them under a guard: a part
 * that faults ends there, and the next one begins. The surest come first, and
 * the longest ones come last: see dbg.h for the rules of this code.
 */

#include <tilck_gen_headers/config_debug.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/string_util.h>

#include <tilck/kernel/dbg.h>
#include <tilck/kernel/cmdline.h>
#include <tilck/kernel/elf_utils.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/interrupts.h>
#include <tilck/kernel/process.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/system_mmap.h>

#define MAX_BACKTRACE_LEN              32

static const struct panic_info *info;
static void (*test_part)(void *);

/* A copy of what has been passed to panic(), or "" if it's not readable */
static char panic_fmt[256];

void panic_report_set_test_part(void (*func)(void *))
{
    if (KERNEL_SELFTESTS)
        test_part = func;
}

const char *frame_walk_get_func(const struct frame_walk *w, long *off)
{
    const ulong before = w->exact_ip ? 0 : 1;
    const char *const name = find_sym_at_addr(w->ip - before, off, NULL);

    if (!name)
        return "???";

    *off += (long)before;
    return name;
}

/* For report_printf(): what to write in place of a `%s` */
static const char *read_kernel_str(const char *str)
{
    static char buf[200];

    if (!dbg_read_str(info->walk.pdir, (ulong)str, buf, sizeof(buf)))
        snprintk(buf, sizeof(buf), "<%p: not readable>", str);
    else if (strlen(buf) == sizeof(buf) - 1)
        strcpy(buf + sizeof(buf) - sizeof("..."), "...");

    return buf;
}

/*
 * As dbg_printf(), for the strings of the kernel: a `%s` can have any pointer,
 * as the string is read with dbg_read_str().
 */
ATTR_PRINTF_LIKE(1)
static void report_printf(const char *fmt, ...)
{
    char buf[512];
    va_list args;

    va_start(args, fmt);
    vsnprintk_with_reader(buf, sizeof(buf), fmt, args, &read_kernel_str);
    va_end(args);

    for (const char *p = buf; *p; p++)
        dbg_putc(*p);
}

static void print_func(void *arg)
{
    const struct frame_walk *const w = arg;
    long off = 0;
    const char *const name = frame_walk_get_func(w, &off);

    report_printf("%s + %ld", name, off);
}

/* The address first, in any case: the table of the symbols can be broken */
static void print_location(struct frame_walk *w)
{
    dbg_printf("[%p] ", TO_PTR(w->ip));

    if (world_guard(&print_func, w))
        dbg_printf("???");

    dbg_printf("\n");
}

/* What has stopped the function that is at the current step of the walk */
static void print_trap_name(struct frame_walk *w)
{
    const int num = regs_intnum(&w->regs);

    if (is_fault(num))
        dbg_printf("%s [%d]", arch_get_fault_name(num), num);
    else
        dbg_printf("Interrupt [%d]", num);
}

/*
 * What has been passed to panic(), as it is in the source: it's almost always
 * enough to find the place.
 */
static void report_text(void *unused)
{
    const struct assert_info *const a = info->assertion;
    const ulong fmt = (ulong)info->fmt;

    panic_fmt[0] = 0;

    if (a) {
        report_printf("ASSERTION '%s' FAILED in %s:%i\n",
                      a->expr, a->file, a->line);
        return;
    }

    if (!dbg_read_str(info->walk.pdir, fmt, panic_fmt, sizeof(panic_fmt))) {
        dbg_printf("panic(%p): the message is not readable\n", info->fmt);
        return;
    }

    dbg_printf("panic(\"");

    for (const char *p = panic_fmt; *p; p++) {
        if (*p == '\n')
            dbg_printf("\\n");
        else
            dbg_putc(*p);
    }

    dbg_printf("\")\n");
}

/*
 * The same, with the values: the arguments can point anywhere. Without any `%`,
 * there is nothing to add.
 */
static void report_message(void *unused)
{
    if (strstr(panic_fmt, "%")) {
        arch_call_with_args(&report_printf, panic_fmt, info->args);
        dbg_start_line();
    }
}

/* Early in the boot, it's normal. After that, something has written there. */
static void report_ram_map(void *unused)
{
    if (!dbg_check_ram_map())
        dbg_printf("No map of the RAM: only the kernel's image is readable\n");
}

/* The first function that was stopped by a fault, if there is one */
static bool find_fault(struct frame_walk *w)
{
    *w = info->walk;

    for (int i = 0; i < MAX_BACKTRACE_LEN; i++) {

        if (w->interrupted)
            return is_fault(regs_intnum(&w->regs));

        if (!arch_walk_next_frame(w))
            break;
    }

    return false;
}

static void report_fault(void *unused)
{
    struct frame_walk w;

    if (!find_fault(&w))
        return;

    print_trap_name(&w);
    dbg_printf(" at ");
    print_location(&w);
    arch_report_fault_details(&w.regs);
}

static void report_regs(void *unused)
{
    struct frame_walk w;

    if (kopt_panic_regs)
        arch_report_regs(find_fault(&w) ? &w.regs : info->regs);
}

static void report_task(void *unused)
{
    const ulong pdir = info->walk.pdir;
    struct task *const curr = get_curr_task();
    struct task ti;
    int pid;

    /* Before the first switch to a task, there is the kernel's own process */
    if (!curr || curr == kernel_process) {
        dbg_printf("Current task: NONE\n");
        return;
    }

    if (!dbg_read(pdir, (ulong)curr, &ti, sizeof(ti))) {
        dbg_printf("Current task: %p, not readable\n", curr);
        return;
    }

    if (IN_RANGE(ti.tid, KERNEL_TID_START, KERNEL_TID_START+KERNEL_MAX_TID)) {

        report_printf("Current task [KERNEL]: tid: %i [%s], kernel stack: %p\n",
                      ti.tid, ti.kthread_name, ti.kernel_stack);

    } else if (IN_RANGE_INC(ti.tid, 1, MAX_PID)                      &&
               dbg_read(pdir, (ulong)&ti.pi->pid, &pid, sizeof(pid)))
    {
        dbg_printf("Current task [USER]: tid: %i, pid: %i, kernel stack: %p\n",
                   ti.tid, pid, ti.kernel_stack);

    } else {

        dbg_printf("Current task: %p, with garbage in it: tid: %i, state: %i\n",
                   curr, ti.tid, atomic_load(&ti.state));
    }
}

static void report_interrupts(void *unused)
{
    dbg_printf("Interrupts: [ ");

#if KRN_TRACK_NESTED_INTERR
    const int count = MIN(nested_interrupts_count, MAX_NESTED_INTERRUPTS);

    for (int i = count - 1; i >= 0; i--)
        dbg_printf("%i ", nested_interrupts[i]);
#else
    if (in_irq())
        dbg_printf("IRQ ");
#endif

    dbg_printf("], preemption disabled: %i\n", get_preempt_disable_count());
}

static void report_backtrace(void *unused)
{
    struct frame_walk w = info->walk;
    int count = 0;

    if (kopt_panic_nobt)
        return;

    dbg_printf("Backtrace:\n");

    do {

        if (w.interrupted) {
            dbg_printf("--- ");
            print_trap_name(&w);
            dbg_printf(" ---\n");
        }

        print_location(&w);

        if (++count == MAX_BACKTRACE_LEN) {
            dbg_printf("... and more\n");
            return;
        }

    } while (arch_walk_next_frame(&w));

    if (w.end_reason)
        dbg_printf("(%s: %p)\n", w.end_reason, TO_PTR(w.fp));
}

static void report_mmap(void *unused)
{
    const int count = MIN(get_mem_regions_count(), MAX_MEM_REGIONS);
    struct mem_region m;
    char buf[96];

    if (!kopt_panic_mmap)
        return;

    dbg_printf("%s\n", MEM_REGION_STR_HEADER);

    for (int i = 0; i < count; i++) {
        get_mem_region(i, &m);
        mem_region_to_str(&m, buf, sizeof(buf));
        dbg_printf("%02d) %s\n", i, buf);
    }
}

/* Before there is a terminal, nobody has seen the messages of the kernel */
static void report_unseen_messages(void *unused)
{
    u32 pos = 0;
    char c;

    if (!printk_peek_ringbuf(pos, &c))
        return;

    dbg_printf("The messages before the panic:\n");

    while (printk_peek_ringbuf(pos++, &c))
        dbg_putc(c);
}

static void report_test(void *unused)
{
    if (KERNEL_SELFTESTS && test_part)
        test_part(NULL);
}

static const struct {
    const char *name;
    void (*func)(void *);
} parts[] = {
    { "the text of the panic",    &report_text            },
    { "the message",              &report_message         },
    { "the map of the RAM",       &report_ram_map         },
    { "the fault",                &report_fault           },
    { "the registers",            &report_regs            },
    { "the current task",         &report_task            },
    { "the interrupts",           &report_interrupts      },
    { "the backtrace",            &report_backtrace       },
    { "the memory map",           &report_mmap            },
    { "the messages before it",   &report_unseen_messages },
    { "the test",                 &report_test            },
};

static void print_guard_result(const char *name, int reason)
{
    dbg_start_line();

    if (reason == GUARD_PANIC)
        dbg_printf("[%s: stopped by a panic]\n", name);
    else
        dbg_printf("[%s: stopped by the fault %d]\n",
                   name, GUARD_FAULT_NUM(reason));
}

void panic_report(const struct panic_info *panic_info)
{
    info = panic_info;
    dbg_printf("********************** KERNEL PANIC **********************\n");

    for (int i = 0; i < ARRAY_SIZE(parts); i++) {

        const int reason = world_guard(parts[i].func, NULL);

        if (reason)
            print_guard_result(parts[i].name, reason);
    }
}
