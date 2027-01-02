/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_mm.h>

#include <tilck/kernel/process_mm.h>
#include <tilck/kernel/pageframe.h>
#include <tilck/kernel/process.h>
#include <tilck/kernel/paging_hw.h>
#include <tilck/kernel/user.h>
#include <tilck/kernel/errno.h>

#include <sys/mman.h>      // system header

/*
 * Creates a mapping and adds it to the address space `mi`. If it's the one of a
 * file, `h` is not NULL and the mapping takes a reference to it: so, it works
 * until it's removed, no matter if the descriptor gets closed before that.
 */
struct user_mapping *
new_user_mapping(struct mappings_info *mi,
                 enum user_mapping_type type,
                 fs_handle h,
                 void *vaddr,
                 size_t len,
                 size_t off,
                 int prot)
{
    struct user_mapping *um;

    ASSERT((len & OFFSET_IN_PAGE_MASK) == 0);

    if (!(um = kzalloc_obj(struct user_mapping)))
        return NULL;

    list_node_init(&um->pi_node);
    list_node_init(&um->inode_node);

    um->type = type;
    um->mi = mi;
    um->h = h;
    um->len = len;
    um->vaddrp = vaddr;
    um->off = off;
    um->prot = prot;

    if (h)
        vfs_retain_handle(h);

    list_add_tail(&mi->mappings, &um->pi_node);
    return um;
}

struct user_mapping *
process_add_user_mapping(fs_handle h,
                         void *vaddr,
                         size_t len,
                         size_t off,
                         int prot)
{
    struct process *pi = get_curr_proc();

    ASSERT(pi->mi);
    ASSERT(kmutex_is_curr_task_holding_lock(&pi->mi->layout_lock));
    ASSERT(!process_get_user_mapping(vaddr));

    return new_user_mapping(pi->mi, USER_MAPPING_MMAP,
                            h, vaddr, len, off, prot);
}

/*
 * Takes a mapping away from its file and from its process, when its pages are
 * not there anymore. Nobody else can find it after that: the caller has to free
 * it, with the preemption enabled. It has layout_lock, or it's the last user of
 * the address space.
 */
void process_remove_user_mapping(struct user_mapping *um)
{
    if (um->h)
        vfs_unregister_mapping(um);

    list_remove(&um->pi_node);
}

/*
 * Frees a mapping that is in no list, and gives back its reference to the open
 * file. If that was the last one, the file is closed here, and that can sleep:
 * vfs_close() checks that the preemption is enabled then.
 */
void free_user_mapping(struct user_mapping *um)
{
    if (um->h)
        vfs_close(um->h);

    kfree_obj(um, struct user_mapping);
}

/* Frees all the mappings in a list of the caller, linked by their `pi_node` */
void free_user_mappings(struct list *mappings)
{
    struct user_mapping *um, *tmp;

    list_for_each(um, tmp, mappings, pi_node) {
        list_remove(&um->pi_node);
        free_user_mapping(um);
    }
}

struct user_mapping *process_get_user_mapping(void *vaddrp)
{
    struct user_mapping *pos;
    const ulong vaddr = (ulong)vaddrp;
    struct process *pi = get_curr_proc();

    ASSERT(pi->mi);
    ASSERT(kmutex_is_curr_task_holding_lock(&pi->mi->layout_lock));

    /*
     * The list contains the process' base regions (program segments, stack,
     * heap) plus any mmap()ed region. It is supposed to be *short*, so a linear
     * scan is acceptable. If it ever grows large, switch to a BST here.
     */

    list_for_each_ro(pos, &pi->mi->mappings, pi_node) {

        if (IN_RANGE(vaddr, pos->vaddr, pos->vaddr + pos->len))
            return pos;
    }

    return NULL;
}

