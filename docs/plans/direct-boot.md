# Direct boot: `-kernel` and `-append` on every architecture

The plan to make Tilck boot under QEMU with `-kernel`, `-initrd` and
`-append` on i386, x86_64 and riscv64, and to give the test runners two boot
modes. Written on 2026-12-24 for the agents that implement it: they have this
file, the study and the repository, and nothing else.

- The study behind it: `boot-protocols-study.md` (facts, sources, probes) and
  `boot-protocols.html` (the same as a page to read).
- Status: done. What was done and where it differs from the plan: section 13.

## 1. What is decided

Decided by the owner on 2026-12-24.

1. **The goal is `-kernel` and `-append` on the three architectures.** No
   Linux-protocol image on x86. No framebuffer in direct boot on x86: VGA text
   mode on i386, the serial console elsewhere.
2. **Multiboot 1 stays** the x86 protocol. The multiboot header gets its
   address fields on i386 and on x86_64.
3. **riscv64 gets a second build product, the flat image**: a raw file in the
   format of Linux's `arch/riscv/boot/Image`, the 64-byte header first. The
   ELF stays, and so does the U-Boot path.
4. **The image layout**: bss last on all architectures; the kernel does not
   read its own ELF file structures from memory any more, it gets what it
   needs from symbols of the linker script.
5. **The runners** get `--boot direct|loader`, direct by default. CI keeps at
   least one job per architecture on the loader path. The interactive tests
   stay on the loader path.
6. **One run script for direct boot**, with an architecture-neutral name,
   generated on every architecture. `run_multiboot_qemu` goes away with no
   alias; every user of the name is updated.
7. **Originality**: a layout fixed by a boot interface is declared by Tilck
   itself, from the public specification, with its own names. The header
   block in `kernel/arch/riscv/start.S` is rewritten that way in this work.

### The two terms that need a definition

- **Address fields.** A multiboot 1 header may carry five more words: the
  header's own address, the load address, the end of the loaded data, the end
  of the bss, the entry address. Flag bit 16 says they are valid. A loader
  that sees the bit **does not read the ELF headers at all**: it loads the
  file as one flat piece at the load address. This is how QEMU comes to
  accept the x86_64 kernel: it refuses an ELF64 only when it has to parse it
  as an ELF (`hw/i386/multiboot.c:193-201` in QEMU 11.1.0). The file stays
  the same ELF64; nothing is converted.
- **Flat image.** A raw file whose first byte is the first byte of the loaded
  kernel: no ELF header, no sections. On riscv64 it begins with the 64-byte
  header that boot loaders look for, and QEMU loads it at the first 2 MB
  boundary after the firmware and jumps to its first byte.

## 2. Out of scope: later stages

Each is a separate decision. Nothing below is to be started, prepared or
half-done by this plan.

- **A boot-info structure owned by the kernel**, with one front end per
  protocol, in place of the multiboot info as the internal format. It would
  remove the `apm_table` trick and the 4 GB limit of the initrd on riscv64.
- **The Linux x86 protocol** (a second image file with a 16-bit setup stub):
  the only way to a framebuffer in QEMU direct boot on a BIOS machine.
- **Tilck as an EFI application** (the UEFI loader carrying the kernel): the
  only way to direct boot under UEFI firmware, on every architecture.
- **`booti` in the riscv64 U-Boot path** in place of the FIT image and
  `bootelf`.

## 3. The design, and who owns what

### 3.1 The image layout belongs to the linker script

Today three places know the layout: the linker scripts, the kernel code that
reads the ELF header at the image base, and the BSP files that add 0x1000 to
find the entry. After this plan:

- **The linker script of each architecture owns the layout** and exports what
  others need as symbols.
- **The kernel's generic code reads no ELF file structure from memory.**
  Today four places do, all through `(My_Elf_Ehdr *)KERNEL_VADDR`:
  `kernel/elf.c:600` (`get_symtab_and_strtab`), `kernel/elf.c:730`
  (`kernel_elf_get_section`), `kernel/elf.c:764`
  (`call_kernel_global_ctors`), `kernel/mm/system_mmap.c:428`
  (`add_kernel_phdrs_to_mmap`). The reason for the change: on riscv64 the
  first bytes of the loaded image have to be the boot header and a jump, and
  the linker can load the ELF file header only at the start of the first
  segment. So on riscv64 the ELF header cannot be in memory at all.
- **What each architecture has at its image base** is then its own business:
  - i386, x86_64: the ELF header page, as today. `_start` stays at image
    base + 0x1000. The kernel no longer reads that page, but it keeps the
    file a flat picture of memory from file offset 0, which is what the
    multiboot address fields describe. Nothing changes for Tilck's loaders.
  - riscv64: the boot header, which is `_start`. No ELF headers are loaded.

The symbols (the names are part of the interface between the steps; change
one only everywhere at once):

