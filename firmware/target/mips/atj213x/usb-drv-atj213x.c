/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2016 by Marcin Bukat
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

/* ATJ213x UDC (CAST cusb2-otg). EP0 follows the hwstub driver, the other
 * endpoints follow the boot ROM ADFU server (adfuserver_63.S), see
 * atj2137_usb.md. The core has EP0 and EP1-4 in both directions (product
 * brief: 4 endpoints + control; hwstub udcprobe), all transfer types. The
 * endpoint buffers share 4KiB of RAM, EP0's data sits at its start
 * (udcprobe.bufdiag), see BUF_BLOCK. Transfers are PIO, except bulk IN on
 * EP1/EP2, where whole packets go by DMA as in the OF (AOTG_UDC.DRV
 * FUN_800bec90): the CPU is free to read the next data meanwhile. */

#include "config.h"
#include "usb.h"
#include "usb_drv.h"

#include "cpu.h"
#include "system.h"
#include "kernel.h"
#include "panic.h"

#include "usb_ch9.h"
#include "usb_core.h"
#include <inttypes.h>
#include <string.h>

#include "intc-atj213x.h"
#include "cmu-atj213x.h"
#include "regs/regs-udc.h"
#include "regs/regs-intc.h"
#include "dma-atj213x.h"
#include "logf.h"

#define EP0_SIZE            64

/* EP1-4 registers by number; regs-udc.h covers EP1/EP2 only and gets the
 * byte registers wrong (32 bit at odd addresses) */
#define UDC_REG8(off)       (*(volatile uint8_t *)(0xb00e0000 + (off)))
#define UDC_REG32(off)      (*(volatile uint32_t *)(0xb00e0000 + (off)))
#define EP_BCL              0
#define EP_BCH              1
#define EP_CON              2
#define EP_CS               3
#define EP_REG(n, in, r)    UDC_REG8(0x08 + 8 * ((n) - 1) + ((in) ? 4 : 0) + (r))
#define EP_FIFO(n)          (&UDC_REG32(0x80 + 4 * (n)))
#define EP_STADDR(n, in)    UDC_REG32(((in) ? 0x340 : 0x300) + 4 * (n))
/* device mode max packet sizes live in the host direction registers */
#define EP_MAXPCKL(n, in)   UDC_REG8(((in) ? 0x3e0 : 0x1e0) + 2 * (n))
#define EP_MAXPCKH(n, in)   UDC_REG8(((in) ? 0x3e0 : 0x1e0) + 2 * (n) + 1)

/* EP0CS */
#define EP0CS_IN_BUSY       0x04
#define EP0CS_NAK           0x02    /* write 1: end the status stage */
#define EP0CS_STALL         0x01

/* OUTnCS / INnCS */
#define EPCS_BUSY           0x02    /* sub-buffer owned by the USB side */

/* OUTnCON / INnCON */
#define EPCON_ENABLE        0x80
#define EPCON_STALL         0x40
#define EPCON_TYPE(t)       (((t) & 3) << 2)
#define EPCON_BUFS(n)       (((n) - 1) & 3)    /* 1-4 sub-buffers */

/* ENDPRST */
#define ENDPRST_FIFO        0x40
#define ENDPRST_TOGGLE      0x20
#define ENDPRST_IN          0x10

/* USBIRQ / USBIEN */
#define USBIRQ_HS           0x20
#define USBIRQ_RESET        0x10
#define USBIRQ_SETUP_DATA   0x01

/* Endpoint buffer RAM in 512 byte blocks, one block per sub-buffer. Only the
 * low 4KiB work: the start address takes values up to 8KiB and reads there
 * give stable data, but an IN endpoint at 0x1200 sent junk (the OF stays
 * below 4KiB too).
 *
 * Bulk endpoints get four sub-buffers, like the OF (with one the host waits
 * for the refill after every packet; bulk IN with two read 6.4 instead of
 * 7.4MB/s), fewer when the RAM runs short. Mass storage fills the 4KiB:
 * OUT at 0, IN at 0x800, the OF's layout. Bulk IN with four at 0x600 and OUT
 * with two at 0x200 (room for another endpoint) corrupted data, maybe a quad buffer wants
 * a 2KiB aligned start: unresolved.
 *
 * EP0's data sits at the start of the RAM too (udcprobe.bufdiag). Mass
 * storage has no control transfer with an OUT data stage, so its OUT
 * buffers share the block, as in the OF; set BUF_EP0_BLOCKS to 1 to keep
 * it free (a class with SET_REPORT / SET_LINE_CODING needs that). */
#define BUF_BLOCK           512
#define BUF_BLOCKS          8
#define BUF_EP0_BLOCKS      0

/* Bulk DMA (UDC_DMAEPSEL can select EP1 and EP2 only, one endpoint at a
 * time: IN and OUT share the channel, as in the OF). The UDC is reached
 * through the special DMA channels 4-7, a bus channel (0-3) never gets its
 * request; the OF uses channel 6 (live registers, of_dmaregs.py). Other
 * endpoints, short packets and an endpoint whose DMA got stuck go by PIO. */
