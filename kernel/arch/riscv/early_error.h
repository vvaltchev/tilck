/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>

/* These functions work with the paging off: see early_error.c */

NORETURN void early_bad_kernel_paddr(ulong kernel_paddr);

/* Called by _early_fault, in start.S */
NORETURN void early_cpu_exception(ulong scause, ulong sepc, ulong stval);
