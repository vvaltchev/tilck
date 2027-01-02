/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * How to look at a kernel that may be broken: for the report of a panic, and
 * for the debugger. The design is in docs/plans/debugger-design.md.
 *
 * For the code in kernel/dbg/, the rest of the kernel is data to read and not
 * code to call: no lock, no allocation, no printk(), no terminal. And no
 * pointer that comes from the kernel is followed: dbg_read() is for that.
 */

#pragma once
#include <tilck/common/basic_defs.h>

#if defined(__i386__) || defined(UNIT_TEST_ENVIRONMENT)

/*
 * To call once at boot, when the map of the memory has its final form: it makes
 * a copy of what dbg_read() needs to know.
 */
void dbg_save_ram_map(void);

#else

/* Only i386 has the code in kernel/dbg/, for now */
static inline void dbg_save_ram_map(void) { }

#endif

/*
 * To call before the first dbg_read(). Returns false if there is no good copy
 * of the map: because it's too early in the boot, or because something has
 * written there. Then, only the image of the kernel can be read.
 */
bool dbg_check_ram_map(void);

/* Is all of this physical memory RAM, and in the kernel's linear mapping? */
bool dbg_is_ram(ulong paddr, size_t len);

/* Is any part of it? */
bool dbg_has_ram(ulong paddr, size_t len);

/*
 * The checked reads: false means that a part of it cannot be read, and that
 * what is in `dest` has no meaning. They cannot fault, whatever the address is
 * and whatever the page tables of the kernel have become, as they look at
 * nothing before they know that it's RAM. The memory of a device is not: to
 * read a register can change the device.
 *
 * dbg_read() takes a virtual address, as seen with the page directory that is
 * at the physical address `pdir`. Its page tables are just data, read in the
 * same way: the CPU may be using others.
 */
bool dbg_read_phys(ulong paddr, void *dest, size_t len);
bool dbg_read(ulong pdir, ulong vaddr, void *dest, size_t len);

/*
 * As dbg_read(), for a string. In `dest` there is always one, with at most
 * `size` bytes: a longer one is cut, and so is one that goes on where nothing
 * can be read. False means that not even its first byte can be, or that `size`
 * is 0: then, nothing is written.
 */
bool dbg_read_str(ulong pdir, ulong vaddr, char *dest, size_t size);

/*
 * For dbg_read(): finds `vaddr` in the page tables, walking them with
 * dbg_read_phys(). Returns false if nothing is mapped there.
 */
bool arch_dbg_walk_ptables(ulong pdir, ulong vaddr, ulong *paddr);
