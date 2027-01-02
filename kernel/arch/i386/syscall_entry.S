# SPDX-License-Identifier: BSD-2-Clause

.intel_syntax noprefix

#define ASM_FILE 1

#include <tilck_gen_headers/config_global.h>
#include <tilck_gen_headers/config_kernel.h>
#include <tilck_gen_headers/config_mm.h>

#include <tilck/kernel/arch/i386/asm_defs.h>

.code32

.section .text

.global syscall_int80_entry
.global sysenter_entry
.global debug_fault_in_kernel
.global context_switch
.global context_switch_take_signals
.global soft_interrupt_resume
.global asm_sysenter_entry_ret  # for the walk of a stack: see panic.c
.global asm_int80_entry_ret

FUNC(sysenter_entry):

    /*
     * The following handling of sysenter expects the user code to call sysenter
     * this way:
     *
     * 1. Set eax = syscall number
     * 2. Set ebx, ecx, etc. the parameters like for int 0x80
     * 3. push return_eip
     * 4. push ecx   # save ecx because the kernel will change it
     * 5. push edx   # save edx because the kenrel will change it
     * 6. push ebp   # save ebp because we'll going to use it to store ESP
     * 7. mov ebp, esp
     * 8. sysenter
     *
     * Note: in Linux sysenter is used by the libc through VDSO, when it is
     * available. Tilck does not have a feature like VDSO therefore,
     * applications have to explicitly use this convention in order to sysenter
     * to work.
     */

    /*
     * Sysenter does not save anything. Push here what `int 0x80` does, so that
     * regs_t has the user registers in this case too: a signal handler gets its
     * frame below that ESP, and returns to that EIP.
     */
    push X86_USER_DATA_SEL                      # SS
    push ebp                                    # ESP: see the point 7 above
    pushf                                       # EFLAGS
.sysenter_eflags_saved:
    push X86_USER_CODE_SEL                      # CS
    push offset sysexit_user_code_user_vaddr    # EIP

    push 0            # unused "err_code"
    push 0x80

    kernel_entry_common
    push_custom_flags (REGS_FL_SYSENTER)

    push offset .sysenter_resume
    mov eax, esp
    cld            # set DF = 0, as C compilers by default assume that.
    push eax
    call syscall_entry
asm_sysenter_entry_ret:

    add esp, 8     # skip the previousy-pushed 'eax' and kernel_resume_eip

.sysenter_resume:

    pop_custom_flags
    resume_base_regs

    /*
     * Sysexit takes the user EIP from edx and the user ESP from ecx. The values
     * of these two registers in regs_t are lost: the user code that sysexit
     * returns to pops them from the stack, and a signal handler does not need
     * them. Just rt_sigreturn() does: it has to be called with `int 0x80`, as
     * the code in the vdso does.
     *
     * The interrupts have to stay disabled until sysexit, and `sti` has effect
     * only after the instruction that follows it. An interrupt here would save
     * the registers of the kernel for a task that is already in user mode, and
     * a signal would then change them to run its handler: in kernel mode.
     */
    mov edx, [esp + 8]    # skip int_num, err_code: edx = eip
    mov ecx, [esp + 20]   # skip also eip, cs, eflags: ecx = useresp
    add esp, 16           # skip int_num, err_code, eip, cs
    and dword ptr [esp], ~EFLAGS_IF
    popf
    sti
.sysexit:                 # one instruction after `popf`: see below
    sysexit

END_FUNC(sysenter_entry)

/*
 * The Debug Exception, raised in kernel mode: fault1 jumps here.
 *
 * With the trap flag set, a program gets this exception after each instruction.
 * Sysenter does not clear the flag. So, in that case, the exception comes in
 * the kernel, in two places: at the first instruction of sysenter_entry and, as
 * `popf` sets the flag again, after the instruction that follows it. Handling
 * them here costs nothing to the other system calls.
 *
 * On the stack: eip, cs, eflags. Note: fault1 has to check cs first, because
 * in user mode a program can get this exception with any eip: it just has to
 * jump there.
 */
FUNC(debug_fault_in_kernel):

    cmp dword ptr [esp], offset sysenter_entry
    je .sysenter_with_trap_flag

    cmp dword ptr [esp], offset .sysexit
    je .sysexit_with_trap_flag

    push 0
    push 1
    jmp asm_fault_entry     # A bug in the kernel: let it panic

.sysenter_with_trap_flag:

    /*
     * Go on from the `pushf` of sysenter_entry, with the same stack that it
     * leaves: eflags, ESP, SS. The CPU has cleared the trap flag, that remains
     * in the eflags to restore at the end.
     */
    push eax
    mov eax, [esp + 12]
    mov [esp + 4], eax                          # EFLAGS, in place of eip
    pop eax
    mov [esp + 4], ebp                          # ESP, in place of cs
    mov dword ptr [esp + 8], X86_USER_DATA_SEL  # SS, in place of eflags
    jmp .sysenter_eflags_saved

.sysexit_with_trap_flag:

    /*
     * Return to user mode with `iret`: it can set the trap flag and the first
     * exception comes after one user instruction, not here. As `popf` has left
     * the stack at the user ESP and SS, the CPU has just completed the frame of
     * `iret`: only the first two values are the ones of the kernel.
     */
    mov [esp], edx                              # EIP
    mov dword ptr [esp + 4], X86_USER_CODE_SEL  # CS
    iret

END_FUNC(debug_fault_in_kernel)

FUNC(syscall_int80_entry):

    push 0
    push 0x80

    kernel_entry_common
    push_custom_flags (0)

    push offset soft_interrupt_resume
    mov eax, esp
    cld            # Set DF = 0, as C compilers by default assume that.
    push eax
    call syscall_entry
asm_int80_entry_ret:

    add esp, 8     # Discard the previousy-pushed 'eax' and kernel_resume_eip

soft_interrupt_resume:
    pop_custom_flags
    kernel_exit_common

END_FUNC(syscall_int80_entry)

FUNC(context_switch):

    add esp, 4 # Discard the return-addr.
    pop esp    # Make ESP = function's 1st (and only) argument: regs *contex.
    ret        # Now at [esp] now there's the value of `kernel_resume_eip`.
               # By default, that value is `soft_interrupt_resume` but changes
               # in special occasions (e.g. sysenter/sysexit).

END_FUNC(context_switch)

/*
 * As context_switch(), for a task that goes back to user mode and has signals
 * to take: before the jump, call usermode_take_signals() on the kernel stack of
 * the task, which is empty but for its registers.
 */
FUNC(context_switch_take_signals):

    add esp, 4     # Discard the return-addr.
    pop esp        # Make ESP = regs
    xor ebp, ebp   # The stack of the old task is not there: no backtrace in it
    push esp       # The argument: regs
    call usermode_take_signals
    add esp, 4
    ret            # To `kernel_resume_eip`, as in context_switch

END_FUNC(context_switch_take_signals)

# Tell GNU ld to not worry about us having an executable stack
.section .note.GNU-stack,"",@progbits