/*
 * Makes the page at `vaddr` usable for an access of the current process, which
 * is a write if `write` is true, through the file that is mapped there: for a
 * page fault in user mode, and for a copy of the kernel before it starts, see
 * user_prepare_range().
 *
 * It can wait, for who is changing the address space and for the file. So, it's
 * called with no lock held, and since the access that faulted everything might
 * have changed: the mapping is looked up here, and the file looks at the page.
 * Nobody can take the mapping away while the file works on it.
 *
 * Returns 0 if the page is usable now, -EFAULT if no file is mapped there for
 * that access, -ENXIO if the file has nothing there, and -ENOMEM.
 */
int user_load_file_page(ulong vaddr, bool write)
{
    struct mappings_info *const mi = get_curr_proc()->mi;
    struct user_mapping *um;
    int rc = -EFAULT;

    ASSERT(is_preemption_enabled());

    kmutex_lock(&mi->layout_lock);
    {
        um = process_get_user_mapping(TO_PTR(vaddr));

        /*
         * The data of the program, its stack, its heap and the anonymous memory
         * have no file: all their pages are mapped since the beginning.
         */
        if (um && um->h && ((um->prot & PROT_WRITE) || !write)) {

            /*
             * The file is going to change a page there. If no file has mapped
             * one in that page table before, the table might be shared.
             */
            rc = make_ptables_private(get_curr_pdir(), TO_PTR(vaddr), 1);

            if (!rc)
                rc = vfs_handle_fault(um, TO_PTR(vaddr), write);
        }
    }
    kmutex_unlock(&mi->layout_lock);
    return rc;
}

/*
 * Makes [vaddr, vaddr + len) of the current process ready for a copy by the
 * kernel that reads it, or that writes it if `write` is true. Called before a
 * transfer starts and before any lock is taken, so that a bad address fails
 * the transfer before anything has changed and the copy itself never needs to
 * enter a file system: a user copy never does (see handle_fault()).
 *
 * Each page must be present and usable for the access, or a page of a file
 * mapping that the fault function of the file makes usable here: an absent
 * page, which it populates, or, for a write, a page there read-only, as a
 * file may show a page until its first write. Anything else is -EFAULT: any
 * other present read-only page fails a write here as the copy would fail it.
 * That can wait: see user_load_file_page().
 * A copy-on-write page is fine: the fault handler copies it during the copy,
 * and only if the copy reaches it. The common case, a present page usable for
 * the access, costs one page-table lookup and no mapping lookup.
 */
int user_prepare_range(void *vaddrp, size_t len, bool write)
{
    struct mappings_info *const mi = get_curr_proc()->mi;
    pdir_t *pdir = get_curr_pdir();
    const ulong begin = (ulong)vaddrp;
    const ulong end = begin + len;
    int rc;

    if (user_out_of_range(vaddrp, len))
        return -EFAULT;

    for (ulong va = begin & PAGE_MASK; va < end; va += PAGE_SIZE) {

        enum page_state state;

        preempt_lock_acquire(&mi->aspace_lock);
        {
            state = get_page_state(pdir, TO_PTR(va));
        }
        preempt_lock_release(&mi->aspace_lock);

        if (state == PAGE_STATE_RW || state == PAGE_STATE_COW)
            continue;

        if (state == PAGE_STATE_RO && !write)
            continue;

        if ((rc = user_load_file_page(va, write)))
            return rc == -ENOMEM ? rc : -EFAULT;
    }

    return 0;
}

/*
 * The files must not reach this address space anymore, because it's going away:
 * un-maps their pages, and takes the mappings away from the files. They are
 * still in the list of `mi`, with their references to the files.
 *
 * A file changes the pages of its mappings, as long as it knows them. So, a
 * mapping leaves its file when none of its pages is mapped anymore: otherwise,
 * the file could free one that is still mapped. With that order, this can be
 * preempted anywhere.
 *
 * The file of the program is different: nobody can write to it nor truncate it,
 * until the reference in `mi->exe` goes away, and that's the last thing that
 * happens to an address space. No page can leave that file before. So its pages
 * can stay here for pdir_destroy(), which looks at each page anyway: every
 * process maps the ones of its program, and to un-map them one by one would be
 * a good part of the cost of a fork() with the end of the child.
 */