#define DMA_CH_USB          6
/* SDRAM to the FIFO register and back: 32 bit, the FIFO side fixed,
 * trigger 23 (UDC); the OF's mode words (AOTG_UDC.DRV FUN_800bec90) */
#define DMA_MODE_TO_UDC     0x1bc0084
#define DMA_MODE_FROM_UDC   0x8401bc

/* bounded busy waits: these run in the interrupt handler too, where the
 * tick does not advance */
#define SPIN_MAX            200000

struct endpoint_t
{
    int ep_num;
    int dir;                    /* DIR_IN / DIR_OUT */
    int type;
    int maxpkt;
    bool enabled;
    int block;                  /* first buffer block */
    int nbufs;                  /* sub-buffers */
    uint8_t *buf;
    int len;                    /* size of the transfer */
    int cnt;                    /* bytes still to transfer */
    bool zlp;                   /* end with a zero length packet */
    int dma;                    /* bytes in the running IN DMA, 0 none */
    volatile bool busy;
    bool wait;                  /* a sender blocks on complete */
    int result;
    struct semaphore complete;
    /* usb_drv_watch() */
    const uint8_t *last_buf;
    int idle_ticks;
};

static struct endpoint_t ep0[2] =
{
    [DIR_OUT] = { .ep_num = 0, .dir = DIR_OUT, .type = USB_ENDPOINT_XFER_CONTROL },
    [DIR_IN]  = { .ep_num = 0, .dir = DIR_IN,  .type = USB_ENDPOINT_XFER_CONTROL },
};
/* EP1-4, [0] unused */
static struct endpoint_t eps[USB_NUM_ENDPOINTS][2];

/* used buffer blocks */
static uint16_t buf_used;

static int ep0_wlength;         /* wLength of the request being handled */
static bool ep0_status_out;     /* status OUT armed, ends with the data IN */
static volatile int udc_speed;  /* 0 = FS, 1 = HS */

struct usb_drv_ep_spec usb_drv_ep_specs[USB_NUM_ENDPOINTS] =
{
    [0] = {{ USB_ENDPOINT_XFER_CONTROL, USB_ENDPOINT_XFER_CONTROL }},
    /* EP1 IN unused: mass storage IN goes to EP2, the endpoint the OF
     * does IN DMA on (a DMA on EP1 IN never got a request) */
    [1] = {{ USB_ENDPOINT_TYPE_ANY,     USB_ENDPOINT_TYPE_NONE }},
    [2] = {{ USB_ENDPOINT_TYPE_ANY,     USB_ENDPOINT_TYPE_ANY }},
    [3] = {{ USB_ENDPOINT_TYPE_ANY,     USB_ENDPOINT_TYPE_ANY }},
    [4] = {{ USB_ENDPOINT_TYPE_ANY,     USB_ENDPOINT_TYPE_ANY }},
};
uint8_t usb_drv_ep_specs_flags = 0;

/* ---- buffer copies: the core's buffers allow 32 bit access only ---- */

/* EP0 data buffers are linear, the bulk FIFOs are one register */
static void copy_from_udc(uint8_t *dst, volatile uint32_t *reg, int sz,
                          bool fifo)
{
    while(sz > 0)
    {
        uint32_t w = *reg;
        if(!fifo)
        {
            reg++;
        }
        if(sz >= 4 && !((uintptr_t)dst & 3))
        {
            *(uint32_t *)dst = w;
            dst += 4;
            sz -= 4;
            continue;
        }
        for(int i = 0; i < 4 && sz > 0; i++, sz--)
        {
            *dst++ = w;
            w >>= 8;
        }
    }
}

static void copy_to_udc(volatile uint32_t *reg, const uint8_t *src, int sz,
                        bool fifo)
{
    while(sz > 0)
    {
        uint32_t w;
        if(sz >= 4 && !((uintptr_t)src & 3))
        {
            w = *(const uint32_t *)src;
        }
        else
        {
            w = 0;
            for(int i = 0; i < 4 && i < sz; i++)
            {
                w |= (uint32_t)src[i] << (8 * i);
            }
        }
        *reg = w;
        if(!fifo)
        {
            reg++;
        }
        src += 4;
        sz -= 4;
    }
}

static void ep_fifo_reset(int ep_num, bool in)
{
    uint8_t sel = (in ? ENDPRST_IN : 0) | ep_num;
    UDC_ENDPRST = sel;
    UDC_ENDPRST = sel | ENDPRST_FIFO | ENDPRST_TOGGLE;
}

/* ---- transfer completion ---- */

static void ep_done(struct endpoint_t *endp, int result)
{
    if(!endp->busy)
    {
        return;
    }
    endp->busy = false;
    endp->result = result;
    usb_core_transfer_complete(endp->ep_num,
                               endp->dir == DIR_IN ? USB_DIR_IN : USB_DIR_OUT,
                               result, result ? 0 : endp->len - endp->cnt);
    if(endp->wait)
    {
        semaphore_release(&endp->complete);
    }
}

static void ep_dma_stop(struct endpoint_t *endp);

