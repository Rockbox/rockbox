/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2006 by Tomasz Malesinski
 * Copyright (C) 2008 by Maurus Cuelenaere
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

#include "config.h"
#include "usb_ch9.h"
#include "usb_drv.h"
#include "usb_core.h"
#include "isp1583.h"
#include "thread.h"
#include "logf.h"
#include "stdio.h"

struct usb_drv_ep_spec usb_drv_ep_specs[USB_NUM_ENDPOINTS]; /* filled in usb_drv_init */
uint8_t usb_drv_ep_specs_flags = 0;

struct usb_endpoint
{
    unsigned char *out_buf;
    /* int, not short -- a 32 KB transfer overflowed these (32768 ->
     * -32768): every USB read >= 32 KB failed (measured: 31 KB ok, 32 KB I/O
     * error) */
    int out_len;
    int out_ptr;
    void (*out_done)(int, unsigned char *, int);
    unsigned char out_in_progress;

    unsigned char *in_buf;
    int in_min_len;     /* int (see out_len) -- writes >= 32 KB */
    int in_max_len;
    int in_ptr;
    void (*in_done)(int, unsigned char *, int);
    unsigned char in_ack;

    unsigned char halt[2];
    unsigned char enabled[2];
    short max_pkt_size[2];
    short type;
};

static unsigned char setup_pkt_buf[8];
static struct usb_endpoint endpoints[USB_NUM_ENDPOINTS];

#if 0
#define ZVM_SPECIFIC                asm volatile( \
                                                 "LDR     R12, =0x50FFC000\n" \
                                                 "LDRH    R12, [R12]\n"  \
                                                 : : : "r12");
#else
#define ZVM_SPECIFIC
#endif

#ifdef CREATIVE_ZVx
/* the datasheet wants >=190 ns between an Endpoint Index write and a Data
 * Port read (>=100 ns before a write); a single NOP is a few ns. Creative's
 * driver does a dummy 16-bit read of 0x50FFC000 at exactly these points. */
#define ISP_DELAY() do { \
        (void)*(volatile unsigned short *)0x50FFC000; \
        (void)*(volatile unsigned short *)0x50FFC000; \
    } while (0)
#else
#define ISP_DELAY() NOP
#endif

static bool high_speed_mode = false;

static bool address_status;
static bool handle_set_address(struct usb_ctrlrequest *req);

/* SET_ADDRESS status belongs to this driver, not the core EP0 machine. */
static void complete_transfer(int ep, int dir, int status, int length)
{
    if(ep == EP_CONTROL && address_status)
        return;
    usb_core_transfer_complete(ep, dir, status, length);
}
#ifdef CREATIVE_ZVx
/* what was last written to each endpoint's EPTYPE (the register reads back
 * garbage on this board, so it is never read) */
static unsigned short zvm_eptype[16];
/* Interrupt Enable is written from this shadow and never read back: reads of
 * some ISP registers are unreliable on this player. */
unsigned long zvm_inten;
static void zvm_set_inten(unsigned long v)
{
    zvm_inten = v;
    set_int_value(ISP1583_INIT_INTEN_A, ISP1583_INIT_INTEN_B, v);
}
#endif

static inline void or_int_value(volatile unsigned short *a, volatile unsigned short *b, unsigned long r, unsigned long value)
{
    set_int_value(*a, *b, (r | value));
}
static inline void bc_int_value(volatile unsigned short *a, volatile unsigned short *b, unsigned long r, unsigned long value)
{
    set_int_value(*a, *b, (r & ~value));
}

static inline void nop_f(void)
{
    yield();
}

#define NOP     asm volatile("nop\n");

static inline int ep_index(int n, bool dir)
{
    return (n << 1) | dir;
}

static inline bool epidx_dir(int idx)
{
    return idx & 1;
}

static inline int epidx_n(int idx)
{
    return idx >> 1;
}

static inline void usb_select_endpoint(int idx)
{
    /* Select the endpoint */
    ISP1583_DFLOW_EPINDEX = idx;
    /* The delay time from the Write Endpoint Index register to the Read Data Port register must be at least 190 ns.
     * The delay time from the Write Endpoint Index register to the Write Data Port register must be at least 100 ns.
     */
    ISP_DELAY();
}

static inline void usb_select_setup_endpoint(void)
{
    /* Select the endpoint */
    ISP1583_DFLOW_EPINDEX = DFLOW_EPINDEX_EP0SETUP;
    /* The delay time from the Write Endpoint Index register to the Read Data Port register must be at least 190 ns.
     * The delay time from the Write Endpoint Index register to the Write Data Port register must be at least 100 ns.
     */
    ISP_DELAY();
}

