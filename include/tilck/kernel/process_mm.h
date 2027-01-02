/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck/common/basic_defs.h>
#include <tilck/kernel/fs/vfs_base.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/list.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/sync.h>

enum user_mapping_type {

    USER_MAPPING_NONE  = 0,
    USER_MAPPING_MMAP,      /* mmap()ed region; lives in the mmap_heap        */
    USER_MAPPING_PROG,      /* ELF PT_LOAD segment (text/rodata/data+bss)     */
    USER_MAPPING_STACK,     /* main-thread user stack                         */
    USER_MAPPING_HEAP,      /* brk() heap: see mappings_info.brk_region       */
    USER_MAPPING_VDSO,      /* kernel's vdso-like page (read-only, exec)      */
};

struct user_mapping {

    struct list_node pi_node;
    struct list_node inode_node;
    struct mappings_info *mi;      /* the address space that it's in */

    fs_handle h;            /* with a reference to it. NULL if it has no file */
    size_t len;
    size_t off;

    union {
        void *vaddrp;
        ulong vaddr;
    };

    int prot;
    enum user_mapping_type type;

};

struct mappings_info {

    /*
     * The page directory of this address space: it's given to the constructor,
     * and it never changes. Who has just a mapping, as a file that changes its
     * pages, finds it here.
     *
     * NOTE: this object is not its owner, and does not destroy it. The owner is
     * the process, with `pi->pdir`: it's the same one, where the scheduler can
     * find it at once. They are set together, when a process gets its address
     * space: see allocate_new_process() and setup_process(). Until then, the
     * owner is who creates the two, as load_elf_program().
     */
    pdir_t *pdir;

    /*
     * A reference to the open file of the program that runs here, or NULL. That
     * open file has the lock of the file. So, as long as the address space is
     * there, nobody can write to the file, and if its last name is removed, the
     * file is still there for the program. The mappings of its segments have
     * their own references, but there might be none of them: a segment can be
     * just a copy of a part of the file. See load_elf_program().
     */
    fs_handle exe;

    struct kmalloc_heap *mmap_heap;
    size_t mmap_heap_size;
    struct list mappings;

    /*
     * The mapping of the heap, the only one of the type USER_MAPPING_HEAP. It
     * begins where the program ends, and that never changes. Its end is the
     * break: brk() moves it. There's no other copy of the break, as it belongs
     * to the address space: a vforked child that moves it does that for its
     * parent too.
     */
    struct user_mapping *brk_region;

    /*
     * The two locks of an address space. They are here and not in struct
     * process, as a vforked child is another process in the same address space:
     * it has this very same object.
     *
     * layout_lock is for who changes the address space: brk(), mmap(), munmap()
     * and fork(), which has to copy it. It makes them happen one at a time, for
     * all their length, and its owner can be preempted. It guards the list of
     * the mappings, the mmap heap and the break. Who looks for a mapping needs
     * it too, until it has finished with that: it's a page fault that a file
     * has to handle, which comes from user mode and can wait, or a system call
     * that does the same before it copies something. See user_load_file_page().
     *
     * execve() and the end of a process do not acquire it: they are the last
     * users of the address space that they throw away. A vforked child gives it
     * back to its parent, which sleeps until then.
     *
     * aspace_lock is for one step of such a change: one page mapped, or the
     * bounds of one mapping. It guards the pages of the address space, also
     * from the other processes: a file changes its pages in every address space
     * that maps it. That's why it comes after the locks of the file. It's for
     * the pages of a new mapping too, even if nobody else can find it yet: they
     * can be in the same page table as others, which a fault can replace.
     *
     * The fault of a page to copy on write acquires neither of them. It comes
     * from anywhere in the kernel, where nobody can wait, and not always in the
     * address space of the current process: see switch_to_task() and execve().
     * All of it runs with the preemption disabled, and so between two steps of
     * the others. It looks at the page tables, never at the mappings.
     *
     * NOTE: for the moment, some of the code does not acquire aspace_lock and
     * has just the preemption disabled, for more than one step: fork(),
     * execve() and the end of a process.
     */
    struct kmutex layout_lock;
    struct preempt_lock aspace_lock;
};

struct user_mapping *
new_user_mapping(struct mappings_info *mi,
                 enum user_mapping_type type,
                 fs_handle h,
                 void *v,
                 size_t ln,
                 size_t off,
                 int prot);
struct user_mapping *
process_add_user_mapping(fs_handle h, void *v, size_t ln, size_t off, int prot);
void process_remove_user_mapping(struct user_mapping *um);
void free_user_mapping(struct user_mapping *um);
void free_user_mappings(struct list *mappings);
void remove_all_user_mappings(struct process *pi);
struct user_mapping *process_get_user_mapping(void *vaddr);
int user_load_file_page(ulong vaddr, bool write);
int user_prepare_range(void *vaddr, size_t len, bool write);
void remove_all_file_mappings(struct mappings_info *mi);
void unmap_all_file_mappings(struct mappings_info *mi);
struct mappings_info *
duplicate_mappings_info(struct mappings_info *mi, pdir_t *new_pdir);
struct mappings_info *alloc_mappings_info(pdir_t *pdir);
void free_mappings_info(struct mappings_info *mi);
void destroy_address_space(struct mappings_info *mi);
void mappings_info_close_exe(struct mappings_info *mi);


/* Internal functions */
bool user_valloc_and_map(ulong user_vaddr, size_t page_count);
void user_vfree_and_unmap(ulong user_vaddr, size_t page_count);
void user_unmap_zero_page(ulong user_vaddr, size_t page_count);
bool user_map_zero_page(ulong user_vaddr, size_t page_count);
int generic_fs_munmap(struct user_mapping *um, void *vaddrp, size_t len);

size_t
user_map_file_pages(struct user_mapping *um,
                    pdir_t *pdir,
                    ulong vaddr,
                    ulong paddr,
                    size_t page_count,
                    u32 pg_flags);

void
user_unmap_file_pages(struct user_mapping *um,
                      pdir_t *pdir,
                      ulong vaddr,
                      size_t page_count);

/* Special one-time funcs */
void set_kernel_process_pdir(pdir_t *pdir);
