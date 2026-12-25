/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * The layout of the kernel's image. The kimg_* symbols are what the rest of
 * the kernel can know about it: include/tilck/kernel/kernel_image.h declares
 * them for the C code.
 */

OUTPUT_ARCH(riscv)
ENTRY(_start)

kernel_paddr        = @KERNEL_PADDR@;
kernel_va           = @KERNEL_VADDR@;

PHDRS
{
    ro_segment PT_LOAD;
    rw_segment PT_LOAD;
}

SECTIONS
{
    . = SEGMENT_START("text-segment", kernel_va);

    /*
     * The image begins with the boot header, in .text.start: see start.S. The
     * ELF headers are only in the file. The alignment is the one of the bss, as
     * the linker places a segment in the file by its alignment: with the same
     * one, both segments are at the same distance in the file and in memory.
     */
    .text : AT(kernel_paddr) ALIGN(64K)
    {
        text = .;
        *(.text.start)
        *(.text.unlikely .text.*_unlikely .text.unlikely.*)
        *(.text.exit .text.exit.*)
        *(.text.startup .text.startup.*)
        *(.text.hot .text.hot.*)
        *(.text .stub .text.* .gnu.linkonce.t.*)
    } : ro_segment

    .rodata : AT(kernel_paddr + (rodata - text))
    {
        rodata = .;
        *(.rodata .rodata.* .gnu.linkonce.r.*)
        *(.srodata .srodata.*)
     } : ro_segment

    /*
     * The constructors: a compiler uses one of the two sections. The ones
     * with a priority (the gcov ones) are in .ctors.* or .init_array.*.
     */
    .ctors : AT(kernel_paddr + (kimg_ctors_start - text))
    {
        kimg_ctors_start = .;
        *(.ctors .ctors.*)
        kimg_ctors_end = .;
     } : ro_segment

    .init_array : AT(kernel_paddr + (kimg_init_array_start - text))
    {
        kimg_init_array_start = .;
        *(.init_array .init_array.*)
        kimg_init_array_end = .;
     } : ro_segment

    .tilck_info : AT(kernel_paddr + (tilck_info - text))
    {
        tilck_info = .;
        *(.tilck_info)
     } : ro_segment

    .Symtab ALIGN(4K) : AT(kernel_paddr + (Symtab - text))
    {
        Symtab = .;
        *(.Symtab)
    } : ro_segment

    .Strtab ALIGN(4): AT(kernel_paddr + (Strtab - text))
    {
        Strtab = .;
        *(.Strtab)
     } : ro_segment

    .data ALIGN(4K) : AT(kernel_paddr + (data - text))
    {
        data = .;
        *(.data .data.* .gnu.linkonce.d.*)
     } : rw_segment

    .sdata ALIGN(4K) : AT(kernel_paddr + (sdata - text))
    {
        sdata = .;
        *(.sdata .sdata.*)
     } : rw_segment

    /*
     * The bss is the last thing in memory: everything before it is in the
     * file, and at the same distances.
     */
    __bss_start = .;
    .bss : AT(kernel_paddr + (bss - text))
    {
        bss = .;
        *(.sbss .sbss.*)
        *(.bss .bss.* .gnu.linkonce.b.*)
    } : rw_segment
    __bss_stop = .;

    kimg_end = .;

    /* Not an allocated section: it is in the file, but never in memory */
    .riscv 0 : { *(.riscv .riscv.* .riscv.attributes) } :NONE

    /* Completely drop out from the file the following sections */
    /DISCARD/ : { *(.eh_frame* .dtors .dtors.* .fini_array .fini_array.*) }
}