static void ep_cancel(struct endpoint_t *endp)
{
    bool out_dma = endp->dir == DIR_OUT && endp->dma;
    ep_dma_stop(endp);
    if(out_dma)
    {
        /* what the DMA left half read must not come out as the start of
         * the next transfer (the OF resets the FIFO on an abort too) */
        ep_fifo_reset(endp->ep_num, false);
    }
    if(!endp->busy)
    {
        return;
    }
    endp->busy = false;
    endp->result = -1;
    if(endp->wait)
    {
        semaphore_release(&endp->complete);
    }
}

/* ---- EP0 ---- */

static void ep0_write_packet(void)
{
    struct endpoint_t *in = &ep0[DIR_IN];
    int n = MIN(in->cnt, EP0_SIZE);

    for(int spin = 0; (UDC_EP0CS & EP0CS_IN_BUSY) && spin < SPIN_MAX; spin++)
    {
    }
    copy_to_udc(&UDC_EP0INDAT, in->buf, n, false);
    in->buf += n;
    in->cnt -= n;
    /* writing the byte count arms the buffer */
    UDC_IN0BC = n;
}

/* status stage of a control read: release the handshake once the data
 * stage is over */
static void ep0_finish_status_out(void)
{
    if(!ep0_status_out)
    {
        return;
    }
    ep0_status_out = false;
    UDC_EP0CS = EP0CS_NAK;
    ep_done(&ep0[DIR_OUT], 0);
}

static void ep0_in_intr(void)
{
    struct endpoint_t *in = &ep0[DIR_IN];
    if(!in->busy)
    {
        return;
    }
    if(in->cnt > 0)
    {
        ep0_write_packet();
    }
    else if(in->zlp)
    {
        in->zlp = false;
        UDC_IN0BC = 0;
    }
    else
    {
        ep_done(in, 0);
        ep0_finish_status_out();
    }
}

static void ep0_out_intr(void)
{
    struct endpoint_t *out = &ep0[DIR_OUT];
    if(!out->busy || ep0_status_out)
    {
        return;
    }
    int n = UDC_OUT0BC;
    copy_from_udc(out->buf, &UDC_EP0OUTDAT, MIN(n, out->cnt), false);
    out->buf += MIN(n, out->cnt);
    out->cnt -= MIN(n, out->cnt);
    if(n < EP0_SIZE || out->cnt == 0)
    {
        ep_done(out, 0);
    }
    else
    {
        UDC_OUT0BC = 0;     /* any write re-arms the buffer */
    }
}

/* end the EP0 transfers of a request the host abandoned, OUT first: in a
 * control read the core expects the status OUT before the data IN */
static void ep0_fail_transfers(void)
{
    ep0_status_out = false;
    ep_done(&ep0[DIR_OUT], -1);
    ep_done(&ep0[DIR_IN], -1);
}

static void ep0_setup_received(void)
{
    union
    {
        uint32_t words[2];
        struct usb_ctrlrequest req;
    } setup;

    /* 32 bit access only */
    setup.words[0] = (&UDC_SETUPDAT)[0];
    setup.words[1] = (&UDC_SETUPDAT)[1];
    logf("udc: setup %08lx %08lx", setup.words[0], setup.words[1]);

    ep0_fail_transfers();

    if(usb_drv_is_set_address(&setup.req))
    {
        /* the core takes the address by itself, only the status stage is
         * left to do */
        UDC_EP0CS = EP0CS_NAK;
        usb_core_notify_set_address(setup.req.wValue & 0x7f);
        return;
    }

    ep0_wlength = setup.req.wLength;
    usb_core_setup_received(&setup.req);
}

static int ep0_send(void *ptr, int length)
{
    struct endpoint_t *in = &ep0[DIR_IN];

    if(length == 0)
    {
        /* status stage of a control write / no-data request */
        UDC_EP0CS = EP0CS_NAK;
        in->busy = true;
        in->len = in->cnt = 0;
        ep_done(in, 0);
        return 0;
    }

    /* never send more than asked for, and end a short answer that fills
     * whole packets with a zero length packet */
    if(length > ep0_wlength)
    {
        length = ep0_wlength;
    }
    in->buf = ptr;
    in->len = in->cnt = length;
    in->zlp = length < ep0_wlength && length % EP0_SIZE == 0;
    in->wait = false;
    in->busy = true;
    in->result = 0;
    ep0_write_packet();
    return 0;
}

static int ep0_recv(void *ptr, int length)
{
    struct endpoint_t *out = &ep0[DIR_OUT];

    out->buf = ptr;
    out->len = out->cnt = length;
    out->wait = false;
    out->busy = true;
    out->result = 0;

    if(length > 0)
    {
        /* data stage of a control write: any write arms the buffer */
        UDC_OUT0BC = 0;
        return 0;
    }

    /* status stage of a control read. The core arms it before it sends
     * the data, so with a data stage to come it ends with the data. A
     * control read the core answers with no data at all is left pending
     * until the next SETUP ends it. */
    if(ep0[DIR_IN].busy || ep0_wlength > 0)
    {
        ep0_status_out = true;
    }
    else
    {
        UDC_EP0CS = EP0CS_NAK;
        ep_done(out, 0);
    }
    return 0;
}