| Symbol | Meaning | Where |
|---|---|---|
| `kimg_ctors_start`, `kimg_ctors_end` | the `.ctors` entries | all |
| `kimg_init_array_start`, `kimg_init_array_end` | the `.init_array` entries | all |
| `kimg_end` | end of the image in memory, bss included (virtual address) | all |
| `kimg_file_end` | end of the part of the image that is in the file (virtual address) | i386, x86_64 |

`kimg_ctors_start` and `kimg_init_array_start` may be the existing `ctors` and
`init_array` symbols if that saves entries in the symbol table (see 9.3); the
`_end` symbol must not be read from C, because the host linker defines its
own `_end` for the unit tests.

The symbol table itself needs no symbol from the linker script. It lives in
two C arrays, `symtab_buf` and `strtab_buf` (`kernel/misc.c:27-28`), which
the build fills after the link (`elfhack --copy`, which copies a prefix and
leaves the rest zero: `copy_section()` in elfhack's `section_cmds.c`). The
kernel reads the arrays directly. The table ends at the first entry that is
all zero after entry 0, or at the end of the array: entry 0 is the ELF null
symbol, and no other entry of a symbol table is all zero.

### 3.2 Bss last

A flat image is one piece of file followed by zeroes. Today the symbol tables
sit after the bss in memory (`special_ro`, the third `PT_LOAD`) but right
after the data in the file. They move before the data, into the read-only
segment. Two `PT_LOAD` segments remain: read-only (text, read-only data,
constructors, `.tilck_info`, symbol tables) and read-write (data, then bss).

### 3.3 The flat image is made from the segments, by one build script

A new build script (Python, in `scripts/build_scripts/`, run as
`merge_compile_commands.py` is: `${CMAKE_COMMAND} -E env python3 ...`) owns
the notion of "flat":

- `--check <elf>`: every `PT_LOAD` has the same `p_paddr - p_offset`, and the
  only one with `p_filesz < p_memsz` is the one with the highest address.
  Used on i386 and x86_64, where the ELF file itself is loaded flat.
- `--output <file> <elf>`: writes the file contents of the `PT_LOAD` segments
  placed by `p_paddr`, from the lowest one, zero between them, nothing after
  the last file byte; and it makes the same checks first. Used on riscv64.

Why not `objcopy -O binary`: it works on sections, and the elfhack steps of
the kernel build change section flags and addresses in ways that only the
segments survive (`--copy` clears the alloc flag of the filled tables;
`--move-metadata` sets it again and gives `.shstrtab` an address computed
from the first segment). Why not `elfhack --verify-flat-elf`: it has the
legacy loader's rules (the entry point must be the lowest address; a NOBITS
section must sit at its file offset) and fails on the kernel today and after
this plan. The helper used for the study's probe is in the study, section 8;
it is a starting point, not the final script.

### 3.4 Who knows how to start a VM, and how a test reaches it

- **CMake** (root `CMakeLists.txt`, the block "For qemu run scripts",
  lines 1271-1291) owns the QEMU options of each architecture and passes
  them to the templates. It gains what direct boot needs (4.2).
- **The generated script `run_direct_qemu`** owns "start this build's kernel
  with `-kernel`". Everything after its name goes to QEMU.
