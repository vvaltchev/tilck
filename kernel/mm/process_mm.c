/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck_gen_headers/config_mm.h>

#include <tilck/common/basic_defs.h>
#include <tilck/common/string_util.h>
#include <tilck/common/utils.h>

#include <tilck/kernel/process.h>
#include <tilck/kernel/process_mm.h>
#include <tilck/kernel/pageframe.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/errno.h>
#include <tilck/kernel/fs/devfs.h>
#include <tilck/kernel/syscalls.h>

#include <sys/mman.h>      // system header

/*
 * The end of a mapping, as an offset in its file, cannot be bigger than this:
 * the offset of a mapping is a size_t, while the one in a file is an offt, and
 * the file systems convert the first to the second.
 */
#define MMAP_MAX_FILE_END        ((size_t)MIN((u64)SIZE_MAX, (u64)OFFT_MAX))

char page_size_buf[PAGE_SIZE] ALIGNED_AT(PAGE_SIZE);

/*
 * The break of a process
 * ------------------------
 *
 * brk() moves it with layout_lock held, so nobody else changes the address
 * space meanwhile, and it disables the preemption just for one page at a time,
 * with aspace_lock: see struct mappings_info. Between two pages, anybody can
 * run. The pages between the old break and the new one are of nobody else:
 * only brk() maps and un-maps them.
 */

/* The break is the end of the region of the heap */
static void *
brk_get(struct mappings_info *mi)
{
    struct user_mapping *const br = mi->brk_region;

    ASSERT(br != NULL);
    return br->vaddrp + br->len;
}

static void
brk_set(struct mappings_info *mi, void *brk)
{
    struct user_mapping *const br = mi->brk_region;

    ASSERT(br != NULL);

    preempt_lock_acquire(&mi->aspace_lock);
    {
        br->len = (ulong)brk - br->vaddr;
    }
    preempt_lock_release(&mi->aspace_lock);
}

static void
brk_shrink(struct mappings_info *mi, void *new_brk)
{
    void *const old_brk = brk_get(mi);

    /*
     * That can fail, while to un-map a page cannot: it comes first. The page
     * tables remain private until we are done, as only a fork() of this
     * address space can share them again, and it needs our lock.
     */
    if (make_ptables_private(mi->pdir, new_brk, (size_t)(old_brk - new_brk)))
        return; /* out of memory: the break doesn't move */

    /* First the region gets shorter, then the pages that it left go away */
    brk_set(mi, new_brk);

    for (void *p = new_brk; p < old_brk; p += PAGE_SIZE) {

        preempt_lock_acquire(&mi->aspace_lock);
        {
            unmap_page(mi->pdir, p, true);
        }
        preempt_lock_release(&mi->aspace_lock);
    }
}

static void
brk_grow(struct mappings_info *mi, void *new_brk)
{
    void *const old_brk = brk_get(mi);
    void *vaddr, *kernel_vaddr;
    ulong paddr;
    int rc;

    /* Just a look: nobody else maps a page there, see above */
    for (vaddr = old_brk; vaddr < new_brk; vaddr += PAGE_SIZE) {

        if (is_mapped(mi->pdir, vaddr))
            return; // error: vaddr is already mapped!
    }

    /* OK, everything looks good here */

    for (vaddr = old_brk; vaddr < new_brk; vaddr += PAGE_SIZE) {

        if (!(kernel_vaddr = kzmalloc(PAGE_SIZE)))
            break; /* we've allocated as much as possible */

        paddr = LIN_VA_TO_PA(kernel_vaddr);

        preempt_lock_acquire(&mi->aspace_lock);
        {
            rc = map_page(mi->pdir, vaddr, paddr, PAGING_FL_RWUS);

            if (!rc)
                pf_set_kind(paddr, PF_USER);
        }
        preempt_lock_release(&mi->aspace_lock);

        if (rc) {
            kfree2(kernel_vaddr, PAGE_SIZE);
            break;
        }
    }

    /* The region grows when its new pages are there, up to where they are */
    brk_set(mi, vaddr);
}