static void
unmap_all_file_mappings(struct mappings_info *mi)
{
    struct user_mapping *um;

    list_for_each_ro(um, &mi->mappings, pi_node) {

        if (!um->h)
            continue;

        if (um->h != mi->exe)
            vfs_munmap(um, um->vaddrp, um->len);

        vfs_unregister_mapping(um);
    }
}

struct mappings_info *alloc_mappings_info(pdir_t *pdir)
{
    struct mappings_info *mi;

    if (!(mi = kalloc_obj(struct mappings_info)))
        return NULL;

    list_init(&mi->mappings);
    kmutex_init(&mi->layout_lock, 0, LRANK_ASPACE_LAYOUT);
    preempt_lock_init(&mi->aspace_lock, LRANK_ASPACE);
    mi->pdir = pdir;
    mi->exe = NULL;
    mi->mmap_heap = NULL;
    mi->mmap_heap_size = 0;
    mi->brk_region = NULL;
    return mi;
}

/*
 * Gives back the reference to the file of the program. If that was the last
 * one, the file is closed here: see free_user_mapping().
 */
static void
mappings_info_close_exe(struct mappings_info *mi)
{
    if (mi->exe) {
        vfs_close(mi->exe);
        mi->exe = NULL;
    }
}

/*
 * Frees all of it, with the mappings that are still there and the reference to
 * the file of the program. Those might have the last reference to their file:
 * so, the preemption has to be enabled.
 */
void free_mappings_info(struct mappings_info *mi)
{
    struct user_mapping *um;

    if (mi->mmap_heap) {
        kmalloc_destroy_heap(mi->mmap_heap);
        kfree2(mi->mmap_heap, kmalloc_get_heap_struct_size());
    }

    list_for_each_ro(um, &mi->mappings, pi_node) {
        if (um->h)
            vfs_unregister_mapping(um);
    }

    free_user_mappings(&mi->mappings);
    mappings_info_close_exe(mi);
    kmutex_destroy(&mi->layout_lock);
    kfree_obj(mi, struct mappings_info);
}

/*
 * Frees a whole address space, that no task is in and no CPU has loaded: its
 * mappings, its pages, its page directory and `mi` itself.
 *
 * It lasts as long as the address space is large, and it closes the files that
 * nobody else has open. So, the preemption is enabled and it can be preempted
 * anywhere: the other tasks can find the address space only from the files that
 * it maps. It allocates nothing and cannot fail: a program that is gone is not
 * there to get an error.
 *
 * The order matters: the files are closed when none of their pages is mapped
 * anymore.
 */
void destroy_address_space(struct mappings_info *mi)
{
    ASSERT(is_preemption_enabled());

    unmap_all_file_mappings(mi);
    pdir_destroy(mi->pdir);
    free_mappings_info(mi);
}

/* The mappings of `mi`, for `new_mi`. No page is mapped yet: see below */
static int
duplicate_mappings(struct mappings_info *new_mi, struct mappings_info *mi)
{
    struct user_mapping *um, *um2;
    int rc;

    if (mi->exe) {
        vfs_retain_handle(mi->exe);
        new_mi->exe = mi->exe;
    }

    if (mi->mmap_heap) {

        if (!(new_mi->mmap_heap = kmalloc_heap_dup(mi->mmap_heap)))
            return -ENOMEM;

        new_mi->mmap_heap_size = mi->mmap_heap_size;
    }

    list_for_each_ro(um, &mi->mappings, pi_node) {

        um2 = new_user_mapping(new_mi, um->type,
                               um->h, um->vaddrp, um->len, um->off, um->prot);

        if (!um2)
            return -ENOMEM;

        /* Keep the shortcut to the heap's mapping pointing at our copy */
        if (um2->type == USER_MAPPING_HEAP)
            new_mi->brk_region = um2;

        /* Just registers it with its file, if the file wants it */
        if (um2->h) {
            if ((rc = vfs_mmap(um2, new_mi->pdir, VFS_MM_DONT_MMAP)))
                return rc;
        }
    }

    return 0;
}