static void usb_setup_endpoint(int idx, int max_pkt_size, int type)
{
    if(epidx_n(idx)!=EP_CONTROL)
    {
#ifdef CREATIVE_ZVx
        /* Order: CTRLFUN = CLBUF twice, EPTYPE = 0, MAXPKT, then the full
         * EPTYPE value in one write. The Endpoint Type register must never be
         * read-modify-written here: reads return garbage, which can turn the
         * endpoint isochronous so that bulk endpoints never handshake. */
        usb_select_endpoint(idx);
        ISP1583_DFLOW_CTRLFUN = DFLOW_CTRLFUN_CLBUF;
        ISP1583_DFLOW_CTRLFUN = DFLOW_CTRLFUN_CLBUF;
        ISP1583_DFLOW_EPTYPE = 0;
        ISP1583_DFLOW_MAXPKSZ = max_pkt_size & 0x7FF;
        zvm_eptype[idx & 15] = DFLOW_EPTYPE_NOEMPKT | DFLOW_EPTYPE_DBLBUF
                             | (type & 0x3);
        ISP1583_DFLOW_EPTYPE = zvm_eptype[idx & 15];
#else
        usb_select_endpoint(idx);
        ISP1583_DFLOW_MAXPKSZ = max_pkt_size & 0x7FF;
        ISP1583_DFLOW_EPTYPE = (DFLOW_EPTYPE_NOEMPKT | DFLOW_EPTYPE_DBLBUF | (type & 0x3));

        /* clear buffer ... */
        ISP1583_DFLOW_CTRLFUN |= DFLOW_CTRLFUN_CLBUF;
        /* ... twice because of double buffering */
        usb_select_endpoint(idx);
        ISP1583_DFLOW_CTRLFUN |= DFLOW_CTRLFUN_CLBUF;
#endif
    }

    struct usb_endpoint *ep;
    ep = &(endpoints[epidx_n(idx)]);
    ep->halt[epidx_dir(idx)] = 0;
    ep->enabled[epidx_dir(idx)] = 0;
    ep->out_in_progress = 0;
    ep->in_min_len = -1;
    ep->in_ack = 0;
    ep->type = type;
    ep->max_pkt_size[epidx_dir(idx)] = max_pkt_size;
}

static void usb_enable_endpoint(int idx)
{
    if(epidx_n(idx)!=EP_CONTROL)
    {
        usb_select_endpoint(idx);
        /* Enable interrupt */
#ifdef CREATIVE_ZVx
        if (!epidx_dir(idx))   /* RX only -- TX is polled (Creative 0x4129) */
            zvm_set_inten(zvm_inten | (1UL << (10 + idx)));     /* no read */
#else
        or_int_value(&ISP1583_INIT_INTEN_A, &ISP1583_INIT_INTEN_B, ISP1583_INIT_INTEN_READ, 1 << (10 + idx));
#endif
        /* Enable endpoint */
#ifdef CREATIVE_ZVx
        zvm_eptype[idx & 15] |= DFLOW_EPTYPE_ENABLE;    /* no read */
        ISP1583_DFLOW_EPTYPE = zvm_eptype[idx & 15];
#else
        ISP1583_DFLOW_EPTYPE |= DFLOW_EPTYPE_ENABLE;
#endif
    }

    endpoints[epidx_n(idx)].enabled[epidx_dir(idx)] = 1;
}
/*
static void usb_disable_endpoint(int idx, bool set_struct)
{
    usb_select_endpoint(idx);
    ISP1583_DFLOW_EPTYPE &= ~DFLOW_EPTYPE_ENABLE;
    bc_int_value(&ISP1583_INIT_INTEN_A, &ISP1583_INIT_INTEN_B, ISP1583_INIT_INTEN_READ, 1 << (10 + idx));

    if(set_struct)
        endpoints[epidx_n(idx)].enabled[epidx_dir(idx)] = 0;
}
*/
static int usb_get_packet(unsigned char *buf, int max_len)
{
    int len, i;
    len = ISP1583_DFLOW_BUFLEN;

    if (max_len < 0 || max_len > len)
        max_len = len;

    i = 0;
    while (i < len)
    {
        unsigned short d = ISP1583_DFLOW_DATA;
        if (i < max_len)
            buf[i] = d & 0xff;
        i++;
        if (i < max_len)
            buf[i] = (d >> 8) & 0xff;
        i++;
    }
    return max_len;
}

static int usb_receive(int n)
{
    logf("usb_receive(%d)", n);
    int len;

    if (endpoints[n].halt[DIR_RX]
        || !endpoints[n].enabled[DIR_RX]
        || endpoints[n].in_min_len < 0
        || !endpoints[n].in_ack)
    {
        return -1;
    }

#ifdef CREATIVE_ZVx
again:
    /* in_ack counts packets waiting in the (double-buffered) endpoint */
    endpoints[n].in_ack--;
#else
    endpoints[n].in_ack = 0;
#endif

    usb_select_endpoint(ep_index(n, DIR_RX));

    len = usb_get_packet(endpoints[n].in_buf + endpoints[n].in_ptr,
                         endpoints[n].in_max_len - endpoints[n].in_ptr);
    endpoints[n].in_ptr += len;

#ifdef CREATIVE_ZVx
    /* a packet shorter than the endpoint's max packet size ends the transfer
     * (USB 2.0 5.8.3). usb_storage asks for up to 512 bytes per command block
     * (MAX_CBW_SIZE) but a CBW is 31 bytes, so a byte-count test alone would
     * never complete the receive. */
    if (endpoints[n].in_ptr >= endpoints[n].in_min_len
        || (n != EP_CONTROL && len < endpoints[n].max_pkt_size[DIR_RX]))
#else
    if (endpoints[n].in_ptr >= endpoints[n].in_min_len)
#endif
    {
        endpoints[n].in_min_len = -1;
        if (endpoints[n].in_done)
            (*(endpoints[n].in_done))(n, endpoints[n].in_buf,
                                      endpoints[n].in_ptr);
    }
#ifdef CREATIVE_ZVx
    else if (endpoints[n].in_ack > 0)
        goto again;     /* the other buffer already holds the next packet */
#endif
    logf("receive_end");
    return 0;
}

static bool usb_out_buffer_full(int ep)
{
    usb_select_endpoint(ep_index(ep, DIR_TX));
#ifdef CREATIVE_ZVx
    /* the EPTYPE register cannot be read back: use the shadow copy */
    if (zvm_eptype[ep_index(ep, DIR_TX) & 15] & DFLOW_EPTYPE_DBLBUF)
#else
    if (ISP1583_DFLOW_EPTYPE & 4)   /* Check if type=bulk and double buffering is set */
#endif
        return (ISP1583_DFLOW_BUFSTAT & 3) == 3; /* Return true if both buffers are filled */
    else
        return (ISP1583_DFLOW_BUFSTAT & 3) != 0; /* Return true if one of the buffers are filled */
}

