/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/common/printk.h>

#include <tilck/kernel/cmdline.h>
#include <tilck/kernel/irq.h>
#include <tilck/kernel/sched.h>
#include <tilck/kernel/sync.h>
#include <tilck/kernel/timer.h>

#include "i8042.h"

#define KB_ITERS_TIMEOUT   10000

/*
 * It guards the controller. To send it a command takes a sequence of steps,
 * with a wait of up to KB_ITERS_TIMEOUT polls at each one: a step or an answer
 * of another sequence must not come in the middle. So, who sends commands holds
 * this mutex from before i8042_disable_ports() to after i8042_enable_ports().
 * Any task can do that: at the start of the driver, and then to set the LEDs.
 *
 * Who does not acquire it:
 *
 *    - The interrupt handler of the keyboard, that reads the scancodes. It
 *      never runs in the middle of a sequence: the first thing that
 *      i8042_disable_ports() does is to mask its interrupt, and the last one
 *      that i8042_enable_ports() does is to clear the mask.
 *
 *    - i8042_reboot(), as nobody else runs anymore: see there.
 */
static struct kmutex i8042_mutex =
    STATIC_KMUTEX_INIT(i8042_mutex, 0, LRANK_LEAF_MUTEX);

/*
 * In panic, just one task runs: with -panic_kb, it handles the keys too, LEDs
 * included. It does not acquire the mutex, because the task that holds it, if
 * any, would never release it.
 */
static void i8042_lock(void)
{
    if (!in_panic())
        kmutex_lock(&i8042_mutex);
}

static void i8042_unlock(void)
{
    if (!in_panic())
        kmutex_unlock(&i8042_mutex);
}

/*
 * The array `sw_port_enabled` determines which ports Tilck wants to keep
 * enabled, not which ports are currently enabled on the controller.
 * The difference is great because temporarely we can disable all the ports,
 * but later we must re-enable only the ones "logically" enabled, as determined
 * by this array.
 */

static bool sw_port_enabled[2] =
{
    true,    /* Primary PS/2 port, keyboard */
    false    /* Secondary PS/2 port, mouse */
};

void i8042_set_sw_port_enabled_state(u8 port, bool enabled)
{
    ASSERT(port <= 1);
    sw_port_enabled[port] = enabled;
}

bool i8042_get_sw_port_enabled_state(u8 port)
{
    ASSERT(port <= 1);
    return sw_port_enabled[port];
}

static NO_INLINE void i8042_io_wait(void)
{
    if (in_hypervisor())
        return;

    delay_us(1);
}

static bool i8042_wait_cmd_fetched(void)
{
    for (int i = 0; !i8042_is_ready_for_cmd(); i++) {

        if (i >= KB_ITERS_TIMEOUT)
            return false;

        i8042_io_wait();
    }

    return true;
}

static NODISCARD bool i8042_wait_for_data(void)
{
    for (int i = 0; !i8042_has_pending_data(); i++) {

        if (i >= KB_ITERS_TIMEOUT)
            return false;

        i8042_io_wait();
    }

    return true;
}

void i8042_drain_any_data(void)
{
    while (i8042_has_pending_data()) {
        i8042_read_data();
        i8042_io_wait();
    }
}

void i8042_force_drain_data(void)
{
    for (int i = 0; i < 16; i++)
        i8042_read_data();
}

static NODISCARD bool i8042_send_cmd(u8 cmd)
{
    if (!i8042_wait_cmd_fetched())
        return false;

    outb(I8042_CMD_PORT, cmd);

    if (!i8042_wait_cmd_fetched())
        return false;

    return true;
}

static NODISCARD bool i8042_send_cmd_and_wait_response(u8 cmd)
{
    if (!i8042_send_cmd(cmd))
        return false;

    if (!i8042_wait_for_data())
        return false;

    return true;
}

static NODISCARD bool i8042_full_wait(void)
{
    u8 ctrl;
    u32 iters = 0;

    do
    {
        if (iters > KB_ITERS_TIMEOUT)
            return false;

        ctrl = inb(I8042_STATUS_PORT);

        if (ctrl & I8042_STATUS_OUTPUT_FULL) {
            i8042_read_data(); /* drain the KB's output */
        }

        iters++;
        i8042_io_wait();

    } while (ctrl & (I8042_STATUS_INPUT_FULL | I8042_STATUS_OUTPUT_FULL));

    return true;
}