/* The pages of `mi`, for `new_mi`. The preemption is disabled for one step */
static int
duplicate_pages(struct mappings_info *new_mi, struct mappings_info *mi)
{
    ulong vaddr = 0;
    int rc = 0;

    while (!rc && vaddr != USERMODE_VADDR_END) {

        preempt_lock_acquire(&mi->aspace_lock);
        preempt_lock_acquire(&new_mi->aspace_lock);
        {
            rc = FORK_NO_COW
                ? pdir_deep_clone_step(new_mi->pdir, mi->pdir, &vaddr)
                : pdir_clone_step(new_mi->pdir, mi->pdir, &vaddr);
        }
        preempt_lock_release(&new_mi->aspace_lock);
        preempt_lock_release(&mi->aspace_lock);
    }

    return rc;
}

/*
 * A copy of the address space `mi` for the child of a fork(), or NULL if there
 * is no memory. The caller has the layout_lock of `mi`: so, its mappings don't
 * change. It lasts as long as the address space is large, and it can be
 * preempted anywhere.
 *
 * The others can change a file that is mapped here, and then the file changes
 * the pages of all its mappings, in a single step. So, the order matters: each
 * mapping of the copy registers with its file before any page is copied. Then,
 * if a page of the copy is not there yet, the file finds nothing to change, and
 * later we copy what the original has by then. If it's there, the file changes
 * it as the one of the original. With the other order, the file could free a
 * page that the copy still maps.
 */
struct mappings_info *duplicate_address_space(struct mappings_info *mi)
{
    struct mappings_info *new_mi;
    pdir_t *pdir;

    ASSERT(is_preemption_enabled());
    ASSERT(kmutex_is_curr_task_holding_lock(&mi->layout_lock));

    /* The one of the kernel has no user space */
    if (!(pdir = pdir_clone(get_kernel_pdir())))
        return NULL;

    if (!(new_mi = alloc_mappings_info(pdir))) {
        pdir_destroy(pdir);
        return NULL;
    }

    preempt_lock_init(&new_mi->aspace_lock, LRANK_ASPACE_NEW);

    if (duplicate_mappings(new_mi, mi) || duplicate_pages(new_mi, mi)) {
        destroy_address_space(new_mi);
        return NULL;
    }

    /* Nobody has it now: who has it cannot be preempted */
    preempt_lock_init(&new_mi->aspace_lock, LRANK_ASPACE);
    return new_mi;
}

void user_vfree_and_unmap(ulong user_vaddr, size_t page_count)
{
    ulong va = user_vaddr;
    pdir_t *pdir = get_curr_pdir();

    for (size_t i = 0; i < page_count; i++, va += PAGE_SIZE) {

        if (!is_mapped(pdir, (void *)va))
            continue;

        unmap_page(pdir, (void *)va, true);
    }
}

bool user_valloc_and_map_slow(ulong user_vaddr, size_t page_count)
{
    void *kernel_vaddr;
    ulong pa, va = user_vaddr;
    pdir_t *pdir = get_curr_pdir();

    for (size_t i = 0; i < page_count; i++, va += PAGE_SIZE) {

        if (is_mapped(pdir, (void *)va)) {
            user_vfree_and_unmap(user_vaddr, i);
            return false;
        }

        if (!(kernel_vaddr = kmalloc(PAGE_SIZE))) {
            user_vfree_and_unmap(user_vaddr, i);
            return false;
        }

        pa = LIN_VA_TO_PA(kernel_vaddr);

        if (map_page(pdir, (void *)va, pa, PAGING_FL_RWUS) != 0) {
            kfree2(kernel_vaddr, PAGE_SIZE);
            user_vfree_and_unmap(user_vaddr, i);
            return false;
        }

        pf_set_kind(pa, PF_USER);
    }

    return true;
}

