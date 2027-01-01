/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2026 Michael McAllister
 *
 * Based on firmware/target/mips/ingenic_x1000/uart-x1000.h,
 * Copyright (C) 2026 Skye Green
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This software is distributed on an "AS IS" basis, WITHOUT WARRANTY OF ANY
 * KIND, either express or implied.
 *
 ****************************************************************************/

#ifndef __UART_X1600_H__
#define __UART_X1600_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Four UARTs, and UART3 is gated by CLKGR1 rather than CLKGR. The vendor
 * instantiates only UART0 and UART2, neither broken out on the case. */
typedef enum {
    PORT_UART0 = 0,
    PORT_UART1 = 1,
    PORT_UART2 = 2,
    PORT_UART3 = 3,
    PORT_MAX = 4,
} uart_port_t;

#include "x1600/uart.h"
extern void uart_init(uart_port_t port, int baud);
extern void uart_deinit(uart_port_t port);
extern void uart_tx(uart_port_t port, const uint8_t *buf, size_t len);
/* Returns false if the data couldn't be sent within 'timeout' ticks */
extern bool uart_tx_timeout(uart_port_t port, const uint8_t *buf, size_t len,
                            int timeout);
extern size_t uart_rx(uart_port_t port, uint8_t *buf, size_t len);
/* Like uart_rx(), but gives up after 'timeout' ticks. Returns the number
 * of bytes received, which may be zero. */
extern size_t uart_rx_timeout(uart_port_t port, uint8_t *buf, size_t len,
                              int timeout);
extern bool uart_pending_rx(uart_port_t port);

/* Common handler for the UART0..3 interrupt vectors. */
extern void uart_irq(uart_port_t port);

/* Ungate the port and unmask its INTC source, or the reverse. Panics on a
 * port this SoC does not have. */
extern void uart_soc_enable(uart_port_t port, bool on);

/* Program the divider for `baud`; returns the rate actually achieved, or 0 for
 * an invalid port or unsupported rate. uart_init() panics on 0. */
extern int uart_set_baud(uart_port_t port, int baud);

/* RX overrun, framing, parity and break errors seen on each port */
extern uint32_t uart_rx_errors[PORT_MAX];

#endif /* __UART_X1600_H__ */
