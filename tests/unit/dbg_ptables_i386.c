/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * The walk of the page tables of i386, on any host: it reads the memory only
 * with dbg_read_phys(), and the tests have a fake memory. This constant is the
 * only thing that its headers miss here.
 */
#ifndef PAGE_DIR_SIZE
    #define PAGE_DIR_SIZE PAGE_SIZE
#endif

#include "../../kernel/arch/i386/dbg_ptables.c"
