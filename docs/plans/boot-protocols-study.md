# Boot protocols for Tilck: the study

The record of a study made on 2026-12-24: what Tilck speaks at boot, what
QEMU, GRUB, Limine, U-Boot and UEFI firmware can load, the options and the
recommendation. Branch `exp-work`, commit ccdccdd80. The study changed
nothing in the repository.

- The same content as a page to read: `boot-protocols.html`.
- The plan that came out of it: `direct-boot.md`.

## What was decided

On 2026-12-24 the owner read the study and decided:

- **The goal is `-kernel` and `-append` on i386, x86_64 and riscv64**: Option
  A of section 5. In his words: "agreed that -kernel and -append is the
  goal". No Linux-protocol image on x86, and no framebuffer in direct boot
  on x86.
- The other questions of section 6 stand as recommended: he started the plan
  with those answers unchanged. Section 6 lists them.
- The later stages (a boot-info structure owned by the kernel, the Linux x86
  protocol, Tilck as an EFI application) are not decided and not planned.

Sections 0 to 5 are the study as it was written, before the decision. Where
the work on the plan showed that a statement was incomplete, a note marked
**Later note** says so.

## Two terms, in plain words

Asked by the owner while reading.

- **"QEMU refuses the ELF64 only on its ELF path."** A multiboot 1 kernel can
  be loaded in two ways. Without flag bit 16 in the multiboot header, the
  loader reads the file's ELF headers; QEMU does that only for a 32-bit ELF
  and stops with "Cannot load x86-64 image, give a 32bit one." With flag
  bit 16, the header carries five addresses (its own, load, end of data, end
  of bss, entry) and the loader **never reads the ELF headers**: it copies
  the file to the load address as one flat piece. The file is the same
  ELF64; nothing is converted to another format.
- **"Flat `Image`."** The format of Linux's `arch/riscv/boot/Image`: a raw
  file, no ELF header and no sections, whose first 64 bytes are a small
  header and whose first byte is where the loader jumps. It is a second
  build product beside the ELF, made from it.

How each fact is marked:

- **[run]** verified by an experiment on this machine (QEMU 11.1.3, TCG unless
  said otherwise). The probes are listed in section 8; their logs were
  temporary files and are not kept.
- **[src]** read in the source or document named, by the author of the
  study.
- **[agent]** read in the primary source by one of three research sub-agents
  (GRUB, Limine, EDK2), and not read again by the author.
- **[believed]** not verified.

Contents: 0. the short version; 1. how Tilck boots today; 2. the protocols;
3. the hypotheses, checked; 4. the support matrix; 5. options and
recommendation; 6. the questions and their answers; 7. what is not
verified; 8. sources and probes.

---

## 0. The short version

**The goal needs much less than a new x86 boot protocol.** `-kernel` with
`-append` on all three architectures is reachable with what the kernel
already speaks:

- **riscv64 already implements the Linux boot protocol at its entry point**
  (the Linux `Image` header, a0 = hart id, a1 = device tree, command line and
  initrd from `/chosen`). What is missing is only the *shape of the file*: QEMU
  needs a flat image whose first bytes are that header. I built such a file
  from the existing ELF with a 20-line script and the unmodified kernel booted
  with `-kernel`, `-initrd` and `-append`, ran the command and powered off in
  **0.37 s** of wall-clock time under TCG. The same boot through U-Boot takes
  2.44 s to the shell prompt. **[run]**
- **x86_64 is refused by QEMU for a narrow reason.** QEMU's multiboot loader
  refuses an ELF64 only on its ELF path. With the multiboot header's address
  fields filled (flag bit 16), it loads the same ELF64 file as a flat image
  and enters it in 32-bit protected mode, which is exactly what Tilck's
  x86_64 `start.S` expects. I patched those five words into the built kernel
  and it reached long mode at the kernel's virtual address. **[run]**
- **i386 works today** and needs nothing.

So the statement "multiboot 1 doesn't work for x86-64" is not right in the
sense that matters here: GRUB and Limine load an ELF64 multiboot-1 kernel, and
QEMU does too once the header carries the address fields.

**What the Linux x86 protocol would add** on top of that, and what it costs:

- It is the only way to get a **framebuffer in QEMU direct boot on a BIOS
  machine** without a video driver: QEMU enters the image's own 16-bit setup
  code with the BIOS alive, and that code can set a VBE mode. No other
  `-kernel` path gives a framebuffer on x86 with SeaBIOS.
- It makes the image loadable by the `linux` command of GRUB and Limine. Both
  already load Tilck through multiboot 1, with the framebuffer the kernel
  asks for (checked with Limine on BIOS and on UEFI: **[run]**).
- It costs a second image format (setup sectors + flat payload), a real-mode
  setup stub, a parser for the "zero page", and an answer to the originality
  question, since part of that ABI is written down only in GPL headers.
- It does **not** give direct boot under UEFI. That needs a PE/COFF EFI
  application, on every architecture.

**Recommendation.** Do the small thing first: flat `Image` on riscv64, address
fields on x86_64, one "direct boot" run script for all architectures, and the
runners with both modes. Keep multiboot 1 on x86: it is the only x86 protocol
in which the *kernel image* asks for the video mode, and every loader that
matters honours it. Treat "Linux protocol on x86" and "boot as an EFI
application" as two separate later stages, each with its own reason, decided
when that reason is wanted. Before a second protocol is added on x86, give the
kernel its own boot-info structure, so that each protocol is a small front
end and not a pretend multiboot loader.

Multiboot 2 does not serve the goal at all: QEMU cannot load it (feature
request open since 2021), and it exists on x86 only.

---

## 1. How Tilck boots today

### 1.1 One internal format: the multiboot 1 info structure

On all three architectures `kmain()` takes a multiboot magic number and a
pointer to a `multiboot_info_t` (`kernel/main.c:365`), and refuses anything
else ("The Tilck kernel requires a multiboot-compatible bootloader",
`kernel/main.c:196-201`). **[src]**

`read_multiboot_info()` (`kernel/main.c:189-262`) takes from it:

| What | Where it comes from | Code |
|---|---|---|
| Memory map | `mmap_addr` / `mmap_length`; mandatory | `main.c:204`, `kernel/mm/system_mmap.c:497` |
| RAM disk (the FAT image) | module 0 | `main.c:232-237` |
| Framebuffer | `framebuffer_*` fields, RGB type only | `main.c:243-245`, `modules/fb/fb_raw.c:150` |
| Command line | `cmdline` | `main.c:253-254`, `kernel/cmdline.c:481` |
| ACPI RSDP, EFI runtime services | **not in multiboot 1.** Tilck's UEFI loader sets the loader name to `TILCK_EFI` and points `apm_table` at a private `struct tilck_extra_boot_info { u32 RSDP; u32 RT; }` | `main.c:212-228`, `include/tilck/common/boot.h`, `boot/efi/multiboot.c:248`, `:287-356` |

The multiboot memory types are used as the kernel's own region types in the
memory code (`system_mmap.c`, `kmalloc_heaps.c.h:408`, `modules/acpi/osl_mm.c:143`,
`modules/debugpanel/dp_data.c:433`), with two private values added for the EFI
runtime regions (`boot.h`). **[src]**

So yes: multiboot info is the kernel's internal boot-info format on every
architecture, riscv64 included, and it is already stretched in two places (the
`apm_table` trick, and the limit below).

### 1.2 i386

- **Entry**: `kernel/arch/i386/start.S`. Multiboot 1 header at lines 36-50:
  flags `PAGE_ALIGN | MEMORY_INFO | VIDEO_MODE` (22-24), graphics mode,
  `PREFERRED_GFX_MODE_W/H`, 32 bpp; the address fields are zero, so loaders
  use the ELF headers. Entered in 32-bit protected mode with eax = magic,
  ebx = info; builds 4 MB page tables, jumps to the high mapping, calls
  `kmain` (54-137). **[src]**
