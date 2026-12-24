/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>

void *ioremap(ulong paddr, size_t size);

/* Undoes ioremap(): takes the address that it returned and the same size */
void iounmap(void *vaddr, size_t size);

