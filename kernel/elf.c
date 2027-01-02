/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_mm.h>
#include <tilck_gen_headers/config_userlim.h>
#include <tilck_gen_headers/config_debug.h>

#include <tilck/common/string_util.h>
#include <tilck/common/utils.h>

#include <tilck/kernel/elf_loader.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/pageframe.h>
#include <tilck/kernel/paging_hw.h>
#include <tilck/kernel/process_mm.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/fs/vfs.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/elf_utils.h>
#include <tilck/kernel/kernel_image.h>
#include <tilck/kernel/fault_resumable.h>
#include <tilck/kernel/fs/flock.h>
#include <tilck/kernel/user.h>
#include <tilck/kernel/test/elf.h>

#include <sys/mman.h>      // system header

#if defined(__x86_64__)
    #define ELF_CURR_ARCH   EM_X86_64
    #define ELF_CURR_CLASS  ELFCLASS64
#elif defined(__i386__)
    #define ELF_CURR_ARCH   EM_386
    #define ELF_CURR_CLASS  ELFCLASS32
#elif defined(__riscv) && __riscv_xlen == 32
    #define ELF_CURR_ARCH   EM_RISCV
    #define ELF_CURR_CLASS  ELFCLASS32
#elif defined(__riscv) && __riscv_xlen == 64
    #define ELF_CURR_ARCH   EM_RISCV
    #define ELF_CURR_CLASS  ELFCLASS64
#elif defined(__aarch64__)
    #define ELF_CURR_ARCH   EM_AARCH64
    #define ELF_CURR_CLASS  ELFCLASS64
#else
    #error Architecture not supported.
#endif

/* The stack of a program is in the last pages of the user space */
#define USER_STACK_BEGIN                                              \
    (USERMODE_VADDR_END - KRN_USER_STACK_PAGES * PAGE_SIZE)

STATIC_ASSERT(KRN_USER_STACK_PAGES >= USER_STACK_ARGS_PAGES);

typedef int (*load_segment_func)(fs_handle *,
                                 struct elf_program_info *,
                                 My_Elf_Phdr *,
                                 ulong *);

static int elf_flags_to_prot(u32 p_flags)
{
    int prot = 0;

    if (p_flags & PF_R)
        prot |= PROT_READ;

    if (p_flags & PF_W)
        prot |= PROT_WRITE;

    if (p_flags & PF_X)
        prot |= PROT_EXEC;

    return prot;
}

static int
add_base_mapping(struct elf_program_info *pinfo,
                 enum user_mapping_type type,
                 ulong vaddr,
                 size_t len,
                 int prot)
{
    struct user_mapping *um;

    um = new_user_mapping(pinfo->mi,
                          type,
                          NULL,       /* h: no file is mapped there */
                          TO_PTR(vaddr),
                          len,
                          0,          /* off */
                          prot);
    if (!um)
        return -ENOMEM;

    if (type == USER_MAPPING_HEAP)
        pinfo->mi->brk_region = um;

    return 0;
}