void *sys_brk(void *new_brk)
{
    struct mappings_info *const mi = get_curr_proc()->mi;
    void *res;

    if (!new_brk)
        return brk_get(mi);

    // TODO: check if Linux accepts non-page aligned addresses.
    // If yes, what to do? how to approx? truncation, round-up/round-down?
    if ((ulong)new_brk & OFFSET_IN_PAGE_MASK)
        return brk_get(mi);

    if (new_brk < mi->brk_region->vaddrp)
        return brk_get(mi); /* before the beginning of the heap */

    if ((ulong)new_brk >= MAX_BRK)
        return brk_get(mi);

    kmutex_lock(&mi->layout_lock);
    {
        if (new_brk < brk_get(mi))
            brk_shrink(mi, new_brk);
        else
            brk_grow(mi, new_brk); /* nothing to do, if it's the same */

        res = brk_get(mi);
    }
    kmutex_unlock(&mi->layout_lock);
    return res;
}

/*
 * The mmap heap of a process
 * ----------------------------
 *
 * It's a kmalloc heap, used just for its bookkeeping: it gives out the
 * addresses of the mappings, in [USER_MMAP_BEGIN, +mmap_heap_size), and takes
 * them back. It never maps nor un-maps a page: mmap() and munmap() do that, as
 * it depends on what is mapped. Therefore, all its allocations are made with
 * KMALLOC_FL_NO_ACTUAL_ALLOC and are freed with KFREE_FL_NO_ACTUAL_FREE.
 */
static int
create_process_mmap_heap(struct process *pi)
{
    struct mappings_info *mi = pi->mi;
    struct kmalloc_heap *mmap_heap;
    bool success;

    ASSERT(mi);
    ASSERT(!mi->mmap_heap);

    if (!(mmap_heap = kzmalloc(kmalloc_get_heap_struct_size())))
        return -ENOMEM;

    mi->mmap_heap = mmap_heap;
    mi->mmap_heap_size = USER_MMAP_MIN_SZ;

    success =
        kmalloc_create_heap(mmap_heap,
                            USER_MMAP_BEGIN,
                            mi->mmap_heap_size,
                            PAGE_SIZE,
                            PAGE_SIZE,            /* alloc block size */
                            false,                /* linear mapping */
                            NULL,                 /* metadata_nodes */
                            NULL,                 /* valloc */
                            NULL);                /* vfree */

    if (!success) {
        kfree2(mi->mmap_heap, kmalloc_get_heap_struct_size());
        mi->mmap_heap = NULL;
        mi->mmap_heap_size = 0;
        return -ENOMEM;
    }

    return 0;
}

/* At most how many addresses go back to the mmap heap in one step */
#define MMAP_FREE_STEP           (64 * PAGE_SIZE)

/*
 * Gives [vaddr, vaddr + len) back to the mmap heap: just the addresses. The
 * caller has layout_lock, which guards the heap, and no page is there anymore.
 *
 * per_heap_kfree() needs the preemption disabled, and it might look at some
 * nodes of the heap's tree for each page: so, it's called for a few at a time.
 */
static void
mmap_free_addresses(struct mappings_info *mi, ulong vaddr, size_t len)
{
    for (size_t off = 0; off < len; off += MMAP_FREE_STEP) {

        size_t step = MIN(MMAP_FREE_STEP, len - off);

        preempt_lock_acquire(&mi->aspace_lock);
        {
            per_heap_kfree(mi->mmap_heap,
                           TO_PTR(vaddr + off),
                           &step,
                           KFREE_FL_ALLOW_SPLIT |
                           KFREE_FL_MULTI_STEP  |
                           KFREE_FL_NO_ACTUAL_FREE);
        }
        preempt_lock_release(&mi->aspace_lock);
    }
}

/*
 * Un-maps the pages of anonymous memory in [vaddr, vaddr + len): each one in a
 * section of its own, as mmap_map_anon_pages() maps them.
 */
