# The 4-space conversion: what whitespace could not fix

Lines that the conversion (docs/plans/indent-4-spaces.md, Phase 1) left
past 80 columns, or left ugly, because the fix needs more than
whitespace: different words, a local, a rename. Each is fixed later, on
its own, with the freedom whitespace does not give, and so with testing.

| Where | What | Why whitespace is not enough |
|-------|------|------------------------------|
| `CMakeLists.txt:2016` | `${CMAKE_SOURCE_DIR}/scripts/build_scripts/merge_compile_commands.py`, 83 columns | a 67-column path three levels in: a variable for the build scripts directory would fit |
| `CMakeLists.txt:313` | `"This probably happened because the minimum GCC version has been bumped "`, 81 columns | a string of a `string(CONCAT)`: split in two it would read the same, but verify takes no split string in CMake, where one may become two arguments |
| `boot/efi/panic.c:17` | `printk("******************* UEFI BOOTLOADER PANIC ********************");`, 81 columns | a banner string: only a shorter banner fits, and splitting it would read badly |
| `include/tilck/kernel/arch/{i386,riscv,x86_64}/arch_utils.h:7` | `#error Never include this header directly. #include <tilck/kernel/hal.h>.`, 81 columns | an `#error` nested two levels in: only a shorter message fits |
| `kernel/arch/generic_x86/paging_generic_x86.c:143` | `ASSERT(!user_mmap); /* user mappings always have a vaddr at this layer */`, 81 columns | a trailing comment with one space before it: only shorter words fit |
| `kernel/arch/i386/gdt_int.h:126` | `u32 contents : 2;        /* Controls GDT_ACCESS_DC and GDT_ACCESS_EX */`, 83 columns | a table of bitfields whose comment column `seg_not_present` already sets at one space: only a shorter comment fits |
| `kernel/arch/riscv/paging_generic.c:197` | `ASSERT(!user_mmap); /* user mappings always have a vaddr at this layer */`, 81 columns | as in paging_generic_x86.c: a trailing comment, one space before it |
| `kernel/mm/process_mm.c:249` | `return -EINVAL; /* MAP_SHARED not supported for anonymous mappings */`, 81 columns | a trailing comment with one space before it: only shorter words fit |
| `kernel/sched.c:1244` | `const u64 selected_vruntime = atomic_load(&selected->ticks.vruntime);`, 81 columns | CLAUDE.md's own naming-ladder example: breaking one of the pair would spoil it; the ladder's fix is `sel_vruntime` |
| `kernel/signal.c:969-970` | the two lines of `user_sp += sizeof(ulong) /* ... */ + SIG_HANDLER_ALIGN_ADJUST; /* ... */`, 83 columns | a table of comments padded to one column: the longer comment ("compensate the forced stack alignment") does not fit at any padding |
| `kernel/user.c:464` | `push_on_user_stack(r, 0); // mandatory final NULL pointer (end of 'env' ptrs)`, 81 columns | a trailing comment with one space before it: only shorter words fit |
| `modules/debugpanel/dp_debugger.c:336` | `dp_write_raw("----...----\n");`, 81 columns | a separator string: split, it would read badly |
| `modules/fb/fb_console.c:284` | `batt_charge_pm = -2; /* Unrecoverable error (anything != out of memory) */`, 82 columns | a trailing comment on a brace-less `else if` body: only shorter words fit |
| `modules/fb/fb_raw.c:409,415,422` | `row++, data+=font_width_bytes` in three `for` headers | compacted to fit, as wrapping them would need braces on the `if`/`else` chain around them; a `y_end` local would read better |
| `modules/serial/serial.c:69` | `return IRQ_NOT_HANDLED; /* Not an IRQ from this "device" [irq sharing] */`, 81 columns | a trailing comment with one space before it: only shorter words fit |
| `modules/tracing/tracing.c:624,647` | `return true; /* we're fine: no need to allocate anything for this param */`, 82 columns | a trailing comment with one space before it: only shorter words fit |
| `modules/tracing/tracing.c:635,656` | `return false; /* we failed: another fmt should be used for this syscall */`, 82 columns | as above |
| `scripts/adv/build_all_musl_toolchains:205` | a here-document never ends: its `EOF` is indented under a plain `<<EOF`, so bash takes the rest of the file into it (`bash -n` fails, at width 3 too) | not a width matter: the script is broken as it is, and the lines after the here-document stay at width 3 until it is fixed (`<<-EOF` with tabs, or the `EOF` at column 0) |
| `scripts/adv/gen_other_builds:16,20` | two lines of the help text printed by `echo`, 81 columns | printed text: only the text re-wrapped, its output with it, fits |
| `scripts/adv/test_all_other_builds:18,28` | two lines of the help text printed by `echo`, 81 columns | printed text: only the text re-wrapped, its output with it, fits |
| `scripts/bash_includes/script_utils:408` | `echo "ERROR: new dir: '$newDirName' exists and it's non-empty"`, 82 columns | a message five levels in: only shorter words fit |
| `scripts/build_apps/mbrhack.c:752` | `bpb_space = (u32)nfo->jmp[1] - 11 + 2; /* Off. rel. to the next instr. */`, 81 columns | a trailing comment already abbreviated to fit: the comment belongs above the line |
| `scripts/build_toolchain:68` | `echo "Determine this script's parent directory using realpath and dirname..."`, 81 columns | a message: only shorter words fit |
| `scripts/cmake_run:60` | `echo "   cmake_run --intr --gcov           # full coverage incl. interactive"`, 81 columns | a row of the help text: only a shorter description fits |
| `scripts/dev/clangd-run-all-files:91,93` | `echo "----...----"`, 81 columns | a separator string: only a shorter one fits |
| `scripts/dev/claude/_reindent/markdown.py:133,134` | `from .dispatch import convert_text  # pylint: disable=import-outside-toplevel`, 81 columns | a pylint pragma after a function-level import, at the two spaces it needs: the imports at the top of the module would drop the pragmas |
| `scripts/dev/claude/_style_check/__main__.py:635` | `use_color = reporter._decide_color(  # pylint: disable=protected-access`, 83 columns | a pylint pragma on the line of the access it excuses: a public name for `_decide_color` would drop it (and the one at line 328, past 80 already at width 3) |
| `scripts/dev/claude/pmpins:169,170,172` | the `echo` lines writing the header of `other/pkg_hashes`, 83 columns | the header of a generated file: re-wrapped, the file's header changes with it |
| `scripts/dev/claude/pmrecord:61` | `rb=$(grep '"run"' <<<"$b" \|\| true); ra=$(grep '"run"' <<<"$a" \|\| true)`, 82 columns | two commands on one line: one per line is not whitespace in shell |
| `scripts/dev/package-gcc-tc:207` | `re="^\s*\[\s*\d+\]\s+\S+\s+\S+\s+\S+\s+\K[0-9A-Fa-f]+\s+[0-9A-Fa-f]+"`, 81 columns | a regular expression in one string: split, it would need a concatenation |
| `scripts/templates/generate_coverage_report:46` | `echo "      --gen           only generate html coverage output assuming that"`, 81 columns | a row of the help text: only the text re-wrapped fits |
| `tests/system/test_signals.c:1148,1168` | `.masked_sig1 = SIGSEGV, /* mask the signal: that should have no effect */`, 81 columns | a trailing comment with one space before it: only shorter words fit |
| `tests/unit/CMakeLists.txt:123` | `"Patching the kernel archive to allow wrapping of symbols in the same TU"`, 81 columns | the one string of a COMMENT: only shorter words fit |
| `userapps/dp/screen_runtime.c:113` | `render_rt_int(&row, col, "clk_resync_cnt", ri.clk_multi_second_resync_count);`, 81 columns | a row of a table whose value column `clk_full_rs_cnt` already sets at no space: a shorter expression (a local) fits |
| `userapps/dp/screen_tasks.c:244,255` | `E_COLOR_BR_WHITE "<ENTER>" RESET_ATTRS ": select mode " TERM_VLINE " "`, 82 columns | a menu line of key segments: a macro for one segment would shorten every one of them |
| `userapps/init.c:316` | `printf("    init -q             Quiet: don't report exit of orphan tasks\n");`, 81 columns | a row of the help table: only a shorter description fits |