static int
load_segment_by_copy(fs_handle *elf_h,
                     struct elf_program_info *pinfo,
                     My_Elf_Phdr *phdr,
                     ulong *end_vaddr_ref)
{
    pdir_t *const pdir = pinfo->pdir;
    offt rc;
    ulong va = phdr->p_vaddr;
    size_t filesz_rem = phdr->p_filesz;
    char *vaddr = (char *) (phdr->p_vaddr & PAGE_MASK);
    const size_t memsz = phdr->p_vaddr + phdr->p_memsz - (ulong)vaddr;
    const size_t page_count = (memsz + PAGE_SIZE - 1) / PAGE_SIZE;
    DEBUG_ONLY(size_t tot_read = 0);

    if (UNLIKELY(phdr->p_memsz == 0))
        return 0; /* very weird (because the phdr has type LOAD) */

    *end_vaddr_ref = (ulong)vaddr + (page_count << PAGE_SHIFT);

    rc = vfs_seek(elf_h, (offt)phdr->p_offset, SEEK_SET);

    if (rc < 0)
        return (int)rc; /* I/O error during seek */

    if (rc != (ssize_t)phdr->p_offset)
        return -ENOEXEC;

    for (u32 j = 0; j < page_count; j++, vaddr += PAGE_SIZE) {

        void *const p = kzmalloc(PAGE_SIZE);

        if (!p)
            return -ENOMEM;

        if ((rc = map_page(pdir, vaddr, LIN_VA_TO_PA(p), PAGING_FL_RWUS))) {
            kfree2(p, PAGE_SIZE);
            return (int)rc;
        }

        pf_set_kind(LIN_VA_TO_PA(p), PF_USER);

        if (filesz_rem) {

            const size_t off = (va & OFFSET_IN_PAGE_MASK);
            const size_t to_read = MIN(filesz_rem, (PAGE_SIZE - off));

            rc = vfs_read(elf_h, p + off, to_read);

            if (rc < 0)
                return (int)rc;           /* I/O error during read */

            if (rc < (ssize_t)to_read)
                return -ENOEXEC;      /* The ELF file is corrupted */

            va += to_read;
            filesz_rem -= to_read;
            DEBUG_ONLY(tot_read += to_read);
        }
    }

    ASSERT(tot_read == phdr->p_filesz);

    if (!(phdr->p_flags & PF_W)) {

        /* Make the read-only pages to be read-only */
        vaddr = (char *) (phdr->p_vaddr & PAGE_MASK);

        for (size_t j = 0; j < page_count; j++, vaddr += PAGE_SIZE)
            set_page_rw(pdir, vaddr, false);
    }

    return add_base_mapping(pinfo,
                            USER_MAPPING_PROG,
                            phdr->p_vaddr & PAGE_MASK,
                            page_count << PAGE_SHIFT,
                            elf_flags_to_prot(phdr->p_flags));
}

static inline int check_segment_alignment(My_Elf_Phdr *phdr)
{
    const ulong file_page_off = phdr->p_offset & OFFSET_IN_PAGE_MASK;
    const ulong mem_page_off = phdr->p_vaddr & OFFSET_IN_PAGE_MASK;

    if (phdr->p_align != PAGE_SIZE) {

        /*
         * We simply cannot possibly support such a scenario. It would imply
         * having cases like:
         *
         *    file_offset   = 0x0000a001
         *    memory_offset = 0x0800b002
         *
         * While we can only map 4k pages, like mapping the whole 4k chunk of
         * the ELF file at 0x0000a000 to the virtual memory address 0x800b000.
         * If the two offsets are not equal, the whole mapping in the memory
         * would have to shift by a given amount in the range [1, 4095] and that
         * could possibily happen only after copying the whole file in memory.
         *
         * NOTE: while it might seem that p_align == PAGE_SIZE means that both
         * file_page_off and mem_page_off must always be zero, that's NOT
         * correct. In reality, it's typical for them to have values != 0 as
         * long as their value is the same, like 0x123, that's absolutely fine.
         * Just, during the mapping, that offset will be simply ignored.
         *
         * See the case below.
         */

        return -ENOEXEC;
    }

    if (file_page_off != mem_page_off) {

        /*
         * The ELF header states that this segment is aligned at PAGE_SIZE but
         * the in-page offset of the file position and the one of the vaddr
         * differ: therefore, the header is lying. The segment is NOT aligned at
         * PAGE_SIZE. We cannot possibly accept that.
         */
        return -ENOEXEC;
    }

    return 0;
}

/*
 * Checks where a segment goes in memory. Its address and its size are chosen by
 * the file, and the loader writes there through the kernel's own mapping, where
 * nothing would stop it: all the segment must be in the user space.
 *
 * `prev_end` is the end of the segments before it, at a page boundary. The ELF
 * format wants the segments in the order of their addresses. Two of them cannot
 * have a page in common either: the page of a read-only segment belongs to the
 * file (see load_segment_by_mmap()), or it is the zero page.
 *
 * The area for the mappings belongs to mmap() and munmap(): they assume that
 * nothing else is there. The pages of the stack have their own mapping, that
 * load_elf_program() adds after the segments.
 */