- **Ways it is started**:
  1. Tilck's legacy BIOS loader (`boot/legacy`): MBR and second stage in
     `boot.S`, third stage in C. It reads the E820 map, loads the kernel ELF
     and the RAM disk from the image, sets a VBE mode or keeps text mode,
     fills a multiboot info and jumps with eax/ebx set
     (`stage3/main.c:86-151`, `stage3/multiboot.c:49-129`).
  2. Tilck's UEFI loader (`boot/efi`, built with gnu-efi as `BOOTIA32.EFI`):
     loads the ELF and the RAM disk from its FAT volume, sets a GOP mode,
     builds the multiboot info, calls `ExitBootServices`, jumps
     (`efimain.c:20-108`).
  3. QEMU `-kernel` (multiboot): `build/run_multiboot_qemu`
     (`scripts/templates/qemu/run_multiboot_qemu:15-16`). No framebuffer: the
     kernel falls back to VGA text mode, or to the serial console with
     `-sercon`.
  4. Any multiboot 1 loader. Checked here with Limine 12.11.3: boots to the
     shell with an 800x600 framebuffer on BIOS and on UEFI. **[run]**
- **Console without a framebuffer**: VGA text mode and the serial port.

### 1.3 x86_64

- **Entry**: `kernel/arch/x86_64/start.S`. The same multiboot 1 header
  (65-79) and the same contract: the file is an ELF64 linked at
  `0xffffffff80100000` with physical address 1 MB, but it is entered in
  **32-bit protected mode** (`.code32`, line 14) with eax/ebx as in
  multiboot. The start code checks for long mode, builds the page tables,
  enters long mode and calls `kmain` (83-365). **[src]**
- **Ways it is started**: the legacy BIOS loader (it loads ELF32 or ELF64:
  `boot/common/main_common_logic.c:8-12`) and the UEFI loader
  (`BOOTX64.EFI`), which leaves long mode and enters the kernel in 32-bit
  protected mode (`boot/efi/x86_64/switchmode.S:14-74`). QEMU `-kernel`
  refuses the file: "Cannot load x86-64 image, give a 32bit one." **[run]**
- **Console**: the loaders force text mode for a 64-bit kernel ("Temporary
  hack: we don't support the framebuffer yet on Tilck 64",
  `main_common_logic.c:156-162`); UEFI has no text mode, so there the loader
  refuses to boot unless the kernel has the serial module (`:660-676`).
- **State of the port**: `kernel/arch/x86_64` is 1,306 lines with 37
  `NOT_IMPLEMENTED()`; CI only builds it (`ci-x86_64.yml`). Booted through
  Tilck's own BIOS loader with a serial console, the kernel prints nothing
  at all; a CPU snapshot shows it halted in long mode. **[run]** Whatever is
  decided for x86_64 can therefore be validated today only up to "the kernel
  is entered and reaches long mode".

### 1.4 riscv64

- **Entry**: `kernel/arch/riscv/start.S`. The Linux riscv `Image` header is
  already there (lines 21-65: `RISCV\0\0\0`, `RSC\x05`, version 0.2, text
  offset 2 MB, image size), and the entry contract is the Linux one:
  a0 = hart id, a1 = device tree (108-111). `parse_fdt()`
  (`kernel/arch/riscv/early_fdt.c:417`) converts the tree **into a multiboot
  info**: `/chosen/bootargs` (272), `linux,initrd-start/end` (239-268),
  `/memory` and `/reserved-memory` (279, 300), a `simple-framebuffer` node
  (336). Then `kmain(MULTIBOOT_BOOTLOADER_MAGIC, mbi)` (`start.S:153-155`).
  **[src]**
- **A defect that comes from the internal format**: an initrd that ends above
  4 GB is refused, because the multiboot module fields are 32 bits wide
  (`early_fdt.c:254-265`, `fdt_report_refused_initrd`).
- **Where the header is**: at `_start`, which is the image base **plus
  0x1000**. The first page of the loaded image is the ELF file header and
  the program headers (`PHDRS { ro_segment PT_LOAD FILEHDR PHDRS; ... }`,
  `kernel/arch/riscv64/linker_script.ld:13`), and the kernel reads its own
  ELF header from that address at run time, for the symbol table
  (`kernel/elf.c:600`, `:730`, `:764`). The same holds on i386 and x86_64.
  **Later note:** a fourth reader is `kernel/mm/system_mmap.c:428`, which
  takes the kernel's memory regions from the program headers.
- **Later note, found while planning:** the section `.sbss` is placed by the
  linker after `__bss_stop` (`linker_script.ld:69-75`), so the start code,
  which clears `[__bss_start, __bss_stop)`, does not clear it. An ELF loader
  zeroes it; a loader of a flat image does not have to.
- **Ways it is started**: only through U-Boot
  (`BOOTLOADER_U_BOOT`, `CMakeLists.txt:557`).
  - QEMU: `-M virt -kernel u-boot.bin` with QEMU's built-in OpenSBI, and the
    image as a virtio disk (`CMakeLists.txt:1286-1289`). The boot script
    (`other/bsp/riscv64/qemu-virt/u-boot.cmd`, `uEnv.txt`, `fit-image.its`)
    loads a FIT image holding the kernel ELF and the RAM disk, runs
    `bootm loados` and `bootelf -p`, writes `bootargs` and the initrd
    addresses into `/chosen`, **makes up a `simple-framebuffer` node**
    (640x480, at a fixed address after the kernel) and runs `bootm go`.
  - licheerv-nano: the vendor's U-Boot 2021.10, a FIT image with the board's
    device tree, `bootargs=tilck -sercon ...`: serial console only.
- **Framebuffer on QEMU**: U-Boot sets up no display. The kernel's own
  `modules/ramfb/riscv/ramfb.c` (`init_ramfb`, line 153) programs QEMU's
  `ramfb` device through fw_cfg, pointing it at the address in that made-up
  node. So on riscv64 the kernel already contains a small QEMU display
  driver. It needs `-device ramfb`, which `run_qemu` does not pass; without
  it the kernel prints "no framebuffer: forcing serial console". **[src]
  [run]**
- **Console without a framebuffer**: the serial port (ns16550 from the device
  tree).

### 1.5 The command line

`kernel/cmdline.c`: the line is split on spaces with no quoting; the options
are `-name [value]` from `include/tilck/common/cmdline_opts.h` (`-sercon`,
`-noacpi`, `-selftest`, `-ttys`, the panic options...); `-cmd` or `--` starts
the command that replaces `/initrd/bin/init` (line 236). **The first word is
ignored unless it starts with `-`** (line 256), because multiboot loaders put
the kernel's name there: Tilck's loaders write `tilck ` first
(`main_common_logic.c:592`), QEMU writes the file name
(`hw/i386/multiboot.c:366`). Under a Linux-style loader that first word is
different: QEMU riscv passes `-append` verbatim, GRUB's `linux` adds
`BOOT_IMAGE=<path>` in front. Whatever is decided, that rule has to be
restated as "what the first word is depends on the protocol".

The boot loaders' interactive menu (`main_common_logic.c:504-512`): `k` kernel
file, `v` video mode, `e` command line, `h` help, `b` boot. If the kernel has
the serial module and the firmware offers no video mode (QEMU `-vga none`),
the loader skips the menu and adds `-sercon` (`:598-618`): this is how the
test runners use it.

### 1.6 Run scripts, runners, CI

- `other/cmake/gen_config_pre.cmake:100-123` generates `run_qemu` and
  `debug_run_qemu` everywhere, `run_multiboot_qemu` and `run_efi_qemu64` on
  x86, `run_efi_qemu32` on i386. On riscv64 `debug_run_qemu` calls
  `run_multiboot_qemu`, which is not generated there. **[src]**
- `tests/runners/single_test_run:287-340` boots `tilck.img` through the boot
  loader with `-vga none -nographic`, waits for the shell prompt on the
  serial port and **writes the test command to QEMU's stdin** (`:116-139`).
  Before commit 40d96ec05 (2024-08-25) it ran
  `qemu-system-i386 -kernel <tilck> -initrd <fatpart> -append "-sercon
  -noacpi -pr [-sat] -cmd /initrd/bin/init -nr -e [-q] [-ns] --
  /initrd/usr/bin/devshell [-dcov] -c <test>"` with stdin closed. The commit
  moved every architecture to stdin because riscv64 had no `-kernel` path.