- **The runner** owns the two boot modes as two objects in
  `tests/runners/lib/` (a new module). Each object knows the QEMU arguments
  of its mode and how the test command reaches the VM: on the kernel command
  line before the VM starts (direct), or written to the serial port when the
  shell prompt shows (loader). Reading the result is the same in both modes
  and stays in `single_test_run`: init's line `the shell with pid N exited
  with status: S`, the kernel's hello line seen twice (a reboot), the dump of
  the coverage files.
- **`vmrun`** (a developer's tool, not part of the build) starts
  `run_direct_qemu` and nothing else.

## 4. Interfaces between the steps

Fixed here so that two agents can work at the same time.

### 4.1 Products in the build directory

| Path | What | Architectures |
|---|---|---|
| `<build>/tilck` | the kernel ELF, as today (`KERNEL_FILE`) | all |
| `<build>/tilck.bin` | the flat image (`KERNEL_BIN_FILE`) | riscv64 |
| `<build>/fatpart` | the RAM disk, as today | all |
| `<build>/run_direct_qemu` | the direct-boot script | all |

### 4.2 CMake variables

Defined in the root `CMakeLists.txt`; whoever lands first adds them with
exactly these names.

- `KERNEL_BIN_FILE`: `${CMAKE_BINARY_DIR}/tilck.bin`, next to `KERNEL_FILE`
  (line 1207). Set on riscv64 only.
- `KERNEL_DIRECT_BOOT_FILE`: what `-kernel` takes on this architecture:
  `${KERNEL_BIN_FILE}` on riscv64, `${KERNEL_FILE}` on i386 and x86_64.
- `QEMU_MACHINE_OPTS`: the options that select the machine: empty on i386
  and x86_64, `-M virt` on riscv64. `QEMU_ARCH_OPTS` on riscv64 is then
  built from it, so that its value does not change.

### 4.3 The runner option

`--boot {direct,loader}` on `run_all_tests` and on `single_test_run`, default
`direct`. `run_all_tests` passes it on.

### 4.4 The kernel command line of a test in direct mode

The one of the runner before commit 40d96ec05, the same on every
architecture:

    -sercon -noacpi -pr -cmd /initrd/bin/init -nr -e [-q] [-ns] --
        /initrd/usr/bin/devshell [-dcov] -c <test>

`-q` and `-dcov` with `DUMP_COV`; `-ns` for a selftest. The old runner also
added `-sat` in CI; that is not restored, because since that commit the CI
builds set `KERNEL_SAT` when they are configured. No first word is
needed for the kernel's name: `kernel/cmdline.c:241-260` skips a first word
that does not start with `-` (QEMU's multiboot loader puts the file name
there) and handles one that does (QEMU on riscv64 passes the text as it is).

## 5. Order, and what can run in parallel

    step 0 (baseline numbers)
        |
        +-- Agent A, kernel:   K1 -> K2 -> K3
        |                            \-> K4
        +-- Agent B, runners:  S1 -> S2 -> S3      (developed on i386)
        |
        +-- then one agent:    C1 (CI) -> D1 (documents) -> final checks

- K1, K2 are strictly sequential. K3 needs K1. K4 needs K1 and K2. K3 and K4
  touch different architectures and can be done in either order, or by two
  agents.
- Agent B can start at once: direct boot works on i386 today, and every step
  of B is testable there. B's steps **land after K4**, in the order S1, S2,
  S3, and B checks riscv64 after rebasing on K4.
- Landing order of the whole series: K1, K2, K3, K4, S1, S2, S3, C1, D1.
  Each commit builds in every configuration and passes the tests that exist
  at that commit.

## 6. Step 0: the numbers before

No commit. Record them in the notes of the work; they are compared in 9.

1. i386, default debug build and `gcc_fast_rel`, TCG (no `-enable-kvm`), ten
   runs each:

       time bash build/run_multiboot_qemu -nographic -no-reboot \
           -device isa-debug-exit,iobase=0xf4,iosize=0x04 \
           -append "-sercon -noacpi -cmd /initrd/bin/init -nr -e -- \
                    /initrd/bin/busybox true" < /dev/null

   Record the wall time and the kernel's own time stamp on the line `Hello
   from Tilck`.
2. Wall time of `./build/st/run_all_tests -c` on i386 and on riscv64 (it is
   the loader path today).
3. The room in the symbol table, per architecture: the size of `.symtab` in
   `readelf -SW <build>/tilck` against `SYMTAB_MAX_SIZE`
   (`config/kernel/config_debug.h:50-66`). On 2026-12-24: i386 0x15f90 of
   96 KB, 527 entries free.

## 7. The kernel part

### K1. `[kernel] the symbol tables before the data: bss is last`

**Changes.**

- `kernel/arch/{i386,x86_64,riscv64}/linker_script.ld`: the output sections
  `.Symtab` and `.Strtab` (and `.riscv` on riscv64) move after `.tilck_info`
  and are assigned to `ro_segment`. `special_ro` is removed from `PHDRS`.
- riscv64 only: `.sbss` and `.srodata` are orphan sections today, placed by
  the linker. `.sbss` lands after `__bss_stop`
  (`linker_script.ld:69-75`), so the start code, which clears
  `[__bss_start, __bss_stop)`, does not clear it. Give both an explicit
  place: `.srodata` with the read-only data, `.sbss` inside the cleared
  range, with the bss.
- `kernel/arch/{i386,x86_64,riscv64}/CMakeLists.txt`: remove the step
  `--set-phdr-rwx-flags 2 r` (lines 156, 119, 138): there is no third
  program header any more.
- New `scripts/build_scripts/<flat image script>` with `--check` (3.3), and a
  `--check` step at the end of the kernel build on i386 and x86_64, in both
  branches of `if (KRN_SYMBOLS)`.

**Must not change.** The elfhack sequence otherwise (the tests read the
kernel file: `tests/runners/run_all_tests:285,299` use `elfhack --dump-sym`
and `nm`). The address of `_start`. Any C file.

**Test.**

    readelf -lW build/tilck        # two LOAD; the second has FileSiz < MemSiz
    readelf -SW build/tilck        # .bss (and .sbss) last among alloc sections
    ./build/gtests
    ./build/st/run_all_tests -c    # i386 and riscv64
    ./build/st/run_interactive_test -a      # i386, the interactive build

and x86_64 builds.

**Done when** the check passes on i386 and x86_64, both architectures with
tests pass them through the loaders, and a kernel panic still prints symbol
names (run one manual test that panics, with `-a`).

### K2. `[kernel] the kernel reads no ELF structure of its own image`

**Changes.**

- The three linker scripts: the symbols of 3.1 (`kimg_file_end` can wait for
  K3).
- A header for them in `include/tilck/kernel/` (one place that declares the
  symbols; the linker scripts are the owner, the header says so).
- `kernel/elf.c`:
  - `call_kernel_global_ctors()` runs the entries of
    `[kimg_ctors_start, kimg_ctors_end)` and of
    `[kimg_init_array_start, kimg_init_array_end)`. One of the two ranges is
    empty with any one compiler. `kernel_elf_get_section()` goes away.
  - `find_sym_at_addr()`, `find_addr_of_symbol()`, `foreach_symbol()` read
    `symtab_buf` and `strtab_buf`, with the end rule of 3.1.
    `get_symtab_and_strtab()` goes away, or becomes the one helper that
    states the rule. No state is cached and nothing is added to the boot
    path.
- `kernel/mm/system_mmap.c:426-444`: one region, from `KERNEL_PADDR` to the
  physical address of `kimg_end` (`KERNEL_VA_TO_PA`,
  `include/tilck/kernel/paging.h:67-78`), same type and `extra` as today.
  Rename the function to what it does; its declaration is in
  `include/tilck/kernel/test/mem_regions.h`.
- Unit tests: the kernel's generic sources are compiled for the host
  (`tests/unit/CMakeLists.txt:86-96`), so the new symbols need definitions
  on the test side, in one of the existing fakes files. No
  `#ifdef UNIT_TEST_ENVIRONMENT` in the kernel sources.

