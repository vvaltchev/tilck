/* SPDX-License-Identifier: BSD-2-Clause */

OUTPUT_ARCH(riscv)
ENTRY(_start)

kernel_paddr        = @KERNEL_PADDR@;
kernel_text_offset  = 0x1000;
kernel_text_paddr   = kernel_paddr + kernel_text_offset;
kernel_va           = @KERNEL_VADDR@ + kernel_text_offset;

PHDRS
{
    ro_segment PT_LOAD FILEHDR PHDRS;
    rw_segment PT_LOAD;
}

SECTIONS
{
    . = SEGMENT_START("text-segment", kernel_va);

    .text : AT(kernel_text_paddr)
    {
        text = .;
        *(.text.start)
        *(.text.unlikely .text.*_unlikely .text.unlikely.*)
        *(.text.exit .text.exit.*)
        *(.text.startup .text.startup.*)
        *(.text.hot .text.hot.*)
        *(.text .stub .text.* .gnu.linkonce.t.*)
    } : ro_segment

    .rodata : AT(kernel_text_paddr + (rodata - text))
    {
        rodata = .;
        *(.rodata .rodata.* .gnu.linkonce.r.*)
        *(.srodata .srodata.*)
     } : ro_segment

    .ctors : AT(kernel_text_paddr + (ctors - text))
    {
        ctors = .;
        *(.ctors .ctors.*)
     } : ro_segment

    .init_array : AT(kernel_text_paddr + (init_array - text))
    {
        init_array = .;
        *(.init_array)
     } : ro_segment

    .tilck_info : AT(kernel_text_paddr + (tilck_info - text))
    {
        tilck_info = .;
        *(.tilck_info)
     } : ro_segment

    .Symtab ALIGN(4K) : AT(kernel_text_paddr + (Symtab - text))
    {
        Symtab = .;
        *(.Symtab)
    } : ro_segment

    .Strtab ALIGN(4): AT(kernel_text_paddr + (Strtab - text))
    {
        Strtab = .;
        *(.Strtab)
     } : ro_segment

    .data ALIGN(4K) : AT(kernel_text_paddr + (data - text))
    {
        data = .;
        *(.data .data.* .gnu.linkonce.d.*)
     } : rw_segment

    .sdata ALIGN(4K) : AT(kernel_text_paddr + (sdata - text))
    {
        sdata = .;
        *(.sdata .sdata.*)
     } : rw_segment

    /*
     * The bss is the last thing in memory: everything before it is in the
     * file, and at the same distances.
     */
    __bss_start = .;
    .bss : AT(kernel_text_paddr + (bss - text))
    {
        bss = .;
        *(.sbss .sbss.*)
        *(.bss .bss.* .gnu.linkonce.b.*)
    } : rw_segment
    __bss_stop = .;

    _end = .;

    /* Not an allocated section: it is in the file, but never in memory */
    .riscv 0 : { *(.riscv .riscv.* .riscv.attributes) } :NONE

    /* Completely drop out from the file the following sections */
    /DISCARD/ : { *(.eh_frame* .dtors .dtors.*) }
}