/* ---- EP1-4 ---- */

/* the caller made sure a sub-buffer is free */
static void ep_in_write_packet(struct endpoint_t *in)
{
    int n = MIN(in->cnt, in->maxpkt);
    int num = in->ep_num;

    copy_to_udc(EP_FIFO(num), in->buf, n, true);
    in->buf += n;
    in->cnt -= n;
    EP_REG(num, true, EP_BCL) = n & 0xff;
    EP_REG(num, true, EP_BCH) = n >> 8;
    EP_REG(num, true, EP_CS) = 0;      /* hand the buffer to the USB side */
}

static struct dma_hwinfo_t dma_hw;
static struct endpoint_t *dma_ep;   /* the endpoint the channel works for */
static uint8_t fifoctrl_pio;
static bool in_dma_off, out_dma_off; /* a DMA got stuck: PIO from then on */

/* why: 1 no progress, 2 bus reset during the DMA */
static void ep_dma_fail(void)
{
    if(dma_ep->dir == DIR_IN)
    {
        in_dma_off = true;
    }
    else
    {
        out_dma_off = true;
    }
}
static void ep_in_fill(struct endpoint_t *in);
static void ep_out_drain(struct endpoint_t *out);

static void ep_dma_stop(struct endpoint_t *endp)
{
    if(endp != dma_ep)
    {
        return;
    }
    dma_stop(DMA_CH_USB);
    /* the OF leaves the endpoint selected without DMA after an OUT DMA
     * (0x01 for EP1 OUT), IN gets back what was there */
    UDC_FIFOCTRL = endp->dir == DIR_OUT ? endp->ep_num : fifoctrl_pio;
    /* Sub-buffers that changed hands during the DMA left the flag set
     * without an interrupt, and the line rises on new events only: a CSW
     * queued behind IN data then waited for the tick backstop (lost IN).
     * Clear it after enabling; the callers poll EP_CS anyway. */
    if(endp->dir == DIR_IN)
    {
        UDC_IN04IEN |= 1 << endp->ep_num;
        UDC_IN04IRQ = 1 << endp->ep_num;
    }
    else
    {
        UDC_OUT04IEN |= 1 << endp->ep_num;
        UDC_OUT04IRQ = 1 << endp->ep_num;
    }
    dma_ep = NULL;
    endp->dma = 0;
}

/* DMA interrupt: the data is in the FIFO, the full packets are armed. The
 * rest (a short packet, a zero length one) goes by PIO. */
static void ep_in_dma_done(void)
{
    struct endpoint_t *in = dma_ep;
    if(!in)
    {
        return;
    }
    int n = in->dma;
    ep_dma_stop(in);
    in->buf += n;
    in->cnt -= n;
    ep_in_fill(in);
}

/* whole packets of the transfer by DMA; false: PIO it */
static bool ep_in_dma_start(struct endpoint_t *in)
{
    uint8_t sel;
    if(in->ep_num == 1)
    {
        sel = BV_UDC_DMAEPSEL_EP_SEL__EP1_IN;
    }
    else if(in->ep_num == 2)
    {
        sel = BV_UDC_DMAEPSEL_EP_SEL__EP2_IN;
    }
    else
    {
        return false;
    }
    uint32_t a = (uint32_t)in->buf;
    int n = in->cnt - in->cnt % in->maxpkt;
    if(in_dma_off || dma_ep || in->type != USB_ENDPOINT_XFER_BULK || n == 0 ||
       (a & 3) || !ATJ_IS_DRAM(a, (uint32_t)n))
    {
        return false;
    }
    /* packets queued by PIO before go out first: the FIFO is in order */
    commit_dcache_range(in->buf, n);
    in->dma = n;
    dma_ep = in;
    /* the sub-buffers freed meanwhile are the DMA's business */
    UDC_IN04IEN &= ~(1 << in->ep_num);
    fifoctrl_pio = UDC_FIFOCTRL;
    UDC_DMAEPSEL = sel;
    UDC_FIFOCTRL = BM_UDC_FIFOCTRL_DMA | BM_UDC_FIFOCTRL_DIR | in->ep_num;
    dma_hw.src = PHYSADDR(a);
    dma_hw.dst = PHYSADDR((uint32_t)EP_FIFO(in->ep_num));
    dma_hw.mode = DMA_MODE_TO_UDC;
    dma_hw.cnt = n;
    dma_setup(DMA_CH_USB, &dma_hw, ep_in_dma_done);
    dma_continue(DMA_CH_USB);
    return true;
}

/* DMA interrupt: whole packets are in memory and their sub-buffers went
 * back to the USB side. The rest (a short last packet) comes by PIO. */
static void ep_out_dma_done(void)
{
    struct endpoint_t *out = dma_ep;
    if(!out)
    {
        return;
    }
    int n = out->dma;
    ep_dma_stop(out);
    discard_dcache_range(out->buf, n);
    out->buf += n;
    out->cnt -= n;
    if(out->cnt == 0)
    {
        ep_done(out, 0);
        return;
    }
    ep_out_drain(out);
}