**Must not change.** What the functions return. The linker scripts'
`FILEHDR PHDRS` on any architecture (that is K4, and riscv64 only).

**Test.** As K1, plus:

    ./build/st/run_all_tests -T selftest        # looks symbols up by name
    scripts/dev/claude/vmrun selftest kcond     # i386

a manual test that panics (symbol names in the backtrace), the tracer's list
of symbols (`foreach_symbol`, `modules/tracing/tracing.c:1413`), and a build
with `KRN_SYMBOLS=0` (`minimal`). On riscv64 through U-Boot as well.

**Done when** `grep -n 'Ehdr \*).*KERNEL_VADDR' kernel modules` finds
nothing, all tests pass on i386 and riscv64, and the memory map printed at
boot shows the same kernel region as before (`KRNL`).

### K3. `[x86] the multiboot header gives the load addresses`

**Changes.**

- `kernel/arch/i386/start.S:22-45` and `kernel/arch/x86_64/start.S:23-74`:
  add the flag for the address fields (`MULTIBOOT_AOUT_KLUDGE` in
  `include/system_headers/multiboot.h`) to `MULTIBOOT_FLAGS`, and replace
  the five zero words after the checksum with, in this order:
  1. the physical address of the header itself (a label on the magic word);
  2. the load address: `KERNEL_PADDR`, the image base, file offset 0;
  3. the end of the loaded data: the physical address of `kimg_file_end`;
  4. the end of the bss: the physical address of `kimg_end`;
  5. the entry: the physical address of `_start`.
- The linker scripts of i386 and x86_64: `kimg_file_end`, right after the
  contents of `.data` (not the start of `.bss`: the bss is aligned at 64 KB
  and the file ends before it).
- The values come from the linker: either as `symbol - KERNEL_BASE_VA` in
  `start.S`, the form both files already use for physical addresses
  (`PAGE_DIR_PADDR`, `PML4`), or as absolute symbols computed in the linker
  script. No post-build patching of the header.
- Comments in both `start.S` say what the fields are for and that the build
  checks the file is flat.

**What the loaders do with it.** QEMU: reads `load_end - load_addr` bytes
from file offset `header offset - (header_addr - load_addr)`, which is 0,
into `load_addr`, zeroes up to the bss end, enters at the entry address
(`hw/i386/multiboot.c:225-275`). GRUB and Limine do the same when the flag
is set. Tilck's BIOS and UEFI loaders do not look at the multiboot header:
they load the ELF by its program headers
(`boot/common/simple_elf_loader.c`).

**Must not change.** The video fields of the header. Anything in `boot/`.

**Test.**

    # i386: all the paths
    bash build/run_multiboot_qemu -nographic -append -sercon     # by hand
    ./build/st/run_all_tests -c
    ./build/st/run_interactive_test -a
    OVMF_CODE=<OVMF_CODE.fd> bash build/run_efi_qemu64           # by hand

    # x86_64: the only check there is (study, section 8, probe 5)
    (sleep 3; printf 'info registers\nquit\n') | qemu-system-x86_64 -m 128 \
        -display none -no-reboot -kernel build/tilck -initrd build/fatpart \
        -append -sercon -serial file:/dev/null -monitor stdio |
        grep -a 'RIP=\|EFER=\|^CS '
    # expected: CS with "CS64", EFER=0000000000000500, RIP=ffffffff80......

Where Limine is installed (`/usr/share/limine`): boot the i386 kernel with
`protocol: multiboot1` on BIOS and on UEFI, as in the study (section 8,
probes 11 and 12), and look at the screen: a framebuffer on both.