bool user_valloc_and_map(ulong user_vaddr, size_t page_count)
{
    size_t count;
    size_t size = (size_t)page_count << PAGE_SHIFT;
    pdir_t *pdir = get_curr_pdir();

    void *kernel_vaddr =
        general_kmalloc(&size, KMALLOC_FL_MULTI_STEP | PAGE_SIZE);

    if (!kernel_vaddr)
        return user_valloc_and_map_slow(user_vaddr, page_count);

    ASSERT(size == (size_t)page_count << PAGE_SHIFT);

    count = map_pages(pdir,
                      (void *)user_vaddr,
                      LIN_VA_TO_PA(kernel_vaddr),
                      page_count,
                      PAGING_FL_US | PAGING_FL_RW);

    if (count != page_count) {
        unmap_pages(pdir, (void *)user_vaddr, count, false);
        general_kfree(kernel_vaddr,
                      &size,
                      KFREE_FL_ALLOW_SPLIT | KFREE_FL_MULTI_STEP);
        return false;
    }

    for (size_t off = 0; off < size; off += PAGE_SIZE)
        pf_set_kind(LIN_VA_TO_PA(kernel_vaddr) + off, PF_USER);

    return true;
}

void user_unmap_zero_page(ulong user_vaddr, size_t page_count)
{
    pdir_t *pdir = get_curr_pdir();
    unmap_pages(pdir, (void *)user_vaddr, page_count, true);
}

bool user_map_zero_page(ulong user_vaddr, size_t page_count)
{
    size_t count = map_zero_pages(get_curr_pdir(),
                                  (void *)user_vaddr,
                                  page_count,
                                  PAGING_FL_US | PAGING_FL_RW);

    if (count != page_count) {
        user_unmap_zero_page(user_vaddr, count);
        return false;
    }

    return true;
}

/*
 * For the mmap() of a file that is one piece of physical memory, or some of
 * them: maps the `page_count` pages that begin at `paddr`. `pdir` is the page
 * directory of the address space that `um` is in.
 *
 * Each page is mapped in one step, with the lock of that address space. Between
 * two of them anybody can run, also another thread that copies on write a page
 * of the same page table: see make_ptable_private().
 *
 * Returns how many pages it has mapped: less than `page_count` if there is no
 * memory for a page table, or if something is mapped there already.
 */
size_t
user_map_file_pages(struct user_mapping *um,
                    pdir_t *pdir,
                    ulong vaddr,
                    ulong paddr,
                    size_t page_count,
                    u32 pg_flags)
{
    int rc;

    for (size_t i = 0; i < page_count; i++) {

        const size_t off = i << PAGE_SHIFT;

        preempt_lock_acquire(&um->mi->aspace_lock);
        {
            rc = map_page(pdir, TO_PTR(vaddr + off), paddr + off, pg_flags);
        }
        preempt_lock_release(&um->mi->aspace_lock);

        if (rc)
            return i;
    }

    return page_count;
}

/* The opposite, for any file. The pages that are not mapped are skipped */
void
user_unmap_file_pages(struct user_mapping *um,
                      pdir_t *pdir,
                      ulong vaddr,
                      size_t page_count)
{
    for (size_t i = 0; i < page_count; i++) {

        void *const va = TO_PTR(vaddr + (i << PAGE_SHIFT));

        preempt_lock_acquire(&um->mi->aspace_lock);
        {
            unmap_page_permissive(pdir, va, false);
        }
        preempt_lock_release(&um->mi->aspace_lock);
    }
}

int generic_fs_munmap(struct user_mapping *um, void *vaddrp, size_t len)
{
    ASSERT(IS_PAGE_ALIGNED(len));

    user_unmap_file_pages(um, um->mi->pdir, (ulong)vaddrp, len >> PAGE_SHIFT);
    return 0;
}