/* The rest of an OUT transfer by DMA, whole packets, the ones already
 * waiting in the sub-buffers too, as the OF does (AOTG_UDC.DRV
 * FUN_800bf480): only with at least two packets to come, so the CBW (one
 * packet armed) and a short packet never leave a DMA waiting for data that
 * does not come. false: PIO it. */
static bool ep_out_dma_start(struct endpoint_t *out)
{
    uint8_t sel;
    if(out->ep_num == 1)
    {
        sel = BV_UDC_DMAEPSEL_EP_SEL__EP1_OUT;
    }
    else if(out->ep_num == 2)
    {
        sel = BV_UDC_DMAEPSEL_EP_SEL__EP2_OUT;
    }
    else
    {
        return false;
    }
    uint32_t a = (uint32_t)out->buf;
    int n = out->cnt - out->cnt % out->maxpkt;
    if(out_dma_off || dma_ep || out->type != USB_ENDPOINT_XFER_BULK ||
       n < 2 * out->maxpkt || (a & (CACHEALIGN_SIZE - 1)) ||
       !ATJ_IS_DRAM(a, (uint32_t)n))
    {
        return false;
    }
    discard_dcache_range(out->buf, n);
    out->dma = n;
    dma_ep = out;
    /* the packets are the DMA's business */
    UDC_OUT04IEN &= ~(1 << out->ep_num);
    fifoctrl_pio = UDC_FIFOCTRL;
    UDC_DMAEPSEL = sel;
    UDC_FIFOCTRL = BM_UDC_FIFOCTRL_DMA | out->ep_num;
    dma_hw.src = PHYSADDR((uint32_t)EP_FIFO(out->ep_num));
    dma_hw.dst = PHYSADDR(a);
    dma_hw.mode = DMA_MODE_FROM_UDC;
    dma_hw.cnt = n;
    dma_setup(DMA_CH_USB, &dma_hw, ep_out_dma_done);
    dma_continue(DMA_CH_USB);
    return true;
}

/* Queue packets while a sub-buffer is free. The transfer is complete once
 * its last packet is queued: the FIFO sends in order, so whatever is queued
 * next (the CSW after the data) still goes out after it, and the data has
 * been copied already. The IN interrupt (a sub-buffer freed) and a stale
 * one after the transfer ended both just call this again. */
static void ep_in_fill(struct endpoint_t *in)
{
    while(in->busy)
    {
        if(in->dma)
        {
            return;     /* ep_in_dma_done() continues */
        }
        if(in->cnt == 0 && !in->zlp)
        {
            ep_done(in, 0);
            return;
        }
        if(ep_in_dma_start(in))
        {
            return;
        }
        if(EP_REG(in->ep_num, true, EP_CS) & EPCS_BUSY)
        {
            return;     /* all sub-buffers queued: wait for the interrupt */
        }
        if(in->cnt == 0)
        {
            in->zlp = false;
        }
        ep_in_write_packet(in);
    }
}

/* take every packet the sub-buffers hold while a transfer is armed */
static void ep_out_drain(struct endpoint_t *out)
{
    int num = out->ep_num;

    if(out->dma)
    {
        return;     /* ep_out_dma_done() continues */
    }
    if(out->busy && ep_out_dma_start(out))
    {
        return;
    }
    while(out->busy && !(EP_REG(num, false, EP_CS) & EPCS_BUSY))
    {
        int n = (EP_REG(num, false, EP_BCH) << 8) | EP_REG(num, false, EP_BCL);
        int take = MIN(n, out->cnt);
        copy_from_udc(out->buf, EP_FIFO(num), take, true);
        EP_REG(num, false, EP_CS) = 0;     /* give the sub-buffer back */
        out->buf += take;
        out->cnt -= take;
        if(n < out->maxpkt || out->cnt == 0)
        {
            ep_done(out, n > take ? -1 : 0);
        }
    }
}

/* first fit, returns the first block or -1 */
static int buf_alloc(int blocks)
{
    uint16_t mask = (1u << blocks) - 1;
    for(int first = 0; first + blocks <= BUF_BLOCKS; first++)
    {
        if(!(buf_used & (mask << first)))
        {
            buf_used |= mask << first;
            return first;
        }
    }
    return -1;
}

static void buf_free(int first, int blocks)
{
    buf_used &= ~(((1u << blocks) - 1) << first);
}

static struct endpoint_t *ep_get(int endpoint, bool in)
{
    int num = EP_NUM(endpoint);
    if(num < 1 || num >= USB_NUM_ENDPOINTS)
    {
        return NULL;
    }
    return &eps[num][in ? DIR_IN : DIR_OUT];
}