STATIC int
check_segment_memory(My_Elf_Phdr *phdr, ulong prev_end)
{
    const ulong mmap_end = USER_MMAP_BEGIN + USER_MMAP_MAX_SZ;

    if (phdr->p_filesz > phdr->p_memsz)
        return -ENOEXEC; /* there is no room for all of its bytes */

    if (!phdr->p_memsz)
        return 0; /* nothing to load, wherever it is */

    if (user_out_of_range(TO_PTR(phdr->p_vaddr), phdr->p_memsz))
        return -ENOEXEC;

    if (phdr->p_vaddr < PAGE_SIZE)
        return -ENOEXEC; /* NULL is not a user address, nor is its page */

    if ((phdr->p_vaddr & PAGE_MASK) < prev_end)
        return -ENOEXEC; /* over another segment, or before it */

    /* The segment is in the user space: this sum cannot wrap */
    const ulong end = phdr->p_vaddr + phdr->p_memsz;

    if (phdr->p_vaddr < mmap_end && end > USER_MMAP_BEGIN)
        return -ENOEXEC; /* over the area for the mappings */

    if (end > USER_STACK_BEGIN)
        return -ENOEXEC; /* over the stack */

    return 0;
}

static int
load_segment_by_mmap(fs_handle *elf_h,
                     struct elf_program_info *pinfo,
                     My_Elf_Phdr *phdr,
                     ulong *end_vaddr_ref)
{
    const ulong vaddr = phdr->p_vaddr & PAGE_MASK;
    const size_t off = phdr->p_offset & PAGE_MASK;
    struct user_mapping *um;
    size_t len;

    /*
     * The program cannot have the very pages of the file if it writes there, or
     * if the segment is larger in memory: the bytes that are not in the file
     * have to be zeros, while the file might have others after them.
     */
    if ((phdr->p_flags & PF_W) || phdr->p_memsz > phdr->p_filesz)
        return load_segment_by_copy(elf_h, pinfo, phdr, end_vaddr_ref);

    if (UNLIKELY(phdr->p_memsz == 0))
        return 0; /* very weird (because the phdr has type LOAD) */

    /*
     * Logic behind the calculation of `len`.
     *
     * First of all, phdr->p_memsz is NOT page aligned; it could have any value.
     * Because we have to map a number of pages, not bytes, the least we can do
     * is to round-up the value of `p_memsz` at PAGE_SIZE. That would do a great
     * job for many cases like:
     *
     *    vaddr:  0x08001000
     *    length: 800 bytes -> 4096 bytes (1 page)
     *       => range [0x08001000, 0x08002000)
     *
     * BUT, because `p_vaddr` is NOT required to be divisible by PAGE_SIZE, see
     * check_segment_alignment(), we will end with a wrong range in some cases.
     * For example:
     *
     *    vaddr: 0x08001c00       (in-page offset: 0xc00 = 3072)
     *    length: 2048 bytes -> 4096 bytes (1 page)
     *         => range [0x08001000, 0x08002000)     <---- WRONG!!
     *
     * The correct way of calculating `length` requires to consider the in-page
     * offset of `vaddr` as part of it. In other words:
     *
     *    0x08001c00 (vaddr) - 0x08001000 (vaddr & PAGE_MASK) + 2048 (p_memsz) =
     *    0xc00 + 2048 = 5120 -> 8192 (2 pages)
     *       => range [0x08001000, 0x08003000)      <---- CORRECT!!
     */

    len = round_up_at(phdr->p_vaddr + phdr->p_memsz - vaddr, PAGE_SIZE);
    *end_vaddr_ref = vaddr + len;

    /*
     * This is a mapping of the file as any other: it has a reference to the
     * open file, and the file knows it. So, the pages of the file stay there as
     * long as the program uses them. In case of error, the caller removes it.
     */
    um = new_user_mapping(pinfo->mi,
                          USER_MAPPING_PROG,
                          elf_h,
                          TO_PTR(vaddr),
                          len,
                          off,
                          elf_flags_to_prot(phdr->p_flags));
    if (!um)
        return -ENOMEM;

    return vfs_mmap(um, pinfo->pdir, 0);
}

struct elf_headers {

    char *header_buf;
    My_Elf_Ehdr *header;
    My_Elf_Phdr *phdrs;
    size_t total_phdrs_size;
};

static void free_elf_headers(struct elf_headers *eh)
{
    ASSERT(eh != NULL);

    if (eh->total_phdrs_size)
        kfree2(eh->phdrs, eh->total_phdrs_size);
}

