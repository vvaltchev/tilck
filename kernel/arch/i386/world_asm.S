# SPDX-License-Identifier: BSD-2-Clause

.intel_syntax noprefix

#define ASM_FILE 1
#include <tilck_gen_headers/config_global.h>
#include <tilck/kernel/arch/i386/asm_defs.h>

/*
 * What the small world of world.c needs in assembly
 */

.code32

.section .text

.global world_guard
.global world_guard_abort
.global world_fault_entries
.global world_nmi_entry

/*
 * int world_guard(void (*func)(void *), void *arg)
 *
 * All that there is to go back to is on the stack, and world_guard_esp says
 * where. A guard inside of another one saves the value of the outer one too.
 */
FUNC(world_guard):

    push ebp
    mov ebp, esp
    push ebx
    push esi
    push edi
    push [world_guard_esp]
    mov [world_guard_esp], esp

    push [ebp + EBP_OFFSET_ARG2]
    call [ebp + EBP_OFFSET_ARG1]
    xor eax, eax            # the function has come to its end: return 0

.guard_end:
    mov esp, [world_guard_esp]
    pop [world_guard_esp]
    pop edi
    pop esi
    pop ebx
    pop ebp
    ret

END_FUNC(world_guard)

/* NORETURN void world_guard_abort(int reason): world_guard() returns reason */
FUNC(world_guard_abort):

    mov eax, [esp + 4]
    jmp .guard_end

END_FUNC(world_guard_abort)

/*
 * The handlers of the 32 faults: one every 8 bytes, so that the address of each
 * one is easy to calculate. None of them returns.
 */
.altmacro

.macro world_fault_entry number
    .align 8
    push \number
    jmp world_fault_common
.endm

.align 8
world_fault_entries:
.set i, 0
.rept 32
    world_fault_entry %i
    .set i, i+1
.endr

FUNC(world_fault_common):

    cld
    push esp                # the argument: a pointer to what is on the stack
    call world_fault

END_FUNC(world_fault_common)

/* A second NMI says nothing new: go on with what we were doing */
FUNC(world_nmi_entry):
    iret
END_FUNC(world_nmi_entry)

# Tell GNU ld to not worry about us having an executable stack
.section .note.GNU-stack,"",@progbits
