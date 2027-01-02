# SPDX-License-Identifier: BSD-2-Clause

.intel_syntax noprefix

#define ASM_FILE 1
#include <tilck_gen_headers/config_global.h>
#include <tilck_gen_headers/config_debug.h>
#include <tilck/kernel/arch/i386/asm_defs.h>

/*
 * The way into the small world of a panic: see dbg.h and panic.c
 */

.code32

.section .bss
.align 4
old_esp:
    .skip 4
old_ecx:
    .skip 4

.section .text

.global panic
.global asm_assert_failed
.global arch_call_with_args

/*
 * It uses no stack: the kernel can be here because there is none left. The
 * first thing is to load ours. Then, all the registers go there, in a regs_t,
 * as they were at the time of the panic, the flags too: up to `pushf`, no
 * instruction changes them, but for the interrupt flag.
 *
 * A panic in the middle of the report has to leave alone the top of the stack,
 * where the report goes back to. All the rest has no use anymore: so, it takes
 * the lower half.
 */
.macro enter_panic_stack

    cli
    mov [old_esp], esp
    mov [old_ecx], ecx

    mov ecx, [panic_state]
    lea ecx, [ecx - PANIC_IN_REPORT]
    mov esp, offset world_stack + WORLD_STACK_SIZE / 2
    jecxz 1f
    mov esp, offset world_stack + WORLD_STACK_SIZE
1:
    mov ecx, [old_ecx]

    push ss
    push [old_esp]              # useresp
    pushf
    push cs
    push 0                      # eip: it's on the old stack
    push 0                      # err_code
    push -1                     # int_num
    save_base_regs
    push 0                      # custom_flags
    push 0                      # kernel_resume_eip
    cld

.endm

/*
 * NORETURN void panic(const char *fmt, ...)
 *
 * The return address and the arguments stay on the old stack: panic_main()
 * reads them there.
 */
FUNC(panic):

    enter_panic_stack
    push 0                      # no struct assert_info
    jmp call_panic_main

END_FUNC(panic)

/* An ASSERT jumps here, with a struct assert_info * in EAX: see assert.h */
FUNC(asm_assert_failed):

    enter_panic_stack
    push eax

call_panic_main:
    lea eax, [esp + 4]
    push eax                    # regs_t *
    call panic_main

#if KERNEL_PANIC_DEBUGGER
    /*
     * It returns only when there is a debugger to run, with all that the CPU
     * was using before, but the stack.
     */
    mov esp, [esp + 8 + REGS_USERESP_OFF]
    call panic_run_debugger
#endif

END_FUNC(asm_assert_failed)

/*
 * void arch_call_with_args(printf_like_func func,
 *                          const char *fmt,
 *                          const ulong *args)
 *
 * The arguments go on the stack as the compiler would do: so `func` can use
 * va_start() as always.
 */
FUNC(arch_call_with_args):

    push ebp
    mov ebp, esp
    mov edx, [ebp + EBP_OFFSET_ARG3]
    mov ecx, PANIC_MAX_ARGS
1:
    push [edx + ecx * 4 - 4]
    dec ecx
    jnz 1b

    push [ebp + EBP_OFFSET_ARG2]
    call [ebp + EBP_OFFSET_ARG1]
    leave
    ret

END_FUNC(arch_call_with_args)

# Tell GNU ld to not worry about us having an executable stack
.section .note.GNU-stack,"",@progbits
