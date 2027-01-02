/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>

#include <tilck/kernel/errno.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/sched.h>

#include "gdt_int.h"

/*
 * Load the LDT described by an entry of the GDT. With the null entry, there is
 * no LDT. No interrupt handler uses the LDT: see the rule in gdt.c.
 */
void load_ldt(u32 entry_index_in_gdt, u32 dpl)
{
    ASSERT(!is_preemption_enabled());

    asmVolatile("lldt %w0"
                : /* no output */
                : "q" (X86_SELECTOR(entry_index_in_gdt, TABLE_GDT, dpl))
                : "memory");
}