static int
load_elf_headers(fs_handle elf_h,
                 char *hdr_buf,
                 struct elf_headers *eh,
                 bool *wrong_arch)
{
    offt rc;
    bzero(eh, sizeof(*eh));

    if ((rc = vfs_seek(elf_h, 0, SEEK_SET)))
        return -EIO;

    rc = vfs_read(elf_h, hdr_buf, ELF_RAW_HEADER_SIZE);

    if (rc < (int)sizeof(*eh->header))
        return -ENOEXEC;

    eh->header = (void *)hdr_buf;

    if (strncmp((const char *)eh->header->e_ident, ELFMAG, 4))
        return -ENOEXEC;

    if (eh->header->e_type != ET_EXEC)
        return -ENOEXEC;

    if (eh->header->e_ident[EI_CLASS] != ELF_CURR_CLASS ||
        eh->header->e_machine != ELF_CURR_ARCH)
    {
        *wrong_arch = true;
        return -ENOEXEC;
    }

    if (eh->header->e_ehsize < sizeof(eh->header))
        return -ENOEXEC;

    if (!eh->header->e_phnum)
        return -ENOEXEC; /* nothing to load, nor to allocate below */

    eh->total_phdrs_size = eh->header->e_phnum * sizeof(My_Elf_Phdr);
    eh->phdrs = kmalloc(eh->total_phdrs_size);

    if (!eh->phdrs)
        return -ENOMEM;

    rc = vfs_seek(elf_h, (offt)eh->header->e_phoff, SEEK_SET);

    if (rc != (ssize_t)eh->header->e_phoff) {
        rc = -ENOEXEC;
        goto errend;
    }

    rc = vfs_read(elf_h, eh->phdrs, eh->total_phdrs_size);

    if (rc != (ssize_t)eh->total_phdrs_size) {
        rc = -ENOEXEC;
        goto errend;
    }

    return 0;

errend:
    free_elf_headers(eh);
    return (int) rc;
}

static int
alloc_and_map_stack_page(pdir_t *pdir, void *stack_top, u32 i)
{
    int rc;
    void *p = kzmalloc(PAGE_SIZE);

    if (!p)
        return -ENOMEM;

    rc = map_page(pdir,
                  (void *)stack_top + (i << PAGE_SHIFT),
                  LIN_VA_TO_PA(p),
                  PAGING_FL_RW | PAGING_FL_US);

    if (rc) {
        kfree2(p, PAGE_SIZE);
        return rc;
    }

    pf_set_kind(LIN_VA_TO_PA(p), PF_USER);
    return 0;
}

/*
 * Opens the file of a program, and locks it: nobody can write to it, as long as
 * somebody has a reference to this open file.
 */
static int
open_elf_file(const char *filepath, fs_handle *elf_file_ref)
{
    struct k_stat64 statbuf;
    struct fs_handle_base *hb;
    fs_handle h;
    int rc;

    if ((rc = vfs_open_exec(filepath, &h)))
        return rc;           /* The file does not exist (typical case) */

    if ((rc = vfs_fstat64(h, &statbuf))) {
        vfs_close(h);
        return rc;           /* Cannot stat() the file */
    }

    if ((statbuf.st_mode & S_IFREG) != S_IFREG) {
        vfs_close(h);
        return -EACCES;      /* Not a regular file: a directory, a device */
    }

    if ((statbuf.st_mode & S_IXUSR) != S_IXUSR) {
        vfs_close(h);
        return -EACCES;      /* Doesn't have exec permission */
    }

    hb = h;

    if ((rc = acquire_subsys_flock_h(h, SUBSYS_PROCMGNT, &hb->lf))) {
        vfs_close(h);
        return rc == -EBADF ? -ENOEXEC : rc;
    }

    *elf_file_ref = h;
    return 0;
}

static bool
is_dyn_exec(struct elf_headers *eh)
{
    My_Elf_Ehdr *hdr = eh->header;

    for (int i = 0; i < hdr->e_phnum; i++) {

        My_Elf_Phdr *phdr = eh->phdrs + i;

        if (phdr->p_type == PT_INTERP)
            return true;
    }

    return false;
}

