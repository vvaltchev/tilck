/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_mm.h>

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include <tilck/common/basic_defs.h>
#include <tilck/kernel/datetime.h>
#include <tilck/kernel/kernel_image.h>

struct hw_timer_info;
struct irq_handler_node;
struct process;
struct task;

/*
 * What the linker script of the kernel defines. No test runs the code that
 * uses these symbols: they are here only for the link.
 */
const kimg_ctor kimg_ctors_start[1];
const kimg_ctor kimg_ctors_end[1];
const kimg_ctor kimg_init_array_start[1];
const kimg_ctor kimg_init_array_end[1];
char kimg_end[1];

void hw_read_clock(struct datetime *out)
{
    memset(out, 0, sizeof(*out));
}

bool hi_vmem_avail(void) { return false; }
void setup_usermode_task_regs(void *r, void *entry, void *stack_addr) { }
void invalidate_page(ulong vaddr) { }
void init_serial_port(u16 port) { }
bool serial_irq_pending(u16 port) { return false; }
void serial_set_irq(u16 port, bool enabled) { }
bool serial_read_ready(u16 port) { return false; }
char serial_read(u16 port) { NOT_REACHED(); return 0; }
void handle_fault(void *r) { }
void handle_syscall(void *r) { }
void arch_irq_handling(void *r) { }
void pic_send_eoi(int irq) { }
void set_kernel_stack(ulong stack) { }
void irq_clear_mask(int irq) { }
void debug_qemu_turn_off_machine(void) { }
void gdt_install(void) { }
void idt_install(void) { }
void irq_install(void) { }
void hw_timer_setup(u32 hz, struct hw_timer_info *out) { }
void irq_install_handler(u8 irq, struct irq_handler_node *n) { }
void irq_uninstall_handler(u8 irq, struct irq_handler_node *n) { }
void setup_sysenter_interface(void) { }
void *pdir_clone(void *pdir) { return (void *)0x2000; /* never accessed */ }
void *pdir_deep_clone(void *pdir) { return pdir_clone(pdir); }

static int fake_clone_step(ulong *vaddr)
{
    *vaddr = USERMODE_VADDR_END;        /* there is nothing to copy */
    return 0;
}

int pdir_clone_step(void *n, void *p, ulong *va) { return fake_clone_step(va); }
int pdir_deep_clone_step(void *n, void *p, ulong *v) { return fake_clone_step(v); }
void set_curr_pdir(void *pdir) { }
void arch_specific_new_proc_setup(struct process *pi,
                                  struct process *parent)
{
    /* nothing to do */
}
void arch_specific_free_proc(struct process *pi) { /* nothing to do */ }
void fpu_context_begin(void) { }
void fpu_context_end(void) { }
void dump_var_mtrrs(void) { }
void poweroff(void) { NOT_REACHED(); }
int get_irq_num(void *ctx) { return -1; }
int get_int_num(void *ctx) { return -1; }
bool irq_is_masked(int irq) { NOT_REACHED(); return false; }
void dump_stacktrace(void *ebp, void *pdir) { NOT_REACHED(); }

/*
 * With FORK_NO_COW, a new task gets its FPU registers at once. There is no FPU
 * to save here: the task remains without a buffer, as with FORK_NO_COW=0, and
 * to free it does nothing.
 */
u32 get_fpu_regs_size(void) { return 0; }
bool allocate_fpu_regs(void *arch_fields) { return true; }
void reset_fpu_regs(void *arch_fields) { NOT_REACHED(); }
bool can_load_fpu_regs(void *arch_fields) { NOT_REACHED(); return false; }
void restore_current_fpu_regs(bool in_kernel) { NOT_REACHED(); }
/*
 * Reachable from init_sched() -> kthread_create(&idle, ...) when the
 * scheduler gtest exercises the real init_sched(). The actual register
 * state set up here is never executed in the test (switch_to_task /
 * context_switch are unreachable on aarch64 host), so a no-op is fine.
 */
void kthread_create_init_regs_arch(void *r, void *func) { }
void kthread_create_setup_initial_stack(struct task *ti, void *r, void *arg) { }
void save_curr_fpu_ctx_if_enabled(void) { }
void arch_usermode_task_switch(struct task *ti) { }

/*
 * hi_vmem_reserve / hi_vmem_release: real test fakes in
 * tests/unit/mm_fakes.cpp -- they need to return malloc'd memory
 * for code paths like alloc_kernel_isolated_stack() to round-trip
 * correctly through the page-table fakes.
 */
void on_first_pdir_update(void) { }

void *get_syscall_func_ptr(u32 n) { return NULL; }
int get_syscall_num(void *func) { return -1; }

void arch_add_initial_mem_regions(void) { }
bool arch_add_final_mem_regions(void) { return false; }
void restore_interrupted_regs(void *r, const void *saved) { NOT_REACHED(); }
int setup_sig_handler(void *r,
                      const ulong *mask,
                      ulong user_func,
                      int signum)
{
    NOT_REACHED();
    return 0;
}
