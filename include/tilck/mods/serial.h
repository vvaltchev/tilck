/* SPDX-License-Identifier: BSD-2-Clause */

#pragma once
#include <tilck_gen_headers/mod_serial.h>
#include <tilck/common/basic_defs.h>

void init_serial_port(u16 port);

/* Has the port an interrupt pending? For the handlers of a shared IRQ */
bool serial_irq_pending(u16 port);

/*
 * Turn the interrupt of the port off, and on again. While it's off, there is no
 * interrupt pending, whatever is there to read.
 */
void serial_set_irq(u16 port, bool enabled);

bool serial_read_ready(u16 port);
void serial_wait_for_read(u16 port);
char serial_read(u16 port);

bool serial_write_ready(u16 port);
void serial_wait_for_write(u16 port);
void serial_write(u16 port, char c);

#if MOD_serial
    void early_init_serial_ports(void);
#else
    static inline void early_init_serial_ports(void) { }
#endif