Also run `build/run_multiboot_qemu` with the oldest and the newest QEMU of
the toolchain (`-q 6.2`, `-q 11.1`).

**Done when** the x86_64 kernel is loaded by `-kernel` and reaches long
mode, and every i386 path above works as before.

### K4. `[riscv64] the image starts with its boot header; the flat image`

**Changes.**

- `kernel/arch/riscv64/linker_script.ld`: no `FILEHDR PHDRS` in
  `ro_segment`; the text starts at the image base (`kernel_text_offset`
  goes away, lines 7-9); `.text.start` stays first.
- `kernel/arch/riscv/start.S:21-65`: the header block is rewritten from the
  specification (below), with Tilck's own names and comments. Nothing is
  taken from another project's source: not the comment, not the macro names,
  not the layout of the lines. The image size becomes the distance from the
  first byte to `kimg_end` (today it adds 0x1000 for the ELF header page).
- `kernel/arch/riscv/paging.c:998-1004` (`prepare_early_mapping`): the
  kernel's physical address is `&_start`, no longer `&_start - 0x1000`. It
  also reads the load offset back from the header through `struct
  linux_image_h`, to find the start of RAM: take it from one constant shared
  with `start.S` instead.
- `include/tilck/common/arch/riscv/image.h` (included by
  `include/tilck/kernel/hal.h:41`): `struct linux_image_h` has the field
  names and comments of U-Boot's `arch/riscv/lib/image.c`. With the change
  above nothing needs a C view of the header: remove the file. If a C view
  turns out to be needed, declare it from the table below with Tilck's own
  names.
- `other/bsp/riscv64/qemu-virt/board_bsp.cmake:11-12` and
  `other/bsp/riscv64/licheerv-nano/board_bsp.cmake:58`: `KERNEL_ENTRY` is
  `KERNEL_PADDR`, no longer `KERNEL_PADDR + 0x1000`. It is the `entry` of
  the FIT image, which `bootm go` jumps to. Nothing else changes in the
  U-Boot path.
- Root `CMakeLists.txt`: `KERNEL_BIN_FILE` and a rule that makes it from
  `${KERNEL_FILE}` with the script of K1 (`--output`), part of the default
  target on riscv64.
- Look for every other user of the old layout before changing it:

      git grep -n '0x1000\|KERNEL_ENTRY\|kernel_text_offset' -- \
          kernel/arch/riscv kernel/arch/riscv64 other/bsp/riscv64 \
          CMakeLists.txt other/cmake

**The header, from `Documentation/arch/riscv/boot-image-header.rst`.** 64
bytes, little endian, at the first byte of the image:

| Offset | Size | Content |
|---|---|---|
| 0x00 | 8 | code: a jump to the start code, padded to 8 bytes |
| 0x08 | 8 | load offset from the start of RAM: 2 MB on a 64-bit machine |
| 0x10 | 8 | size of the image in memory, bss included; mandatory |
| 0x18 | 8 | flags: bit 0 set means big endian; 0 here |
| 0x20 | 4 | header version: major in the high 16 bits, minor in the low; 0.2 |
| 0x24 | 4 | reserved, 0 |
| 0x28 | 8 | reserved, 0 |
| 0x30 | 8 | the first magic, the bytes `RISCV` and three zero bytes (deprecated since 0.2, still filled) |
| 0x38 | 4 | the second magic, the bytes `RSC` and 0x05 |
| 0x3c | 4 | reserved for the offset of a PE header: 0 |

Entry state: supervisor mode, paging off, a0 = hart id, a1 = address of the
device tree (`Documentation/arch/riscv/boot.rst`).

**Known side effect to check, not to fix by a trick.** `elfhack
--move-metadata` gives `.shstrtab` the address "first segment + its file
offset" and the alloc flag. With no ELF headers in the first segment that
address is inside the text. Nothing reads it: loaders use the program
headers, the flat image is made from the segments. Check that `nm` and
`elfhack --dump-sym` on the riscv64 kernel work as before (the runners use
them), and that `bootelf -p` loads the kernel. If something does read the
section table and breaks, stop and report.

**Must not change.** The U-Boot scripts and the FIT description, other than
the value of the entry. `early_fdt.c`. The ELF as a product.

**Test.**

    # direct: the unmodified question of the study, now with a real product
    qemu-system-riscv64 -M virt -m 128 -nographic -monitor none \
        -kernel build/tilck.bin -initrd build/fatpart \
        -append "-sercon -noacpi -pr -cmd /initrd/bin/init -nr -e -- \
                 /initrd/bin/busybox ls /initrd/usr/bin" < /dev/null
    # expected: the listing, "[init] the shell with pid ... status: 0",
    # and QEMU ends by itself

    # the loader path must still work
    ./build/st/run_all_tests -c

    # the header
    xxd -l 64 build/tilck.bin

The same direct command with the toolchain's oldest QEMU (6.2.0) and newest.
A build for the licheerv-nano board (`BOARD=licheerv-nano`): it cannot be
run here; check that it builds and that the FIT's entry is the image base.

