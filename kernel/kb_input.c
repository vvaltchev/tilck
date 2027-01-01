/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/kernel/kb.h>
#include <tilck/kernel/sched.h>

static struct list kb_devices_list = STATIC_LIST_INIT(kb_devices_list);

/*
 * It guards the list of the keyboards from the tasks that register a keyboard
 * or a handler: the driver of a keyboard adds it to the list, and a new handler
 * goes to each keyboard that is there. No interrupt handler uses the list.
 */
static struct preempt_lock kb_devices_lock =
    STATIC_PREEMPT_LOCK(LRANK_KB_DEVICES);

void register_keyboard_device(struct kb_dev *kb)
{
    preempt_lock_acquire(&kb_devices_lock);
    {
        list_add_tail(&kb_devices_list, &kb->node);
    }
    preempt_lock_release(&kb_devices_lock);
}

void register_keypress_handler(struct keypress_handler_elem *e)
{
    struct kb_dev *kb;

    preempt_lock_acquire(&kb_devices_lock);
    {
        list_for_each_ro(kb, &kb_devices_list, node) {
            kb->register_handler(e);
        }
    }
    preempt_lock_release(&kb_devices_lock);
}

u8 kb_get_current_modifiers(struct kb_dev *kb)
{
    u8 shift = 1u * kb_is_shift_pressed(kb);
    u8 alt   = 2u * kb_is_alt_pressed(kb);
    u8 ctrl  = 4u * kb_is_ctrl_pressed(kb);

    /*
     * 0 nothing
     * 1 shift
     * 2 alt
     * 3 shift + alt
     * 4 ctrl
     * 5 shift + ctrl
     * 6 alt + ctrl
     * 7 shift + alt + ctrl
     */

    return shift + alt + ctrl;
}

/* NOTE: returns 0 if `key` not in [F1 ... F12] */
int kb_get_fn_key_pressed(u32 key)
{
    /*
     * We know that on the PC architecture, in the PS/2 set 1, keys F1-F12 have
     * all a scancode long 1 byte.
     */

    if (key >= 256)
        return 0;

    static const char fn_table[256] =
    {
        [KEY_F1]  =  1,
        [KEY_F2]  =  2,
        [KEY_F3]  =  3,
        [KEY_F4]  =  4,
        [KEY_F5]  =  5,
        [KEY_F6]  =  6,
        [KEY_F7]  =  7,
        [KEY_F8]  =  8,
        [KEY_F9]  =  9,
        [KEY_F10] = 10,
        [KEY_F11] = 11,
        [KEY_F12] = 12,
    };

    return fn_table[(u8) key];
}
