# SPDX-License-Identifier: BSD-2-Clause

#define ASM_FILE 1

#include <tilck_gen_headers/config_global.h>
#include <tilck_gen_headers/config_kernel.h>
#include <tilck_gen_headers/config_boot.h>
#include <tilck/kernel/arch/riscv/asm_defs.h>

#include <multiboot.h>

.section .bss
.global kernel_initial_stack
.comm kernel_initial_stack, ASM_KERNEL_STACK_SZ, 8192

.section .text.start
.global _start
.global _boot_cpu_hartid

/* Version 0.2: the major in the high 16 bits, the minor in the low ones */
#define BOOT_HEADER_VERSION      0x00000002

FUNC(_start):

    /*
     * The boot header: the first 64 bytes of the kernel's image.
     *
     * It is for the boot loaders that take the kernel as a raw file, like QEMU
     * with -kernel: they read from here where to copy the image and how much
     * memory it needs, then they jump to its first byte. That is why the header
     * begins with a jump over the rest of it. The first number of each comment
     * is the offset of the field. The format is specified by the document
     * Documentation/arch/riscv/boot-image-header.rst of the Linux kernel.
     */

    j start_code                  /* 0x00: code, padded to 8 bytes */
    .balign 8

    .dword KERNEL_RAM_OFFSET      /* 0x08: distance from the start of the RAM */
    .dword kimg_end - _start      /* 0x10: size in memory, with the bss */
    .dword 0                      /* 0x18: flags: little endian */
    .word  BOOT_HEADER_VERSION    /* 0x20: version of this header */
    .word  0                      /* 0x24: reserved */
    .dword 0                      /* 0x28: reserved */
    .ascii "RISCV\0\0\0"          /* 0x30: magic, for old loaders */
    .ascii "RSC\x05"              /* 0x38: magic */
    .word  0                      /* 0x3c: offset of the PE header: none */

start_code:
    csrw CSR_SIE, zero
    csrw CSR_SIP, zero
    csrw CSR_SSCRATCH, zero

    /*
     * Let user mode read the `cycle`, `time` and `instret` counters.
     *
     * `scounteren` has no architectural reset value, so U-mode inherits
     * whatever the SBI implementation happened to leave in it. Firmware
     * that enabled every counter is why RDTSC() in user space worked so
     * far; when it doesn't, `rdcycle` traps as an illegal instruction.
     * Never rely on that: set the register explicitly.
     */
    li t0, SCNT_CY | SCNT_TM | SCNT_IR
    csrw CSR_SCOUNTEREN, t0

    /* Disable FPU */
    li t0, SR_FS
    csrc sstatus, t0

    /* The first hart to get the lottery continues to execute */
    lla   a6, _boot_lottery
    li   a7, 1
    amoadd.w a6, a7, (a6)
    bnez   a6, _wait_forerver

    /* clear bss */
    la a3, __bss_start
    la a4, __bss_stop
    ble a4, a3, clear_bss_done
clear_bss:
    REG_S zero, (a3)
    add a3, a3, RISCV_SZPTR
    blt a3, a4, clear_bss
clear_bss_done:

    /* Setup temporary trap handler */
    lla   a5, _early_fault
    csrw  CSR_STVEC, a5

    mv s0, a0   /* Save hart ID */
    mv s1, a1   /* Save DTB physical address */
    la a2, _boot_cpu_hartid
    REG_S a0, (a2)

    la sp, kernel_initial_stack + ASM_KERNEL_STACK_SZ
    call sbi_init

    mv a0, s1
    call prepare_early_mapping

    call parse_fdt
    mv s2, a0   /* Save multiboot info structure physical address */

    call early_get_cpu_features

    mv a0, s1
    call init_early_mapping

    la a0, page_size_buf
    li a1, SATP_MODE
    srl a0, a0, 12
    or a0, a0, a1

    la a1, kernel_va_pa_offset
    REG_L a1, (a1)

    /* Enable paging */
    sfence.vma
    csrw CSR_SATP, a0

    /* Calculate return address */
    la ra, .next_step
    add ra, ra, a1

    /* Return to .next_step using high virtual address */
    ret

.next_step:

    /* Enable access to user memory */
    li t0, SR_SUM
    csrs CSR_SSTATUS, t0

    la sp, kernel_initial_stack + ASM_KERNEL_STACK_SZ
    mv a1, s2   /* 2st argument: multiboot information structure */
    li a0, MULTIBOOT_BOOTLOADER_MAGIC   /* 1nd argument: multiboot magic */
    call kmain

.align 2
_wait_forerver:
    /* We lack SMP support, so park this hart */
    wfi
    j _wait_forerver

.align 3
_early_fault:
    /* A second exception would come here again: just stop, in that case */
    lla   a5, _wait_forerver
    csrw  CSR_STVEC, a5

    /* The stack pointer may be the reason of the exception: start over */
    lla   sp, kernel_initial_stack + ASM_KERNEL_STACK_SZ
    csrr  a0, CSR_SCAUSE
    csrr  a1, CSR_SEPC
    csrr  a2, CSR_STVAL
    call  early_cpu_exception

END_FUNC(_start)

.section .data
.align 3
_boot_lottery:
    RISCV_PTR   0
_boot_cpu_hartid:
    .word   0