**Done when** the direct command works, the tests pass through U-Boot, and
`git grep -n 'RISCV_IMAGE_MAGIC\|RISCV_HEADER_VERSION\|linux_image'` finds
nothing (the identifiers of the old header block).

## 8. Scripts, runners, CI, documents

### S1. `[scripts] run_direct_qemu on every architecture`

**Changes.**

- `scripts/templates/qemu/run_multiboot_qemu` becomes
  `scripts/templates/qemu/run_direct_qemu`:

      "$QEMU" @QEMU_COMMON_OPTS@ @QEMU_MACHINE_OPTS@ -gdb tcp::$GDB_PORT \
          @QEMU_RAM_OPT@ -kernel "@KERNEL_DIRECT_BOOT_FILE@" \
          -initrd "$FATPART" "$@"

  `GDB_PORT` from the environment, 1234 by default, as today. No device for
  powering off in the script: the caller adds it (S2, S3).
- `other/cmake/gen_config_pre.cmake:100-123`: `run_direct_qemu` is generated
  on every architecture; `run_multiboot_qemu` is not generated any more.
- Root `CMakeLists.txt`: the variables of 4.2.
- `scripts/templates/qemu/debug_run_qemu:4` calls `run_direct_qemu`. This
  also repairs it on riscv64, where it calls a script that does not exist.
- Every other user of the old name, in this same commit:
  `scripts/dev/claude/vmrun:233,241`, `README.md:265`,
  `userapps/play.c:518`, and `CLAUDE.md` (lines 317-384: the name only; the
  text of those sections is rewritten in D1). Not
  `docs/annotated-commit-history.txt`, `docs/ancient_commits.md` and
  `docs/plans/tty-canonical-editing-redesign.md`: they are records.

**Must not change.** `run_qemu`, `run_efi_qemu32`, `run_efi_qemu64`. What
the script does on i386.

**Test.** On each architecture: `bash build/run_direct_qemu -nographic
-append -sercon` reaches the shell (x86_64: the probe of K3);
`bash build/debug_run_qemu -nographic` waits for a debugger on port 1234 and
continues after `target remote :1234` and `c`; `scripts/dev/claude/vmrun cmd
fsio8` on i386.

**Done when** `git grep run_multiboot_qemu` finds only the three records
and this plan.

### S2. `[runners] two boot modes: direct and through the loader`

**Changes.**

- New module in `tests/runners/lib/`: the two boot modes (3.4).
  - Loader: exactly what `single_test_run:287-340` and `:116-139` do today.
    The stale `replace()` calls at lines 295-296 can go with the move, if
    the QEMU arguments stay the same; print the argument list before and
    after to show it.
  - Direct: `[qemu, -m, <mem>, -nographic, <common opts>, <machine opts>,
    -kernel, <KERNEL_DIRECT_BOOT_FILE>, -initrd, <fatpart>, -append,
    <4.4>]`; on riscv64 also `-monitor none`; standard input closed.
  - Both: on i386 and x86_64 the device `isa-debug-exit,iobase=0xf4,
    iosize=0x04` (the kernel turns the VM off through it,
    `kernel/arch/generic_x86/debug_generic.c:16`); on riscv64 nothing (the
    kernel asks the firmware and QEMU ends); `-enable-kvm -cpu host` only
    when `is_kvm_installed()` says so, as today.
- `tests/runners/single_test_run`: the option `--boot`, default `direct`;
  the new template constants (`@KERNEL_DIRECT_BOOT_FILE@`,
  `@QEMU_MACHINE_OPTS@`). The parsing of the output is untouched.
- `tests/runners/run_all_tests`: the option `--boot`, passed to
  `single_test_run` (`:326-345`). It applies to the selftests and the
  shellcmds. The interactive tests always use the loader; the unit tests
  have no VM.
- `tests/runners/run_interactive_test`: not touched.

**Must not change.** The loader mode's behaviour and timing. The meaning of
any existing option or environment variable (`DUMP_COV`, `TILCK_VM_MEM`,
`VERBOSE`).

**Test.** On i386 and on riscv64:

    ./build/st/run_all_tests                  # one VM per test, direct
    ./build/st/run_all_tests -c               # compact, direct
    ./build/st/run_all_tests -c --boot loader
    ./build/st/run_all_tests -T shellcmd -f '^fsio8$' -o --boot loader
    DUMP_COV=1 REPORT_COV=1 ./build/st/run_all_tests -c    # a gcov build

A test that panics (with `-a`) is reported as failed in both modes and the
VM ends. A test that times out is killed in both modes.

**Done when** both modes pass the whole suite on i386 and riscv64 and the
wall times are recorded (9.2).

### S3. `[dev] vmrun on every architecture`

`scripts/dev/claude/vmrun`: the check that refuses anything but i386 goes
(lines 236-238); the QEMU options that depend on the architecture (the
power-off device and KVM on x86 only) are chosen from `ARCH` in the build
directory's `CMakeCache.txt`, which it already reads. The header comment is
updated.

