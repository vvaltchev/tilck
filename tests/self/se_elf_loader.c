/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_mm.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>
#include <tilck/common/string_util.h>
#include <tilck/common/elf_types.h>

#include <tilck/kernel/debug_utils.h>
#include <tilck/kernel/self_tests.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/kmalloc_debug.h>
#include <tilck/kernel/process_mm.h>
#include <tilck/kernel/elf_loader.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/fs/vfs.h>
#include <tilck/kernel/fs/flock.h>

/* A program that is in every image */
static const char prog_path[] = "/initrd/bin/init";

/* The program that selftest_elf_load_over_stack() makes */
static const char bad_prog_path[] = "/tmp/se_elf_loader";

static int load_program(const char *path, struct elf_program_info *pinfo)
{
    char hdr[ELF_RAW_HEADER_SIZE];

    bzero(pinfo, sizeof(*pinfo));
    return load_elf_program(path, hdr, pinfo);
}

/*
 * Makes each allocation of load_elf_program() fail in turn, until it succeeds.
 * Returns the number of times it failed.
 */
static u32 load_fail_each_alloc(void)
{
    const size_t used_mem = debug_kmalloc_get_used_mem();
    struct elf_program_info pinfo;
    u32 count = 0;
    int rc;

    while (true) {

        debug_kmalloc_inject_fail(count, 0 /* min_size */);

        if (!(rc = load_program(prog_path, &pinfo)))
            break;

        VERIFY(rc == -ENOMEM);
        VERIFY(debug_kmalloc_get_used_mem() == used_mem);
        count++;
    }

    /* The failure is still armed, for the first allocation from now on */
    VERIFY(kmalloc(1) == NULL);

    pdir_destroy(pinfo.pdir);
    free_mappings_info(pinfo.mi);
    release_subsys_flock(pinfo.lf);
    VERIFY(debug_kmalloc_get_used_mem() == used_mem);
    return count;
}

/*
 * An execve() that runs out of memory while it loads the program, at any point,
 * leaves no memory allocated.
 *
 * With the interrupts disabled, as nothing else must allocate memory: neither
 * take the failure meant for the loader, nor change the amount in use. The
 * preemption stays enabled, as the loader wants: nothing can use it.
 */
void selftest_elf_load_oom(void)
{
    ulong var;
    u32 count;

    if (!DEBUG_CHECKS) {
        printk("elf_load_oom: needs DEBUG_CHECKS=1 for kmalloc failures\n");
        se_regular_end();
        return;
    }

    disable_interrupts(&var);
    {
        count = load_fail_each_alloc();
    }
    enable_interrupts(&var);

    printk("load_elf_program(): %u failures\n", count);
    se_regular_end();
}

REGISTER_SELF_TEST(elf_load_oom, se_short, &selftest_elf_load_oom)

/* Makes a program with one segment, in the last page of the user's stack */
static void make_prog_over_stack(void)
{
    struct {
        My_Elf_Ehdr eh;
        My_Elf_Phdr ph;
    } elf;

    fs_handle h;

    /* What tells the architecture of the program is taken from a real one */
    VERIFY(vfs_open(prog_path, &h, O_RDONLY, 0) == 0);
    VERIFY(vfs_read(h, &elf.eh, sizeof(elf.eh)) == sizeof(elf.eh));
    vfs_close(h);

    elf.eh.e_phoff = sizeof(elf.eh);
    elf.eh.e_phnum = 1;
    elf.ph = (My_Elf_Phdr) {
        .p_type = PT_LOAD,
        .p_flags = PF_R | PF_W,
        .p_vaddr = USERMODE_VADDR_END - PAGE_SIZE,
        .p_memsz = PAGE_SIZE,
        .p_align = PAGE_SIZE,
    };

    VERIFY(vfs_open(bad_prog_path, &h, O_CREAT | O_EXCL | O_WRONLY, 0755) == 0);
    VERIFY(vfs_write(h, &elf, sizeof(elf)) == sizeof(elf));
    vfs_close(h);
}

/*
 * A program with a segment where the last page of the stack must go is not
 * loaded, and it leaves no memory allocated.
 */
void selftest_elf_load_over_stack(void)
{
    struct elf_program_info pinfo;
    size_t used_mem;
    ulong var;

    make_prog_over_stack();
    disable_interrupts(&var);
    {
        used_mem = debug_kmalloc_get_used_mem();
        VERIFY(load_program(bad_prog_path, &pinfo) == -ENOEXEC);
        VERIFY(debug_kmalloc_get_used_mem() == used_mem);
    }
    enable_interrupts(&var);

    VERIFY(vfs_unlink(bad_prog_path) == 0);
    se_regular_end();
}

REGISTER_SELF_TEST(elf_load_over_stack, se_short, &selftest_elf_load_over_stack)
