/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>

/*
 * The debugger of the kernel: a prompt with a few commands, on a terminal. Each
 * function is there only if the option with its name is on, KERNEL_*.
 *
 * panic_debugger() is for panic(), which calls it as its last thing when the
 * kernel has the boot option -panic_kb. When it returns, there is nothing left
 * to do but to halt the machine.
 *
 * panic_run_debugger() is how panic() gets there, on i386 and on x86_64: first
 * it prepares what the debugger needs of a kernel that has panicked.
 *
 * runtime_debugger() is for a program, that gets there with the system call
 * TILCK_CMD_DEBUGGER_TOOL. It returns when the debugger ends: 0, or an error.
 */
void panic_debugger(void);
NORETURN void panic_run_debugger(void);
int panic_get_debugger_irq(void);
int runtime_debugger(void);
