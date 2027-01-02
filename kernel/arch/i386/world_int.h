/* SPDX-License-Identifier: BSD-2-Clause */

/* What the small world shares with the way into it: see panic_entry.S */

#pragma once
#include <tilck/common/basic_defs.h>
#include <tilck/kernel/hal.h>

extern char world_stack[WORLD_STACK_SIZE];

/* Where the current world_guard() has saved the registers, or 0 */
extern ulong world_guard_esp;

/* In world_asm.S: ends the current world_guard(), that returns `reason` */
NORETURN void world_guard_abort(int reason);

/*
 * Something is wrong in the report itself: a fault, or a call of panic(). It
 * ends the function called by world_guard(), if we are in one. Otherwise, it's
 * a bug in the few lines outside of any guard, and the end of the report.
 */
NORETURN void world_fail(int reason, ulong eip);

/*
 * Is what world_leave() has to load good enough to run the debugger there, with
 * the interrupt `irq`? It's just for that, and it goes away with it: see the
 * step 3 in docs/plans/debugger-design.md. Only with KERNEL_PANIC_DEBUGGER.
 */
bool world_can_leave(int irq);