/*
 * Frees what load_elf_program() has created, for a program that is not going to
 * run. That closes its file, unless others run it: the preemption is enabled.
 */
void
free_elf_program(struct elf_program_info *pinfo)
{
    if (pinfo->mi)
        destroy_address_space(pinfo->mi);
    else if (pinfo->pdir)
        pdir_destroy(pinfo->pdir);   /* there was no memory for its `mi` */

    pinfo->mi = NULL;
    pinfo->pdir = NULL;
}

int
load_elf_program(const char *filepath,
                 char *header_buf,
                 struct elf_program_info *pinfo)
{
    load_segment_func load_seg = NULL;
    fs_handle elf_h = NULL;
    struct elf_headers eh;
    ulong brk = 0;
    size_t count;
    int rc;

    pinfo->wrong_arch = false;
    pinfo->dyn_exec = false;
    pinfo->mi = NULL;

    if ((rc = open_elf_file(filepath, &elf_h)))
        return rc;

    /* Fails for every script too: execve() tries first to load it as an ELF */
    if ((rc = load_elf_headers(elf_h, header_buf, &eh, &pinfo->wrong_arch)))
        goto no_headers;

    if (is_dyn_exec(&eh)) {
        pinfo->dyn_exec = true;
        rc = -ENOEXEC;
        goto out;
    }

    load_seg = is_mmap_supported(elf_h)
        ? &load_segment_by_mmap
        : &load_segment_by_copy;

    ASSERT(pinfo->pdir == NULL);

    if (!(pinfo->pdir = pdir_clone(get_kernel_pdir()))) {
        rc = -ENOMEM;
        goto out;
    }

    if (!(pinfo->mi = alloc_mappings_info(pinfo->pdir))) {
        rc = -ENOMEM;
        goto out;
    }

    /* The address space has its own reference to the file of its program */
    vfs_retain_handle(elf_h);
    pinfo->mi->exe = elf_h;

    for (int i = 0; i < eh.header->e_phnum; i++) {

        ulong end_vaddr = 0;
        My_Elf_Phdr *phdr = eh.phdrs + i;

        if (phdr->p_type != PT_LOAD)
            continue;

        rc = check_segment_alignment(phdr);

        if (rc < 0)
            goto out;

        rc = check_segment_memory(phdr, brk);

        if (rc < 0)
            goto out;

        rc = load_seg(elf_h, pinfo, phdr, &end_vaddr);

        if (rc < 0)
            goto out;

        if (end_vaddr > brk)
            brk = end_vaddr;
    }

    /*
     * Mapping the user stack.
     *
     * In the "NOCOW" case, all the pages are pre-allocated.
     * In the default case instead, most of the pages are zero-mapped and so,
     * therefore, allocated on-demand. But, `USER_STACK_ARGS_PAGES` pages are
     * pre-allocated anyway: execve() will write there, where it cannot fail.
     */

    const size_t pre_allocated_pages =
        MMAP_NO_COW ? KRN_USER_STACK_PAGES : USER_STACK_ARGS_PAGES;

    const size_t zero_mapped_pages = KRN_USER_STACK_PAGES - pre_allocated_pages;

    const ulong stack_top = USER_STACK_BEGIN;

    count = map_zero_pages(pinfo->pdir,
                           (void *)stack_top,
                           zero_mapped_pages,
                           PAGING_FL_US | PAGING_FL_RW);

    if (count != zero_mapped_pages) {
        unmap_pages(pinfo->pdir, (void *)stack_top, count, true);
        rc = -ENOMEM;
        goto out;
    }

    for (u32 i = zero_mapped_pages; i < KRN_USER_STACK_PAGES; i++) {
        if ((rc = alloc_and_map_stack_page(pinfo->pdir, (void *)stack_top, i)))
            goto out;
    }

    /* Record the stack and the (initially empty) brk heap as base mappings */
    rc = add_base_mapping(pinfo,
                          USER_MAPPING_STACK,
                          stack_top,
                          KRN_USER_STACK_PAGES * PAGE_SIZE,
                          PROT_READ | PROT_WRITE);
    if (rc < 0)
        goto out;

    rc = add_base_mapping(pinfo,
                          USER_MAPPING_HEAP,
                          brk,
                          0,
                          PROT_READ | PROT_WRITE);
    if (rc < 0)
        goto out;

