/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2026 Michael McAllister
 *
 * Based on firmware/target/mips/ingenic_x1000/uart-x1000.c,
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

/* X1600 UART controller. */

#include "kernel.h"
#include "panic.h"
#include "semaphore.h"
#include "system.h"
#include "thread.h"
#include "ingenic-soc.h"
#include "uart-baud-x1600.h"
#include "dma-ingenic.h"
#include <assert.h>

static const uint8_t uart_irq_num[PORT_MAX] = {
    IRQ_UART0, IRQ_UART1, IRQ_UART2, IRQ_UART3
};

void uart_soc_enable(uart_port_t port, bool on)
{
    if((unsigned)port >= PORT_MAX)
        panicf("invalid UART port %d", port);

    /* Unlike the X1000, UART3's clock gate is in CLKGR1; UART0..2 stay in
     * CLKGR. `gate` is the inverse of `on`: the register bit gates the clock. */
    int gate = on ? 0 : 1;

    if(on) {
        switch(port) {
        case PORT_UART0: jz_writef(CPM_CLKGR,  UART0(gate)); break;
        case PORT_UART1: jz_writef(CPM_CLKGR,  UART1(gate)); break;
        case PORT_UART2: jz_writef(CPM_CLKGR,  UART2(gate)); break;
        case PORT_UART3: jz_writef(CPM_CLKGR1, UART3(gate)); break;
        default: panicf("invalid UART port %d", port);
        }
        system_enable_irq(uart_irq_num[port]);
    } else {
        system_disable_irq(uart_irq_num[port]);
        switch(port) {
        case PORT_UART0: jz_writef(CPM_CLKGR,  UART0(gate)); break;
        case PORT_UART1: jz_writef(CPM_CLKGR,  UART1(gate)); break;
        case PORT_UART2: jz_writef(CPM_CLKGR,  UART2(gate)); break;
        case PORT_UART3: jz_writef(CPM_CLKGR1, UART3(gate)); break;
        default: panicf("invalid UART port %d", port);
        }
    }
}

static dma_desc tx_dma_desc;
static struct semaphore tx_done_sem[PORT_MAX];

static uint8_t *rx_buf[PORT_MAX];
static size_t rx_available[PORT_MAX];

static struct semaphore rx_done_sem[PORT_MAX];

uint32_t uart_rx_errors[PORT_MAX];

/* Reading ULSR clears its error bits, so every read goes through here */
static uint32_t read_ulsr(uart_port_t port)
{
    uint32_t ulsr = jz_read(UART_ULSR(port));
    if (ulsr & (BM_UART_ULSR_OVER | BM_UART_ULSR_FMER |
                BM_UART_ULSR_PARER | BM_UART_ULSR_BI))
        uart_rx_errors[port]++;
    return ulsr;
}

static void uart_tx_dma_cb_0(int evt)
{
    if (evt != DMA_EVENT_COMPLETE) return;;
    semaphore_release(&tx_done_sem[0]);
}

void uart_init(uart_port_t port, int baud) {
    if((unsigned)port >= PORT_MAX)
        panicf("invalid UART port %d", port);

    uart_soc_enable(port, true);

    rx_available[port] = 0;

    semaphore_init(&tx_done_sem[port], 1, 0);
    semaphore_init(&rx_done_sem[port], 1, 0);

    jz_write(UART_ULCR(port), 0);
    jz_write(UART_UIER(port), 0);

    jz_overwritef(UART_ULCR(port), WLS(0b11));
    if(uart_set_baud(port, baud) == 0)
        panicf("UART(%d): unsupported baud %d", port, baud);
    jz_overwritef(UART_UMCR(port), MDCE(1), FCM(1));
    jz_overwritef(UART_UFCR(port), RDTR(0b11), UME(1), TFRT(1), RFRT(1), FME(1), DME(1));
    dma_set_callback(DMA_CHANNEL_UART_TX, uart_tx_dma_cb_0);
}

void uart_deinit(uart_port_t port) {
    if((unsigned)port >= PORT_MAX)
        panicf("invalid UART port %d", port);

    jz_write(UART_ULCR(port), 0);
    jz_write(UART_UIER(port), 0);
    jz_writef(UART_UFCR(port), UME(0));

    if (rx_available[port] > 0) {
        semaphore_release(&rx_done_sem[port]);
    }

    uart_soc_enable(port, false);
}

/* Assume EXCLK as the UART source; this still needs a baud-rate
 * measurement on hardware. */
int uart_set_baud(uart_port_t port, int baud) {
    /* Rates above EXCLK are unreachable; bound the divisor arithmetic. */
    if((unsigned)port >= PORT_MAX || baud <= 0 || baud > X1600_EXCLK_FREQ)
        return 0;

    uint32_t best_m, best_dl, best_rate, best_err;
    uart_calc_divisor(X1600_EXCLK_FREQ, baud,
                      &best_m, &best_dl, &best_rate, &best_err);

    if(best_m == 0)
        return 0;

    /* Framing tolerates roughly 2-3% clock error across both ends */
    if(best_err > (uint32_t)baud / 50)
        panicf("bad baud error %lu", best_err);

    jz_writef(UART_ULCR(port), DLAB(1));
    jz_write(UART_UDLLR(port), best_dl & 0xff);
    jz_write(UART_UDLHR(port), (best_dl >> 8) & 0xff);
    jz_writef(UART_ULCR(port), DLAB(0));
    jz_write(UART_UMR(port), best_m);
    jz_write(UART_UACR(port), 0);

    return best_rate;
}

