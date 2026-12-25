/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * What the kernel knows about its own image in memory.
 *
 * The linker script of each architecture owns the layout of the image, in
 * kernel/arch/<arch>/linker_script.ld, and defines the kimg_* symbols. Only
 * their addresses have a meaning. They are the only source: the kernel does not
 * read its ELF headers, as an architecture may not have them in memory.
 */

#pragma once
#include <tilck/common/basic_defs.h>

typedef void (*kimg_ctor)(void);

/* The two arrays of constructors: at least one of them is empty */
extern const kimg_ctor kimg_ctors_start[];
extern const kimg_ctor kimg_ctors_end[];
extern const kimg_ctor kimg_init_array_start[];
extern const kimg_ctor kimg_init_array_end[];

/* The end of the image, bss included */
extern char kimg_end[];

/*
 * The symbol table and its strings (KRN_SYMBOLS=1). These are C arrays, not
 * symbols of the linker script: the build fills them after the link, from
 * their first byte on, and what is left of them stays zero.
 */
extern char symtab_buf[];
extern char strtab_buf[];
