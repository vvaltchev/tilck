/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/tilck_sound.h>
#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/errno.h>
#include <tilck/kernel/modules.h>
#include <tilck/kernel/hal.h>
#include <tilck/kernel/kmalloc.h>
#include <tilck/kernel/paging.h>
#include <tilck/kernel/irq.h>
#include <tilck/kernel/irq_lock.h>
#include <tilck/kernel/fs/devfs.h>
#include <tilck/kernel/fs/vfs.h>
#include <tilck/kernel/io_cursor.h>
#include <tilck/kernel/user.h>
#include <tilck/kernel/process.h>
#include <tilck/kernel/timer.h>

#include "sb16.h"

/* One-time sb16 configuration shared with sb16_hw.c */
struct sb16_info sb16_info;

/* Device's MAJOR number */
static u16 sb16_major;

/*
 * Guards what the driver shares with its interrupt handler: the variables below
 * and `owner`. The handler ends the slot that was playing, goes to the next one
 * or stops, and wakes up the owner if it sleeps. Just one task at a time uses
 * the device, its owner: so, a task has nobody but the handler to keep out.
 *
 * Who needs to know only if the card is playing looks at `sb16_playing` without
 * the lock, once or in a loop: that's why it's volatile.
 */
static struct irq_lock sb16_lock = STATIC_IRQ_LOCK(LRANK_IRQ_LEAF);

static bool producer_is_sleeping;     /* the owner waits for the handler */
static bool sb16_have_slot[2];        /* the slots with data to play */
static u8 sb16_slot;                  /* the one that is playing */
static volatile bool sb16_playing;

/* DSP config: only the owner uses it */
static struct tilck_sound_params dsp_params;
static u32 curr_buf_sz;

/* The task currently owning the sound device */
static struct task *owner;

/*
 * Guards `owner` and the callback that clears it when the owner exits: they
 * change together. The interrupt handler reads `owner` too: so, who changes it
 * does that with sb16_set_owner().
 */
static struct preempt_lock owner_lock = STATIC_PREEMPT_LOCK(LRANK_LEAF);

static void
sb16_set_owner(struct task *ti)
{
    irq_lock_acquire(&sb16_lock);
    {
        owner = ti;
    }
    irq_lock_release(&sb16_lock);
}

static void
sb16_set_producer_sleeping(bool value)
{
    irq_lock_acquire(&sb16_lock);
    {
        producer_is_sleeping = value;
    }
    irq_lock_release(&sb16_lock);
}

/*
 * For the owner, when it has to wait for the card: it sleeps until the next
 * interrupt, or for 100 ms, and then the caller looks again. If a signal is
 * pending, this fails with -EINTR. In any case, when this returns nobody waits
 * for the card anymore: an interrupt that comes later has no sleep to end.
 */
static int
sb16_wait_for_irq(void)
{
    sb16_set_producer_sleeping(true);
    kernel_sleep_ms(100);
    sb16_set_producer_sleeping(false);

    return pending_signals() ? -EINTR : 0;
}

static int
sb16_alloc_buf(void)
{
    size_t sz = 64 * KB;
    sb16_info.buf = general_kmalloc(&sz, KMALLOC_FL_DMA);

    if (!sb16_info.buf)
        return -ENOMEM;

    sb16_info.buf_paddr = LIN_VA_TO_PA(sb16_info.buf);

    /* The buffer must be aligned at 64-KB boundary */
    ASSERT((sb16_info.buf_paddr & (64 * KB - 1)) == 0);
    return 0;
}

static enum irq_action
sb16_handle_irq(void *ctx)
{
    struct task *sleeping_owner = NULL;

    if (!sb16_is_irq_pending())
        return IRQ_NOT_HANDLED;    /* it's of another device on the same line */

    irq_lock_acquire(&sb16_lock);
    {
        SB16_DBG("sb16, irq, completed slot: %u\n", sb16_slot);

        /* Mark the current slot as "used" */
        sb16_have_slot[sb16_slot] = false;

        /* Switch to the other slot */
        sb16_slot = !sb16_slot;

        /* ACK the hardware */
        sb16_irq_ack();

        if (!sb16_have_slot[sb16_slot]) {

            SB16_DBG("sb16, irq, no data for slot %u: STOP\n", sb16_slot);
            /* We don't have data ready in the new slot, stop */
            sb16_pause();
            sb16_playing = false;

        } else {

            SB16_DBG("sb16, irq, switch to slot: %u\n", sb16_slot);
        }

        if (producer_is_sleeping)
            sleeping_owner = owner;
    }
    irq_lock_release(&sb16_lock);

    /*
     * To wake up a task, no lock of a device can be held. The owner cannot go
     * away in the meanwhile: no task runs until the end of this handler.
     */
    if (sleeping_owner)
        task_end_sleep(sleeping_owner);

    return IRQ_HANDLED;
}

DEFINE_IRQ_HANDLER_NODE(dsp_irq_node, &sb16_handle_irq, NULL);