Test: `vmrun cmd fsio8`, `vmrun selftest kcond`, `vmrun run
/initrd/bin/busybox ls /`, `vmrun -n 20 cmd fsio8` with `-b` on an i386
build and on a riscv64 build.

### C1. `[ci] direct boot by default, the loaders in one job each`

- `.github/workflows/ci-i386.yml`:
  - `build-matrix` (seven configurations): unchanged commands, so direct.
  - `interactive`: `./build/st/run_all_tests -c --boot loader`. It is the
    job that already depends on the loader for the interactive tests.
  - `coverage`: `--boot loader`, so that the coverage figures do not move
    for a reason that is not a change in the code.
- `.github/workflows/ci-riscv64.yml`:
  - `gcc_12_4` and `gcc_13_3` (seven configurations each): unchanged, so
    direct.
  - `coverage`: `--boot loader`. It is the riscv64 job on the U-Boot path.
- `.github/workflows/ci-x86_64.yml`: unchanged (it only builds).

The workflows are not dispatched by the agents.

### D1. `[docs]`

- `CLAUDE.md`: the section "Fast iteration loop under QEMU" and "One command
  per boot" (the script's name, the note "Only i386 boots this way" and the
  paragraph about 40d96ec05, which are no longer true); the "Testing"
  section (`--boot`).
- `docs/testing.md`: "Running the tests with the runner" and "Runner's other
  options": the two modes, one paragraph.
- `README.md`: the script's name, if not done in S1.
- `docs/plans/ROADMAP.md`: the area "Booting" says what is done (its "Today"
  and "Direction" lines).
- This file: a short section at the end with what was done, the commits and
  the numbers of 9.

## 9. Measurements

1. **Boot time, i386, `-kernel`, TCG.** The numbers of step 0 again after K3,
   same builds, same command (with the new script name after S1). The rule
   of the project is under 50 ms for a boot with `-kernel`. If the kernel's
   time stamp at the hello line or the wall time is worse than before beyond
   the run-to-run spread, stop and report.
2. **The suite's wall time**, per architecture, `run_all_tests -c` and
   `run_all_tests` (one VM per test), in both modes.
3. **The symbol table's room**, per architecture, before and after K2 and K3:
   the plan adds up to six symbols. `elfhack --copy` fails the build when
   the table does not fit. If it fails, stop and report with the numbers; do
   not enlarge the buffer on your own.

## 10. Checks before it is called done

On the final tree, every configuration rebuilt after the last commit.

- i386, with CI's flags (`CMAKE_ARGS` of `build-matrix` in
  `ci-i386.yml`): `gcc` (the default), `gcc_fast_rel`, `minimal`,
  `gcc_nocow`: build, `./build/gtests`, `./build/st/run_all_tests -c` in
  both modes.
- i386, the interactive build as CI's `interactive` job makes it:
  `RUNNING_IN_CI=1 ./build/st/run_all_tests -c --boot loader` and
  `./build/st/run_interactive_test -a`.
- riscv64, with CI's flags (`ci-riscv64.yml`): `gcc` and `gcc_nocow`: build,
  `run_all_tests -c` in both modes.
- x86_64: builds; the long-mode probe of K3.
- `scripts/dev/claude/style_check` on every C, H and Python file touched
  (it judges both languages): the three commands of `CLAUDE.md`, zero
  violations. The Python rules are in `docs/plans/python-style.md`.
- The package manager is not touched; if a step seems to need a toolchain
  change (a new elfhack, a new package), stop and report.

## 11. Hosts

Everything under `scripts/` and `tests/runners/` must work on Linux, macOS
and FreeBSD, though only Linux can be tested here.

- Shell scripts start with `#!/usr/bin/env bash`.
- No GNU-only option of `sed`, `grep`, `dd`, `stat`, `readlink`, `date`. No
  `/proc`.
- No KVM outside Linux: the runners already ask `is_kvm_installed()`; do not
  add `-enable-kvm` anywhere else. Nothing may require an accelerator.
- The build script of 3.3 uses only the Python standard library.
- The unit tests are built on macOS too: the test-side definitions of the
  linker symbols (K2) must not depend on a symbol the GNU linker provides.

## 12. Risks, and what to do

The rule for all of them: **if a step does not work as this plan or the
study says, stop and report what was found. Do not work around it**, and do
not widen a step to make it pass.

- **The linker does not keep the file flat after K1** (a gap between the
  segments in the file that is not in memory). The check of K1 says so.
  Report the `readelf -lW` output.
- **A loader rejects the address fields.** Tilck's own loaders ignore them;
  QEMU was tried in the study with a patched header (probe 5), but with the
  symbol tables left out of the load. GRUB is not installed here and cannot
  be tried: say so in the final notes.
- **riscv64: something depends on the ELF header page** that the search in
  K4 does not show (the early page tables, the reserved megabyte below the
  kernel in `kernel/arch/riscv/mmap.c:19`). The loader path is the test: it
  must pass at every commit.