static int usb_send(int n)
{
    logf("usb_send(%d)", n);
    int max_pkt_size, len;
    int i;
    unsigned char *p;

    if (endpoints[n].halt[DIR_TX]
        || !endpoints[n].enabled[DIR_TX]
        || !endpoints[n].out_in_progress)
    {
        logf("NOT SEND TO EP!");
        return -1;
    }

    if (endpoints[n].out_ptr < 0)
    {
        endpoints[n].out_in_progress = 0;
        if (endpoints[n].out_done)
            (*(endpoints[n].out_done))(n, endpoints[n].out_buf,
                                       endpoints[n].out_len);
        logf("ALREADY SENT TO EP!");
        return -1;
    }

#ifdef CREATIVE_ZVx
    /* The Buffer Status register is not checked: reads of some ISP registers
     * return garbage here, which could make every send be skipped. As in the
     * original firmware, write the packet and poll the TX bit. Rockbox has at
     * most one packet in flight per endpoint (the next goes on the TX
     * interrupt), so a double-buffered endpoint is never full. */
    usb_select_endpoint(ep_index(n, DIR_TX));
    if (0 && usb_out_buffer_full(n))   /* never: see above */
#else
    if (usb_out_buffer_full(n))
#endif
    {
        logf("BUFFER FULL!");
        return -1;
    }

    usb_select_endpoint(ep_index(n, DIR_TX));
    max_pkt_size = endpoints[n].max_pkt_size[DIR_TX];
    len = endpoints[n].out_len - endpoints[n].out_ptr;
    if (len > max_pkt_size)
        len = max_pkt_size;

    if(len < max_pkt_size)
        ISP1583_DFLOW_BUFLEN = len;

    p = endpoints[n].out_buf + endpoints[n].out_ptr;
    i = 0;
    while (len - i >= 2)
    {
        ISP1583_DFLOW_DATA = p[i] | (p[i + 1] << 8);
        i += 2;
    }
    if (i < len)
        ISP1583_DFLOW_DATA = p[i];

    endpoints[n].out_ptr += len;

/*
    if (endpoints[n].out_ptr == endpoints[n].out_len
        && len < max_pkt_size)
*/
    if (endpoints[n].out_ptr == endpoints[n].out_len)
        endpoints[n].out_ptr = -1;

    logf("send_end");
    return 0;
}

static void usb_stall_endpoint(int idx)
{
    usb_select_endpoint(idx);
    ISP1583_DFLOW_CTRLFUN |= DFLOW_CTRLFUN_STALL;
    endpoints[epidx_n(idx)].halt[epidx_dir(idx)] = 1;
}

static void usb_unstall_endpoint(int idx)
{
    usb_select_endpoint(idx);
    ISP1583_DFLOW_CTRLFUN &= ~DFLOW_CTRLFUN_STALL;
#ifdef CREATIVE_ZVx
    ISP1583_DFLOW_EPTYPE = zvm_eptype[idx & 15] & ~DFLOW_EPTYPE_ENABLE;
    ISP1583_DFLOW_EPTYPE = zvm_eptype[idx & 15];
#else
    ISP1583_DFLOW_EPTYPE &= ~DFLOW_EPTYPE_ENABLE;
    ISP1583_DFLOW_EPTYPE |= DFLOW_EPTYPE_ENABLE;
#endif
    ISP1583_DFLOW_CTRLFUN |= DFLOW_CTRLFUN_CLBUF;
    if (epidx_dir(idx) == DIR_TX)
        endpoints[epidx_n(idx)].out_in_progress = 0;
    else
    {
        endpoints[epidx_n(idx)].in_min_len = -1;
        endpoints[epidx_n(idx)].in_ack = 0;
    }
    endpoints[epidx_n(idx)].halt[epidx_dir(idx)] = 0;
}

static void usb_status_ack(int ep, int dir)
{
    logf("usb_status_ack(%d)", dir);
    if(ep == EP_CONTROL)
        usb_select_setup_endpoint();
    else
        usb_select_endpoint(ep_index(ep, dir));

    ISP1583_DFLOW_CTRLFUN |= DFLOW_CTRLFUN_STATUS;
}

static void usb_data_stage_enable(int ep, int dir)
{
    logf("usb_data_stage_enable(%d)", dir);
    usb_select_endpoint(ep_index(ep, dir));
    ISP1583_DFLOW_CTRLFUN |= DFLOW_CTRLFUN_DSEN;
}

static void usb_handle_setup_rx(void)
{
    int len;
    usb_select_setup_endpoint();
    len = usb_get_packet(setup_pkt_buf, 8);

    if (len == 8)
    {
#ifndef CREATIVE_ZVx    /* Creative never acks the setup itself (0xaac59c) */
        ISP1583_DFLOW_CTRLFUN |= DFLOW_CTRLFUN_STATUS; /* Acknowledge packet */
#endif
        if(!handle_set_address((struct usb_ctrlrequest*)setup_pkt_buf))
            usb_core_setup_received((struct usb_ctrlrequest*)setup_pkt_buf);
    }
    else
    {
        usb_drv_stall(EP_CONTROL, true, false);
        usb_drv_stall(EP_CONTROL, true, true);
        logf("usb_handle_setup_rx() failed");
        return;
    }

    logf("usb_handle_setup_rx(): %02x %02x %02x %02x %02x %02x %02x %02x", setup_pkt_buf[0], setup_pkt_buf[1], setup_pkt_buf[2], setup_pkt_buf[3], setup_pkt_buf[4], setup_pkt_buf[5], setup_pkt_buf[6], setup_pkt_buf[7]);
}