void uart_empty_rx(uart_port_t port) {
    int slots = jz_read(UART_URCR(port));
    while (slots > 0 && rx_available[port] > 0) {
        *rx_buf[port] = jz_read(UART_URBR(port));
        rx_available[port]--;
        rx_buf[port]++;
        slots--;
    }
}

void uart_tx(uart_port_t port, const uint8_t *buf, size_t len) {
    uart_tx_timeout(port, buf, len, TIMEOUT_BLOCK);
}

bool uart_tx_timeout(uart_port_t port, const uint8_t *buf, size_t len,
                     int timeout) {
    long deadline = current_tick + timeout;
    assert(buf != NULL);
    assert(len > 0);
    tx_dma_desc.cm = jz_orf(DMA_CHN_CM, SAI(1), DAI(0), RDIL(7),
                              SP_V(8BIT), DP_V(8BIT), TSZ_V(AUTO),
                              STDE(0), TIE(1), LINK(0));
    tx_dma_desc.sa = PHYSADDR(buf);
    tx_dma_desc.ta = PHYSADDR(JA_UART_UTHR(port));
    tx_dma_desc.tc = len;
    tx_dma_desc.sd = 0;
    switch (port) {
        case PORT_UART0:
            tx_dma_desc.rt = jz_orf(DMA_CHN_RT, TYPE_V(UART0_TX));
            break;
        case PORT_UART1:
            tx_dma_desc.rt = jz_orf(DMA_CHN_RT, TYPE_V(UART1_TX));
            break;
        case PORT_UART2:
            tx_dma_desc.rt = jz_orf(DMA_CHN_RT, TYPE_V(UART2_TX));
            break;
        case PORT_UART3:
            tx_dma_desc.rt = jz_orf(DMA_CHN_RT, TYPE_V(UART3_TX));
            break;
        default:
            panicf("invalid UART port %d", port);
    }
    commit_dcache_range(buf, len);
    commit_dcache_range(&tx_dma_desc, sizeof(dma_desc));
    REG_DMA_CHN_DA(DMA_CHANNEL_UART_TX) = PHYSADDR(&tx_dma_desc);
    jz_writef(DMA_CHN_CS(DMA_CHANNEL_UART_TX), DES8(1), NDES(0));
    jz_set(DMA_DB, 1 << DMA_CHANNEL_UART_TX);
    jz_writef(DMA_CHN_CS(DMA_CHANNEL_UART_TX), CTE(1));
    if (semaphore_wait(&tx_done_sem[port], timeout) == OBJ_WAIT_TIMEDOUT) {
        /* Peer is holding CTS off, or isn't there at all */
        jz_writef(DMA_CHN_CS(DMA_CHANNEL_UART_TX), CTE(0));
        semaphore_wait(&tx_done_sem[port], TIMEOUT_NOBLOCK);
        jz_writef(UART_UFCR(port), TFRT(1));
        return false;
    }
    while (jz_vreadf(read_ulsr(port), UART_ULSR, TEMP) == 0) {
        if (timeout != TIMEOUT_BLOCK && TIME_AFTER(current_tick, deadline)) {
            jz_writef(UART_UFCR(port), TFRT(1));
            return false;
        }
        yield();
    }
    return true;
}

size_t uart_rx(uart_port_t port, uint8_t *buf, size_t len) {
    return uart_rx_timeout(port, buf, len, TIMEOUT_BLOCK);
}

size_t uart_rx_timeout(uart_port_t port, uint8_t *buf, size_t len,
                       int timeout) {
    rx_buf[port] = buf;
    rx_available[port] = len;
    jz_writef(UART_UIER(port), RTOIE(1), RDRIE(1));
    if (semaphore_wait(&rx_done_sem[port], timeout) == OBJ_WAIT_TIMEDOUT) {
        int irq = disable_irq_save();
        jz_writef(UART_UIER(port), RDRIE(0), RLSIE(0), RTOIE(0));
        restore_irq(irq);
        /* The IRQ may have completed the read before it was masked */
        semaphore_wait(&rx_done_sem[port], TIMEOUT_NOBLOCK);
    }
    size_t rem = rx_available[port];
    rx_available[port] = 0;
    return len - rem;
}

bool uart_pending_rx(uart_port_t port) {
    return jz_read(UART_URCR(port)) > 0;
}

void uart_irq(uart_port_t port) {
    uint32_t uiir = jz_read(UART_UIIR(port));
    if (jz_vreadf(uiir, UART_UIIR, INPEND) != 0) {
        return;
    }

    uint32_t ulsr = read_ulsr(port);

    if (jz_vreadf(ulsr, UART_ULSR, DRY) != 0) {
        bool was_avail = rx_available[port] > 0;
        uart_empty_rx(port);
        if (was_avail && rx_available[port] == 0) {
            jz_writef(UART_UIER(port), RDRIE(0), RLSIE(0), RTOIE(0));
            semaphore_release(&rx_done_sem[port]);
            return;
        }
    }

    if (jz_vreadf(uiir, UART_UIIR, INID) == 0b110) {
        jz_writef(UART_UIER(port), RDRIE(0), RLSIE(0), RTOIE(0));
        semaphore_release(&rx_done_sem[port]);
    }
}

/* INTC vector slots. Weak aliases in system-x1600.c point at UIRQ until these
 * definitions take them over. */
void UART0(void)
{
    uart_irq(PORT_UART0);
}

void UART1(void)
{
    uart_irq(PORT_UART1);
}

void UART2(void)
{
    uart_irq(PORT_UART2);
}

void UART3(void)
{
    uart_irq(PORT_UART3);
}