static int
sb16_install_irq_handler(void)
{
    sb16_info.irq = sb16_get_irq();
    printk("sb16: using irq #%u\n", sb16_info.irq);
    irq_install_handler(sb16_info.irq, &dsp_irq_node);
    return 0;
}

static ssize_t
sb16_read(fs_handle h, struct io_cursor *c, offt *pos)
{
    return 0;
}

static void
sb16_fill_buf_with_mute(void *buf, size_t len)
{
    u16 mute = (u16)(dsp_params.sign ? 0 : (1 << ((u32)dsp_params.bits-1)) - 1);

    if (dsp_params.bits == 8)
        memset(buf, mute, len);
    else
        memset16(buf, mute, len / 2);
}

static void
sb16_fill_slot_with_mute(u8 slot)
{
    u8 *buf = sb16_info.buf + (slot << 15);
    sb16_fill_buf_with_mute(buf, 32 * KB);
}

static void
do_start_play(u8 next_slot, u32 sz)
{
    static bool played_anything;

    bool currently_playing;

    irq_lock_acquire(&sb16_lock);
    {
        currently_playing = sb16_playing;

        if (currently_playing) {

            /* Mark the data in the next slot as "ready" */
            SB16_DBG("write(): mark slot %u as available\n", next_slot);
            sb16_have_slot[next_slot] = true;

        } else {

            /*
             * The card is stopped: no interrupt comes until we program it. Then
             * it begins from the slot 0, always.
             */
            sb16_slot = 0;
            sb16_have_slot[0] = true;
            sb16_have_slot[1] = false;
            sb16_playing = true;
        }
    }
    irq_lock_release(&sb16_lock);

    if (!currently_playing) {

        SB16_DBG("write(): not playing, START!\n");

        if (next_slot == 1) {

            /*
             * The card was playing the slot 0 when sb16_write() chose this one.
             * Then it stopped before the data was here, as there was nothing
             * else to play: so, this is the beginning of a new sound.
             */
            memcpy(sb16_info.buf, sb16_info.buf + 32 * KB, 32 * KB);
        }

        sb16_fill_slot_with_mute(1);

        curr_buf_sz = MAX(sz, played_anything ? 4 * KB : 8 * KB);
        played_anything = true;

        sb16_program_dma(dsp_params.bits, sz < 32 * KB ? sz : 64 * KB);
        sb16_program(&dsp_params, curr_buf_sz);

    } else {

        SB16_DBG("write(): playing slot %u, do nothing\n", !next_slot);
    }
}

static ssize_t
sb16_write(fs_handle h, struct io_cursor *c, offt *pos)
{
    bool must_sleep;
    u8 next_slot;
    u8 *dest_buf;
    int rc;

    if (get_curr_task() != owner) {
        /* The current task, does not own the resource */
        return -EPERM;
    }

    if (!dsp_params.bits) {
        /* Audio hasn't been configured with TILCK_IOCTL_SOUND_SETUP yet */
        return -EINVAL;
    }

    const size_t sz = MIN(c->left, 32 * KB);

    do {

        must_sleep = false;
        irq_lock_acquire(&sb16_lock);
        {
            if (sb16_playing) {

                next_slot = !sb16_slot;

                if (sb16_have_slot[next_slot] || curr_buf_sz < 32 * KB) {

                    if (curr_buf_sz < 32 * KB)
                        SB16_DBG("force sleep on write() because buf < 32KB\n");

                    must_sleep = true;
                }

            } else {
                next_slot = 0;
            }
        }
        irq_lock_release(&sb16_lock);

        if (must_sleep) {

            SB16_DBG("write() requires to sleep (waiting for slot)\n");

            if ((rc = sb16_wait_for_irq()))
                return rc;
        }

    } while (must_sleep);

    SB16_DBG("write(): using slot: %u\n", next_slot);
    dest_buf = sb16_info.buf + (next_slot << 15);

    /*
     * A slot plays whole or not at all: if the copy stops short, the slot is
     * not handed to the card, and the write moved nothing (the VFS returns
     * the copy's error).
     */
    if (io_copy_from(c, dest_buf, sz) < sz)
        return 0;

    if (sz < 32 * KB) {

        if (dsp_params.bits == 16 || dsp_params.channels == 2) {

            if (sz % 2)
                return -EINVAL;

            if (dsp_params.bits == 16 && dsp_params.channels == 2)
                if (sz % 4)
                    return -EINVAL;
        }

        SB16_DBG("write(): small buf %u, fill %u with mute\n", sz, 32*KB - sz);
        sb16_fill_buf_with_mute(dest_buf + sz, 32 * KB - sz);
    }

    do_start_play(next_slot, sz);
    return (ssize_t)sz;
}