static void usb_handle_data_int(int ep, int dir)
{
    int len;
    if (dir == DIR_TX)
    {
        len = usb_send(ep);
    }
    else
    {
#ifdef CREATIVE_ZVx
        /* mark "data waiting" BEFORE trying to read it. usb_receive()
         * refuses while in_ack is 0, so the old order (receive, then set
         * in_ack) never read the packet that raised this interrupt -- the
         * first mass-storage command (CBW) was lost. */
        if (endpoints[ep].in_ack < 2)  /* two buffers -> at most 2 waiting */
            endpoints[ep].in_ack++;
        len = usb_receive(ep);
#else
        len = usb_receive(ep);
        endpoints[ep].in_ack = 1;
#endif
    }
    logf("usb_handle_data_int(%d, %d) finished", ep, dir);
    (void)len;
}

bool usb_drv_powered(void)
{
#if 0
    return (ISP1583_INIT_OTG & INIT_OTG_BSESS_VALID) ? true : false;
#else
    return (ISP1583_INIT_MODE & INIT_MODE_VBUSSTAT) ? true : false;
#endif
}

static void setup_endpoints(void)
{
    int i;
    int max_pkt_size = (high_speed_mode ? 512 : 64);

    usb_setup_endpoint(ep_index(EP_CONTROL, DIR_RX), 64,
            USB_ENDPOINT_XFER_CONTROL);
    usb_setup_endpoint(ep_index(EP_CONTROL, DIR_TX), 64,
            USB_ENDPOINT_XFER_CONTROL);

#ifdef CREATIVE_ZVx
    /* Creative configures only the endpoints it uses (0xaac0e4: EP2
     * OUT/IN), at init and on SET_CONFIGURATION -- never all of them on every
     * bus reset / speed change. Here the used ones are configured by
     * usb_drv_init_endpoint() when the host sets the configuration. */
    (void)max_pkt_size;
    if (0)
#endif
    for(i = 1; i < USB_NUM_ENDPOINTS-1; i++)
    {
        usb_setup_endpoint(ep_index(i, DIR_RX), max_pkt_size,
                USB_ENDPOINT_XFER_BULK);
        usb_setup_endpoint(ep_index(i, DIR_TX), max_pkt_size,
                USB_ENDPOINT_XFER_BULK);
    }

    usb_enable_endpoint(ep_index(EP_CONTROL, DIR_RX));
    usb_enable_endpoint(ep_index(EP_CONTROL, DIR_TX));

#ifdef CREATIVE_ZVx
    if (0)
#endif
    for (i = 1; i < USB_NUM_ENDPOINTS-1; i++)
    {
        usb_enable_endpoint(ep_index(i, DIR_RX));
        usb_enable_endpoint(ep_index(i, DIR_TX));
    }

    ZVM_SPECIFIC;
}

#if 0 /* currently unused */
static void usb_helper(void)
{
    if(ISP1583_GEN_INT_READ & ISP1583_INIT_INTEN_READ)
    {
        logf("Helper detected interrupt... [%d]", (int)current_tick);
        usb_drv_int();
    }
}
#endif

void usb_drv_init(void)
{
    /* Disable interrupt at CPU level */
    DIS_INT_CPU_TARGET;

    /* Unlock the device's registers */
    ISP1583_GEN_UNLCKDEV = ISP1583_UNLOCK_CODE;

    /* Soft reset the device */
    ISP1583_INIT_MODE = INIT_MODE_SFRESET;
    sleep(10);
    /* Enable CLKAON & GLINTENA */
    ISP1583_INIT_MODE = STANDARD_INIT_MODE;

    /* Disable all OTG functions */
    ISP1583_INIT_OTG = 0;

#ifdef DEBUG
    logf("BUS_CONF/DA0:%d MODE0/DA1: %d MODE1: %d", (bool)(ISP1583_INIT_MODE & INIT_MODE_TEST0), (bool)(ISP1583_INIT_MODE & INIT_MODE_TEST1), (bool)(ISP1583_INIT_MODE & INIT_MODE_TEST2));
    logf("Chip ID: 0x%x", ISP1583_GEN_CHIPID);
    //logf("INV0: 0x% IRQEDGE: 0x%x IRQPORT: 0x%x", IO_GIO_INV0, IO_GIO_IRQEDGE, IO_GIO_IRQPORT);
#endif

    /*Set interrupt generation to target-specific mode +
     * Set the control pipe to ACK only interrupt +
     * Set the IN pipe to ACK only interrupt +
     * Set OUT pipe to ACK and NYET interrupt
     */

    ISP1583_INIT_INTCONF = 0x54 | INT_CONF_TARGET;
    /* Clear all interrupts */
    set_int_value(ISP1583_GEN_INT_A, ISP1583_GEN_INT_B, 0xFFFFFFFF);
    /* Enable USB interrupts */
#ifdef CREATIVE_ZVx
    zvm_set_inten(STANDARD_INTEN);
#else
    set_int_value(ISP1583_INIT_INTEN_A, ISP1583_INIT_INTEN_B, STANDARD_INTEN);
#endif

    ZVM_SPECIFIC;

    /* Enable interrupt at CPU level */
#ifdef CREATIVE_ZVx
    {   /* GIO7 = ISP158x INT. Armed only here, after the controller reset:
         * arming it at boot hangs the player. IRQPORT bit 7 set and IRQEDGE
         * bit 7 clear, as the original firmware sets them. */
        IO_GIO_IRQEDGE &= ~(1 << 7);
        IO_GIO_IRQPORT |= (1 << 7);
        IO_INTC_IRQ1 = INTR_IRQ1_EXT7;   /* drop anything stale */
    }
#endif
    EN_INT_CPU_TARGET;

    setup_endpoints();
#ifdef CREATIVE_ZVx   /* poll only while USB is up (cable in) */
    {   extern void zvm_usb_poll_start(void); zvm_usb_poll_start(); }
#endif

    /* Clear device address and disable it */
    ISP1583_INIT_ADDRESS = 0;

    /* Turn SoftConnect on */
    ISP1583_INIT_MODE |= INIT_MODE_SOFTCT;

    ZVM_SPECIFIC;

    //tick_add_task(usb_helper);

    /* Fill endpoint spec table FIXME: should be done in usb_drv_startup() */
    usb_drv_ep_specs[0].type[DIR_OUT] = USB_ENDPOINT_XFER_CONTROL;
    usb_drv_ep_specs[0].type[DIR_IN] = USB_ENDPOINT_XFER_CONTROL;
    for(int i = 1; i < USB_NUM_ENDPOINTS; i += 1) {
        usb_drv_ep_specs[i].type[DIR_OUT] = USB_ENDPOINT_XFER_BULK;
        usb_drv_ep_specs[i].type[DIR_IN] = USB_ENDPOINT_XFER_BULK;
    }

    logf("usb_init_device() finished");
}