void usb_drv_ep_init(const struct usb_drv_ep_alloc_ctx* ctx, int ep)
{
    int num = EP_NUM(ep);
    int dir = EP_DIR(ep);
    bool in = dir == DIR_IN;
    struct endpoint_t *endp = &eps[num][dir];
    int type = ctx->type[num][dir];
    int maxpkt = ctx->max_packet_size[num][dir];

    /* the buffers hold 512 bytes per sub-buffer */
    if(type == USB_ENDPOINT_XFER_BULK || maxpkt <= 0 || maxpkt > BUF_BLOCK)
    {
        maxpkt = usb_drv_port_speed() ? BUF_BLOCK : 64;
    }

    int nbufs;
    if(type == USB_ENDPOINT_XFER_BULK)
    {
        nbufs = 4;
    }
    else if(type == USB_ENDPOINT_XFER_ISOC)
    {
        nbufs = 2;
    }
    else
    {
        nbufs = 1;
    }
    int block = -1;
    for(; nbufs > 0; nbufs /= 2)
    {
        block = buf_alloc(nbufs);
        if(block >= 0)
        {
            break;
        }
    }
    if(block < 0)
    {
        panicf("usb: no buffer for ep%d %s", num, in ? "IN" : "OUT");
    }

    endp->type = type;
    endp->maxpkt = maxpkt;
    endp->block = block;
    endp->nbufs = nbufs;

    EP_MAXPCKL(num, in) = maxpkt & 0xff;
    EP_MAXPCKH(num, in) = maxpkt >> 8;
    EP_STADDR(num, in) = block * BUF_BLOCK;
    EP_REG(num, in, EP_CON) = EPCON_ENABLE | EPCON_TYPE(type) | EPCON_BUFS(nbufs);
    ep_fifo_reset(num, in);
    if(in)
    {
        UDC_IN04IRQ = 1 << num;
        UDC_IN04IEN |= 1 << num;
    }
    else
    {
        UDC_OUT04IRQ = 1 << num;
        UDC_OUT04IEN |= 1 << num;
    }
    endp->enabled = true;
    logf("udc: ep%d %s type %d maxpkt %d bufs %d at %x", num, in ? "IN" : "OUT",
         type, maxpkt, nbufs, block * BUF_BLOCK);
}

void usb_drv_ep_deinit(const struct usb_drv_ep_alloc_ctx* ctx, int ep)
{
    (void)ctx;
    int num = EP_NUM(ep);
    bool in = EP_DIR(ep) == DIR_IN;
    struct endpoint_t *endp = ep_get(ep, in);

    if(!endp || !endp->enabled)
    {
        return;
    }

    int oldlevel = disable_irq_save();
    if(in)
    {
        UDC_IN04IEN &= ~(1 << num);
    }
    else
    {
        UDC_OUT04IEN &= ~(1 << num);
    }
    EP_REG(num, in, EP_CON) &= ~EPCON_ENABLE;
    ep_cancel(endp);
    endp->enabled = false;
    buf_free(endp->block, endp->nbufs);
    restore_irq(oldlevel);
}

/* SET_ADDRESS is done in ep0_setup_received(), the UDC latches the address
 * itself */
void usb_drv_set_address(int address)
{
    (void)address;
}

static int _usb_drv_send(int endpoint, void *ptr, int length, bool block)
{
    if(EP_NUM(endpoint) == 0)
    {
        int oldlevel = disable_irq_save();
        int rc = ep0_send(ptr, length);
        restore_irq(oldlevel);
        return rc;
    }

    struct endpoint_t *in = ep_get(endpoint, true);
    if(!in || !in->enabled)
    {
        return -1;
    }

    /* drop a release left over from a transfer that ended after its
     * waiter had already given up */
    if(block)
    {
        semaphore_wait(&in->complete, TIMEOUT_NOBLOCK);
    }

    int oldlevel = disable_irq_save();
    in->buf = ptr;
    in->len = in->cnt = length;
    in->zlp = length == 0;      /* a zero length transfer is one empty packet */
    in->wait = block;
    in->busy = true;
    in->result = 0;
    ep_in_fill(in);
    restore_irq(oldlevel);

    if(!block)
    {
        return 0;
    }

    /* not forever: a host that gave up on the transfer would wedge the
     * calling thread for good */
    if(semaphore_wait(&in->complete, HZ) == OBJ_WAIT_TIMEDOUT)
    {
        oldlevel = disable_irq_save();
        bool pending = in->busy;
        if(pending && in->cnt == 0 && !in->zlp &&
           !(EP_REG(in->ep_num, true, EP_CS) & EPCS_BUSY))
        {
            /* the last packet went out, its interrupt got lost */
            ep_done(in, 0);
            pending = false;
        }
        in->busy = false;
        restore_irq(oldlevel);
        if(pending)
        {
            return -1;
        }
    }
    return in->result;
}

int usb_drv_send(int endpoint, void *ptr, int length)
{
    return _usb_drv_send(endpoint, ptr, length, true);
}

int usb_drv_send_nonblocking(int endpoint, void *ptr, int length)
{
    return _usb_drv_send(endpoint, ptr, length, false);
}

