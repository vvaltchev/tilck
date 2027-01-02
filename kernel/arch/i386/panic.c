/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_debug.h>

#include <tilck/common/basic_defs.h>

#include <tilck/kernel/cmdline.h>
#include <tilck/kernel/dbg.h>
#include <tilck/kernel/debugger.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/interrupts.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/term.h>
#include <tilck/kernel/tty.h>

#include "gdt_int.h"
#include "world_int.h"

volatile bool __in_panic;
volatile bool __in_kernel_shutdown;
volatile bool __in_panic_debugger;

/*
 * PANIC_IN_REPORT, while the report is made: then, a panic is a bug of the
 * report itself. Any other value means that it's the first one. It's not a
 * bool, because something may have written there: see panic_entry.S.
 */
ulong panic_state;

/* Called by panic_entry.S. For a call of panic(), `assertion` is NULL */
void panic_main(regs_t *r, const struct assert_info *assertion);

/* ASSERT_FAILED() writes this struct in assembly */
STATIC_ASSERT(OFFSET_OF(struct assert_info, ip) == 0);
STATIC_ASSERT(OFFSET_OF(struct assert_info, expr) == 4);
STATIC_ASSERT(OFFSET_OF(struct assert_info, file) == 8);
STATIC_ASSERT(OFFSET_OF(struct assert_info, line) == 12);

/* Right after the call of a C function, in each entry point of the kernel */
extern char asm_fault_entry_ret[];
extern char asm_irq_entry_ret[];
extern char asm_int80_entry_ret[];
extern char asm_sysenter_entry_ret[];

static ulong fault_vaddr;   /* CR2 */

/* What a call of panic() leaves on the stack of who calls */
struct panic_call {
    ulong ret_addr;
    ulong fmt;
    ulong args[PANIC_MAX_ARGS];
};

const char *arch_get_fault_name(int fault_num)
{
    return x86_exception_names[fault_num];
}

static bool is_entry_point(ulong ret_addr)
{
    return ret_addr == (ulong)asm_fault_entry_ret ||
           ret_addr == (ulong)asm_irq_entry_ret   ||
           ret_addr == (ulong)asm_int80_entry_ret ||
           ret_addr == (ulong)asm_sysenter_entry_ret;
}

/* To what an entry point has interrupted: its registers are at w->trap_regs */
static bool walk_to_interrupted_func(struct frame_walk *w)
{
    const ulong trap_regs = w->trap_regs;

    w->trap_regs = 0;

    if (!dbg_read(w->pdir, trap_regs, &w->regs, sizeof(w->regs))) {
        w->end_reason = "the registers there are not readable";
        return false;
    }

    if (regs_in_usermode(&w->regs))
        return false; /* a program: nothing of the kernel is above */

    /* The CPU doesn't save these two, when the stack remains the same */
    w->regs.esp = trap_regs + REGS_USERESP_OFF;
    w->regs.ss = X86_KERNEL_DATA_SEL;

    w->interrupted = true;
    w->exact_ip = true;
    w->ip = w->regs.eip;
    w->fp = w->regs.ebp;
    return true;
}

/*
 * The frame of a function begins with the frame pointer of the one that has
 * called it, and then there is the return address. After that there are the
 * arguments. An entry point gives to its C function just one, a pointer to the
 * registers that it has saved, which are right after it.
 */
bool arch_walk_next_frame(struct frame_walk *w)
{
    struct {
        ulong fp;
        ulong ret_addr;
    } frame;

    if (w->trap_regs)
        return walk_to_interrupted_func(w);

    if (!w->fp)
        return false;

    if (!dbg_read(w->pdir, w->fp, &frame, sizeof(frame))) {
        w->end_reason = "the next frame is not readable";
        return false;
    }

    if (is_entry_point(frame.ret_addr)) {

        w->trap_regs = w->fp + sizeof(frame) + sizeof(ulong);

    } else {

        /* The first function of a kernel thread has nobody above */
        if (!frame.fp || !frame.ret_addr)
            return false;

        if (frame.fp <= w->fp) {
            w->end_reason = "the next frame is not above this one";
            return false;
        }
    }

    w->interrupted = false;
    w->exact_ip = false;
    w->ip = frame.ret_addr;
    w->fp = frame.fp;
    return true;
}

void arch_report_fault_details(const regs_t *r)
{
    dbg_printf("esp: %p, error code: %p", TO_PTR(r->esp), TO_PTR(r->err_code));

    if (r->int_num == FAULT_PAGE_FAULT || r->int_num == FAULT_DOUBLE_FAULT)
        dbg_printf(", last page fault at: %p", TO_PTR(fault_vaddr));

    dbg_printf("\n");
}