int usb_drv_port_speed(void)
{
    return (int)high_speed_mode;
}

void usb_drv_exit(void)
{
    logf("usb_drv_exit()");

#ifdef CREATIVE_ZVx   /* poll only while USB is up (cable in) */
    {   extern void zvm_usb_poll_stop(void); zvm_usb_poll_stop(); }
#endif
    /* Disable device */
    ISP1583_INIT_MODE &= ~INIT_MODE_SOFTCT;
    ISP1583_INIT_ADDRESS = 0;

    /* Disable interrupts */
#ifdef CREATIVE_ZVx
    zvm_set_inten(0);
#else
    set_int_value(ISP1583_INIT_INTEN_A, ISP1583_INIT_INTEN_B, 0);
#endif
    /* and the CPU's one... */
    DIS_INT_CPU_TARGET;


    /* Send usb controller to suspend mode */
    ISP1583_INIT_MODE = INIT_MODE_GOSUSP;
    ISP1583_INIT_MODE = 0;

    //tick_remove_task(usb_helper);

    ZVM_SPECIFIC;
}

void usb_drv_stall(int endpoint, bool stall, bool in)
{
#ifdef CREATIVE_ZVx
    endpoint = EP_NUM(endpoint);   /* callers pass the USB address (0x81 = EP1
                                    * IN) */
#endif
    logf("%sstall EP%d %s", (stall ? "" : "un"), endpoint, (in ? "RX" : "TX" ));
    if (stall)
        usb_stall_endpoint(ep_index(endpoint, (int)in));
    else
        usb_unstall_endpoint(ep_index(endpoint, (int)in));
}

bool usb_drv_stalled(int endpoint, bool in)
{
#ifdef CREATIVE_ZVx
    endpoint = EP_NUM(endpoint);   /* callers pass the USB address (0x81 = EP1
                                    * IN) */
#endif
    return (endpoints[endpoint].halt[(int)in] == 1);
}

static void out_callback(int ep, unsigned char *buf, int len)
{
    (void)buf;
    logf("out_callback(%d, 0x%x, %d)", ep, (int)buf, len);
#ifdef CREATIVE_ZVx
    if (ep == EP_CONTROL)   /* Creative never touches CTRLFUN on bulk */
#endif
    usb_status_ack(ep, DIR_RX);
    complete_transfer(ep, USB_DIR_IN, 0, len); /* the core expects
                                                * USB_DIR_IN/OUT, not a bool */
}

static void in_callback(int ep, unsigned char *buf, int len)
{
    (void)buf;
    logf("in_callback(%d, 0x%x, %d)", ep, (int)buf, len);
#ifdef CREATIVE_ZVx
    if (ep == EP_CONTROL)   /* Creative never touches CTRLFUN on bulk */
#endif
    usb_status_ack(ep, DIR_TX);
    complete_transfer(ep, USB_DIR_OUT, 0, len);
}

#ifdef CREATIVE_ZVx
/* control transfers the way Creative's driver does them (creativeos.jrm
 * 0xaac69c / 0xaac7ec): data first on EP0 IN (index 1) with DSEN per packet,
 * poll the chip's EP0TX bit, and only then the status stage on index 0.
 * Rockbox set STATUS on the setup index before writing any data, so the chip
 * closed the transfer and the reply never left. Synchronous like
 * Creative's: this runs in interrupt context, where waiting for the EP0TX
 * interrupt itself could never work. */
static bool zvm_poll_int(unsigned long bit)
{
    unsigned long n = 0;
    while (!(ISP1583_GEN_INT_READ & bit) && ++n < 2000000)
        nop_f();
    if (n >= 2000000)
    {
        return false;
    }
    set_int_value(ISP1583_GEN_INT_A, ISP1583_GEN_INT_B, bit);
    return true;
}

static void zvm_ep0_status(void)
{
    ISP1583_DFLOW_EPINDEX = 0;                      /* EP0 OUT */
    ISP_DELAY();
    ISP1583_DFLOW_CTRLFUN |= DFLOW_CTRLFUN_STATUS;
    ISP_DELAY();
}