    /*
     * The kernel's vdso-like page (sysenter return path + signal trampolines)
     * is mapped read-only into every process through the shared kernel page
     * tables; record it too, so the mappings list covers 100% of the
     * user-accessible address space.
     */
    rc = add_base_mapping(pinfo,
                          USER_MAPPING_VDSO,
                          USER_VDSO_VADDR,
                          PAGE_SIZE,
                          PROT_READ | PROT_EXEC);
    if (rc < 0)
        goto out;

    // Finally setting the output-params.

    pinfo->stack = (void *) USERMODE_STACK_MAX;
    pinfo->entry = (void *) eh.header->e_entry;

out:
    free_elf_headers(&eh);

no_headers:
    if (UNLIKELY(rc != 0))
        free_elf_program(pinfo);

    vfs_close(elf_h);
    return rc;
}

/*
 * The entry `i` of the kernel's own symbol table, or NULL after the last one.
 *
 * symtab_buf is an array with room for more symbols than the kernel has: the
 * build fills the first part of it and the rest is zero. So, the table ends at
 * the first entry that is all zero, other than the entry 0: that is the null
 * symbol which every ELF symbol table begins with.
 */
static ALWAYS_INLINE My_Elf_Sym *get_kernel_symbol(ulong i)
{
    My_Elf_Sym *const s = (My_Elf_Sym *)TO_PTR(symtab_buf) + i;

    if (i == SYMTAB_MAX_SIZE / sizeof(My_Elf_Sym))
        return NULL;

    if (!s->st_name && !s->st_info && !s->st_other && !s->st_shndx &&
        !s->st_value && !s->st_size && i > 0)
    {
        return NULL;
    }

    return s;
}

const char *find_sym_at_addr(ulong vaddr, long *offset, u32 *sym_size)
{
    My_Elf_Sym *s;

    if (!KRN_SYMBOLS)
        return NULL;

    for (ulong i = 0; (s = get_kernel_symbol(i)); i++) {

        if (IN_RANGE(vaddr, s->st_value, s->st_value + s->st_size)) {

            if (offset)
                *offset = (long)(vaddr - s->st_value);

            if (sym_size)
                *sym_size = (u32) s->st_size;

            return strtab_buf + s->st_name;
        }
    }

    return NULL;
}

ulong find_addr_of_symbol(const char *searched_sym)
{
    My_Elf_Sym *s;

    if (!KRN_SYMBOLS)
        return 0;

    for (ulong i = 0; (s = get_kernel_symbol(i)); i++) {
        if (!strcmp(strtab_buf + s->st_name, searched_sym))
            return s->st_value;
    }

    return 0;
}

int foreach_symbol(int (*cb)(struct elf_symbol_info *, void *), void *arg)
{
    My_Elf_Sym *s;
    int ret = 0;

    if (!KRN_SYMBOLS)
        return 0;

    for (ulong i = 0; (s = get_kernel_symbol(i)); i++) {

        struct elf_symbol_info info = {
            .vaddr = TO_PTR(s->st_value),
            .size = (u32) s->st_size,
            .name = strtab_buf + s->st_name,
        };

        if ((ret = cb(&info, arg)))
            break;
    }

    return ret;
}

static void
find_sym_at_addr_no_ret(ulong vaddr,
                        long *offset,
                        u32 *sym_size,
                        const char **sym_name_ref)
{
    *sym_name_ref = find_sym_at_addr(vaddr, offset, sym_size);
}

const char *
find_sym_at_addr_safe(ulong vaddr, long *offset, u32 *sym_size)
{
    const char *sym_name = NULL;
    fault_resumable_call(ALL_FAULTS_MASK, &find_sym_at_addr_no_ret, 4,
                         vaddr, offset, sym_size, &sym_name);

    return sym_name;
}

static void
run_ctors(const kimg_ctor *begin, const kimg_ctor *end)
{
    for (const kimg_ctor *p = begin; p < end; p++)
        (*p)();
}

void call_kernel_global_ctors(void)
{
    run_ctors(kimg_ctors_start, kimg_ctors_end);
    run_ctors(kimg_init_array_start, kimg_init_array_end);
}
