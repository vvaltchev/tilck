# SPDX-License-Identifier: BSD-2-Clause

#define ASM_FILE 1
#include <tilck_gen_headers/config_mm.h>
#include <tilck/kernel/arch/riscv/asm_defs.h>

.text

.global vdso_begin
.global vdso_end

.balign 4096
vdso_begin:

.align 4
# When each signal handler returns, it will jump here
.post_sig_handler:
li a7, 139 # sys_rt_sigreturn_impl()
ecall      # do the syscall

.space 4096-(.-vdso_begin), 0
vdso_end:

.global post_sig_handler_user_vaddr
post_sig_handler_user_vaddr:
RISCV_PTR USER_VDSO_VADDR + (.post_sig_handler - vdso_begin)