static int zvm_ep0_send(const unsigned char *p, int len)
{
    int mps = endpoints[0].max_pkt_size[DIR_TX];
    int off = 0;
    if (mps <= 0)
        mps = 64;
    do
    {
        int n = len - off, i;
        if (n > mps)
            n = mps;
        ISP1583_DFLOW_EPINDEX = 1;                  /* EP0 IN */
        ISP_DELAY();
        if (n < mps)
            ISP1583_DFLOW_BUFLEN = n;
        for (i = 0; i + 1 < n; i += 2)
            ISP1583_DFLOW_DATA = p[off + i] | (p[off + i + 1] << 8);
        if (i < n)
            ISP1583_DFLOW_DATA = p[off + i];
        /* DSEN AFTER the data, exactly as Creative (creativeos.jrm
         * 0xaac704-0xaac710: data, dummy read, CTRLFUN |= 4, poll INT bit 11).
         * Setting it before the data, as the datasheet suggests, lost most
         * replies (EP0TX timeouts). */
        ISP_DELAY();
        ISP1583_DFLOW_CTRLFUN |= DFLOW_CTRLFUN_DSEN;
        ISP_DELAY();
        if (!zvm_poll_int(INT_IEP0TX))
        {
            return -1;
        }
        off += n;
    } while (off < len);
    zvm_ep0_status();
    return 0;
}
#endif

int usb_drv_recv_nonblocking(int ep, void* ptr, int length)
{
#ifdef CREATIVE_ZVx
    ep = EP_NUM(ep);   /* callers pass the USB address (0x81 = EP1 IN) */
#endif
    logf("usb_drv_recv_nonblocking(%d, 0x%x, %d)", ep, (int)ptr, length);
    if(ep == EP_CONTROL && length == 0 && ptr == NULL)
    {
#ifdef CREATIVE_ZVx
        /* Status stage of a control-in transfer. The chip handles it on its
         * own (Creative's driver never reads it either), so report the OUT
         * completion the core's EP0 state machine is waiting for. */
        complete_transfer(EP_CONTROL, USB_DIR_OUT, 0, 0);
#else
        usb_status_ack(ep, DIR_TX);
#endif
        return 0;
    }
    endpoints[ep].in_done = in_callback;
    endpoints[ep].in_buf = ptr;
    endpoints[ep].in_max_len = length;
    endpoints[ep].in_min_len = length;
    endpoints[ep].in_ptr = 0;
    if(ep == EP_CONTROL)
    {
        usb_data_stage_enable(ep, DIR_RX);
        return usb_receive(ep);
    }
    else
#ifdef CREATIVE_ZVx
    {   /* endpoint select + FIFO access must not be split by the USB
         * interrupt / 10 ms poll (they select other endpoints); Creative does
         * each transfer in one context (0xaac858 / 0xaac9f4). */
        int rc, old = disable_irq_save();
        rc = usb_receive(ep);
        restore_irq(old);
        return rc;
    }
#else
        return usb_receive(ep);
#endif
}

int usb_drv_send_nonblocking(int ep, void* ptr, int length)
{
    /* First implement DMA... */
    return usb_drv_send(ep, ptr, length);
}

static void usb_drv_wait(int ep, bool send)
{
    logf("usb_drv_wait(%d, %d)", ep, send);
#ifdef CREATIVE_ZVx
    /* bounded -- this runs inside the GIO7 interrupt, where the EP0 TX
     * interrupt that would end it can never arrive */
    {
        unsigned long n = 0;
        if(send)
            while (endpoints[ep].out_in_progress && ++n < 2000000)
                nop_f();
        else
            while (endpoints[ep].in_ack && ++n < 2000000)
                nop_f();
    }
#else
    if(send)
    {
        while (endpoints[ep].out_in_progress)
            nop_f();
    }
    else
    {
        while (endpoints[ep].in_ack)
            nop_f();
    }
#endif
}

int usb_drv_send(int ep, void* ptr, int length)
{
#ifdef CREATIVE_ZVx
    ep = EP_NUM(ep);   /* callers pass the USB address (0x81 = EP1 IN) */
#endif
    logf("usb_drv_send_nb(%d, 0x%x, %d)", ep, (int)ptr, length);
#ifdef CREATIVE_ZVx
    if(ep == EP_CONTROL)
    {
        int rc = 0;
        if(length == 0 || ptr == NULL)
            zvm_ep0_status();                       /* status stage */
        else
            rc = zvm_ep0_send(ptr, length);
        /* EP0 is sent synchronously (polled), so it is complete here. The
         * core's EP0 state machine wants an IN completion for both the data
         * stage and the status stage of a control transfer. */
        if (rc == 0)
            complete_transfer(EP_CONTROL, USB_DIR_IN, 0, length);
        return rc;
    }
#endif
    if(ep == EP_CONTROL && length == 0 && ptr == NULL)
    {
        usb_status_ack(ep, DIR_RX);
        return 0;
    }
    if(endpoints[ep].out_in_progress == 1)
        return -1;
    endpoints[ep].out_done = out_callback;
    endpoints[ep].out_buf = ptr;
    endpoints[ep].out_len = length;
    endpoints[ep].out_ptr = 0;
    endpoints[ep].out_in_progress = 1;
    if(ep == EP_CONTROL)
    {
        int rc = usb_send(ep);
        usb_data_stage_enable(ep, DIR_TX);
        usb_drv_wait(ep, DIR_TX);
        return rc;
    }
    else
#ifdef CREATIVE_ZVx
    {   /* bulk IN the way the original firmware does it:
         * write one packet, POLL the endpoint's TX bit in the Interrupt
         * register, clear it, next packet; report completion after the last.
         * Its INTEN (0x4129) never enables EP TX, so waiting for an EP1 TX
         * interrupt after the data never ends and the CSW would never be
         * sent. Endpoint select + FIFO writes stay in one
         * IRQ-off block. */
        unsigned long bit = 1UL << (10 + ep_index(ep, DIR_TX));
        while (1)
        {
            int rc, old = disable_irq_save();
            rc = usb_send(ep);
            restore_irq(old);
            if (rc < 0)
                return rc;
            if (!zvm_poll_int(bit))
            {
                endpoints[ep].out_in_progress = 0;
                return -1;
            }
            if (endpoints[ep].out_ptr < 0)              /* last packet sent */
            {
                endpoints[ep].out_in_progress = 0;
                if (endpoints[ep].out_done)
                    (*(endpoints[ep].out_done))(ep, endpoints[ep].out_buf,
                                                endpoints[ep].out_len);
                return 0;
            }
        }
    }
#else
        return usb_send(ep);
#endif
}