static void
mmap_unmap_anon_pages(struct mappings_info *mi, ulong vaddr, size_t len)
{
    for (ulong va = vaddr; va < vaddr + len; va += PAGE_SIZE) {

        preempt_lock_acquire(&mi->aspace_lock);
        {
            if (MMAP_NO_COW)
                user_vfree_and_unmap(va, 1);
            else
                user_unmap_zero_page(va, 1);
        }
        preempt_lock_release(&mi->aspace_lock);
    }
}

/*
 * The pages of an anonymous mapping: all of them show the zero page, and each
 * one is copied at its first write. With MMAP_NO_COW, they are pages of its own
 * from the start.
 *
 * The preemption is disabled for one page at a time: between two pages, anybody
 * can run. If the memory is over, no page is left mapped.
 */
static int
mmap_map_anon_pages(struct mappings_info *mi, struct user_mapping *um)
{
    const ulong end = um->vaddr + um->len;
    bool success = true;
    ulong va;

    for (va = um->vaddr; va < end; va += PAGE_SIZE) {

        preempt_lock_acquire(&mi->aspace_lock);
        {
            if (MMAP_NO_COW)
                success = user_valloc_and_map(va, 1);
            else
                success = user_map_zero_page(va, 1);
        }
        preempt_lock_release(&mi->aspace_lock);

        if (!success)
            break;
    }

    if (success)
        return 0;

    mmap_unmap_anon_pages(mi, um->vaddr, va - um->vaddr);
    return -ENOMEM;
}

/*
 * Takes addresses for `*actual_len_ref` bytes from the mmap heap, which grows
 * if it has to, and creates the mapping for them. No page is mapped here.
 *
 * All of this is guarded by layout_lock, which the caller has. The heap grows
 * with the preemption enabled: its bookkeeping, that has to be copied, is up to
 * 512 KB.
 *
 * NOTE: the preemption is disabled, with aspace_lock, just because
 * per_heap_kmalloc() needs that. It's not for a short time, if the mapping is
 * large: it marks some nodes of the heap's tree for each page that it gives.
 */
static struct user_mapping *
mmap_on_user_heap(struct process *pi,
                  size_t *actual_len_ref,
                  fs_handle handle,
                  size_t off,
                  int prot)
{
    struct mappings_info *const mi = pi->mi;
    struct user_mapping *um = NULL;
    void *res;
    const u32 kmalloc_flags =
        KMALLOC_FL_MULTI_STEP | KMALLOC_FL_NO_ACTUAL_ALLOC | PAGE_SIZE;

    while (true) {

        struct kmalloc_heap *new_heap;
        struct kmalloc_heap *h = mi->mmap_heap;
        size_t heap_sz = mi->mmap_heap_size;

        preempt_lock_acquire(&mi->aspace_lock);
        {
            res = per_heap_kmalloc(h, actual_len_ref, kmalloc_flags);

            if (LIKELY(res != NULL)) {

                /* NOTE: `handle` is NULL for anonymous memory: that's OK */
                um = process_add_user_mapping(handle,
                                              res,
                                              *actual_len_ref,
                                              off,
                                              prot);
            }
        }
        preempt_lock_release(&mi->aspace_lock);

        if (LIKELY(res != NULL)) {

            if (!um) /* no memory for its struct */
                mmap_free_addresses(mi, (ulong)res, *actual_len_ref);

            return um;
        }

        if (heap_sz == USER_MMAP_MAX_SZ)
            return NULL; /* cannot expand the heap more than that */

        new_heap = kmalloc_heap_dup_expanded(h, heap_sz * 2);

        if (!new_heap)
            return NULL; /* no enough memory */

        mi->mmap_heap_size = heap_sz * 2;
        mi->mmap_heap = new_heap;
        kmalloc_destroy_heap(h);
        kfree2(h, kmalloc_get_heap_struct_size());
    }
}

