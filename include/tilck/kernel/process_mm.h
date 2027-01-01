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
    USER_MAPPING_HEAP,      /* brk() heap; its `len` tracks pi->brk           */
    USER_MAPPING_VDSO,      /* kernel's vdso-like page (read-only, exec)      */
};

struct user_mapping {

    struct list_node pi_node;
    struct list_node inode_node;
    struct process *pi;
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

    struct kmalloc_heap *mmap_heap;
    size_t mmap_heap_size;
    struct list mappings;
    struct user_mapping *brk_region;   /* the USER_MAPPING_HEAP entry (brk) */

    /*
     * The two locks of an address space. They are here and not in struct
     * process, as a vforked child is another process in the same address space:
     * it has this very same object.
     *
     * layout_lock is for who changes the address space: brk(), mmap(), munmap()
     * and fork(), which has to copy it. It makes them happen one at a time, for
     * all their length, and they can be preempted while they hold it. It guards
     * the mmap heap and the break, which nobody else uses. execve() and the end
     * of a process do not acquire it: they are the last users of the address
     * space that they throw away.
     *
     * aspace_lock is for one step of such a change: one page mapped, or one
     * mapping added to the list. It guards the list of the mappings and the
     * pages that they map from who cannot wait: the handler of the page
     * faults. Who has layout_lock acquires it inside; who cannot wait, or is
     * the last user of the address space, acquires it alone.
     *
     * NOTE: for the moment, some of the code does not acquire aspace_lock and
     * has just the preemption disabled, for more than one step: munmap(),
     * fork(), execve() and the page fault handler. A file system changes the
     * pages of a mapped file in every address space that maps it, with its own
     * lock: see ramfs_show_new_block().
     */
    struct kmutex layout_lock;
    struct preempt_lock aspace_lock;
};

struct user_mapping *
new_user_mapping(struct mappings_info *mi,
                 enum user_mapping_type type,
                 struct process *pi,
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
int user_prepare_range(void *vaddr, size_t len, bool write);
void remove_all_file_mappings(struct process *pi);
void unmap_all_file_mappings(struct process *pi);
struct mappings_info *
duplicate_mappings_info(struct process *new_pi, struct mappings_info *mi);
struct mappings_info *alloc_mappings_info(void);
void free_mappings_info(struct mappings_info *mi);


/* Internal functions */
bool user_valloc_and_map(ulong user_vaddr, size_t page_count);
void user_vfree_and_unmap(ulong user_vaddr, size_t page_count);
void user_unmap_zero_page(ulong user_vaddr, size_t page_count);
bool user_map_zero_page(ulong user_vaddr, size_t page_count);
int generic_fs_munmap(struct user_mapping *um, void *vaddrp, size_t len);

/* Special one-time funcs */
void set_kernel_process_pdir(pdir_t *pdir);
