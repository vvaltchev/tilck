/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * The following two defines refer to the memory regions
 * that are required at runtime by EFI.
 *
 * See EfiToMultibootMemType() and
 * setup_uefi_runtime_services() for more details.
 *
 * Their values must not be the ones of another type of memory region. Those are
 * the types of the BIOS (E820): multiboot.h has a name for the first five, but
 * the ACPI specification goes up to 12, and a bootloader passes on whatever the
 * BIOS says.
 */
#pragma once
#include <multiboot.h> // system header

#ifdef CLANGD
    #define uint32_t unsigned int
#endif


#define TILCK_BOOT_EFI_RUNTIME_RO    16
#define TILCK_BOOT_EFI_RUNTIME_RW    17

struct tilck_extra_boot_info
{
    uint32_t RSDP;
    uint32_t RT;
};

#ifdef CLANGD
    #undef uint32_t
#endif