/* Can the file be mapped like that? */
static int
mmap_check_file(struct fs_handle_base *handle,
                size_t actual_len,
                int prot,
                size_t pgoffset)
{
    const int fl = vfs_get_fl_flags(handle);

    if ((prot & (PROT_READ | PROT_WRITE)) == 0)
        return -EINVAL; /* nor read nor write prot */

    if ((prot & (PROT_READ | PROT_WRITE)) == PROT_WRITE)
        return -EINVAL; /* disallow write-only mappings */

    /*
     * A file mapping needs the descriptor open for reading, whatever its
     * protection, and a writable one (always shared) for writing too.
     */
    if ((fl & O_ACCMODE) == O_WRONLY)
        return -EACCES;

    if ((prot & PROT_WRITE) && (fl & O_ACCMODE) != O_RDWR)
        return -EACCES;

    if (pgoffset > (MMAP_MAX_FILE_END - actual_len) >> PAGE_SHIFT)
        return -EOVERFLOW;

    return 0;
}

/* The caller has layout_lock, and has checked the file */
static long
do_mmap_int(struct fs_handle_base *handle,
            size_t len,
            int prot,
            size_t pgoffset)
{
    size_t actual_len = pow2_round_up_at(len, PAGE_SIZE);
    int rc;
    struct user_mapping *um = NULL;
    struct process *pi = get_curr_proc();
    struct mappings_info *const mi = pi->mi;

    ASSERT(kmutex_is_curr_task_holding_lock(&mi->layout_lock));

    if (!mi->mmap_heap) {
        if ((rc = create_process_mmap_heap(pi)))
            return rc;
    }

    um = mmap_on_user_heap(pi,
                           &actual_len,
                           handle,
                           pgoffset << PAGE_SHIFT,
                           prot);

    if (!um)
        return -ENOMEM;

    ASSERT(actual_len == pow2_round_up_at(len, PAGE_SIZE));

    /*
     * The mapping is there, with its addresses: now, its pages. The ones of
     * anonymous memory are mapped one at a time, each in a section of its own,
     * as ramfs_mmap() does for the ones of a file.
     */
    if (handle)
        rc = vfs_mmap(um, pi->pdir, 0);
    else
        rc = mmap_map_anon_pages(mi, um);

    if (rc) {

        /*
         * The pages could not be mapped: the file refused, or there is no
         * memory. None is mapped now: forget the mapping and its addresses.
         */

        mmap_free_addresses(mi, um->vaddr, actual_len);
        process_remove_user_mapping(um);
        free_user_mapping(um);
        return rc;
    }

    if (!handle) {

        if (MMAP_NO_COW)
            bzero(um->vaddrp, actual_len);

        if (!(prot & PROT_WRITE)) {

            /* The pages were mapped as writable, or CoW */
            for (size_t i = 0; i < actual_len; i += PAGE_SIZE) {

                preempt_lock_acquire(&mi->aspace_lock);
                {
                    set_page_rw(pi->pdir, um->vaddrp + i, false);
                }
                preempt_lock_release(&mi->aspace_lock);
            }
        }
    }

    return (long)um->vaddr;
}

/* Maps the file `handle`, or anonymous memory if that's NULL */
static long
do_mmap(struct fs_handle_base *handle, size_t len, int prot, size_t pgoffset)
{
    struct mappings_info *const mi = get_curr_proc()->mi;
    const size_t actual_len = pow2_round_up_at(len, PAGE_SIZE);
    long rc;

    if (handle) {
        if ((rc = mmap_check_file(handle, actual_len, prot, pgoffset)))
            return rc;
    }

    kmutex_lock(&mi->layout_lock);
    {
        rc = do_mmap_int(handle, len, prot, pgoffset);
    }
    kmutex_unlock(&mi->layout_lock);
    return rc;
}

