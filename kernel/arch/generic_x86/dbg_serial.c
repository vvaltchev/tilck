/* SPDX-License-Identifier: BSD-2-Clause */

#include <tilck/common/basic_defs.h>
#include <tilck/kernel/dbg.h>
#include <tilck/kernel/hal.h>

/* The registers of the port and, of each one, only the values that we need */
#define UART_DATA                            (COM1 + 0)
#define UART_INTR_ENABLE                     (COM1 + 1)
#define UART_FIFO_CTRL                       (COM1 + 2)
#define UART_LINE_CTRL                       (COM1 + 3)
#define UART_MODEM_CTRL                      (COM1 + 4)
#define UART_LINE_STATUS                     (COM1 + 5)

/* With UART_DIVISOR_ACCESS, the first two registers are the divisor */
#define UART_DIVISOR_LOW                     UART_DATA
#define UART_DIVISOR_HIGH                    UART_INTR_ENABLE
#define UART_DIVISOR_ACCESS                  0b10000000
#define UART_8_BITS_NO_PARITY                0b00000011
#define UART_FIFO_ON                         0b11000001
#define UART_MODEM_ON                        0b00001011

#define UART_CAN_WRITE                       0b00100000
#define UART_ALL_SENT                        0b01000000

/*
 * To read a register takes about 1 us on real hardware. At 115200 baud, 1
 * second is enough to send 11 KB: a port that takes longer does not work.
 */
#define MAX_WAIT_LOOPS                       1000000

static bool port_works;

static void wait_for_port(u8 status)
{
    /* Where there is no port, all the bits are 1: there is nothing to wait */
    for (int i = 0; i < MAX_WAIT_LOOPS; i++)
        if (inb(UART_LINE_STATUS) & status)
            return;

    port_works = false;
}

/*
 * The same configuration that the driver of the port uses. It's done again also
 * when the driver has done it: that's simpler than to find out.
 */
void arch_dbg_serial_init(void)
{
    port_works = true;
    wait_for_port(UART_ALL_SENT); /* the last bytes of the kernel, if any */

    outb(UART_INTR_ENABLE, 0);
    outb(UART_LINE_CTRL, UART_DIVISOR_ACCESS);
    outb(UART_DIVISOR_LOW, 1); /* 115200 baud */
    outb(UART_DIVISOR_HIGH, 0);
    outb(UART_LINE_CTRL, UART_8_BITS_NO_PARITY);
    outb(UART_FIFO_CTRL, UART_FIFO_ON);
    outb(UART_MODEM_CTRL, UART_MODEM_ON);
}

void arch_dbg_serial_write(char c)
{
    if (port_works)
        wait_for_port(UART_CAN_WRITE);

    if (port_works)
        outb(UART_DATA, (u8)c);
}
