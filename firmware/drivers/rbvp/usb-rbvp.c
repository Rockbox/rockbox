/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * RBVP USB device controller. QEMU exports it to a host over USB/IP.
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
#include <string.h>
#include "config.h"
#include "system.h"
#include "kernel.h"
#include "usb.h"
#include "usb_drv.h"
#include "usb_core.h"
#include "usb_ch9.h"
#include "rbvp.h"

/*#define LOGF_ENABLE*/
#include "logf.h"

#define USB_REG(off)        RBVP_REG(RBVP_USB_BASE, off)
#define EP_REG(n, in, off)  RBVP_REG(RBVP_USB_BASE, RBVP_USB_EP_BASE(n, in) + (off))

struct ep_state
{
    void *buf;
    int length;
    int status;                 /* 0 for success, -1 if cancelled */
    int type;
    int max_packet_size;        /* 0: the controller's default */
    bool busy;
    struct semaphore complete;
};

/* endpoints[n][DIR_OUT or DIR_IN] */
static struct ep_state endpoints[USB_NUM_ENDPOINTS][2];

/* SETUP lands here. A request is 8 bytes; room for 64 costs nothing. */
static union
{
    struct usb_ctrlrequest req;
    unsigned char raw[64];
} setup_buf USB_DEVBSS_ATTR;

/* SET_ADDRESS is answered here, so its status stage is not the core's. */
static bool address_status;

/* EP1 to 3 take any type in either direction. */
struct usb_drv_ep_spec usb_drv_ep_specs[USB_NUM_ENDPOINTS] = {
    {.type = {USB_ENDPOINT_XFER_CONTROL, USB_ENDPOINT_XFER_CONTROL}},
    {.type = {USB_ENDPOINT_TYPE_ANY, USB_ENDPOINT_TYPE_ANY}},
    {.type = {USB_ENDPOINT_TYPE_ANY, USB_ENDPOINT_TYPE_ANY}},
    {.type = {USB_ENDPOINT_TYPE_ANY, USB_ENDPOINT_TYPE_ANY}},
};
uint8_t usb_drv_ep_specs_flags = 0;

static uint32_t ep_ctrl_bits(int n, int dir)
{
    struct ep_state *ep = &endpoints[n][dir];
    int type = n == EP_CONTROL ? USB_ENDPOINT_XFER_CONTROL : ep->type;

    return ((uint32_t)type << RBVP_USB_EP_CTRL_TYPE_SHIFT) |
           ((uint32_t)ep->max_packet_size << RBVP_USB_EP_CTRL_MPS_SHIFT);
}

static void ep_transfer(int n, int dir, void *ptr, int length)
{
    struct ep_state *ep = &endpoints[n][dir];
    int oldlevel = disable_irq_save();

    ep->buf = ptr;
    ep->length = length;
    ep->status = -1;
    ep->busy = true;

    if(length)
    {
        if(dir == DIR_IN)
            commit_dcache_range(ptr, length);
        else
            commit_discard_dcache_range(ptr, length);
    }

    EP_REG(n, dir, RBVP_USB_EP_ADDR) = RBVP_PHYS(ptr);
    EP_REG(n, dir, RBVP_USB_EP_LEN) = length;
    EP_REG(n, dir, RBVP_USB_EP_CTRL) =
        (EP_REG(n, dir, RBVP_USB_EP_CTRL) & RBVP_USB_EP_CTRL_STALL) |
        ep_ctrl_bits(n, dir) | RBVP_USB_EP_CTRL_ARM;

    restore_irq(oldlevel);
}

/* Stop a transfer and wake anyone waiting for it, with an error. */
static void ep_cancel(int n, int dir)
{
    struct ep_state *ep = &endpoints[n][dir];

    EP_REG(n, dir, RBVP_USB_EP_CTRL) &= ~RBVP_USB_EP_CTRL_ARM;
    if(ep->busy)
    {
        ep->busy = false;
        ep->status = -1;
        semaphore_release(&ep->complete);
    }
}

static void cancel_transfers(bool ep0)
{
    int oldlevel = disable_irq_save();

    for(int n = ep0 ? 0 : 1; n < USB_NUM_ENDPOINTS; n++)
    {
        ep_cancel(n, DIR_OUT);
        ep_cancel(n, DIR_IN);
    }
    restore_irq(oldlevel);
}

