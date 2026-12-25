/* SPDX-License-Identifier: BSD-2-Clause */

/*
 * The layout of the kernel's image. The kimg_* symbols are what the rest of
 * the kernel can know about it: include/tilck/kernel/kernel_image.h declares
 * them for the C code.
 */

OUTPUT_FORMAT("elf64-x86-64", "elf64-x86-64", "elf64-x86-64")
OUTPUT_ARCH(i386:x86-64)
ENTRY(_start)

SEARCH_DIR("=/tmp/x86-64--glibc--stable/usr/x86-64-buildroot-linux-gnu/lib64");
SEARCH_DIR("=/tmp/x86-64--glibc--stable/usr/x86-64-buildroot-linux-gnu/lib");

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
     } : ro_segment

    /*
     * The constructors: a compiler uses one of the two sections. The ones
     * with a priority (the gcov ones) are in .ctors.* or .init_array.*.
     */
    .ctors : AT(kernel_text_paddr + (kimg_ctors_start - text))
    {
        kimg_ctors_start = .;
        *(.ctors .ctors.*)
        kimg_ctors_end = .;
     } : ro_segment

    .init_array : AT(kernel_text_paddr + (kimg_init_array_start - text))
    {
        kimg_init_array_start = .;
        *(.init_array .init_array.*)
        kimg_init_array_end = .;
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

    .Strtab ALIGN(4) : AT(kernel_text_paddr + (Strtab - text))
    {
        Strtab = .;
        *(.Strtab)
     } : ro_segment

    .data ALIGN(4K) : AT(kernel_text_paddr + (data - text))
    {
        data = .;
        *(.data .data.* .gnu.linkonce.d.*)
     } : rw_segment

    /* Not the start of .bss, which is aligned: the file ends here */
    kimg_file_end = .;

    /*
     * The bss is the last thing in memory: everything before it is in the
     * file, and at the same distances. The build checks that with
     * scripts/build_scripts/flat_image.py.
     */
    .bss : AT(kernel_text_paddr + (bss - text))
    {
        bss = .;
        *(.bss .bss.* .gnu.linkonce.b.*)
     } : rw_segment

    kimg_end = .;

    /* Completely drop out from the file the following sections */
    /DISCARD/ : { *(.eh_frame* .dtors .dtors.* .fini_array .fini_array.*) }
}