static NODISCARD bool i8042_disable_ports(void)
{
    ASSERT(in_panic() || kmutex_is_curr_task_holding_lock(&i8042_mutex));
    irq_set_mask(X86_PC_KEYBOARD_IRQ);

    if (!i8042_full_wait())
        return false;

    if (!i8042_send_cmd(I8042_CMD_PORT1_DISABLE))
        return false;

    if (!i8042_send_cmd(I8042_CMD_PORT2_DISABLE))
        return false;

    if (!i8042_full_wait())
        return false;

    return true;
}

static NODISCARD bool i8042_enable_ports(void)
{
    ASSERT(in_panic() || kmutex_is_curr_task_holding_lock(&i8042_mutex));

    if (!i8042_full_wait())
        return false;

    if (sw_port_enabled[0])
        if (!i8042_send_cmd(I8042_CMD_PORT1_ENABLE))
            return false;

    if (sw_port_enabled[1])
        if (!i8042_send_cmd(I8042_CMD_PORT2_ENABLE))
            return false;

    if (!i8042_full_wait())
        return false;

    i8042_force_drain_data();
    irq_clear_mask(X86_PC_KEYBOARD_IRQ);
    return true;
}

static bool kb_send_cmd_with_arg_unsafe(u8 cmd, u8 arg)
{
    ASSERT(in_panic() || kmutex_is_curr_task_holding_lock(&i8042_mutex));

    if (!i8042_full_wait())
        return false;

    outb(I8042_DATA_PORT, cmd);

    if (!i8042_full_wait())
        return false;

    outb(I8042_DATA_PORT, arg);

    if (!i8042_full_wait())
        return false;

    return true;
}

bool kb_led_set(u8 val)
{
    bool ok = false;

    i8042_lock();

    if (!i8042_disable_ports()) {
        printk("KB: i8042_disable_ports() fail\n");
        goto out;
    }

    ok = kb_send_cmd_with_arg_unsafe(KB_CMD_SET_LED, val & 0b111);

    if (!ok)
        printk("kb_led_set() failed: timeout in i8042_full_wait()\n");

    if (!i8042_enable_ports()) {
        printk("KB: i8042_enable_ports() fail\n");
        ok = false;
    }

out:
    i8042_unlock();
    return ok;
}

/*
 * From http://wiki.osdev.org/PS/2_Keyboard
 *
 * BITS [0..4]: Repeat rate (00000b = 30 Hz, ..., 11111b = 2 Hz)
 * BITS [5..6]: Delay before keys repeat (00b = 250 ms, ..., 11b = 1000 ms)
 * BIT  [7]: Must be zero
 *
 * Note: this function sets just the repeat rate.
 */

bool kb_set_typematic_byte(u8 val)
{
    bool ok = false;

    i8042_lock();

    if (!i8042_disable_ports()) {
        printk("KB: i8042_disable_ports() fail\n");
        goto out;
    }

    ok = kb_send_cmd_with_arg_unsafe(KB_CMD_SET_TYPEMATIC_BYTE, val & 0b11111);

    if (!ok)
        printk("kb_set_typematic_byte() failed: "
               "timeout in i8042_full_wait()\n");

    if (!i8042_enable_ports()) {
        printk("KB: i8042_enable_ports() fail\n");
        ok = false;
    }

out:
    i8042_unlock();
    return ok;
}

NODISCARD bool i8042_self_test(void)
{
    u8 res, resend_count = 0;
    bool success = false;

    i8042_lock();

    if (!i8042_disable_ports())
        goto out;

    do {

        if (resend_count >= 3)
            break;

        if (!i8042_send_cmd_and_wait_response(I8042_CMD_SELFTEST))
            goto out;

        res = i8042_read_data();
        resend_count++;

    } while (res == KB_RESPONSE_RESEND);

    if (res == I8042_RESPONSE_SELF_TEST_OK)
        success = true;

out:
    if (!i8042_enable_ports())
        success = false;

    i8042_unlock();
    return success;
}

NODISCARD bool i8042_reset(void)
{
    u8 res;
    u8 status;
    u8 resend_count = 0;
    bool success = false;

    i8042_lock();

    if (!i8042_disable_ports())
        goto out;

    status = inb(I8042_STATUS_PORT);

    printk("KB: reset procedure\n");
    printk("KB: initial status: %#x\n", status);
    printk("KB: sending 0xFF (reset) to the controller\n");

    if (!i8042_send_cmd_and_wait_response(I8042_CMD_RESET))
        goto out;

    do {

        if (resend_count >= 3)
            break;

        res = i8042_read_data();
        printk("KB: response: %#x\n", res);
        resend_count++;

    } while (res == KB_RESPONSE_RESEND);

    if (res != KB_RESPONSE_ACK) {

        if (res == I8042_RESPONSE_BAT_OK)
            success = true;

        goto out;
    }

    /* We got an ACK, now wait for the success/failure of the reset itself */

    if (!i8042_wait_for_data())
        goto out;

    res = i8042_read_data();
    printk("KB: response: %#x\n", res);

    if (res == I8042_RESPONSE_BAT_OK)
        success = true;

out:
    if (!i8042_enable_ports())
        success = false;

    i8042_unlock();
    printk("KB: reset success: %u\n", success);
    return success;
}