void usb_drv_reset_endpoint(int ep, bool send)
{
#ifdef CREATIVE_ZVx
    ep = EP_NUM(ep);   /* callers pass the USB address (0x81 = EP1 IN) */
#endif
    logf("reset endpoint(%d, %d)", ep, send);
    usb_setup_endpoint(ep_index(ep, (int)send), endpoints[ep].max_pkt_size[(int)send], endpoints[ep].type);
    usb_enable_endpoint(ep_index(ep, (int)send));
}

void usb_drv_cancel_all_transfers(void)
{
    logf("usb_drv_cancel_all_tranfers()");
    int i;

    for(i=0;i<USB_NUM_ENDPOINTS-1;i++)
        endpoints[i].halt[0] = endpoints[i].halt[1] = 1;
}

void usb_drv_ep_init(const struct usb_drv_ep_alloc_ctx* ctx, int ep)
{
#ifdef CREATIVE_ZVx
    /* SET_CONFIGURATION first cancels all transfers, which halts every
     * endpoint, then calls this for each endpoint of the new configuration.
     * Like Creative's firmware, (re)configure and enable the data endpoints
     * here; that also clears the halt flags. */
    {
        const int n = EP_NUM(ep), dir = EP_DIR(ep);
        if (n != EP_CONTROL && n < USB_NUM_ENDPOINTS - 1)
        {
            usb_setup_endpoint(ep_index(n, dir), high_speed_mode ? 512 : 64,
                               ctx->type[n][dir]);
            usb_enable_endpoint(ep_index(n, dir));
        }
    }
#else
    /* FIXME: support max packet size override */
    (void)ctx;
    (void)ep;
#endif
}

void usb_drv_ep_deinit(const struct usb_drv_ep_alloc_ctx* ctx, int ep)
{
    (void)ctx;
    (void)ep;
}

static void bus_reset(void)
{
    /* Enable CLKAON & GLINTENA */
#ifdef CREATIVE_ZVx
    /* keep SoftConnect on. A plain write clears SOFTCT, which drops the D+
     * pull-up, so the device disconnects on every bus reset (Windows resets
     * right after the first GET_DESCRIPTOR). Only OR SOFTCT in. */
    ISP1583_INIT_MODE = STANDARD_INIT_MODE | INIT_MODE_SOFTCT;
#else
    ISP1583_INIT_MODE = STANDARD_INIT_MODE;
#endif
    /* Enable USB interrupts */
    ISP1583_INIT_INTCONF = 0x54 | INT_CONF_TARGET;
#ifdef CREATIVE_ZVx
    zvm_set_inten(STANDARD_INTEN);
#else
    set_int_value(ISP1583_INIT_INTEN_A, ISP1583_INIT_INTEN_B, STANDARD_INTEN);
#endif

    /* Disable all OTG functions */
    ISP1583_INIT_OTG = 0;

    /* Clear device address and enable it */
    ISP1583_INIT_ADDRESS = INIT_ADDRESS_DEVEN;

    ZVM_SPECIFIC;

    /* Reset endpoints to default */
    setup_endpoints();

    logf("bus reset->done");
}