- `tests/runners/run_interactive_test` is i386 only (line 25), boots
  `tilck.img`, drives the keyboard through QMP, and sleeps 3 s + 1 s for the
  boot loader and the kernel before the first screenshot (`:427-433`).
- `scripts/dev/claude/vmrun`: one command per boot through `-kernel` and
  `-append`, i386 only.
- CI: i386 runs unit tests, `run_all_tests -c` and the interactive tests;
  riscv64 runs `run_all_tests -c`; x86_64 only builds.

Measured here, time to the shell prompt, TCG: i386 through the BIOS loader
0.47 s, i386 with `-kernel` 0.31 s; riscv64 through U-Boot 2.44 s. A whole
one-command run with `-kernel`: i386 0.27 s, riscv64 (flat image) 0.37 s.
**[run]**

---

## 2. The protocols

For each: the state at entry, what the kernel is given, what the image has to
be, who loads it.

### 2.1 Multiboot 1 (specification 0.6.96)

- **Entry**: 32-bit protected mode, paging off, eax = `0x2BADB002`, ebx =
  info structure. x86 only. **[src]** (spec; Tilck's `start.S`)
- **Image**: any file with the 12-word header in its first 8192 bytes. An ELF
  is loaded by its program headers; with header flag bit 16 the header
  itself gives load address, end of data, end of bss and entry ("a.out
  kludge"), and then the file format does not matter. An ELF64 is accepted by
  GRUB and Limine and entered in 32-bit mode all the same. **[agent]**
- **Given**: command line, modules, memory map, loader name. Framebuffer:
  the **image asks** (header flag bit 2: graphics or text, width, height,
  depth, as a preference), the loader answers in the info (flag bit 12).
  **No ACPI RSDP, no EFI system table or memory map.**
- **Who loads it**:
  - QEMU `-kernel` with SeaBIOS: yes, ELF32 or address fields; refuses an
    ELF64 on the ELF path; ignores the video request ("multiboot knows VBE.
    we don't") and gives no framebuffer; the command line is the kernel file
    name, a space, the `-append` text; `-initrd` gives the modules
    (`hw/i386/multiboot.c:147-404`). **[src] [run]**
  - QEMU with OVMF: no. QEMU treats the file as multiboot and OVMF finds
    nothing to boot. **[run]**
  - GRUB (`multiboot`, `module`): every x86 platform, BIOS and EFI; honours
    the video request with VBE on BIOS and GOP on EFI; on EFI it passes the
    framebuffer but no ACPI and no EFI pointers. Not built for riscv64 or
    arm64. Not deprecated: the manual calls multiboot "the native format
    supported by GRUB". **[agent]**
  - Limine (`protocol: multiboot1`): x86 BIOS and UEFI; the header's request
    is honoured unless the config overrides it. **[agent] [run]**
  - Also iPXE and syslinux `mboot.c32`. Not U-Boot. **[agent]**
  - Tilck's own loaders.

### 2.2 Multiboot 2

- **Entry**: 32-bit protected mode, eax = `0x36d76289`. The header's
  `architecture` field has two values: i386 and 32-bit MIPS. The only 64-bit
  entry is on x86_64 UEFI with boot services still running (header tags 7 and
  9); the specification itself says a full 64-bit mode "should be designed
  very carefully" if ever needed. **[agent]**
- **Given**: a list of tags: command line, modules, memory map, framebuffer
  (requested by a header tag, as in multiboot 1), **ACPI RSDP (old and new),
  EFI system table, EFI memory map**.
- **Who loads it**: GRUB on x86 (BIOS and EFI) and Limine on x86 (BIOS and
  UEFI; Limine does not implement the boot-services tag, so always 32-bit
  after `ExitBootServices`). **Not QEMU**: there is no multiboot 2 code in
  QEMU 11.1.0 (**[src]**), and the request "Add multiboot2 support"
  (gitlab.com/qemu-project/qemu/-/issues/389) is open since 2021-06-04
  (**[agent]**). Not iPXE, not syslinux, not U-Boot. **Not on riscv64 or
  aarch64 anywhere.**

### 2.3 Linux on x86: one image, four ways in

The image (`bzImage`): a first part of `(setup_sects + 1) * 512` bytes, at
most 32 KB, holding the 16-bit setup code and, at offset 0x1f1, the **setup
header** (boot flag 0xAA55 at 0x1fe, a jump at 0x200, the signature `HdrS` at
0x202, the protocol version at 0x206, then fields up to 0x268); the rest of
the file is the protected-mode kernel, loaded at 1 MB or at the header's
preferred address. Documentation: `Documentation/arch/x86/boot.rst` and
`zero-page.rst`, Linux 6.12. **[src]**

1. **16-bit entry.** The loader copies the first part to low memory, writes a
   few header fields (command-line pointer, initrd address and size,
   `vid_mode`, loader id) and jumps to the setup code in real mode, at
   segment + 0x20, offset 0. **The kernel's own setup code** then asks the
   BIOS for the memory map, sets the video mode, enters protected mode and
   jumps to the 32-bit entry.
2. **32-bit entry.** The loader builds the "zero page" itself
   (`struct boot_params`: the setup header copied in, plus the E820 table,
   `screen_info`, `acpi_rsdp_addr`, `efi_info`...) and jumps to the start of
   the protected-mode part in 32-bit protected mode, paging off, esi = zero
   page, flat segments with selectors 0x10 and 0x18, interrupts off.
3. **64-bit entry.** The same, in long mode with identity paging, at the
   start of the protected-mode part plus 0x200, rsi = zero page. Only for
   images that say so (`xloadflags`, protocol 2.12).
4. **EFI.** See 2.4.

- **Given**: command line (a pointer in the header); memory map (BIOS calls
  in case 1, E820 table in the zero page otherwise); initrd (address and size
  in the header); ACPI RSDP (`acpi_rsdp_addr`, optional); EFI (`efi_info`).
- **Video: the image cannot ask.** There is no field of the setup header by
  which the kernel image requests a mode. In case 1 the *user* gives `vga=`
  and the loader writes it into `vid_mode`, which the kernel's setup code
  applies through the BIOS. In cases 2 and 3 the loader sets the mode from
  its own configuration and only reports it in `screen_info`.
- **Who loads it**:
  - QEMU `-kernel` with SeaBIOS: **always case 1**. QEMU recognises `HdrS`
    before trying multiboot or PVH (`hw/i386/x86-common.c:687`); it loads the
    first part at 0x10000 and the rest at 1 MB for protocol 2.02 and later,
    parses `vga=` out of the `-append` text into `vid_mode` (`:822-845`),
    writes loader type 0xB0, the heap end and the initrd fields, and its
    option ROM `linuxboot_dma.bin` enters real mode at segment + 0x20
    (`pc-bios/optionrom/linuxboot_dma.c:137-210`). **[src]**
  - GRUB on BIOS: `linux` is case 2 (needs `HdrS`, version 2.03 or later and
    the "loaded high" flag; a non-relocatable kernel is loaded at 1 MB);
    `linux16` is case 1. **[agent]**
  - GRUB on x86 EFI: 2.06 is case 2 after `ExitBootServices`, with
    `efi_info`. 2.12 and 2.14: if the file is a PE image with image version
    1 or more, the EFI path (2.4); otherwise the old path, with case 3 on
    x86_64 when the image declares a 64-bit entry and case 2 otherwise.
    Distribution forks differ: Fedora's requires the EFI handover entry.
    **[agent]**
  - Limine `protocol: linux`: case 2 on BIOS and on UEFI (after leaving boot
    services); never the setup code, never the EFI stub. Needs `HdrS`,
    version 2.02 or later, "loaded high"; a non-relocatable kernel goes
    exactly at its preferred address. It fills `acpi_rsdp_addr` always;
    GRUB does not on BIOS or EFI. **[agent]**
  - OVMF with `-kernel` and an image that is not PE: an old fallback enters
    by case 2 with `screen_info` from GOP, but only for a relocatable
    kernel, and it is deprecated: "in a year or two: remove the legacy
    loader" (EDK2 commit d2cbaefc08, 2025-12-11). **[agent]**

### 2.4 The EFI stub model (Linux on every UEFI architecture)

The kernel image is itself a **PE/COFF EFI application**: on x86 a bzImage
whose first bytes are also a PE header, on arm64 and riscv64 an `Image` whose
first instruction decodes as "MZ". Whoever starts it uses the firmware's
`LoadImage` and `StartImage`. The image's own EFI code then does the boot
loader's job:

- command line: the loaded image's `LoadOptions` (UTF-16);
- initrd: the `LoadFile2` protocol on a device path with the Linux initrd
  media GUID (Linux 5.8 and later), or `initrd=` on the command line;
- framebuffer: it asks GOP itself, whatever mode is current;
- memory map, RSDP, runtime services: from the system table; then it calls
  `ExitBootServices`.

The older **EFI handover protocol** (the loader jumps into the image at an
offset from the header, with the system table and a zero page) is marked
deprecated in `boot.rst`. **[src]**

- **Who loads it**: any UEFI firmware and shell; systemd-boot (only this);
  GRUB 2.12 and later `linux` on EFI (on riscv64 and arm64 it is the *only*
  thing `linux` accepts: "plain image kernel not supported - rebuild with
  CONFIG_(U)EFI_STUB enabled"), and `chainloader` in any GRUB EFI build;
  Limine `protocol: efi`; U-Boot `bootefi`; **QEMU `-kernel` under OVMF and
  under EDK2 for riscv64**. **[agent]**
- **It does not have to be Linux.** OVMF started Tilck's own `BOOTX64.EFI`
  given as `-kernel`, with the `-append` text as load options. **[run]** One
  catch on x86: QEMU refuses `-initrd` for a file without a Linux setup
  header ("linux kernel too old to load a ram disk"). **[run]**

### 2.5 Xen PVH (the "x86/HVM direct boot ABI")

- **Image**: an ELF, 32 or 64 bit, with a note of type 18
  (`XEN_ELFNOTE_PHYS32_ENTRY`) holding a 32-bit physical entry address.
- **Entry**: 32-bit protected mode, paging off, ebx = `hvm_start_info`.
- **Given**: command line, modules (the initrd), ACPI RSDP, and since
  version 1 an E820-style memory map. **No framebuffer, no EFI.** The
  header that defines it is MIT-licensed.
- **Who loads it**: QEMU `-kernel` since 4.0 (2019) on BIOS machines, through
  the option ROM `pvh.bin` (`x86-common.c:706-756`,
  `pc-bios/optionrom/pvh_main.c:72-132`); Xen, Cloud Hypervisor,
  Firecracker. No boot loader: not GRUB, not Limine. **[src] [agent]**
- I added such a note to the built x86_64 kernel: QEMU loaded the ELF64 and
  the kernel reached long mode. **[run]**

### 2.6 Linux on riscv64 (and arm64): the flat `Image`

- **Image**: a flat binary that starts with a 64-byte header: two
  instructions (a jump to the code), the load offset from the start of RAM
  (2 MB), the image size including bss, flags, version, two magic numbers
  (`Documentation/arch/riscv/boot-image-header.rst`). arm64 uses the same
  layout with the magic `ARM\x64`. **[src]**
- **Entry**: supervisor mode, `satp` = 0, a0 = hart id, a1 = device tree; on
  arm64 x0 = device tree, MMU off (`Documentation/arch/riscv/boot.rst`,
  `arch/arm64/booting.rst`). **[src]**
- **Given**, all in the device tree: command line (`/chosen/bootargs`),
  initrd (`/chosen/linux,initrd-start` and `-end`), memory (`/memory`,
  `/reserved-memory`), the hardware. Framebuffer: a `simple-framebuffer`
  node, *if the previous stage set up a display and wrote one*.
- **Who loads it**:
  - QEMU `virt` with `-kernel`, `-initrd`, `-append` and the default
    OpenSBI: yes. A raw file is loaded at the first 2 MB boundary after the
    firmware (0x80200000) and entered there; `bootargs` and the initrd are
    written into the tree (`hw/riscv/boot.c:266-332`). **[src] [run]**
  - QEMU with an **ELF** file: it is entered at its lowest load address
    since 7.2 ("Use low address not ELF entry point", `boot.c:280`) and at
    the ELF entry point in 6.2 (`boot.c:156-159` there). Tilck's ELF fits
    neither: its lowest address is the ELF header and its entry point is a
    virtual address. It hangs. **[src] [run]**
  - U-Boot `booti`: checks the magic, moves the image to RAM base + load
    offset, jumps with the hart id and the tree
    (`arch/riscv/lib/image.c`, U-Boot 2024.04). **[src]**
  - Limine `protocol: linux` on riscv64 and aarch64 UEFI: accepts the flat
    `Image` without any PE part, but what it hands over is the contract of
    Linux's *EFI stub*, not this one: it loads the image at any 2 MB
    boundary, **removes every `/memory` node** from the tree, and puts the
    EFI system table and memory map in `/chosen` and the framebuffer in an
    EFI configuration table. **[agent]**
  - GRUB riscv64/arm64, systemd-boot, EDK2 `-kernel`: no. They take a PE
    image only. EDK2 for riscv64 did not start the flat image. **[run]**

### 2.7 The Limine protocol, for comparison

64-bit kernels only (x86_64, aarch64, riscv64, loongarch64): no i386. The
kernel is an ELF64 placed in the higher half and entered in long mode (or the
equivalent) with paging on; it declares what it wants as "request" structures
inside the image, and the loader fills in the answers: memory map, direct
map offset, framebuffer, modules, command line, RSDP, EFI tables, device
tree. The kernel cannot ask for a video mode; the user's configuration does.
Only Limine implements it. **[agent]**

---

## 3. The hypotheses, checked

1. **QEMU x86 `-kernel` with a bzImage goes through an option ROM and enters
   the 16-bit setup code.** Confirmed **[src]**. The BIOS is alive there, so
   the image's setup code can set a VBE mode. Tilck's legacy loader already
   has that code (`boot/legacy/stage3/vbe.c`, `mm.c` for E820,
   `realmode_call.c` + `rm_calls.S` to call the BIOS from protected mode):
   a setup stub could be that third stage without the disk, FAT and menu
   parts, as long as it fits in the 32 KB the protocol allows. Under OVMF,
   `-kernel` wants a PE application; the non-PE fallback exists since
   edk2-stable202005, needs a relocatable kernel, and is announced for
   removal.
2. **QEMU's multiboot loader takes only ELF32 or the address fields, and
   gives no framebuffer; a 64-bit kernel can be loaded with the address
   fields.** Confirmed **[src] [run]**. It is a serious option and a cheap
   one: Tilck's x86_64 entry code *is* the 32-bit trampoline. The cost is in
   the layout: the file must be loadable as one flat piece, so the bss has to
   come last (today the symbol-table segment sits after the bss in memory
   but right after the data in the file). QEMU has no multiboot 2 loader:
   confirmed.
3. **QEMU loads an ELF with a PVH note, ELF64 included.** Confirmed **[src]
   [run]**. Since QEMU 4.0, BIOS machines only. Start info: command line,
   initrd as module, RSDP, memory map; no framebuffer.
4. **Under the Linux x86 protocol the image cannot declare a wanted video
   mode.** Confirmed **[agent]**. What a user writes:
   - GRUB: `set gfxpayload=1024x768x32` (or `keep`) before `linux`, and on
     EFI also `insmod all_video`. Without it: on BIOS the kernel gets **VGA
     text mode**, even if GRUB's own menu was graphical; on EFI it gets the
     GOP mode GRUB picks if a video module is loaded, and otherwise nothing
     ("Booting in blind mode").
   - Limine: nothing. **Its default is a framebuffer** (the monitor's
     preferred mode, else 1024x768, 800x600, 640x480); `resolution:` picks
     one; `textmode: yes` gives text mode on BIOS only.
   - `linux16` and QEMU: `vga=<mode>` on the command line.
5. **riscv64: the `Image` header, a0/a1, `bootargs` and the initrd in
   `/chosen`, all done by QEMU with the default OpenSBI.** Confirmed **[run]**
   with Tilck itself. Framebuffer: nothing in this path provides one. U-Boot
   for QEMU can drive only the Bochs display (`-device VGA`), with a mode
   fixed at build time, and does not write a `simple-framebuffer` node by
   itself; EDK2 offers GOP; `ramfb` is programmed by whoever knows it, which
   in Tilck's case is the kernel. QEMU can load a plain ELF, but not Tilck's
   (2.6).
6. **UEFI: the EFI stub model, the deprecated handover, GRUB 2.06 against
   2.12, Limine.** As in 2.3 and 2.4. What Tilck's UEFI loader would have to
   become is in 5.5.
7. **Multiboot 2 against the Linux protocol.** Multiboot 2: GRUB and Limine,
   x86 only, never QEMU. Linux: everywhere, but as three unrelated contracts
   (x86 zero page; device-tree `Image`; EFI application). Section 4.
8. **Installed here**: QEMU 11.1.3 (x86 and riscv), SeaBIOS 1.17.0, edk2-ovmf
   202608 for x64 and riscv64, Limine 12.11.3, the toolchain's QEMU 6.2.0,
   7.2.0, 8.2.0, 9.2.0, 10.2.0 and 11.1.0, U-Boot 2024.04 for riscv64,
   QEMU's OpenSBI 1.8.1. No GRUB.

Two of the owner's statements need a correction:

- *"multiboot 1.0 doesn't work for x86-64"*: it does for a kernel that is
  entered in 32-bit mode, which is what Tilck's is. Only QEMU's ELF path
  refuses it, and the header's address fields avoid that path.
- *"everyone supports the Linux boot protocol"*: on x86, yes. On riscv64 and
  aarch64, GRUB accepts only a PE image and Limine hands over an EFI-flavoured
  device tree; the plain device-tree `Image` is what QEMU and U-Boot load.

---

## 4. The support matrix

Y = yes, N = no, P = partial (the note says what is missing).

### 4.1 Who can load what

| Protocol | QEMU `-kernel`, SeaBIOS | QEMU `-kernel`, OVMF | QEMU `-kernel`, riscv64 `virt` | GRUB BIOS | GRUB x86 EFI | GRUB riscv64 / arm64 | Limine BIOS | Limine x86 UEFI | Limine riscv64 / aarch64 | U-Boot | systemd-boot, bare UEFI | Tilck's loaders |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| Multiboot 1 | P (1) | N | N | Y | P (2) | N | Y | P (2) | N | N | N | Y |
| Multiboot 2 | N | N | N | Y | Y | N | Y | P (3) | N | N | N | N |
| Linux x86, 16-bit entry | Y | N | - | Y (`linux16`) | N | - | N | N | - | N | N | N |
| Linux x86, 32-bit entry | N (4) | P (5) | - | Y | Y (6) | - | Y | Y | - | P (7) | N | N |
| Linux x86, 64-bit entry | N | N | - | N | P (8) | - | N | P (9) | - | N | N | N |
| EFI application (the EFI stub model) | - | P (10) | P (11) | - | Y (12) | Y (12) | - | Y | Y | Y (`bootefi`) | Y | N |
| Xen PVH | Y (13) | N | - | N | N | - | N | N | - | N | N | N |
| Linux riscv64 / arm64 `Image` | - | - | Y | - | - | N | - | - | P (14) | Y (`booti`) | N | N (15) |
| Limine protocol | N | N | N | N | N | N | P (16) | P (16) | Y | N | N | N |

Notes:

1. ELF32, or any file with the header's address fields. No framebuffer, no
   RSDP. **[src] [run]**
2. Works, with the framebuffer the header asks for, but the kernel gets no
   ACPI RSDP and no EFI tables: Tilck booted by Limine on UEFI prints "PCI:
   no ACPI". **[run] [agent]**
3. Always 32-bit after `ExitBootServices`; the boot-services tag is not
   implemented. **[agent]**
4. QEMU only ever uses the 16-bit entry. **[src]**
5. OVMF's deprecated fallback for images that are not PE: relocatable kernels
   only. **[agent]**
6. GRUB 2.06 always; 2.12 and later when the file is not a PE image of
   version 1 or more. Fedora's fork needs the handover entry. **[agent]**
7. U-Boot on x86 has `zboot`; not relevant to Tilck's boards. **[believed]**
8. GRUB 2.12 and later on x86_64 EFI, for an image that declares the 64-bit
   entry. **[agent]**
9. Only when the image declares it *and* was loaded above 4 GB. **[agent]**
10. Any PE application of the firmware's architecture; with `-initrd` the
    file also needs a Linux setup header. No 32-bit firmware any more:
    OVMF IA32 was removed from EDK2 in 2025-09. **[run] [agent]**
11. With EDK2 as firmware (two pflash drives), a riscv64 PE application.
    **[agent]**; the flat image is not started **[run]**.
12. GRUB 2.12 and later through `linux`; any GRUB EFI build through
    `chainloader`. GRUB 2.06 on riscv64: "Linux not supported yet".
    **[agent]**
13. Since QEMU 4.0; `pc`, `q35`, `microvm`. **[src] [run]**
14. See 2.6: an EFI-flavoured hand-over that a kernel written for QEMU and
    U-Boot does not understand. **[agent]**
15. Tilck has no loader of its own on riscv64; it uses U-Boot with `bootm`
    and `bootelf`, not `booti`.
16. x86_64 kernels only. **[agent]**

### 4.2 What each protocol hands to the kernel

| | Command line | Memory map | Initrd | Framebuffer | Who picks the video mode | ACPI RSDP | EFI tables | Device tree |
|---|---|---|---|---|---|---|---|---|
| Multiboot 1 | yes | yes | modules | yes, if the loader can | **the image asks**; the loader may override | no | no | no |
| Multiboot 2 | yes | yes | modules | yes | **the image asks** | yes | yes | no |
| Linux x86, 16-bit | pointer in the header | the kernel asks the BIOS | header fields | the kernel's setup code sets it through the BIOS | the user (`vga=`) | the kernel searches | no (BIOS) | no |
| Linux x86, 32/64-bit | pointer | E820 table in the zero page | header fields | `screen_info` | the loader's configuration | optional field; Limine fills it, GRUB does not | `efi_info` on UEFI | optional |
| EFI application | load options | from the firmware | `LoadFile2` | the image asks GOP | the image (any GOP mode) | from the system table | all | configuration table on DT systems |
| Xen PVH | yes | yes (version 1) | module | **no** | - | yes | no | no |
| riscv64 / arm64 `Image` | `/chosen/bootargs` | `/memory` nodes | `/chosen` | `simple-framebuffer` node, if a previous stage made one | the previous stage | no (device tree instead) | no | **yes**, it is the interface |
| Limine protocol | yes | yes | modules | yes | the user's configuration | yes | yes | yes |

---

## 5. Options and recommendation

Two facts shape everything below.

- **"The Linux boot protocol" is not one protocol.** x86 (setup header and
  zero page), riscv64/arm64 (flat `Image` and device tree) and UEFI (PE
  application) share a name and nothing else. Choosing "Linux everywhere"
  means writing three front ends, not one.
- **The framebuffer is a property of the path, not of the protocol.** Where a
  real boot loader runs, it sets the mode. QEMU's `-kernel` is not a boot
  loader that sets video modes: on a BIOS machine the only way to a
  framebuffer is code *inside the image* that calls the BIOS (the Linux
  16-bit entry), and under OVMF it is an EFI application asking GOP.

### 5.1 Option A (recommended): direct boot with the protocols Tilck already speaks

- **riscv64**: a second build product, the flat `Image`, with the header in
  its first bytes. Entry code, device-tree parsing and the rest stay as they
  are. The run script is `qemu-system-riscv64 -M virt -kernel Image -initrd
  fatpart -append "..."`.
- **x86_64**: the multiboot 1 header gets its address fields (load address,
  end of data, end of bss, entry). QEMU then loads the ELF64. i386 can take
  the same fields for uniformity or stay as it is.
- **Both need one layout change**: bss last in the image, so that the file is
  a flat picture of memory and "image size" can cover the bss. On riscv64
  the first bytes of the loaded image must also be the header and a jump,
  which today is where the ELF file header sits (1.4): the kernel has to
  find its own section table some other way than "the ELF header is at the
  image base". That is the one design point of this option; the plan will
  propose a linker-script symbol.
  **Later note:** it goes further than a symbol for the ELF header. The
  linker can load the ELF file header only at the start of the first
  segment, so on riscv64 it cannot be in memory at all once the boot header
  is there. The plan therefore makes the kernel read no ELF structure of
  its own image: constructors and the image's extent come from linker
  symbols, the symbol table from the two arrays the build already fills
  (`direct-boot.md`, 3.1).
- **Internal format**: unchanged (multiboot info).
- **Tilck's loaders**: unchanged.
- **Framebuffer**: from Tilck's loaders, GRUB and Limine as today. In QEMU
  direct boot: none on x86 (VGA text mode on i386, serial); serial on
  riscv64.
- **Third-party loaders after it**: GRUB and Limine by multiboot 1 on x86
  (today already); U-Boot `booti` on riscv64 (which could later replace the
  FIT and `bootelf` script).
- **Size**: about 100 to 200 lines in the kernel tree (linker scripts, the
  header, a build step), plus the scripts and runners. **Later note:** with
  the change above and a build script that makes and checks the flat image,
  200 to 300 is the better guess.
- **Boot time**: unchanged for the kernel. For the tests: riscv64 2.4 s to
  0.4 s per boot under TCG; i386 0.47 s to 0.27 s and no prompt detection.
- **Risks**: small. The x86_64 part cannot be tested beyond "enters long
  mode" until the port prints something. A flat image fixes the kernel's
  physical address at 2 MB above the start of RAM, which QEMU `virt` and the
  licheerv-nano board both satisfy.
- **Named alternative for x86_64**: a PVH note instead of the address
  fields. No layout constraint, and the start info carries the RSDP; but it
  is a second x86 front end (about 150 lines), for QEMU only.

### 5.2 Option B: the Linux protocol everywhere, multiboot dropped

- **x86 image**: a bzImage-style file: a setup part with the header and a
  16-bit stub, then the kernel as a flat payload at 1 MB. The stub (needed
  for QEMU with SeaBIOS and for `linux16`) gets the E820 map, sets a VBE
  mode, enters protected mode. The 32-bit entry (GRUB `linux`, Limine) reads
  the zero page. For x86_64, optionally the 64-bit entry.
- **Tilck's loaders** stop pretending to be multiboot loaders and fill a zero
  page, which has proper fields for the RSDP and the EFI tables.
- **Internal format**: the zero page on x86 and the device tree on riscv64,
  or a neutral structure filled from both.
- **Framebuffer**: Tilck's loaders as today; QEMU direct boot on BIOS through
  the stub's VBE call (the gain of this option); GRUB by `gfxpayload` in the
  user's configuration, **text mode if the user forgets**; Limine by default.
- **What is lost**: the image can no longer say "I need a graphics mode,
  800x600". Under GRUB on BIOS a default entry lands in text mode, and under
  GRUB on EFI without a video module in nothing at all.
- **Size**: roughly 1,000 to 1,500 new lines (image builder, setup stub,
  zero-page front end, loaders converted), and a reorganisation of
  `boot/legacy` to share its BIOS code with the stub.
- **Risks**: the largest. A new image format; real-mode code inside the
  kernel image; the originality question (5.6); loader differences (Fedora's
  GRUB on EFI wants the handover entry; OVMF's fallback wants a relocatable
  kernel and is going away), so UEFI direct boot still needs 5.5.

### 5.3 Option C: the Linux x86 protocol added beside multiboot 1

The same image work as B, but multiboot stays: Tilck's loaders, GRUB
`multiboot` and Limine `multiboot1` keep working, and the bzImage-style file
is an extra product for QEMU direct boot with a framebuffer and for the
`linux` command. One ELF file cannot be both at once in a clean way (the
setup header would have to live inside the ELF's header page, and QEMU would
then always choose the Linux path); two files, as Linux has `vmlinux` and
`bzImage`, is the plain form.

This is Option A plus one later stage. It is only worth its cost if a
framebuffer in direct boot is wanted (for instance to start the interactive
tests without the boot loader, which today costs 4 s of sleeping per test).

### 5.4 Option D: PVH on x86, `Image` on riscv64

Described as the alternative in 5.1. It gives nothing that A does not, except
the RSDP in direct boot, and it has no boot-loader support at all.

### 5.5 Not an option but a later stage: Tilck as an EFI application

Direct boot under UEFI firmware (QEMU with OVMF, systemd-boot, GRUB on
riscv64/arm64, EDK2 on riscv64) is the same thing on every architecture: one
PE file that carries the loader and the kernel. For Tilck that is its UEFI
loader with three changes: the kernel ELF embedded in it instead of read from
its volume; the command line from the load options when there are any (and no
menu then); the RAM disk from `LoadFile2` when the firmware offers it. On x86
the file would also need a Linux setup header for QEMU to accept `-initrd`.
Estimated at 300 to 400 lines in `boot/efi` for x86; riscv64 would need the
UEFI loader ported first. Nothing in Option A is in its way.

### 5.6 The originality rule and an ABI

A boot protocol is an interface: magic numbers, field offsets, register
conventions. Implementing one "from the public documentation" under
`CLAUDE.md`'s rule would mean:

- the facts (offsets, sizes, values) are taken from the specification;
- every declaration, name, comment and line of code is written in Tilck's
  style, with Tilck's names, and nothing is transcribed from another
  project's header.

Where this is easy and where it is not:

- **Multiboot 1 and 2**: the specifications are complete, and the reference
  header is MIT-licensed. Tilck already ships that header as
  `include/system_headers/multiboot.h` (FSF copyright, MIT terms).
- **PVH**: fully described in Xen's public header, MIT-licensed.
- **riscv64 `Image`**: 64 bytes, fully described in
  `boot-image-header.rst`.
- **Linux x86**: the setup header and the top level of the zero page are
  described by offset in `boot.rst` and `zero-page.rst`. **The layout of
  `screen_info` (the framebuffer description) and of the E820 entry and
  `efi_info` is not in the documentation**: it is defined only in Linux's
  UAPI headers (GPL-2.0 with the syscall note). Limine's source, which is
  BSD-2-Clause, declares the same layouts independently.

One existing case to know about: the header block in
`kernel/arch/riscv/start.S:21-65` follows Linux's `arch/riscv/kernel/head.S`
and `asm/image.h` closely: the same comment text ("Image header expected by
Linux boot-loaders ... Do not modify it without modifying the structure and
all bootloaders that expects this header format!!"), the same macro names
(`RISCV_IMAGE_MAGIC`, `RISCV_IMAGE_MAGIC2`, `RISCV_HEADER_VERSION_MAJOR/MINOR`)
and the same sequence of directives. **[src]**, compared with Linux 6.12. I
compared only this block; the rest of the riscv64 early-boot files was not
audited.

**Later note, found while planning:** a second case is
`include/tilck/common/arch/riscv/image.h`. Its `struct linux_image_h` has the
field names and comments of the struct of the same name in U-Boot's
`arch/riscv/lib/image.c` (U-Boot 2024.04). The plan removes it.

### 5.7 The longer horizon

- **aarch64**: no multiboot of any version. The formats are the same two as
  on riscv64: the flat `Image` with a device tree in x0 (QEMU `virt`, U-Boot
  `booti`, the Raspberry Pi firmware) and the PE application for UEFI. The
  device-tree front end written for riscv64 serves aarch64 as it is, if it is
  kept out of `arch/riscv`.
- **The multi-kernel** (`docs/plans/multi-kernel.md`): a soft reboot of one
  instance means that something inside Tilck loads a kernel and starts it on
  a partition of the machine. What it hands over is a description of that
  partition: memory, RAM disk, command line, devices. A structure defined by
  Tilck is the natural contract there; faking a multiboot loader or a Linux
  zero page from inside Tilck is not. On device-tree machines the
  description of a partition can itself be a device tree.
- This is the reason to prefer, in time, **one boot-info structure owned by
  the kernel, with one small front end per protocol**, over "the kernel's
  internal format is protocol X". Multiboot info as the internal format
  already costs the `apm_table` trick and the 4 GB initrd limit on riscv64.

### 5.8 Recommendation

Points 1 to 3 were accepted and are the plan `direct-boot.md`; point 4 is
not decided.

1. **Option A now.** It reaches the stated goal on the three architectures
   with the least code and no new protocol, and it obviously works: both
   halves were demonstrated on the unmodified kernel.
2. **Keep multiboot 1 on x86.** It is the only x86 protocol in which the
   image asks for its video mode, which is what a kernel without a video
   driver wants; GRUB and Limine honour it on BIOS and UEFI; QEMU loads it.
3. **Runners**: a `--boot` option with two values, direct and through the
   loader. Direct brings back the command-line behaviour from before
   40d96ec05 on every architecture; the loader mode stays as it is and stays
   in CI, because Tilck's loaders must remain tested. The interactive tests
   stay on the loader path (they need the framebuffer).
4. **As separate, later decisions**, in this order if wanted:
   a kernel-owned boot-info structure with front ends (5.7);
   the Linux x86 front end and bzImage-style file (Option C), if a
   framebuffer in direct boot is wanted;
   Tilck as an EFI application (5.5).

What I would not do: drop multiboot for the Linux x86 protocol (Option B). It
replaces a protocol that fits Tilck's one hard constraint with one that does
not, at ten times the cost of Option A, and it still leaves UEFI direct boot
to a third mechanism.

---

## 6. The questions, and their answers

The questions as they were put to the owner, with the answer each has now.
Q1 was answered in words; the others stand as recommended, because the plan
was started with them unchanged (2026-12-24).

**Q1. Is the goal "QEMU `-kernel` and `-append` on all architectures", or is
it "Tilck is a Linux-protocol image on x86 too"?**
Decided: the first. "agreed that -kernel and -append is the goal". No
framebuffer in direct boot on x86: VGA text mode on i386, serial elsewhere.

**Q2. Keep multiboot 1 on x86?**
Stands as recommended: yes. It is the only x86 protocol in which the image
asks for its video mode.

**Q3. The kernel's internal boot-info format: keep the multiboot info, or
give the kernel its own structure with one front end per protocol?**
Stands as recommended: its own structure, as a separate later step. It is
not part of `direct-boot.md`.

**Q4. Runners and CI: which mode is the default, and what does CI run?**
Stands as recommended: direct boot by default, `--boot loader` for the
other; at least one CI job per architecture stays on the loader path.

**Q5. The originality rule against an ABI.**
Stands as recommended: (a) Tilck declares a layout fixed by a boot interface
itself, from the public specification, with its own names; (b) the header
block in `kernel/arch/riscv/start.S` is rewritten that way in this work.

**Q6. On riscv64, should the U-Boot path change too?**
Stands as recommended: no.

Accepted with them: bss last in the kernel image on all three
architectures; the kernel finds what it needs about its own image through
the linker script's symbols; one direct-boot run script with an
architecture-neutral name on every architecture, and no alias for the old
name; the address fields in the multiboot header on both x86 architectures.

---

## 7. What is not verified

- Everything marked **[agent]**: read in GRUB 2.06/2.12/2.14, Limine 12.12.0
  and EDK2 sources by sub-agents only, and none of it run, except the
  two Limine multiboot 1 boots.
- GRUB was not run at all (not installed here). In particular "a bare `linux`
  entry on BIOS gives text mode" is from reading the source.
- Fedora's GRUB fork: only its source was read; what the shipped binaries do
  is not known.
- The x86_64 kernel under `-kernel`: verified to be loaded and to reach long
  mode, by a CPU snapshot. It prints nothing in any boot path, so nothing
  beyond that could be checked.
- The Linux 16-bit entry with a non-Linux image: not tried (it needs the stub
  to exist). That a VBE call from there works is an inference from what
  Linux does.
- U-Boot `booti` with a Tilck flat image: not tried. Read in the source only.
- QEMU versions between 4.0 and 6.2 for PVH, and whether `ramfb` exists on
  riscv64 `virt` before 6.2: not checked (6.2.0 is the oldest QEMU the
  toolchain builds).
- macOS and FreeBSD hosts: nothing was run there. The direct-boot command
  lines use no host-specific option except `-enable-kvm`, which the runners
  already add only when KVM is found.
- The size estimates are estimates.
- Probe 5 (the x86_64 kernel with the multiboot address fields) set the end
  of the loaded data at the end of `.data`, so the symbol tables, which sit
  after the bss today, were not loaded. It shows that QEMU takes the file
  and that the start code runs; it does not show a whole kernel image
  loaded that way. That needs the layout change of the plan.
- `elfhack --verify-flat-elf` cannot serve as the build's check that the
  kernel file is flat: it has the legacy loader's rules (the entry point
  must be the lowest address) and fails on the kernel. Found while
  planning.

---

## 8. Sources and probes

### Sources read locally

- QEMU 11.1.0 (`toolchain5/cache/qemu-11.1.0.tar.xz`):
  `hw/i386/x86-common.c:594-995`, `hw/i386/multiboot.c:147-404`,
  `pc-bios/optionrom/linuxboot_dma.c`, `pvh_main.c`, `pvh.S`,
  `hw/riscv/boot.c:94-332`, `include/hw/elf_ops.h.inc:275-627`,
  `include/hw/xen/start_info.h`. For comparison `hw/riscv/boot.c` of 6.2.0,
  7.2.0, 8.2.0, 9.2.0, 10.2.0.
- Linux 6.12.107 (`toolchain5/cache/linux-6.12.107.tar.xz`):
  `Documentation/arch/x86/boot.rst`, `zero-page.rst`,
  `Documentation/arch/riscv/boot.rst`, `boot-image-header.rst`,
  `Documentation/admin-guide/efi-stub.rst`,
  `Documentation/arch/arm64/booting.rst`; `arch/riscv/kernel/head.S` and
  `arch/riscv/include/asm/image.h` only for the comparison in 5.6.
- U-Boot 2024.04 (`toolchain5/cache/u-boot-2024.04.tar.bz2`):
  `arch/riscv/lib/image.c`, `doc/usage/cmd/booti.rst`,
  `doc/board/emulation/qemu-riscv.rst`.

### Sources read by the sub-agents

- GRUB 2.06, 2.12, 2.14 release tarballs from ftp.gnu.org:
  `grub-core/Makefile.core.def`, `loader/i386/linux.c`,
  `loader/i386/pc/linux.c`, `loader/efi/linux.c`, `loader/multiboot.c`,
  `loader/multiboot_mbi2.c`, `loader/multiboot_elfxx.c`,
  `loader/i386/multiboot_mbi.c`, `docs/grub.texi`, `NEWS`.
- Limine 12.12.0, https://github.com/Limine-Bootloader/Limine: `README.md`,
  `CONFIG.md`, `USAGE.md`, `common/protos/linux_x86.c`, `linux_risc.c`,
  `multiboot1.c`, `multiboot2.c`, `limine.c`, `chainload.c`; the protocol at
  https://github.com/Limine-Bootloader/limine-protocol.
- EDK2 master (2026-12-24), https://github.com/tianocore/edk2:
  `OvmfPkg/QemuKernelLoaderFsDxe`, `OvmfPkg/Library/X86QemuLoadImageLib`,
  `GenericQemuLoadImageLib`, `LoadLinuxLib`, `OvmfPkg/RiscVVirt`,
  `OvmfPkg/RUNTIME_CONFIG.md`; commits 1fb88ffe28, d2cbaefc08.
- Xen: `docs/misc/pvh.pandoc`,
  `xen/include/public/arch-x86/hvm/start_info.h`.
- Multiboot: https://www.gnu.org/software/grub/manual/multiboot/multiboot.html,
  https://www.gnu.org/software/grub/manual/multiboot2/multiboot.html.
- systemd 263: the `systemd-boot` manual, `src/boot/`; the Boot Loader
  Specification at uapi-group.org.

Their reports and the sources they downloaded were temporary files and
are not kept; what they found is in sections 2 to 4.

### Probes

All run on 2026-12-24 with QEMU 11.1.3, without KVM unless said. The logs
were temporary; the commands and the two helper scripts are here.

| # | What | Result |
|---|---|---|
| 1 | riscv64, `-M virt -kernel <Tilck ELF>` | hangs: entered at 0x80200000, the ELF header |
| 2 | riscv64, flat image made by `mkflat.py` (below), `-kernel`, `-initrd`, `-append "tilck -sercon -noacpi -pr -cmd /initrd/bin/init -nr -e -- /initrd/bin/busybox ls /initrd/usr/bin"` | boots, runs the command, powers off; 0.37 s |
| 3 | x86_64, `-kernel <Tilck ELF64>` | "Cannot load x86-64 image, give a 32bit one." |
| 4 | x86_64 ELF64 with a PVH note added by `patch_x64.py pvh` (below) | loaded by `pvh.bin`; CPU in long mode at the kernel's address after 3 s |
| 5 | x86_64 ELF64 with the multiboot address fields set by `patch_x64.py aout` | loaded by `multiboot_dma.bin`; the same final state |
| 6 | i386 and x86_64 `tilck.img` through the BIOS loader, serial console | i386 reaches the shell; x86_64 prints nothing |
| 7 | OVMF, `-kernel build/boot/efi/BOOTX64.EFI -append ...` | Tilck's UEFI loader runs as the "kernel", then cannot find the kernel file |
| 8 | the same with `-initrd` | QEMU exits: "linux kernel too old to load a ram disk" |
| 9 | OVMF, `-kernel build/tilck` (multiboot ELF32) | "No bootable option or device was found" |
| 10 | riscv64 EDK2, `-kernel <flat image>` | not started |
| 11 | Limine 12.11.3, UEFI, `protocol: multiboot1`, today's i386 kernel | shell, 800x600 framebuffer, "PCI: no ACPI" |
| 12 | Limine 12.11.3, BIOS (ISO), the same | shell, 800x600 framebuffer, ACPI works |
| 13 | timings | see 1.6 |

**Probe 2: the flat image.** `mkflat.py <elf> <out> 0000106f`: the last
argument is the instruction `j +0x1000`, written over the first four bytes
(the ELF magic) so that the image base holds a jump to `_start`. That
overwrite is what the plan replaces with a real layout.

```python
#!/usr/bin/env python3
# Flatten an ELF64's PT_LOAD segments into a raw image whose offset 0 is the
# lowest physical address, then patch the first 4 bytes with the given word.
import struct, sys
src, dst, patch = sys.argv[1], sys.argv[2], int(sys.argv[3], 16)
d = open(src, 'rb').read()
assert d[:4] == b'\x7fELF' and d[4] == 2
e_phoff, = struct.unpack_from('<Q', d, 0x20)
e_phentsize, e_phnum = struct.unpack_from('<HH', d, 0x36)
segs = []
for i in range(e_phnum):
    p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = \
        struct.unpack_from('<IIQQQQQQ', d, e_phoff + i * e_phentsize)
    if p_type == 1:
        segs.append((p_paddr, p_offset, p_filesz))
base = min(s[0] for s in segs)
out = bytearray(max(s[0] + s[2] for s in segs) - base)
for pa, off, sz in segs:
    out[pa - base: pa - base + sz] = d[off:off + sz]
out[0:4] = struct.pack('<I', patch)
open(dst, 'wb').write(out)
```

**Probes 4 and 5: the x86_64 ELF64.** `patch_x64.py pvh|aout <elf> <out>`:

```python
#!/usr/bin/env python3
# Patch an x86_64 ELF kernel that has a multiboot-1 header.
#   pvh  : add a PT_NOTE program header with the Xen note of type 18, and
#          remove the multiboot magic (QEMU tries multiboot first).
#   aout : set the multiboot header's address fields (flag bit 16).
import struct, sys
mode, src, dst = sys.argv[1:4]
d = bytearray(open(src, 'rb').read())
assert d[:4] == b'\x7fELF' and d[4] == 2
e_entry, e_phoff = struct.unpack_from('<QQ', d, 0x18)
e_phentsize, e_phnum = struct.unpack_from('<HH', d, 0x36)
segs = [struct.unpack_from('<IIQQQQQQ', d, e_phoff + i * e_phentsize)
        for i in range(e_phnum)]
load = [s for s in segs if s[0] == 1]
va0, pa0 = load[0][3], load[0][4]
entry_pa = e_entry - va0 + pa0
mb = next(i for i in range(0, 8192, 4)
          if struct.unpack_from('<I', d, i)[0] == 0x1BADB002)
if mode == 'pvh':
    note_off = 0x800
    note = struct.pack('<III', 4, 8, 18) + b'Xen\0' + struct.pack('<Q', entry_pa)
    assert not any(d[note_off:note_off + len(note)])
    d[note_off:note_off + len(note)] = note
    ph = struct.pack('<IIQQQQQQ', 4, 4, note_off, va0 + note_off,
                     pa0 + note_off, len(note), len(note), 4)
    off = e_phoff + e_phnum * e_phentsize
    assert not any(d[off:off + len(ph)])
    d[off:off + len(ph)] = ph
    struct.pack_into('<H', d, 0x38, e_phnum + 1)
    struct.pack_into('<I', d, mb, 0)
else:
    flags = struct.unpack_from('<I', d, mb + 4)[0] | 0x10000
    data = load[1]
    load_end = data[4] + data[5]              # paddr + filesz
    bss_end = data[4] + data[6]               # paddr + memsz
    struct.pack_into('<II', d, mb + 4, flags, (-(0x1BADB002 + flags)) & 0xffffffff)
    struct.pack_into('<IIIII', d, mb + 12, pa0 + mb, pa0, load_end, bss_end, entry_pa)
open(dst, 'wb').write(d)
```

The check that the kernel was entered, since the x86_64 kernel prints
nothing:

    (sleep 3; printf 'info registers\nquit\n') | qemu-system-x86_64 -m 128 \
        -display none -no-reboot -kernel <patched elf> -initrd <fatpart> \
        -append "tilck -sercon" -serial file:/dev/null -monitor stdio |
        grep -a 'RIP=\|EFER=\|^CS '

Result in both cases: `CS =0008 ... CS64`, `EFER=0000000000000500`,
`RIP=ffffffff80105260`, the CPU halted.

**Probes 11 and 12: Limine.** The same `limine.conf` for both:

    timeout: 0
    serial: yes

    /Tilck (multiboot1)
        protocol: multiboot1
        path: boot():/boot/tilck
        cmdline: -pr
        module_path: boot():/boot/fatpart

UEFI: a directory with `EFI/BOOT/BOOTX64.EFI` (from `/usr/share/limine`),
`limine.conf`, `boot/tilck` and `boot/fatpart`, given to QEMU as a FAT
drive:

    qemu-system-x86_64 -m 256 -machine q35 -bios <OVMF.fd> \
        -drive format=raw,file=fat:rw:<dir> -vga std

BIOS: the same files under `boot/` with `limine-bios.sys`,
`limine-bios-cd.bin` and `limine-uefi-cd.bin` in `boot/limine/`, then

    xorriso -as mkisofs -R -r -J -b boot/limine/limine-bios-cd.bin \
        -no-emul-boot -boot-load-size 4 -boot-info-table -hfsplus \
        -apm-block-size 2048 --efi-boot boot/limine/limine-uefi-cd.bin \
        -efi-boot-part --efi-boot-image --protective-msdos-label <dir> \
        -o limine.iso
    limine bios-install limine.iso
    qemu-system-i386 -m 256 -cdrom limine.iso -vga std

The screen was read with the monitor's `screendump` after a few seconds.
