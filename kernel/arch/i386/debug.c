/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/dbg.h>
#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/paging_hw.h>

/* With NULL, `ebp` is the current frame and `pdir` the current directory */
void dump_stacktrace(void *ebp, pdir_t *pdir)
{
    struct frame_walk w = {
        .pdir = LIN_VA_TO_PA(pdir ? pdir : get_curr_pdir()),
        .fp = (ulong)(ebp ? ebp : __builtin_frame_address(0)),
    };

    dbg_check_ram_map();
    printk("Stacktrace:\n");

    for (int i = 0; i < 32 && arch_walk_next_frame(&w); i++) {

        long off = 0;
        const char *const name = frame_walk_get_func(&w, &off);

        printk("[%p] %s + %ld\n", TO_PTR(w.ip), name, off);
    }

    if (w.end_reason)
        printk("(%s: %p)\n", w.end_reason, TO_PTR(w.fp));

    printk("\n");
}