/* Method for handling interrupts, must be called from usb-<target>.c */
void IRAM_ATTR usb_drv_int(void)
{
    unsigned long ints;
#ifdef CREATIVE_ZVx
    ints = ISP1583_GEN_INT_READ & zvm_inten;
#else
    ints = ISP1583_GEN_INT_READ & ISP1583_INIT_INTEN_READ;
#endif

    if(!ints)
        return;

    /* Unlock the device's registers */
    ISP1583_GEN_UNLCKDEV = ISP1583_UNLOCK_CODE;

    //logf(" handling int [0x%lx & 0x%lx = 0x%x]", ISP1583_GEN_INT_READ, ISP1583_INIT_INTEN_READ, (int)ints);

    if(ints & INT_IEBRST) /* Bus reset */
    {
        logf("BRESET");
        high_speed_mode = false;
        bus_reset();
        address_status = false;
        usb_core_bus_reset();
        /* Mask bus reset interrupt */
        set_int_value(ISP1583_GEN_INT_A, ISP1583_GEN_INT_B, INT_IEBRST);
        return;
    }
    if(ints & INT_IEP0SETUP) /* EP0SETUP interrupt */
    {
        logf("EP0SETUP");
        usb_handle_setup_rx();
    }
    if(ints & INT_IEHS_STA) /* change from full-speed to high-speed mode -> endpoints need to get reconfigured!! */
    {
        logf("HS_STA");
        high_speed_mode = true;
        setup_endpoints();
    }
    if(ints & INT_EP_MASK) /* Endpoints interrupt */
    {
        unsigned long ep_event;
        unsigned short i = 10;
        ep_event = ints & INT_EP_MASK;
        while(ep_event)
        {
            if(i>25)
                break;

            if(ep_event & (1 << i))
            {
                logf("EP%d %s interrupt", (i - 10) / 2, i % 2 ? "RX" : "TX");
#ifdef CREATIVE_ZVx
                {   /* Clear an endpoint's bit before reading the packet.
                     * Clearing it at the end of this handler (as below for the
                     * other bits) wipes the event of a packet that arrived in
                     * the second buffer meanwhile, so that packet is never
                     * read and multi-packet writes from the PC stall. */
                    int k;
                    set_int_value(ISP1583_GEN_INT_A, ISP1583_GEN_INT_B,
                                  1UL << i);
                    usb_handle_data_int((i - 10) / 2, i % 2);
                    for (k = 0; k < 8 && (ISP1583_GEN_INT_READ & (1UL << i));
                         k++)
                    {
                        set_int_value(ISP1583_GEN_INT_A, ISP1583_GEN_INT_B,
                                      1UL << i);
                        usb_handle_data_int((i - 10) / 2, i % 2);
                    }
                }
#else
                usb_handle_data_int((i - 10) / 2, i % 2);
#endif
                ep_event &= ~(1 << i);
            }
            i++;
        }
    }
    if(ints & INT_IERESM && !(ints & INT_IESUSP)) /* Resume status: status change from suspend to resume (active) */
    {
        logf("RESM");
    }
    if(ints & INT_IESUSP && !(ints & INT_IERESM)) /* Suspend status: status change from active to suspend */
    {
        logf("SUSP");
    }
    if(ints & INT_IEDMA) /* change in the DMA Interrupt Reason register */
    {
        logf("DMA");
    }
    if(ints & INT_IEVBUS) /* transition from LOW to HIGH on VBUS */
    {
        logf("VBUS");
    }
    /* Mask all (enabled) interrupts */
#ifdef CREATIVE_ZVx
    /* endpoint bits were cleared before their packets were read */
    set_int_value(ISP1583_GEN_INT_A, ISP1583_GEN_INT_B, ints & ~INT_EP_MASK);
#else
    set_int_value(ISP1583_GEN_INT_A, ISP1583_GEN_INT_B, ints);
#endif

    ZVM_SPECIFIC;
}

void usb_drv_set_test_mode(int mode)
{
    logf("usb_drv_set_test_mode(%d)", mode);
    switch(mode){
        case 0:
            ISP1583_GEN_TSTMOD = 0;
            /* Power cycle... */
            break;
        case 1:
            ISP1583_GEN_TSTMOD = GEN_TSTMOD_JSTATE;
            break;
        case 2:
            ISP1583_GEN_TSTMOD = GEN_TSTMOD_KSTATE;
            break;
        case 3:
            ISP1583_GEN_TSTMOD = GEN_TSTMOD_SE0_NAK;
            break;
        case 4:
            //REG_PORTSC1 |= PORTSCX_PTC_PACKET;
            break;
        case 5:
            //REG_PORTSC1 |= PORTSCX_PTC_FORCE_EN;
            break;
    }
}

#ifndef BOOTLOADER
int dbg_usb_num_items(void)
{
    return 2+USB_NUM_ENDPOINTS*2;
}

const char* dbg_usb_item(int selected_item, void *data,
                         char *buffer, size_t buffer_len)
{
    if(selected_item < 2)
    {
        switch(selected_item)
        {
            case 0:
                snprintf(buffer, buffer_len, "USB connected: %s", (usb_drv_connected() ? "Yes" : "No"));
                return buffer;
            case 1:
                snprintf(buffer, buffer_len, "HS mode: %s", (high_speed_mode ? "Yes" : "No"));
                return buffer;
        }
    }
    else
    {
        int n = ep_index((selected_item - 2) / 2, (selected_item - 2) % 2);
        if(endpoints[n].enabled == false)
            snprintf(buffer, buffer_len, "EP%d[%s]: DISABLED", epidx_n(n), (epidx_dir(n) ? "TX" : "RX"));
        else
        {
            if(epidx_dir(n))
            {
                if(endpoints[n].out_in_progress)
                    snprintf(buffer, buffer_len, "EP%d[TX]: TRANSFERRING DATA -> %d bytes/%d bytes", epidx_n(n), (endpoints[n].out_len - endpoints[n].out_ptr), endpoints[n].out_len);
                else
                    snprintf(buffer, buffer_len, "EP%d[TX]: STANDBY", epidx_n(n));
            }
            else
            {
                if(endpoints[n].in_buf && !endpoints[n].in_ack)
                    snprintf(buffer, buffer_len, "EP%d[RX]: RECEIVING DATA -> %d bytes/%d bytes", epidx_n(n), endpoints[n].in_ptr, endpoints[n].in_max_len);
                else
                    snprintf(buffer, buffer_len, "EP%d[RX]: STANDBY", epidx_n(n));
            }
        }
        return buffer;
    }
    return NULL;
    (void)data;
}
#endif

static bool handle_set_address(struct usb_ctrlrequest *req)
{
    address_status = false;
    if(!usb_drv_is_set_address(req))
        return false;

    const uint8_t address = req->wValue & 0x7f;
    address_status = true;
#ifdef CREATIVE_ZVx
    /* The chip latches the new address after the status stage, so Creative
     * writes it BEFORE the status reply; acking first sends the status from
     * the new address, which the host never sees. */
    ISP1583_INIT_ADDRESS = address | INIT_ADDRESS_DEVEN;
    ZVM_SPECIFIC;
    usb_drv_send_nonblocking(EP_CONTROL, NULL, 0);
    usb_drv_cancel_all_transfers();
#else
    usb_drv_cancel_all_transfers();
    usb_drv_send_nonblocking(EP_CONTROL, NULL, 0);
    ISP1583_INIT_ADDRESS = address | INIT_ADDRESS_DEVEN;
    ZVM_SPECIFIC;
#endif
    usb_core_notify_set_address(address);
    return true;
}