int usb_drv_recv_nonblocking(int endpoint, void* ptr, int length)
{
    int oldlevel = disable_irq_save();
    int rc = 0;

    if(EP_NUM(endpoint) == 0)
    {
        rc = ep0_recv(ptr, length);
    }
    else
    {
        struct endpoint_t *out = ep_get(endpoint, false);
        if(out && out->enabled)
        {
            out->buf = ptr;
            out->len = out->cnt = length;
            out->wait = false;
            out->busy = true;
            out->result = 0;
            /* packets may already be waiting in the sub-buffers */
            ep_out_drain(out);
        }
        else
        {
            rc = -1;
        }
    }

    restore_irq(oldlevel);
    return rc;
}

/* after a bus reset nothing armed before it will ever complete; blocked
 * senders are woken with an error */
void usb_drv_cancel_all_transfers(void)
{
    int oldlevel = disable_irq_save();
    for(int num = 1; num < USB_NUM_ENDPOINTS; num++)
    {
        for(int dir = 0; dir < 2; dir++)
        {
            struct endpoint_t *endp = &eps[num][dir];
            ep_cancel(endp);
            if(endp->enabled)
            {
                ep_fifo_reset(num, dir == DIR_IN);
            }
        }
    }
    restore_irq(oldlevel);
}

void usb_drv_set_test_mode(int mode)
{
    (void)mode;
}

int usb_drv_port_speed(void)
{
    return udc_speed;
}

bool usb_drv_stalled(int endpoint, bool in)
{
    if(EP_NUM(endpoint) == 0)
    {
        return UDC_EP0CS & EP0CS_STALL;
    }
    if(!ep_get(endpoint, in))
    {
        return false;
    }
    return EP_REG(EP_NUM(endpoint), in, EP_CON) & EPCON_STALL;
}

void usb_drv_stall(int endpoint, bool stall, bool in)
{
    int num = EP_NUM(endpoint);

    if(num == 0)
    {
        /* protocol stall, the next SETUP ends it */
        if(stall)
        {
            UDC_EP0CS = EP0CS_STALL;
        }
        return;
    }
    if(!ep_get(endpoint, in))
    {
        return;
    }

    volatile uint8_t *con = &EP_REG(num, in, EP_CON);
    if(stall)
    {
        *con |= EPCON_STALL;
    }
    else
    {
        *con &= ~EPCON_STALL;
        /* clearing a halt resets the data toggle only: mass storage queues
         * the CSW behind the halt (a rejected command), a FIFO reset here
         * threw it away and the host timed out and reset the device */
        uint8_t sel = (in ? ENDPRST_IN : 0) | num;
        UDC_ENDPRST = sel;
        UDC_ENDPRST = sel | ENDPRST_TOGGLE;
    }
}

void usb_drv_startup(void)
{
}

/* once per connection, called by usb_core_init(). The bus connect happens
 * in usb_drv_connect(), once the core is set up. */
/* Backstop for a lost interrupt: an IN transfer whose buffer the USB side
 * gave back two ticks in a row without progress, or OUT packets waiting
 * for an armed transfer. Runs in the tick interrupt. */
static void usb_drv_watch(void)
{
    /* A DMA that makes no progress: give up on it and on DMA for that
     * direction. Whole packets moved go on from there by PIO, the host sees
     * a delay; else the transfer fails. IN: half a second; OUT one second,
     * the host may take its time sending. */
    static uint32_t dma_rem;
    static int dma_idle;
    struct endpoint_t *d = dma_ep;
    if(d)
    {
        uint32_t rem = DMAC_DMA_REM(DMA_CH_USB);
        if(rem != dma_rem)
        {
            dma_rem = rem;
            dma_idle = 0;
        }
        else if(++dma_idle >= (d->dir == DIR_IN ? HZ / 2 : HZ))
        {
            int moved = d->dma - (int)rem;
            dma_idle = 0;
            ep_dma_fail();
            ep_dma_stop(d);
            if(moved >= 0 && moved % d->maxpkt == 0)
            {
                if(d->dir == DIR_OUT)
                {
                    discard_dcache_range(d->buf, moved);
                }
                d->buf += moved;
                d->cnt -= moved;
                if(d->dir == DIR_IN)
                {
                    ep_in_fill(d);
                }
                else
                {
                    ep_out_drain(d);
                }
            }
            else
            {
                ep_done(d, -1);
            }
        }
    }
    else
    {
        dma_idle = 0;
    }
    for(int num = 1; num < USB_NUM_ENDPOINTS; num++)
    {
        struct endpoint_t *in = &eps[num][DIR_IN];
        if(in->busy && !in->dma && !(EP_REG(num, true, EP_CS) & EPCS_BUSY))
        {
            if(in->buf == in->last_buf && ++in->idle_ticks >= 2)
            {
                in->idle_ticks = 0;
                /* the flag of the lost completion must not complete the
                 * next transfer later */
                UDC_IN04IRQ = 1 << num;
                ep_in_fill(in);
            }
            else if(in->buf != in->last_buf)
            {
                in->idle_ticks = 0;
            }
            in->last_buf = in->buf;
        }
        else
        {
            in->idle_ticks = 0;
        }

        struct endpoint_t *out = &eps[num][DIR_OUT];
        if(out->busy && !out->dma && !(EP_REG(num, false, EP_CS) & EPCS_BUSY))
        {
            ep_out_drain(out);
        }
    }
}