void arch_report_regs(const regs_t *r)
{
    const u32 f = r->eflags;

    dbg_printf("eflags: %p [ %s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s], IOPL: %u\n",
               TO_PTR(f),
               f & EFLAGS_CF ? "CF " : "",
               f & EFLAGS_PF ? "PF " : "",
               f & EFLAGS_AF ? "AF " : "",
               f & EFLAGS_ZF ? "ZF " : "",
               f & EFLAGS_SF ? "SF " : "",
               f & EFLAGS_TF ? "TF " : "",
               f & EFLAGS_IF ? "IF " : "",
               f & EFLAGS_DF ? "DF " : "",
               f & EFLAGS_OF ? "OF " : "",
               f & EFLAGS_NT ? "NT " : "",
               f & EFLAGS_RF ? "RF " : "",
               f & EFLAGS_VM ? "VM " : "",
               f & EFLAGS_AC ? "AC " : "",
               f & EFLAGS_VIF ? "VIF " : "",
               f & EFLAGS_VIP ? "VIP " : "",
               f & EFLAGS_ID ? "ID " : "",
               (f & EFLAGS_IOPL) >> 12);

    /* Only 16 bits of a segment register have a meaning */
    dbg_printf("ss:  %p, cs:  %p, ds:  %p, esp: %p\n",
               TO_PTR(r->ss & 0xffff), TO_PTR(r->cs & 0xffff),
               TO_PTR(r->ds & 0xffff), TO_PTR(r->esp));

    dbg_printf("eip: %p, eax: %p, ecx: %p, edx: %p\n",
               TO_PTR(r->eip), TO_PTR(r->eax), TO_PTR(r->ecx), TO_PTR(r->edx));

    dbg_printf("ebx: %p, ebp: %p, esi: %p, edi: %p\n",
               TO_PTR(r->ebx), TO_PTR(r->ebp), TO_PTR(r->esi), TO_PTR(r->edi));
}

/*
 * The handler of a double fault runs as another x86 task, which has its own TSS
 * in TR. Then, the registers of who has caused it are in the main one. Before
 * that TSS is ready, early in the boot, TR still has the value of the loader.
 */
static bool is_double_fault_handler_running(void)
{
    u16 tr;
    asmVolatile("str %0" : "=r" (tr));

    return tss_array[TSS_DOUBLE_FAULT].eip &&
           tr == X86_SELECTOR(GDT_IDX_DOUBLE_FAULT_TSS, TABLE_GDT, 0);
}

#if KERNEL_PANIC_DEBUGGER

/* The debugger runs on a terminal, and in the current task */
static void check_debugger_needs(void *arg)
{
    const ulong pdir = world_get_kernel_pdir();
    bool *const res = arg;
    struct task ti;

    *res = term_is_initialized()                                    &&
           get_curr_tty()                                           &&
           dbg_read(pdir, (ulong)get_curr_task(), &ti, sizeof(ti));
}

static bool can_run_debugger(void)
{
    static bool done;
    bool res = false;

    /* After a panic of the debugger itself, there is just the report */
    if (!kopt_panic_kb || done)
        return false;

    done = true;

    if (!world_can_leave(panic_get_debugger_irq())) {
        dbg_printf("No debugger: the GDT or the IDT of the kernel is broken\n");
        return false;
    }

    if (world_guard(&check_debugger_needs, &res) || !res) {
        dbg_printf("No debugger: it needs a terminal and the current task\n");
        return false;
    }

    return true;
}

#else

static bool can_run_debugger(void)
{
    return false;
}

#endif

/*
 * The return address and the arguments of panic() are on the old stack. One
 * word at a time, as the end of that stack can be in the middle.
 */
static void
read_panic_call(ulong pdir, ulong esp, struct panic_call *call)
{
    ulong *const words = (void *)call;

    for (size_t i = 0; i < sizeof(*call) / sizeof(ulong); i++) {
        if (!dbg_read(pdir, esp + i * sizeof(ulong), &words[i], sizeof(ulong)))
            break;
    }
}

void panic_main(regs_t *r, const struct assert_info *assertion)
{
    const bool in_double_fault = is_double_fault_handler_running();
    struct assert_info assert_copy = {0};
    struct panic_call call = {0};
    struct panic_info info;
    ulong pdir;

    if (panic_state == PANIC_IN_REPORT)
        world_fail(GUARD_PANIC, 0);

    panic_state = PANIC_IN_REPORT;
    world_guard_esp = 0;

    __in_panic = true;
    asmVolatile("mov %%cr2, %0" : "=r" (fault_vaddr));
    world_enter();
    pdir = world_get_kernel_pdir();

    if (assertion) {

        dbg_read(pdir, (ulong)assertion, &assert_copy, sizeof(assert_copy));
        r->eip = assert_copy.ip;
        r->esp = r->useresp;

    } else {

        read_panic_call(pdir, r->useresp, &call);
        r->eip = call.ret_addr;
        r->esp = r->useresp + sizeof(ulong);
    }

    info = (struct panic_info) {
        .fmt = TO_PTR(call.fmt),
        .args = call.args,
        .assertion = assertion ? &assert_copy : NULL,
        .regs = r,
        .walk = {
            .pdir = pdir,
            .ip = r->eip,
            .fp = r->ebp,
            .exact_ip = !!assertion,
        },
    };

    if (in_double_fault) {

        copy_main_tss_on_regs(&info.walk.regs);
        info.walk.regs.int_num = FAULT_DOUBLE_FAULT;
        info.walk.interrupted = true;
        info.walk.exact_ip = true;
        info.walk.ip = info.walk.regs.eip;
        info.walk.fp = info.walk.regs.ebp;
    }

    panic_report(&info);

    if (!can_run_debugger())
        world_power_off();

    world_leave();
    panic_state = 0;
}
