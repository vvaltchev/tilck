/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * The errors of the first part of the boot that panic() cannot show.
 *
 * With the paging off, panic() has to enable it in order to print something.
 * That cannot work when the kernel is at an address where it cannot be mapped,
 * nor after a CPU exception at any point of the code called by _start. So, the
 * functions here just write to the console of the SBI firmware, one character
 * at a time, and stop the CPU.
 *
 * Like all the code that runs with the paging off, they cannot use a pointer
 * stored in the kernel's data, because it is a virtual address.
 */

#include <tilck/common/basic_defs.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/arch/riscv/sbi.h>

#include "paging_int.h"
#include "early_error.h"

static void early_write(const char *str)
{
    for (; *str; str++)
        sbi_console_putchar(*str);
}

static void early_write_hex(const char *name, ulong val)
{
    early_write(name);
    early_write("0x");

    for (int shift = NBITS - 4; shift >= 0; shift -= 4)
        sbi_console_putchar("0123456789abcdef"[(val >> shift) & 0xf]);

    early_write("\r\n");
}

static void early_write_header(void)
{
    early_write("\r\n********************** KERNEL PANIC "
                "**********************\r\n");
}

static NORETURN void early_stop(void)
{
    while (true) { halt(); }
}

NORETURN void early_bad_kernel_paddr(ulong kernel_paddr)
{
    early_write_header();
    early_write("The kernel is loaded at a bad physical address\r\n");
    early_write_hex("Loaded at:            ", kernel_paddr);
    early_write_hex("Must be a multiple of ", L1_PAGE_SIZE);
    early_stop();
}

NORETURN void early_cpu_exception(ulong scause, ulong sepc, ulong stval)
{
    early_write_header();
    early_write("CPU exception in the early boot\r\n");
    early_write_hex("scause: ", scause);
    early_write_hex("sepc:   ", sepc);
    early_write_hex("stval:  ", stval);
    early_stop();
}