long
sys_mmap_pgoff(void *addr, size_t len, int prot,
               int flags, int fd, size_t pgoffset)
{
    fs_handle handle;
    long rc;

    if ((flags & MAP_PRIVATE) && (flags & MAP_SHARED))
        return -EINVAL; /* non-sense parameters */

    if (!len)
        return -EINVAL;

    if (addr)
        return -EINVAL; /* addr != NULL not supported */

    if (!(prot & PROT_READ))
        return -EINVAL;

    if (len > USER_MMAP_MAX_SZ)
        return -ENOMEM; /* it never fits, and rounding it up can wrap */

    if (fd == -1) {

        if (!(flags & MAP_ANONYMOUS))
            return -EINVAL;

        /* MAP_SHARED not supported for anonymous mappings */
        if (flags & MAP_SHARED)
            return -EINVAL;

        if (!(flags & MAP_PRIVATE))
            return -EINVAL;

        if (pgoffset != 0)
            return -EINVAL; /* pgoffset != 0 does not make sense here */

        return do_mmap(NULL, len, prot, 0);
    }

    if (!(flags & MAP_SHARED))
        return -EINVAL;

    if (!(handle = get_fs_handle(fd)))
        return -EBADF;

    rc = do_mmap(handle, len, prot, pgoffset);
    put_fs_handle(handle);
    return rc;
}

long sys_mmap(void *addr, size_t len, int prot,
              int flags, int fd, size_t offset)
{
    if (UNLIKELY(offset & (~PAGE_MASK)))
        return -EINVAL;

    return sys_mmap_pgoff(addr, len, prot, flags, fd,
                          offset >> PAGE_SHIFT);
}

/*
 * Gives to a new mapping what `um` has from `vaddr` on, pages included. Returns
 * false if there is no memory for it: then, nothing has changed.
 */
static bool
split_user_mapping(struct process *pi, struct user_mapping *um, ulong vaddr)
{
    struct mappings_info *const mi = pi->mi;
    const size_t first_len = vaddr - um->vaddr;
    struct user_mapping *um2;
    int rc;

    um2 = new_user_mapping(mi,
                           um->type,
                           um->h,
                           TO_PTR(vaddr),
                           um->len - first_len,
                           um->off + first_len,
                           um->prot);
    if (!um2)
        return false;

    if (um->h) {

        /* Just registers it with its file, if the file wants it */
        rc = vfs_mmap(um2, pi->pdir, VFS_MM_DONT_MMAP);
        VERIFY(rc == 0);
    }

    /*
     * The file knows both, now. Until `um` gets shorter, it finds the pages of
     * `um2` twice: that's fine, as what it does to a page the first time leaves
     * nothing to do for the second one. It must not miss any.
     */
    preempt_lock_acquire(&mi->aspace_lock);
    {
        um->len = first_len;
    }
    preempt_lock_release(&mi->aspace_lock);
    return true;
}

/*
 * Un-maps [vaddr, vaddr + len), which must be inside the mapping `um`. It can
 * fail (-ENOMEM) only when the range is strictly inside `um`, as `um` has to
 * be split in two; in that case, nothing has changed. If the range is all of
 * `um`, that is moved to the list `removed`: see munmap_int().
 *
 * The preemption is disabled for one page at a time. So, another process can
 * change the file in the middle, and then the file has to find each page of it
 * that is still mapped: that's why the pages go away first, and only then the
 * mapping gets shorter. Nobody maps other pages there in the meanwhile: a page
 * fault needs layout_lock, and a file changes only the pages that it finds.
 */
static int
munmap_mapping_part(struct process *pi,
                    struct user_mapping *um,
                    ulong vaddr,
                    size_t len,
                    struct list *removed)
{
    struct mappings_info *const mi = pi->mi;
    const ulong vend = vaddr + len;
    int rc;

    ASSERT(um->type == USER_MAPPING_MMAP);
    ASSERT(um->vaddr <= vaddr && vend <= um->vaddr + um->len);

    if (um->vaddr < vaddr && vend < um->vaddr + um->len) {
        if (!split_user_mapping(pi, um, vend))
            return -ENOMEM; /* Linux is allowed to do that, too */
    }

