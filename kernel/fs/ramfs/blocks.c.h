/* SPDX-License-Identifier: BSD-2-Clause */

#include "ramfs_int.h"

/*
 * The fault handler of a mapping of a file (mmap.c.h) works on the tree of its
 * blocks without the inode's `rwlock`. So every change of the tree is made with
 * another lock as well, the `blocks_lock` of the inode: the handler never meets
 * the tree in the middle of a change. It can add a block too. Therefore, every
 * look at the tree needs that lock, also for who has the `rwlock`. But a block
 * that is found stays there as long as the `rwlock` is held, shared or not: the
 * handler never takes one away.
 *
 * The same is for the size of the file, which tells the handler what is there.
 * It changes with both the locks, so each one is enough to read it. On 32-bit
 * systems it's two words: without the lock, the handler could find just a half
 * of a change.
 *
 * The same lock guards the list of the mappings of the file, as a change of the
 * tree changes also what they show: the pages of each one, in its own address
 * space, are changed with the lock of that address space, acquired inside.
 *
 * NOTE: fork(), which copies the mappings in duplicate_mappings_info(), doesn't
 * acquire `blocks_lock`: it has just the preemption disabled.
 *
 * The key of the tree is the offset of the block in the file: it's an offt, so
 * the *_ptr() functions of bintree.h cannot be used here. They compare integers
 * of the size of a pointer: on 32-bit systems, half of the offset.
 */

static long ramfs_compare_offsets(offt a, offt b)
{
    return a < b ? -1 : a > b;
}

static long ramfs_insert_remove_block_cmp(const void *a, const void *b)
{
    const struct ramfs_block *b1 = a;
    const struct ramfs_block *b2 = b;
    return ramfs_compare_offsets(b1->offset, b2->offset);
}

static long ramfs_find_block_cmp(const void *obj, const void *valptr)
{
    const struct ramfs_block *b = obj;
    const offt *searched_offset = valptr;
    return ramfs_compare_offsets(b->offset, *searched_offset);
}

/* The block of the page of the file at the offset `page`, NULL for a hole */
static struct ramfs_block *
ramfs_find_block(struct ramfs_inode *inode, offt page)
{
    ASSERT(preempt_lock_is_held(&inode->blocks_lock));

    return bintree_find(inode->blocks_tree_root,
                        &page,
                        ramfs_find_block_cmp,
                        struct ramfs_block,
                        node);
}

static struct ramfs_block *ramfs_new_block(offt page)
{
    struct ramfs_block *b;

    /* Allocate memory for the block object */
    if (!(b = kalloc_obj(struct ramfs_block)))
        return NULL;

    /* Allocate block's data */
    if (!(b->vaddr = kzmalloc(PAGE_SIZE))) {
        kfree_obj(b, struct ramfs_block);
        return NULL;
    }

    /* Retain the pageframe used by this block */
    retain_pageframes_mapped_at(get_kernel_pdir(), b->vaddr, PAGE_SIZE);

    /* Init the block object */
    bintree_node_init(&b->node);
    b->offset = page;
    return b;
}

static void ramfs_destroy_block(struct ramfs_block *b)
{
    /* Release the pageframe used by this block */
    release_pageframes_mapped_at(get_kernel_pdir(), b->vaddr, PAGE_SIZE);

    /* Who still maps it would see, or change, the memory of somebody else */
    ASSERT(pf_ref_count_get(LIN_VA_TO_PA(b->vaddr)) == 0);

    /* Free the memory pointed by this block */
    kfree2(b->vaddr, PAGE_SIZE);

    /* Free the memory used by the block object itself */
    kfree_obj(b, struct ramfs_block);
}

static void
ramfs_append_new_block(struct ramfs_inode *inode, struct ramfs_block *block)
{
    ASSERT(!is_preemption_enabled());

    DEBUG_ONLY_UNSAFE(bool success =)
        bintree_insert(&inode->blocks_tree_root,
                       block,
                       ramfs_insert_remove_block_cmp,
                       struct ramfs_block,
                       node);

    ASSERT(success);
    inode->blocks_count++;
    ramfs_show_new_block(inode, block);
}

static void
ramfs_remove_block(struct ramfs_inode *inode, struct ramfs_block *block)
{
    preempt_lock_acquire(&inode->blocks_lock);
    {
        ramfs_hide_block(inode, block);
        bintree_remove(&inode->blocks_tree_root,
                       block,
                       ramfs_insert_remove_block_cmp,
                       struct ramfs_block,
                       node);

        inode->blocks_count--;
    }
    preempt_lock_release(&inode->blocks_lock);
    ramfs_destroy_block(block);
}

static int ramfs_inode_extend(struct ramfs_inode *i, offt new_len)
{
    ASSERT(rwlock_wp_holding_exlock(&i->rwlock));
    ASSERT(new_len > i->fsize);

    preempt_lock_acquire(&i->blocks_lock);
    {
        i->fsize = new_len;
    }
    preempt_lock_release(&i->blocks_lock);
    return 0;
}