- **The licheerv-nano board** cannot be run. Its U-Boot is the vendor's
  2021.10. The change there is one constant; the owner tests the board.
- **x86_64 prints nothing** in any boot path today. "Reaches long mode" is
  the only check; do not try to make the port print as part of this work.
- **The symbol table has little room** (527 entries free on i386 on
  2026-12-24; x86_64 filled it once on 2026-12-23). See 9.3.
- **`-noacpi` in direct mode.** It is the old runner's command line. It
  means the default mode no longer runs ACPICA's initialization on i386; the
  loader-path jobs still do. If the owner wants it on in direct mode, it is
  one word in 4.4.

## 13. What was done

All the steps, on 2026-12-24, in the landing order of section 5, one commit
each:

| Step | Commit |
|---|---|
| K1 | `[kernel] the symbol tables before the data: bss is last` |
| K2 | `[kernel] the kernel reads no ELF structure of its own image` |
| K3 | `[x86] the multiboot header gives the load addresses` |
| K4 | `[riscv64] the image starts with its boot header; the flat image` |
| S1 | `[scripts] run_direct_qemu on every architecture` |
| S2 | `[runners] two boot modes: direct and through the loader` |
| S3 | `[dev] vmrun on every architecture` |
| C1 | `[ci] direct boot by default, the loaders in one job each` |
| D1 | `[docs] direct boot: done` |

The script of 3.3 is `scripts/build_scripts/flat_image.py`, the header of K2
is `include/tilck/kernel/kernel_image.h`, the module of 3.4 is
`tests/runners/lib/boot_modes.py`.

### Where it differs from the plan

- **`.riscv` (K1) is not in the read-only segment.** It is not an allocated
  section: no loader copies it, and next to the symbol tables it would be a
  hole of 16 KB in the image. It has no address now.
- **`.init_array.*` and `.fini_array.*`** (K2, K3): in a gcov build the
  compiler makes `.init_array.00100` and `.fini_array.00100`, that no linker
  script named. The first one is now part of `.init_array`, otherwise the
  ranges of 3.1 would have missed the constructors of gcov. The second one is
  dropped, as `.dtors` was: it was between `.data` and the bss.
- **The first segment on riscv64 (K4) is aligned at 64 KB**, as the bss makes
  the second one. Without that, the linker leaves in the file, between the two
  segments, a gap that is not in memory, and the check of 3.3 fails. The file
  has the same size in both cases.
- **The kernel cuts the words of its command line at 255 characters**, which
  4.4 does not consider. `run_all_tests -c -f` packs up to 50 names in one
  word: the direct mode makes more words of it.
- **`KRNL` in the memory map (K2)** is the same as before on i386. On riscv64
  it is 12 KB larger: the bss is aligned at 64 KB, and what comes before it is
  not the same any more.
- **`CLAUDE.md`** (S1, D1) was not changed by these commits: it is changed
  separately.

### The numbers of section 9

All on the same machine, "before" being the tree before K1.

Boot on i386 with `-kernel` under TCG, the command of section 6, 20 runs each,
old and new kernels in turns: median of the wall time, and the time stamp of the
hello line.

| Build | Before | After |
|---|---|---|
| default | 273.8 ms, 112 ms | 273.4 ms, 112 ms |
| `gcc_fast_rel` | 249.7 ms, 108 ms | 249.6 ms, 108 ms |

The tests, default builds, KVM on i386, wall time in seconds, without the unit
tests. "Before" is the loader path, the only one there was.

| | Before | Direct | Loader |
|---|---|---|---|
| i386, `run_all_tests -c` | 61 | 59 | 61 |
| i386, `run_all_tests` (218 VMs) | | 136 | 179 |
| riscv64, `run_all_tests -c` | 76 | 73 | 76 |
| riscv64, `run_all_tests` (216 VMs) | | 268 | 751 |

Free entries in the symbol table:

| Build | Before | After |
|---|---|---|
| i386, default | 519 | 518 |
| i386, `gcc_fast_rel` | 1573 | 1571 |
| i386, `gcc_nocow` with CI's flags | | 465 |
| riscv64, default | 2466 | 2476 |
| x86_64, default | 673 | 672 |

### What was not verified

- GRUB: not installed.
- The licheerv-nano board: it builds, and the entry of its FIT image is
  0x80200000. Not run.
- x86_64 beyond long mode: the port prints nothing.
- macOS and FreeBSD hosts; GCC 12.4 for riscv64, which CI uses; the CI
  workflows.

### A consequence to know

The default of `run_all_tests` was used also by the toolchain workflows
(`ci-tc-*.yml`, through `ci_run_all_tests_wrapper`), so on riscv64 they would
not have run the U-Boot they have just built. The owner decided on 2026-12-24:
they pass `--boot loader`. The system tests of the package manager
(`build_toolchain --system-tests`) still take the default and boot with
`-kernel`.