    /* From here on, the range is at the beginning or at the end of `um` */
    if (um->h) {

        /* A file that has mmap() must have munmap() as well */
        rc = vfs_munmap(um, TO_PTR(vaddr), len);
        VERIFY(rc == 0);

    } else {

        mmap_unmap_anon_pages(mi, vaddr, len);
    }

    if (len == um->len) {

        process_remove_user_mapping(um);
        list_add_tail(removed, &um->pi_node);

    } else {

        preempt_lock_acquire(&mi->aspace_lock);
        {
            if (vaddr == um->vaddr) {
                um->vaddr += len;
                um->off += len;
            }

            um->len -= len;
        }
        preempt_lock_release(&mi->aspace_lock);
    }

    mmap_free_addresses(mi, vaddr, len);
    return 0;
}

/*
 * The mappings that go away are moved to the list `removed`. The caller has to
 * free them after it has released layout_lock, no matter what this returns:
 * each one might have the last reference to its file.
 */
static int
munmap_int(struct process *pi, void *vaddrp, size_t len, struct list *removed)
{
    struct user_mapping *um, *temp;
    bool found = false;
    int rc;
    const ulong vaddr = (ulong)vaddrp;
    const ulong vend = vaddr + pow2_round_up_at(len, PAGE_SIZE);

    ASSERT(kmutex_is_curr_task_holding_lock(&pi->mi->layout_lock));

    /*
     * That can fail, so it comes first. They remain private until we are done:
     * only a fork() can share them again, and it needs our lock.
     */
    if ((rc = make_ptables_private(pi->pdir, vaddrp, vend - vaddr)))
        return rc;

    /*
     * Un-map the part of each mapping inside [vaddr, vend). The range might
     * cover several mappings and the gaps between them: the gaps are skipped.
     * Only a range strictly inside a single mapping can fail, before changing
     * anything, as it is the only one that requires to split a mapping.
     */
    list_for_each(um, temp, &pi->mi->mappings, pi_node) {

        const ulong start = MAX(vaddr, um->vaddr);
        const ulong end = MIN(vend, um->vaddr + um->len);

        if (start >= end)
            continue;

        if ((rc = munmap_mapping_part(pi, um, start, end - start, removed)))
            return rc;

        found = true;
    }

    if (!found) {

        /*
         * We just don't have any user_mappings in [vaddrp, vaddrp+len).
         * Just ignore that and return 0 [linux behavior].
         */

        printk("[%d] Un-map unknown chunk at [%p, %p)\n",
               pi->pid, TO_PTR(vaddr), TO_PTR(vend));
    }

    return 0;
}

/* Is [vaddr, vaddr + len) inside the mmap area, as large as it is now? */
static bool
is_in_mmap_area(struct mappings_info *mi, ulong vaddr, size_t len)
{
    const ulong area_end = USER_MMAP_BEGIN + mi->mmap_heap_size;

    if (!mi->mmap_heap)
        return false;

    if (!IN_RANGE(vaddr, USER_MMAP_BEGIN, area_end))
        return false;

    /* The range must not reach past the end of the mmap area either */
    return len <= area_end - vaddr;
}

int sys_munmap(void *vaddrp, size_t len)
{
    int rc = -EINVAL;
    ulong vaddr = (ulong) vaddrp;
    struct task *curr = get_curr_task();
    struct process *pi = curr->pi;
    struct mappings_info *const mi = pi->mi;
    struct list removed;

    if (!len || !IS_PAGE_ALIGNED(vaddr))
        return -EINVAL;

    list_init(&removed);
    kmutex_lock(&mi->layout_lock);
    {
        if (is_in_mmap_area(mi, vaddr, len))
            rc = munmap_int(pi, vaddrp, len, &removed);
    }
    kmutex_unlock(&mi->layout_lock);

    /* That might close some files: not with the lock held */
    free_user_mappings(&removed);
    return rc;
}