void usb_drv_init(void)
{
    semaphore_init(&ep0[DIR_OUT].complete, 1, 0);
    semaphore_init(&ep0[DIR_IN].complete, 1, 0);
    ep0[DIR_OUT].busy = ep0[DIR_IN].busy = false;
    for(int num = 1; num < USB_NUM_ENDPOINTS; num++)
    {
        for(int dir = 0; dir < 2; dir++)
        {
            struct endpoint_t *endp = &eps[num][dir];
            memset(endp, 0, sizeof(*endp));
            endp->ep_num = num;
            endp->dir = dir;
            semaphore_init(&endp->complete, 1, 0);
        }
    }
    buf_used = (1u << BUF_EP0_BLOCKS) - 1;
    ep0_status_out = false;
    udc_speed = 0;

    atj213x_clk_enable(BP_CMU_DEVCLKEN_USBC);

    /* stay off the bus until usb_drv_connect() */
    UDC_USBCS |= BM_UDC_USBCS_SOFT_CONNECT;

    ep_fifo_reset(0, true);
    ep_fifo_reset(0, false);

    /* clear all pending interrupts */
    UDC_USBIRQ = 0xff;
    UDC_OTGIRQ = 0xff;
    UDC_IN04IRQ = 0xff;
    UDC_OUT04IRQ = 0xff;
    UDC_USBEIRQ = 0x50;     /* with 0x40 there is an irq storm */

    UDC_USBIEN = USBIRQ_HS | USBIRQ_RESET | USBIRQ_SETUP_DATA;
    UDC_OTGIEN = 0;
    UDC_IN04IEN = 1;
    UDC_OUT04IEN = 1;

    atj213x_intc_unmask(BP_INTC_MSK_USB);
    tick_add_task(usb_drv_watch);
}

/* Present ourselves to the host. The boot ROM, adfuload or hwstub may have
 * left the controller enumerated as another device: drop off the bus first
 * so the host enumerates us afresh. */
void usb_drv_connect(void)
{
    UDC_USBCS |= BM_UDC_USBCS_SOFT_CONNECT;
    mdelay(20);
    UDC_USBCS &= ~BM_UDC_USBCS_SOFT_CONNECT;
}

/* The clock stays on: usb_detect() reads OTGSTATUS */
void usb_drv_exit(void)
{
    tick_remove_task(usb_drv_watch);
    UDC_USBCS |= BM_UDC_USBCS_SOFT_CONNECT;
    atj213x_intc_mask(BP_INTC_MSK_USB);
    usb_drv_cancel_all_transfers();
    int oldlevel = disable_irq_save();
    ep0_fail_transfers();
    restore_irq(oldlevel);
}

void INT_USB(void)
{
    /* An event that comes in while the handler runs (a packet sent from
     * here completes within microseconds) does not raise the line again:
     * handle until nothing enabled is pending. */
    for(int pass = 0; pass < 8; pass++)
    {
        unsigned int usbirq = UDC_USBIRQ;
        unsigned int inirq = UDC_IN04IRQ;
        unsigned int outirq = UDC_OUT04IRQ;
        unsigned int otgirq = UDC_OTGIRQ;

        /* clear everything that is set, also what is not enabled: a pending
         * flag keeps the interrupt line up (an irq storm when only the
         * enabled ones were cleared). Clear before handling: handling arms
         * the next packets. */
        UDC_USBIRQ = usbirq;
        UDC_IN04IRQ = inirq;
        UDC_OUT04IRQ = outirq;
        UDC_OTGIRQ = otgirq;

        usbirq &= UDC_USBIEN;
        inirq &= UDC_IN04IEN;
        outirq &= UDC_OUT04IEN;
        if(!(usbirq | inirq | outirq))
        {
            break;
        }
        if(usbirq & USBIRQ_RESET)
        {
            udc_speed = 0;
            if(dma_ep)
            {
                ep_dma_fail();
            }
            ep_fifo_reset(0, true);
            ep_fifo_reset(0, false);
            usb_drv_cancel_all_transfers();
            ep0_fail_transfers();
            usb_core_bus_reset();
            /* completions from before the reset are stale */
            inirq = outirq = 0;
        }
        if(usbirq & USBIRQ_HS)
        {
            udc_speed = 1;
        }

        /* EP0 completions before a SETUP: when both are pending, the
         * completion belongs to the older request, which the SETUP ends */
        if(inirq & 1)
        {
            ep0_in_intr();
        }
        if(outirq & 1)
        {
            ep0_out_intr();
        }
        if(usbirq & USBIRQ_SETUP_DATA)
        {
            ep0_setup_received();
        }

        for(int num = 1; num < USB_NUM_ENDPOINTS; num++)
        {
            if(outirq & (1 << num))
            {
                ep_out_drain(&eps[num][DIR_OUT]);
            }
            if(inirq & (1 << num))
            {
                ep_in_fill(&eps[num][DIR_IN]);
            }
        }
    }

    UDC_USBEIRQ = 0x50;
}