static bool i8042_read_ctr_unsafe(u8 *ctr)
{
    ASSERT(in_panic() || kmutex_is_curr_task_holding_lock(&i8042_mutex));

    if (!i8042_send_cmd_and_wait_response(I8042_CMD_READ_CTR)) {
        printk("KB: send cmd failed\n");
        return false;
    }

    *ctr = i8042_read_data();
    return true;
}

static bool i8042_read_cto_unsafe(u8 *cto)
{
    ASSERT(in_panic() || kmutex_is_curr_task_holding_lock(&i8042_mutex));

    if (!i8042_send_cmd_and_wait_response(I8042_CMD_READ_CTO)) {
        printk("KB: send cmd failed\n");
        return false;
    }

    *cto = i8042_read_data();
    return true;
}

bool i8042_read_regs(u8 *ctr, u8 *cto)
{
    bool ok = true;
    ASSERT(are_interrupts_enabled());

    i8042_lock();

    if (!i8042_disable_ports()) {
        printk("KB: disable ports failed\n");
        ok = false;
    }

    if (ctr && ok)
        ok = i8042_read_ctr_unsafe(ctr);

    if (cto && ok)
        ok = i8042_read_cto_unsafe(cto);

    if (!i8042_enable_ports()) {
        printk("KB: enable ports failed\n");
        ok = false;
    }

    i8042_unlock();
    return ok;
}

static void i8042_dump_regs(u8 ctr, u8 cto, u8 status)
{
    bool masked = irq_is_masked(X86_PC_KEYBOARD_IRQ);
    printk("KB: IRQ masked:                   %u\n",  masked);
    printk("KB: Ctrl Config. Byte (CTR):   0x%02x\n", ctr);
    printk("KB: Ctrl Output Port (CTO):    0x%02x\n", cto);
    printk("KB: Status register:           0x%02x\n", status);
}

static bool i8042_init_first_steps(void)
{
    u8 status, ctr = 0, cto = 0;
    bool dump_regs = kopt_ps2_log;

    ASSERT(in_panic() || kmutex_is_curr_task_holding_lock(&i8042_mutex));
    status = i8042_read_status();

    if (!i8042_read_ctr_unsafe(&ctr)) {
        printk("KB: read CTR failed\n");
        return false;
    }

    if (!in_hypervisor() && !(ctr & I8042_CTR_SYS_FLAG)) {
        printk("KB: Warning: unset system flag in CTR\n");
        dump_regs = true;
    }

    if (dump_regs) {

        if (!i8042_read_cto_unsafe(&cto)) {
            printk("KB: read CTO failed\n");
            return false;
        }

        i8042_dump_regs(ctr, cto, status);
    }

    return true;
}

/* Is there a controller that works? It's the first thing that a driver calls */
NODISCARD bool i8042_init(void)
{
    bool ok;

    i8042_lock();
    {
        ok = i8042_disable_ports();

        if (ok) {

            ok = i8042_init_first_steps();

            if (!i8042_enable_ports())
                ok = false;
        }
    }
    i8042_unlock();

    if (!ok)
        return false;

    if (!kopt_ps2_selftest)
        return true;

    if (i8042_self_test())
        return true;

    printk("KB: PS/2 controller self-test failed, trying a reset\n");

    if (i8042_reset()) {
        printk("KB: PS/2 controller: reset successful\n");
        return true;
    }

    printk("KB: Unable to initialize the PS/2 controller\n");
    return false;
}

/*
 * The last thing that the kernel does, also in a panic: see reboot(). All of
 * it runs with the interrupts disabled. So, no other task can run, and the one
 * that holds the mutex, if any, would never release it: that's why this
 * function does not acquire it. If the reset does not work, what comes next is
 * a panic. The controller takes this command also in the middle of a sequence.
 */
void i8042_reboot(void)
{
    ASSERT(!are_interrupts_enabled());
    printk("Performing i8042 reset...\n");

    if (!i8042_send_cmd(I8042_CMD_CPU_RESET)) {
        printk("Unable to reboot using the 8042 controller\n");
        return;
    }

    /* Ok, now just loop tight for a bit, while the machine resets */
    for (int i = 0; i < 100; i++)
        delay_us(10 * 1000);

    printk("ERROR: i8042 reset didn't work\n");
}