static void ep_complete(int n, int dir)
{
    struct ep_state *ep = &endpoints[n][dir];
    int actual = EP_REG(n, dir, RBVP_USB_EP_ACTUAL);

    if(!ep->busy)
        return;
    ep->busy = false;
    ep->status = 0;
    if(dir == DIR_OUT && actual)
        discard_dcache_range(ep->buf, actual);

    if(n == EP_CONTROL && dir == DIR_IN && address_status)
        address_status = false;
    else
        usb_core_transfer_complete(n, dir == DIR_IN ? USB_DIR_IN : USB_DIR_OUT,
                                   0, actual);
    semaphore_release(&ep->complete);
}

static bool handle_set_address(const struct usb_ctrlrequest *req)
{
    if(!usb_drv_is_set_address(req))
        return false;

    uint8_t address = req->wValue & 0x7f;

    USB_REG(RBVP_USB_ADDRESS) = address;
    address_status = true;
    cancel_transfers(false);
    ep_transfer(EP_CONTROL, DIR_IN, NULL, 0);
    usb_core_notify_set_address(address);
    return true;
}

static void handle_setup(void)
{
    struct usb_ctrlrequest req;

    discard_dcache_range(&setup_buf, sizeof(setup_buf));
    memcpy(&req, &setup_buf.req, sizeof(req));
    logf("usb-rbvp: setup %02x %02x", req.bRequestType, req.bRequest);

    /* A SETUP replaces whatever EP0 was doing. */
    if(endpoints[EP_CONTROL][DIR_OUT].busy || endpoints[EP_CONTROL][DIR_IN].busy)
    {
        ep_cancel(EP_CONTROL, DIR_OUT);
        ep_cancel(EP_CONTROL, DIR_IN);
        address_status = false;
        usb_core_control_cancelled();
    }

    if(!handle_set_address(&req))
        usb_core_setup_received(&req);
}

static void usb_irq(void)
{
    uint32_t ints = USB_REG(RBVP_USB_INT) & USB_REG(RBVP_USB_INTEN);
    uint32_t epints = USB_REG(RBVP_USB_EPINT) & USB_REG(RBVP_USB_EPINTEN);

    USB_REG(RBVP_USB_INT) = ints;
    USB_REG(RBVP_USB_EPINT) = epints;

    if(ints & RBVP_USB_INT_RESET)
    {
        logf("usb-rbvp: bus reset");
        USB_REG(RBVP_USB_ADDRESS) = 0;
        address_status = false;
        cancel_transfers(true);
        usb_core_bus_reset();
        /* Completions from before the reset are stale. */
        epints = 0;
    }

    /* Finish old transfers before a new SETUP can supersede them. */
    for(int n = 0; n < USB_NUM_ENDPOINTS; n++)
    {
        if(epints & RBVP_USB_EPINT_OUT(n))
            ep_complete(n, DIR_OUT);
        if(epints & RBVP_USB_EPINT_IN(n))
            ep_complete(n, DIR_IN);
    }

    if(ints & RBVP_USB_INT_SETUP)
        handle_setup();
}

/* Driver API */

void usb_drv_init(void)
{
    logf("usb-rbvp: init");
    for(int n = 0; n < USB_NUM_ENDPOINTS; n++)
    {
        for(int dir = 0; dir < 2; dir++)
        {
            endpoints[n][dir].busy = false;
            endpoints[n][dir].type = USB_ENDPOINT_XFER_BULK;
            endpoints[n][dir].max_packet_size = 0;
            semaphore_init(&endpoints[n][dir].complete, 1, 0);
            EP_REG(n, dir, RBVP_USB_EP_CTRL) = 0;
        }
    }
    address_status = false;

    USB_REG(RBVP_USB_SETUP_ADDR) = RBVP_PHYS(&setup_buf);
    USB_REG(RBVP_USB_INT) = 0xffffffff;
    USB_REG(RBVP_USB_EPINT) = 0xffffffff;
    USB_REG(RBVP_USB_INTEN) = RBVP_USB_INT_RESET | RBVP_USB_INT_SETUP;
    USB_REG(RBVP_USB_EPINTEN) = 0xffffffff;
    system_enable_irq(RBVP_IRQ_USB);
    /* Pull-up on: a host sees the device from here. */
    USB_REG(RBVP_USB_CTRL) = RBVP_USB_CTRL_CONNECT | RBVP_USB_CTRL_IRQEN;
}