static int
sb16_ioctl_sound_setup(struct tilck_sound_params *user_params)
{
    if (get_curr_task() != owner) {
        /* The current task, does not own the resource */
        return -EPERM;
    }

    if (sb16_playing)
        return -EBUSY;

    if (copy_from_user(&dsp_params, user_params, sizeof(dsp_params)))
        return -EFAULT;

    if (dsp_params.sample_rate <= 44100                          &&
        (dsp_params.bits == 8 || dsp_params.bits == 16)          &&
        (dsp_params.channels == 1 || dsp_params.channels == 2)   &&
        (dsp_params.sign == 0 || dsp_params.sign == 1))
    {
        irq_lock_acquire(&sb16_lock);
        {
            sb16_have_slot[0] = false;
            sb16_have_slot[1] = false;
        }
        irq_lock_release(&sb16_lock);

        sb16_fill_slot_with_mute(0);
        sb16_fill_slot_with_mute(1);
        return 0;
    }

    bzero(&dsp_params, sizeof(dsp_params));
    return -EINVAL;
}

static void
sb16_release_on_exit(struct task *ti)
{
    preempt_lock_acquire(&owner_lock);
    {
        /* If we had two callbacks, by now another task might have the card */
        if (owner == ti)
            sb16_set_owner(NULL);
    }
    preempt_lock_release(&owner_lock);
    SB16_DBG("sb16: release ownership from TID: %d\n", ti->tid);
}

static int
sb16_ioctl_acquire(void)
{
    int rc = 0;
    preempt_lock_acquire(&owner_lock);
    {
        if (owner && get_curr_task() != owner) {

            /* The current task, does not own the resource */
            rc = -EPERM;

        } else {

            rc = register_on_task_exit_cb(&sb16_release_on_exit);

            if (rc >= 0)
                sb16_set_owner(get_curr_task());
        }
    }
    preempt_lock_release(&owner_lock);
    return rc;
}

static int
sb16_ioctl_release(void)
{
    int rc = 0;
    preempt_lock_acquire(&owner_lock);
    {
        if (get_curr_task() != owner) {

            /* The current task does not own the resource */
            rc = -EPERM;

        } else {

            unregister_on_task_exit_cb(&sb16_release_on_exit);
            sb16_set_owner(NULL);
        }
    }
    preempt_lock_release(&owner_lock);
    return rc;
}

static int
sb16_ioctl_get_info(struct tilck_sound_card_info *user_info)
{
    static const struct tilck_sound_card_info info = {
        .name = "sb16",
        .max_sample_rate = 44100,
        .max_bits = 16,
        .max_channels = 2,
    };
    int rc;

    rc = copy_to_user(user_info, &info, sizeof(info));
    if (rc)
        return rc;

    return 0;
}

static int
sb16_ioctl_wait_for_completion(void)
{
    int rc;

    if (get_curr_task() != owner) {
        /* The current task does not own the resource */
        return -EPERM;
    }

    while (sb16_playing) {

        if ((rc = sb16_wait_for_irq()))
            return rc;
    }

    return 0;
}

static int
sb16_ioctl(fs_handle h, ulong request, void *user_argp)
{
    switch (request) {

        case TILCK_IOCTL_SOUND_ACQUIRE:
            return sb16_ioctl_acquire();

        case TILCK_IOCTL_SOUND_RELEASE:
            return sb16_ioctl_release();

        case TILCK_IOCTL_SOUND_SETUP:
            return sb16_ioctl_sound_setup(user_argp);

        case TILCK_IOCTL_SOUND_GET_INFO:
            return sb16_ioctl_get_info(user_argp);

        case TILCK_IOCTL_SOUND_WAIT_COMPLETION:
            return sb16_ioctl_wait_for_completion();

        default:
            return -EINVAL;
    }
}

static int
create_sb16_device(int minor,
                   enum vfs_entry_type *type,
                   struct devfs_file_info *nfo)
{
    static const struct file_ops static_ops_sb16 = {
        .read = sb16_read,
        .write = sb16_write,
        .ioctl = sb16_ioctl,
    };

    *type = VFS_CHAR_DEV;
    nfo->fops = &static_ops_sb16;
    return 0;
}

static void
init_sb16(void)
{
    int rc;

    if (sb16_detect_dsp_hw_and_reset() < 0)
        return;

    if (sb16_check_version() < 0)
        return;

    printk("sb16: hw init success, version: %u.%u\n",
           sb16_info.ver_major, sb16_info.ver_minor);

    if (sb16_install_irq_handler() < 0)
        return;

    if (sb16_alloc_buf() < 0) {
        printk("sb16: failed to alloc buffer\n");
        return;
    }

    outb(DSP_WRITE, DSP_ENABLE_SPKR);

    struct driver_info *const di = kalloc_obj(struct driver_info);

    if (!di) {
        printk("sb16: out of memory\n");
        return;
    }

    di->name = "sb16";
    di->create_dev_file = create_sb16_device;
    rc = register_driver(di, -1);

    if (rc < 0) {
        printk("sb16: failed to register driver (%d)\n", rc);
        return;
    }

    sb16_major = (u16) rc;
    rc = create_dev_file("sb16", sb16_major, 0 /* minor */, NULL);

    if (rc != 0)
        panic("sb16: unable to create /dev/sb16 (error: %d)", rc);
}

static struct module sb16_module = {

    .name = "sb16",
    .priority = MOD_sb16_prio,
    .init = &init_sb16,
};

REGISTER_MODULE(&sb16_module);
