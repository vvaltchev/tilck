/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>

/*
 * The debugger of the kernel: a prompt with a few commands, on a terminal.
 *
 * panic_debugger() is for panic(), which calls it as its last thing when the
 * kernel has the boot option -panic_kb. When it returns, there is nothing left
 * to do but to halt the machine.
 *
 * runtime_debugger() is for a program, that gets there with the system call
 * TILCK_CMD_DEBUGGER_TOOL. It returns when the debugger ends.
 */
void panic_debugger(void);
int runtime_debugger(void);