void usb_drv_exit(void)
{
    logf("usb-rbvp: exit");
    USB_REG(RBVP_USB_CTRL) = 0;
    system_disable_irq(RBVP_IRQ_USB);
    cancel_transfers(true);
}

void usb_drv_stall(int endpoint, bool stall, bool in)
{
    int n = EP_NUM(endpoint), dir = in ? DIR_IN : DIR_OUT;
    int oldlevel = disable_irq_save();

    if(stall)
        EP_REG(n, dir, RBVP_USB_EP_CTRL) |= RBVP_USB_EP_CTRL_STALL;
    else
        EP_REG(n, dir, RBVP_USB_EP_CTRL) &= ~RBVP_USB_EP_CTRL_STALL;
    restore_irq(oldlevel);
}

bool usb_drv_stalled(int endpoint, bool in)
{
    int n = EP_NUM(endpoint), dir = in ? DIR_IN : DIR_OUT;

    return EP_REG(n, dir, RBVP_USB_EP_CTRL) & RBVP_USB_EP_CTRL_STALL;
}

int usb_drv_send_nonblocking(int endpoint, void *ptr, int length)
{
    ep_transfer(EP_NUM(endpoint), DIR_IN, ptr, length);
    return 0;
}

int usb_drv_recv_nonblocking(int endpoint, void *ptr, int length)
{
    ep_transfer(EP_NUM(endpoint), DIR_OUT, ptr, length);
    return 0;
}

static int wait_transfer(int n, int dir)
{
    struct ep_state *ep = &endpoints[n][dir];

    while(ep->busy && usb_detect() == USB_INSERTED)
        semaphore_wait(&ep->complete, HZ);
    return ep->status;
}

int usb_drv_send(int endpoint, void *ptr, int length)
{
    int n = EP_NUM(endpoint);

    ep_transfer(n, DIR_IN, ptr, length);
    return wait_transfer(n, DIR_IN);
}

int usb_drv_recv_blocking(int endpoint, void *ptr, int length)
{
    int n = EP_NUM(endpoint);

    ep_transfer(n, DIR_OUT, ptr, length);
    return wait_transfer(n, DIR_OUT) ? -1 : length;
}

void usb_drv_reset_endpoint(int endpoint, bool send)
{
    int oldlevel = disable_irq_save();

    ep_cancel(EP_NUM(endpoint), send ? DIR_IN : DIR_OUT);
    restore_irq(oldlevel);
}

void usb_drv_cancel_all_transfers(void)
{
    cancel_transfers(false);
}

int usb_drv_port_speed(void)
{
    return !!(USB_REG(RBVP_USB_STATUS) & RBVP_USB_STATUS_HIGHSPEED);
}

void usb_drv_set_test_mode(int mode)
{
    (void)mode;
}

bool usb_drv_connected(void)
{
    return !!(USB_REG(RBVP_USB_STATUS) & RBVP_USB_STATUS_HOST);
}

void usb_drv_ep_init(const struct usb_drv_ep_alloc_ctx *ctx, int ep)
{
    int n = EP_NUM(ep), dir = EP_DIR(ep);

    int mps = ctx->max_packet_size[n][dir];

    endpoints[n][dir].type = ctx->type[n][dir];
    /* -1 asks for the default, which the controller picks from the speed. */
    endpoints[n][dir].max_packet_size = mps > 0 ? mps : 0;
}

void usb_drv_ep_deinit(const struct usb_drv_ep_alloc_ctx *ctx, int ep)
{
    int n = EP_NUM(ep), dir = EP_DIR(ep);

    (void)ctx;
    usb_drv_reset_endpoint(ep, dir == DIR_IN);
    endpoints[n][dir].type = USB_ENDPOINT_XFER_BULK;
    endpoints[n][dir].max_packet_size = 0;
}

/* Target hooks */

void usb_init_device(void)
{
    system_set_irq_handler(RBVP_IRQ_USB, usb_irq);
}

int usb_detect(void)
{
    return (USB_REG(RBVP_USB_STATUS) & RBVP_USB_STATUS_VBUS)
        ? USB_INSERTED : USB_EXTRACTED;
}

void usb_enable(bool on)
{
    if(on)
        usb_core_init();
    else
        usb_core_exit();
}

void usb_attach(void)
{
    usb_enable(true);
}
