/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2007 by Björn Stenberg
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
#include "string.h"
#include "system.h"
#include "usb_core.h"
#include "usb_drv.h"
#include "usb_class_driver.h"
/*#define LOGF_ENABLE*/
#include "logf.h"
#include "storage.h"
#include "disk.h"
#include "fs_defines.h"
/* Needed to get at the audio buffer */
#include "audio.h"
#include "usb_storage.h"
#if CONFIG_RTC
#include "timefuncs.h"
#endif
#include "core_alloc.h"
#include "panic.h"

#ifdef USB_USE_RAMDISK
#define RAMDISK_SIZE 2048
#endif

/* These defaults allow the operation */
#ifndef USBSTOR_READ_SECTORS_FILTER
#define USBSTOR_READ_SECTORS_FILTER() ({ 0; })
#endif

#ifndef USBSTOR_WRITE_SECTORS_FILTER
#define USBSTOR_WRITE_SECTORS_FILTER() ({ 0; })
#endif

/* the ARC driver currently supports up to 64k USB transfers. This is
 * enough for efficient mass storage support, as commonly host OSes
 * don't do larger SCSI transfers anyway, so larger USB transfers
 * wouldn't buy us anything.
 * Due to being the double-buffering system used, using a smaller write buffer
 * ends up being more efficient. Measurements have shown that 24k to 28k is
 * optimal, except for sd devices that apparently don't gain anything from
 * double-buffering
 */
#ifdef USB_READ_BUFFER_SIZE
#define READ_BUFFER_SIZE USB_READ_BUFFER_SIZE
#else
#if CONFIG_USBOTG == USBOTG_AS3525
/* We'd need to implement multidescriptor dma for sizes >65535 */
#define READ_BUFFER_SIZE (1024*63)
#else
#define READ_BUFFER_SIZE (1024*64)
#endif /* CONFIG_CPU == AS3525 */
#endif /* USB_READ_BUFFER_SIZE */

/* We don't use sizeof() here, because we *need* a multiple of 32 */
#define MAX_CBW_SIZE 512

#ifdef USB_WRITE_BUFFER_SIZE
#define WRITE_BUFFER_SIZE USB_WRITE_BUFFER_SIZE
#else
#if CONFIG_STORAGE_HAS(SD)
#if CONFIG_USBOTG == USBOTG_AS3525
/* We'd need to implement multidescriptor dma for sizes >65535 */
#define WRITE_BUFFER_SIZE (1024*63)
#else
#define WRITE_BUFFER_SIZE (1024*64)
#endif /* CONFIG_CPU == AS3525 */
#else
#define WRITE_BUFFER_SIZE (1024*24)
#endif /* CONFIG_STORAGE_HAS(SD) */
#endif /* USB_WRITE_BUFFER_SIZE */

#define ALLOCATE_BUFFER_SIZE (2*MAX(READ_BUFFER_SIZE,WRITE_BUFFER_SIZE))

/* Written data can sit in RAM after GOOD status (a storage driver that
 * needs storage_flush()): MODE SENSE reports a write cache (caching page,
 * WCE) so the host sends SYNCHRONIZE CACHE before it considers the data
 * safe, which flushes it. */
#ifdef HAVE_STORAGE_FLUSH
#define USB_STORAGE_WRITE_CACHE
#endif

/* bulk-only class specific requests */
#define USB_BULK_RESET_REQUEST   0xff
#define USB_BULK_GET_MAX_LUN     0xfe

#define DIRECT_ACCESS_DEVICE     0x00    /* disks */
#define DEVICE_REMOVABLE         0x80

#define CBW_SIGNATURE            0x43425355
#define CSW_SIGNATURE            0x53425355

#define SCSI_TEST_UNIT_READY      0x00
#define SCSI_INQUIRY              0x12
#define SCSI_MODE_SENSE_6         0x1a
#define SCSI_MODE_SENSE_10        0x5a
#define SCSI_REQUEST_SENSE        0x03
#define SCSI_ALLOW_MEDIUM_REMOVAL 0x1e
#define SCSI_READ_CAPACITY_10     0x25
#define SCSI_READ_CAPACITY_16     0x9e
#define USB_UFI_READ_FORMAT_CAPACITY 0x23
#define SCSI_READ_10              0x28
#define SCSI_WRITE_10             0x2a
#define SCSI_START_STOP_UNIT      0x1b
#define SCSI_REPORT_LUNS          0xa0
#define SCSI_WRITE_BUFFER         0x3b

#define SAT_ATA_PASSTHROUGH_12    0xa1
#define SAT_ATA_PASSTHROUGH_16    0x85

#define SCSI_READ_16              0x88
#define SCSI_WRITE_16             0x8a
#define SCSI_SYNCHRONIZE_CACHE_10 0x35
#define SCSI_SYNCHRONIZE_CACHE_16 0x91

#define UMS_STATUS_GOOD            0x00
#define UMS_STATUS_FAIL            0x01
#define UMS_STATUS_PHASE_ERROR     0x02

#define SENSE_NOT_READY             0x02
#define SENSE_MEDIUM_ERROR          0x03
#define SENSE_ILLEGAL_REQUEST       0x05
#define SENSE_UNIT_ATTENTION        0x06
#define SENSE_DATA_PROTECT          0x07

#define ASC_MEDIUM_NOT_PRESENT      0x3a
#define ASC_INVALID_FIELD_IN_CBD    0x24
#define ASC_LBA_OUT_OF_RANGE        0x21
#define ASC_WRITE_ERROR             0x0C
#define ASC_READ_ERROR              0x11
#define ASC_NOT_READY               0x04
#define ASC_INVALID_COMMAND         0x20
#define ASC_LOGICAL_UNIT_NOT_SUPPORTED 0x25
#define ASC_WRITE_PROTECTED         0x27

/* A drive whose driver can only read it is reported write protected */
#ifdef HAVE_STORAGE_READONLY
#define LUN_READONLY(lun)   storage_readonly(lun)
#else
#define LUN_READONLY(lun)   false
#endif

#define ASCQ_BECOMING_READY         0x01

#define SCSI_FORMAT_CAPACITY_FORMATTED_MEDIA 0x02000000

/* storage interface */

#define USB_SC_SCSI      0x06            /* Transparent */
#define USB_PROT_BULK    0x50            /* bulk only */

static struct usb_interface_descriptor __attribute__((aligned(2)))
                                       interface_descriptor =
{
    .bLength            = sizeof(struct usb_interface_descriptor),
    .bDescriptorType    = USB_DT_INTERFACE,
    .bInterfaceNumber   = 0,
    .bAlternateSetting  = 0,
    .bNumEndpoints      = 2,
    .bInterfaceClass    = USB_CLASS_MASS_STORAGE,
    .bInterfaceSubClass = USB_SC_SCSI,
    .bInterfaceProtocol = USB_PROT_BULK,
    .iInterface         = 0
};

static struct usb_endpoint_descriptor __attribute__((aligned(2)))
                                      endpoint_descriptor =
{
    .bLength          = sizeof(struct usb_endpoint_descriptor),
    .bDescriptorType  = USB_DT_ENDPOINT,
    .bEndpointAddress = 0,
    .bmAttributes     = USB_ENDPOINT_XFER_BULK,
    .wMaxPacketSize   = 0,
    .bInterval        = 0
};

struct inquiry_data {
    unsigned char DeviceType;
    unsigned char DeviceTypeModifier;
    unsigned char Versions;
    unsigned char Format;
    unsigned char AdditionalLength;
    unsigned char Reserved[2];
    unsigned char Capability;
    unsigned char VendorId[8];
    unsigned char ProductId[16];
    unsigned char ProductRevisionLevel[4];
} __attribute__ ((packed));

struct report_lun_data {
    unsigned int lun_list_length;
    unsigned int reserved1;
    unsigned char luns[NUM_DRIVES][8];
} __attribute__ ((packed));

struct sense_data {
    unsigned char ResponseCode;
    unsigned char Obsolete;
    unsigned char fei_sensekey;
    unsigned int Information;
    unsigned char AdditionalSenseLength;
    unsigned int  CommandSpecificInformation;
    unsigned char AdditionalSenseCode;
    unsigned char AdditionalSenseCodeQualifier;
    unsigned char FieldReplaceableUnitCode;
    unsigned char SKSV;
    unsigned short SenseKeySpecific;
} __attribute__ ((packed));

struct mode_sense_bdesc_longlba {
    unsigned char num_blocks[8];
    unsigned char reserved[4];
    unsigned char block_size[4];
} __attribute__ ((packed));

struct mode_sense_bdesc_shortlba {
    unsigned char density_code;
    unsigned char num_blocks[3];
    unsigned char reserved;
    unsigned char block_size[3];
} __attribute__ ((packed));

struct mode_sense_data_10 {
    unsigned short mode_data_length;
    unsigned char medium_type;
    unsigned char device_specific;
    unsigned char longlba;
    unsigned char reserved;
    unsigned short block_descriptor_length;
    struct mode_sense_bdesc_longlba block_descriptor;
} __attribute__ ((packed));

struct mode_sense_data_6 {
    unsigned char mode_data_length;
    unsigned char medium_type;
    unsigned char device_specific;
    unsigned char block_descriptor_length;
    struct mode_sense_bdesc_shortlba block_descriptor;
} __attribute__ ((packed));

struct command_block_wrapper {
    unsigned int signature;
    unsigned int tag;
    unsigned int data_transfer_length;
    unsigned char flags;
    unsigned char lun;
    unsigned char command_length;
    unsigned char command_block[16];
} __attribute__ ((packed));

struct command_status_wrapper {
    unsigned int signature;
    unsigned int tag;
    unsigned int data_residue;
    unsigned char status;
} __attribute__ ((packed));

struct capacity_10 {
    unsigned char block_count[4];
    unsigned char block_size[4];
} __attribute__ ((packed));

struct capacity_16 {
    unsigned char block_count[8];
    unsigned char block_size[4];
    unsigned char flags[2];
    unsigned char lowest_aligned_lba[2];
} __attribute__ ((packed));

struct format_capacity {
    unsigned int following_length;
    unsigned int block_count;
    unsigned int block_size;
} __attribute__ ((packed));


static union {
    unsigned char* transfer_buffer;
    struct inquiry_data* inquiry;
    struct capacity_10* capacity_data_10;
    struct capacity_16* capacity_data_16;
    struct format_capacity* format_capacity_data;
    struct sense_data *sense_data;
    struct mode_sense_data_6 *ms_data_6;
    struct mode_sense_data_10 *ms_data_10;
    struct report_lun_data *lun_data;
    struct command_status_wrapper* csw;
    char *max_lun;
} tb;

static char *cbw_buffer;

static struct {
    sector_t sector;
    unsigned int count;
    unsigned int cur_cmd;
    unsigned int block_size;
    unsigned int tag;
    unsigned int lun;
    unsigned char *data[2];
    unsigned char data_select;
    unsigned int last_result;
    unsigned int data_residue;
    unsigned int data_length;       /* dCBWDataTransferLength */
    bool data_in;                   /* the CBW's direction */
} cur_cmd;

static struct {
    unsigned char sense_key;
    unsigned char information;
    unsigned char asc;
    unsigned char ascq;
} cur_sense_data;

static void handle_scsi(struct command_block_wrapper* cbw);
static void send_csw(int status);
static void reject_command(const struct command_block_wrapper *cbw);
static bool data_stage_ok(bool dev_in, uint64_t dev_len);
static void account_data_transfer(int dir, int status, int length);
static void send_command_result(void *data,int size);
static void send_block_data(void *data,int size);
static void receive_block_data(void *data,int size);
#if CONFIG_RTC
static void receive_time(void);
#endif
static void fill_inquiry(IF_MD_NONVOID(int lun));
static void send_and_read_next(void);
static bool ejected[NUM_DRIVES];
static bool locked[NUM_DRIVES];

static bool set_transfer_range(uint64_t usb_lba, uint32_t usb_count,
                               unsigned int multiplier, sector_t hw_sector_cnt)
{
    usb_lba *= multiplier;

    if(usb_lba > hw_sector_cnt)
        return false;

    uint64_t blocks = (uint64_t)usb_count * multiplier;
    if(usb_lba > hw_sector_cnt || blocks > hw_sector_cnt - usb_lba)
        return false;

    cur_cmd.sector = usb_lba;
    cur_cmd.count = blocks;
    return true;
}

static int usb_interface;

static struct usb_class_driver_ep_allocation ep_allocs[2] = {
    {.type = USB_ENDPOINT_XFER_BULK, .dir = DIR_IN, .optional = false, .mps = -1},
    {.type = USB_ENDPOINT_XFER_BULK, .dir = DIR_OUT, .optional = false, .mps = -1},
};

#define EP_IN (ep_allocs[0].ep)
#define EP_OUT (ep_allocs[1].ep)

#if defined(HAVE_MULTIDRIVE)
static bool skip_first = 0;
#endif

#ifdef USB_USE_RAMDISK
static unsigned char* ramdisk_buffer;
#endif

static enum {
    WAITING_FOR_COMMAND,
    WAITING_FOR_STORAGE,
    SENDING_BLOCKS,
    SENDING_RESULT,
    RECEIVING_BLOCKS,
#if CONFIG_RTC
    RECEIVING_TIME,
#endif
    WAITING_FOR_CSW_COMPLETION_OR_COMMAND,
    WAITING_FOR_CSW_COMPLETION
} state = WAITING_FOR_COMMAND;

/* EP_OUT is armed for the data of a WRITE (or the clock). A command that
 * fails part way leaves it armed, and the CBW receive that follows the CSW
 * must not be set up on top of it. */
static bool out_data = false;

#if CONFIG_RTC
static void yearday_to_daymonth(int yd, int y, int *d, int *m)
{
    static char t[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };

    bool leap = (y%4 == 0 && y%100 != 0) || y%400 == 0;
    t[1] = leap ? 29 : 28;

    int i;
    for (i = 0; i < 12 && yd >= t[i]; i++)
        yd -= t[i];

    *d = yd+1;
    *m = i;
}
#endif /* CONFIG_RTC */

static bool check_disk_present(IF_MD_NONVOID(int volume))
{
#ifdef USB_USE_RAMDISK
    return true;
#else
    return disk_present(IF_MD(volume));
#endif
}

#ifdef HAVE_HOTSWAP
static void usb_storage_notify_hotswap(int volume,bool inserted)
{
    logf("notify %d",inserted);
    if(inserted && check_disk_present(IF_MD(volume))) {
        ejected[volume] = false;
    }
    else {
        ejected[volume] = true;
        /* If this happens while the device is locked, weird things may happen.
           At least try to keep our state consistent */
        locked[volume]=false;
    }
}
#endif

#ifdef HAVE_MULTIDRIVE
void usb_set_skip_first_drive(bool skip)
{
    skip_first = skip;
}
#endif

/* called by usb_core_init() */
static void usb_storage_init(void)
{
    logf("usb_storage_init done");
}

static int usb_storage_set_first_interface(int interface)
{
    usb_interface = interface;
    return interface + 1;
}

static int usb_storage_get_config_descriptor(unsigned char *dest,int max_packet_size)
{
    unsigned char *orig_dest = dest;

    interface_descriptor.bInterfaceNumber = usb_interface;
    PACK_DATA(&dest, interface_descriptor);

    endpoint_descriptor.wMaxPacketSize = max_packet_size;

    endpoint_descriptor.bEndpointAddress = EP_IN;
    PACK_DATA(&dest, endpoint_descriptor);

    endpoint_descriptor.bEndpointAddress = EP_OUT;
    PACK_DATA(&dest, endpoint_descriptor);

    return (dest - orig_dest);
}
#if (CONFIG_CPU == IMX31L || defined(CPU_TCC780X) || \
     CONFIG_CPU == S5L8702 || CONFIG_CPU == S5L8701 || CONFIG_CPU == AS3525v2 || \
     defined(BOOTLOADER) || CONFIG_CPU == DM320) && !defined(CPU_PP502x)
#define USB_STATIC_ALLOC
#else
static int usb_handle = 0;
#endif

/* Sets up the buffers and primes the rx endpoint for the first command.
 * The buffers are allocated only once Rockbox has handed the storage over:
 * the host configures the device before every thread has acknowledged the
 * connect, while for example the recording buffer still holds all free
 * memory. Until then the host's first command waits at the endpoint. */
static void start_receiving_commands(void)
{
    /* prime rx endpoint. We only need room for commands */
    state = WAITING_FOR_COMMAND;

#ifdef USB_STATIC_ALLOC
    static unsigned char _cbw_buffer[MAX_CBW_SIZE]
        USB_DEVBSS_ATTR __attribute__((aligned(32)));
    cbw_buffer = (void *)_cbw_buffer;

    static unsigned char _transfer_buffer[ALLOCATE_BUFFER_SIZE]
        USB_DEVBSS_ATTR __attribute__((aligned(32)));
    tb.transfer_buffer = (void *)_transfer_buffer;
#ifdef USB_USE_RAMDISK
    static unsigned char _ramdisk_buffer[RAMDISK_SIZE*SECTOR_SIZE];
    ramdisk_buffer = _ramdisk_buffer;
#endif
#else
    unsigned char * buffer;

    if (usb_handle > 0)
        return; /* already receiving */

    // Add 31 to handle worst-case misalignment
    usb_handle = core_alloc_ex(ALLOCATE_BUFFER_SIZE + MAX_CBW_SIZE + 31,
                               &buflib_ops_locked);
    if (usb_handle < 0)
        panicf("%s(): OOM", __func__);

    buffer = core_get_data(usb_handle);
#if defined(UNCACHED_ADDR) && CONFIG_CPU != AS3525
    cbw_buffer = (void *)UNCACHED_ADDR((unsigned int)(buffer+31) & 0xffffffe0);
#else
    cbw_buffer = (void *)((unsigned int)(buffer+31) & 0xffffffe0);
#endif
    tb.transfer_buffer = cbw_buffer + MAX_CBW_SIZE;
    commit_discard_dcache();
#ifdef USB_USE_RAMDISK
    ramdisk_buffer = tb.transfer_buffer + ALLOCATE_BUFFER_SIZE;
#endif
#endif
    usb_drv_recv_nonblocking(EP_OUT, cbw_buffer, MAX_CBW_SIZE);
}

static bool receiving_commands(void)
{
#ifdef USB_STATIC_ALLOC
    return true;
#else
    return usb_handle > 0;
#endif
}

static int usb_storage_init_connection(void)
{
    logf("ums: set config");
    state = WAITING_FOR_COMMAND;
#ifndef USB_STATIC_ALLOC
    if(usb_exclusive_storage())
#endif
        start_receiving_commands();

    int i;
    for(i=0;i<storage_num_drives();i++) {
        locked[i] = false;
        ejected[i] = !check_disk_present(IF_MD(i));
        queue_broadcast(SYS_USB_LUN_LOCKED, (i<<16)+0);
    }
    return 0;
}

void usb_storage_disconnect(void)
{
    out_data = false;
#ifndef USB_STATIC_ALLOC
    usb_handle = core_free(usb_handle);
#endif
}

/* called by usb_core_transfer_complete() */
static void usb_storage_transfer_complete(int ep,int dir,int status,int length)
{
    (void)ep;
    struct command_block_wrapper* cbw = (void*)cbw_buffer;
#if CONFIG_RTC
    struct tm tm;
#endif


    logf("transfer result for ep %d/%d %X %d", ep,dir,status, length);

    account_data_transfer(dir, status, length);
    if(dir == USB_DIR_OUT)
        out_data = false;

    switch(state) {
        case WAITING_FOR_STORAGE:
            /* The CBW is retained until usb_storage_notify_event(). */
            break;
        case RECEIVING_BLOCKS:
            if(dir==USB_DIR_IN) {
                logf("IN received in RECEIVING");
            }
            logf("scsi write %llu %d", cur_cmd.sector, cur_cmd.count);
            if(status==0) {
                unsigned int expected = MIN(WRITE_BUFFER_SIZE,
                                    cur_cmd.block_size * cur_cmd.count);
                if((unsigned int)length != expected) {
                    logf("unexpected length: %d != %u", length, expected);
                    cur_sense_data.sense_key = SENSE_MEDIUM_ERROR;
                    cur_sense_data.asc = ASC_WRITE_ERROR;
                    cur_sense_data.ascq = 0;
                    send_csw(UMS_STATUS_FAIL);
                    break;
                }

                sector_t next_sector = cur_cmd.sector +
                             (WRITE_BUFFER_SIZE/cur_cmd.block_size);
                unsigned int next_count = cur_cmd.count -
                             MIN(cur_cmd.count,WRITE_BUFFER_SIZE/cur_cmd.block_size);
                int next_select = !cur_cmd.data_select;

                if(next_count!=0) {
                    /* Ask the host to send more, to the other buffer */
                    receive_block_data(cur_cmd.data[next_select],
                                       MIN(WRITE_BUFFER_SIZE,next_count*cur_cmd.block_size));
                }

                /* Now write the data that just came in, while the host is
                   sending the next bit */
#ifdef USB_USE_RAMDISK
                memcpy(ramdisk_buffer + cur_cmd.sector*cur_cmd.block_size,
                        cur_cmd.data[cur_cmd.data_select],
                        MIN(WRITE_BUFFER_SIZE/cur_cmd.block_size, cur_cmd.count)*cur_cmd.block_size);
#else
                int result = USBSTOR_WRITE_SECTORS_FILTER();

                if (result == 0) {
                    result = storage_write_sectors(IF_MD(cur_cmd.lun,)
                        cur_cmd.sector,
                        MIN(WRITE_BUFFER_SIZE/cur_cmd.block_size, cur_cmd.count),
                        cur_cmd.data[cur_cmd.data_select]);
                }

                if(result != 0) {
                    send_csw(UMS_STATUS_FAIL);
                    cur_sense_data.sense_key=SENSE_MEDIUM_ERROR;
                    cur_sense_data.asc=ASC_WRITE_ERROR;
                    cur_sense_data.ascq=0;
                    break;
                }
#endif
                if(next_count==0) {
                    send_csw(UMS_STATUS_GOOD);
                }

                /* Switch buffers for the next one */
                cur_cmd.data_select=!cur_cmd.data_select;

                cur_cmd.sector = next_sector;
                cur_cmd.count = next_count;
            }
            else {
                logf("Transfer failed %X",status);
                send_csw(UMS_STATUS_FAIL);
                /* TODO fill in cur_sense_data */
                cur_sense_data.sense_key=0;
                cur_sense_data.information=0;
                cur_sense_data.asc=0;
                cur_sense_data.ascq=0;
            }
            break;
        case WAITING_FOR_CSW_COMPLETION_OR_COMMAND:
            if(dir==USB_DIR_IN) {
                /* This was the CSW */
                state = WAITING_FOR_COMMAND;
            }
            else {
                /* This was the command */
                state = WAITING_FOR_CSW_COMPLETION;
                /* We now have the CBW, but we won't execute it yet to avoid
                 * issues with the still-pending CSW */
            }
            break;
        case WAITING_FOR_COMMAND:
            if(dir==USB_DIR_IN) {
                /* A CSW or data transfer that a bulk reset abandoned. The
                 * buffer holds no new command: running it would fail the
                 * signature check and stall both pipes again. */
                logf("IN received in WAITING_FOR_COMMAND");
                break;
            }
            handle_scsi(cbw);
            break;
        case WAITING_FOR_CSW_COMPLETION:
            if(dir==USB_DIR_OUT) {
                logf("OUT received in WAITING_FOR_CSW_COMPLETION");
            }
            handle_scsi(cbw);
            break;
        case SENDING_RESULT:
            if(dir==USB_DIR_OUT) {
                logf("OUT received in SENDING");
            }
            if(status==0) {
                //logf("data sent, now send csw");
                send_csw(UMS_STATUS_GOOD);
            }
            else {
                logf("Transfer failed %X",status);
                send_csw(UMS_STATUS_FAIL);
                /* TODO fill in cur_sense_data */
                cur_sense_data.sense_key=0;
                cur_sense_data.information=0;
                cur_sense_data.asc=0;
                cur_sense_data.ascq=0;
            }
            break;
        case SENDING_BLOCKS:
            if(dir==USB_DIR_OUT) {
                logf("OUT received in SENDING");
            }
            if(status==0) {
                if(cur_cmd.count==0) {
                    //logf("data sent, now send csw");
                    if(cur_cmd.last_result!=0) {
                        /* The last read failed. */
                        send_csw(UMS_STATUS_FAIL);
                        cur_sense_data.sense_key=SENSE_MEDIUM_ERROR;
                        cur_sense_data.asc=ASC_READ_ERROR;
                        cur_sense_data.ascq=0;
                        return;
                    }
                    else
                        send_csw(UMS_STATUS_GOOD);
                }
                else {
                    send_and_read_next();
                }
            }
            else {
                logf("Transfer failed %X",status);
                send_csw(UMS_STATUS_FAIL);
                /* TODO fill in cur_sense_data */
                cur_sense_data.sense_key=0;
                cur_sense_data.information=0;
                cur_sense_data.asc=0;
                cur_sense_data.ascq=0;
            }
            break;
#if CONFIG_RTC
        case RECEIVING_TIME:
            tm.tm_year=(tb.transfer_buffer[0]<<8)+tb.transfer_buffer[1] - 1900;
            tm.tm_yday=(tb.transfer_buffer[2]<<8)+tb.transfer_buffer[3];
            tm.tm_hour=tb.transfer_buffer[5];
            tm.tm_min=tb.transfer_buffer[6];
            tm.tm_sec=tb.transfer_buffer[7];
            yearday_to_daymonth(tm.tm_yday,tm.tm_year + 1900,&tm.tm_mday,&tm.tm_mon);
            set_day_of_week(&tm);
            set_time(&tm);
            send_csw(UMS_STATUS_GOOD);
            break;
#endif /* CONFIG_RTC */
    }
}

#if CONFIG_STORAGE_HAS(ATA)
static void usb_storage_send_ata_identify(void)
{
    unsigned short* identify_info = ata_get_identify();

    for (int i = 0 ; i < ATA_IDENTIFY_WORDS ; i++) {
        tb.transfer_buffer[i*2] = identify_info[i] & 0xff;
        tb.transfer_buffer[i*2+1] = identify_info[i] >> 8;
    }
    cur_cmd.count = 0;
    cur_cmd.last_result = 0;
    /* IDENTIFY can be the first data command after SET_CONFIGURATION.
     * cur_cmd.data[] belongs to previous READ/WRITE commands and may be
     * unset, or refer to a buffer freed by a USB reset. */
    if(data_stage_ok(true, ATA_IDENTIFY_WORDS * 2))
        send_block_data(tb.transfer_buffer, ATA_IDENTIFY_WORDS * 2);
}
#ifdef HAVE_ATA_SMART
static void usb_storage_send_smart(uint8_t cmd)
{
    ata_read_smart((struct ata_smart_values*) tb.transfer_buffer, cmd);
    cur_cmd.count = 0;
    cur_cmd.last_result = 0;
    cur_cmd.data[0] = tb.transfer_buffer;
    if(data_stage_ok(true, 512))
        send_block_data(cur_cmd.data[0], 512);
}
#endif /* HAVE_ATA_SMART */
#endif /* CONFIG_STORAGE_HAS(ATA) */

/* called by usb_core_control_request() */
static bool usb_storage_control_request(struct usb_ctrlrequest* req, uint8_t* reqdata, size_t reqdata_size)
{
    (void)reqdata_size;

    bool handled = false;

    switch (req->bRequest) {
        case USB_BULK_GET_MAX_LUN: {
            /* comes before the handover, without the transfer buffer */
            reqdata[0] = storage_num_drives() - 1;
#if defined(HAVE_MULTIDRIVE)
            if(skip_first) reqdata[0]--;
#endif
            logf("ums: getmaxlun");
            usb_core_control_response(USB_CONTROL_ACK, reqdata, 1);
            handled = true;
            break;
        }

        case USB_BULK_RESET_REQUEST:
            logf("ums: bulk reset");
            /* BOT 3.1: the reset readies the device for the next CBW, and
             * the device shall preserve its data toggle bits and STALL
             * conditions; the host clears the halts next (BOT 5.3.4). */
#ifdef USB_HAS_RESET_ENDPOINT
            /* Drop whatever transfer the host abandoned: an armed IN would
             * answer the next command with stale data, an armed OUT would
             * take the next CBW as write data, and after an invalid CBW or
             * a cancelled transfer nothing waits for a CBW at all. Then
             * accept a new CBW, discarding any retained one: do not replay
             * a cancelled command. */
            usb_drv_reset_endpoint(EP_IN, true);
            usb_drv_reset_endpoint(EP_OUT, false);
            out_data = false;
            usb_drv_recv_nonblocking(EP_OUT, cbw_buffer, MAX_CBW_SIZE);
#else
            /* Without a way to cancel one endpoint's transfer, a CBW receive
             * can only be armed where none is pending. A driver should
             * implement usb_drv_reset_endpoint() (see usb_drv.h). */
            if(state == WAITING_FOR_STORAGE) {
                /* Discard the retained CBW on host reset and accept a new
                 * one; do not replay the cancelled command when ready. */
                usb_drv_recv_nonblocking(EP_OUT, cbw_buffer, MAX_CBW_SIZE);
            }
#endif
            state = WAITING_FOR_COMMAND;
            usb_core_control_response(USB_CONTROL_ACK, NULL, 0);
            handled = true;
            break;
    }

    return handled;
}

static void send_and_read_next(void)
{
    int result = USBSTOR_READ_SECTORS_FILTER();

    if(result != 0 && cur_cmd.last_result == 0)
        cur_cmd.last_result = result;

    send_block_data(cur_cmd.data[cur_cmd.data_select],
                    MIN(READ_BUFFER_SIZE,cur_cmd.count*cur_cmd.block_size));

    /* Switch buffers for the next one */
    cur_cmd.data_select=!cur_cmd.data_select;

    cur_cmd.sector+=(READ_BUFFER_SIZE/cur_cmd.block_size);
    cur_cmd.count-=MIN(cur_cmd.count,READ_BUFFER_SIZE/cur_cmd.block_size);

    if(cur_cmd.count!=0) {
        /* already read the next bit, so we can send it out immediately when the
         * current transfer completes.  */
#ifdef USB_USE_RAMDISK
        memcpy(cur_cmd.data[cur_cmd.data_select],
                ramdisk_buffer + cur_cmd.sector*cur_cmd.block_size,
                MIN(READ_BUFFER_SIZE/cur_cmd.block_size, cur_cmd.count)*cur_cmd.block_size);
#else
        result = storage_read_sectors(IF_MD(cur_cmd.lun,)
                cur_cmd.sector,
                MIN(READ_BUFFER_SIZE/cur_cmd.block_size, cur_cmd.count),
                cur_cmd.data[cur_cmd.data_select]);
        if(cur_cmd.last_result == 0)
            cur_cmd.last_result = result;

#endif
    }
}
/****************************************************************************/

/* caching mode page (SBC), returned with "all pages" and on its own:
 * WCE when written data can wait in RAM for SYNCHRONIZE CACHE */
#define CACHING_PAGE_SIZE 20
static unsigned int put_caching_page(unsigned char *p, unsigned int lun)
{
    (void)lun;  /* LUN_READONLY() may not use it */
    memset(p, 0, CACHING_PAGE_SIZE);
    p[0] = 0x08;                        /* page code */
    p[1] = CACHING_PAGE_SIZE - 2;       /* page length */
#ifdef USB_STORAGE_WRITE_CACHE
    if (!LUN_READONLY(lun))
    {
        p[2] = 0x04;                    /* WCE */
    }
#endif
    return CACHING_PAGE_SIZE;
}

static void handle_scsi_ready(struct command_block_wrapper* cbw)
{
    struct storage_info info;
    /* What the device means to send. The host's dCBWDataTransferLength is
     * checked against it when the data stage starts (data_stage_ok()). */
    unsigned int length = ~0u;
    sector_t hw_sector_count;
    unsigned int hw_sector_size;
    unsigned short lun = cbw->lun;
    bool lun_present=true;

    if(letoh32(cbw->signature) != CBW_SIGNATURE) {
        logf("ums: bad cbw signature (%x)", cbw->signature);
        usb_drv_stall(EP_IN, true,true);
        usb_drv_stall(EP_OUT, true,false);
        return;
    }
    /* Clear the signature to prevent possible bugs elsewhere
     * to trigger a second execution of the same command with
     * bogus data */
    cbw->signature=0;

#if defined(HAVE_MULTIDRIVE)
    if(skip_first) lun++;
#endif

    /* The LUN comes from the host and indexes ejected[] and locked[], so
     * refuse one past the last drive before it is used anywhere. */
    if(lun >= storage_num_drives()) {
        cur_cmd.data_residue = letoh32(cbw->data_transfer_length);
        cur_cmd.data_length = cur_cmd.data_residue;
        cur_cmd.data_in = (cbw->flags & USB_DIR_IN) != 0;
        cur_cmd.tag = cbw->tag;
        reject_command(cbw);
        cur_sense_data.asc = ASC_LOGICAL_UNIT_NOT_SUPPORTED;
        return;
    }

    storage_get_info(lun,&info);
#ifdef USB_USE_RAMDISK
    hw_sector_size = SECTOR_SIZE;
    hw_sector_count = RAMDISK_SIZE;
#else
    hw_sector_size=info.sector_size;
    hw_sector_count=info.num_sectors;
#endif

    if(storage_removable(lun) && !storage_present(lun))
        ejected[lun] = true;

    if(ejected[lun])
        lun_present = false;

    unsigned int block_size_mult = 1; /* Number of LOGICAL storage device blocks in each USB block */
#ifdef MAX_VIRT_SECTOR_SIZE
    block_size_mult = disk_get_sector_multiplier(IF_MD(lun));
#endif

    uint32_t bsize = hw_sector_size*block_size_mult;
    sector_t bcount = hw_sector_count/block_size_mult;

    cur_cmd.data_residue = letoh32(cbw->data_transfer_length);
    cur_cmd.data_length = cur_cmd.data_residue;
    cur_cmd.data_in = (cbw->flags & USB_DIR_IN) != 0;
    cur_cmd.tag = cbw->tag;
    cur_cmd.lun = lun;
    cur_cmd.cur_cmd = cbw->command_block[0];

    switch (cbw->command_block[0]) {
        case SCSI_TEST_UNIT_READY:
            logf("scsi test_unit_ready %d",lun);
            if(lun_present) {
                send_csw(UMS_STATUS_GOOD);
            }
            else {
                send_csw(UMS_STATUS_FAIL);
                cur_sense_data.sense_key=SENSE_NOT_READY;
                cur_sense_data.asc=ASC_MEDIUM_NOT_PRESENT;
                cur_sense_data.ascq=0;
            }
            break;

        case SCSI_REPORT_LUNS: {
            logf("scsi report luns %d",lun);
            unsigned int allocation_length=0;
            int i;
            unsigned int response_length = 8+8*storage_num_drives();
            allocation_length|=(cbw->command_block[6]<<24);
            allocation_length|=(cbw->command_block[7]<<16);
            allocation_length|=(cbw->command_block[8]<<8);
            allocation_length|=(cbw->command_block[9]);
            memset(tb.lun_data,0,sizeof(struct report_lun_data));
            tb.lun_data->lun_list_length=htobe32(8*storage_num_drives());
            for(i=0;i<storage_num_drives();i++)
            {
                if(storage_removable(i))
                    tb.lun_data->luns[i][1]=1;
                else
                    tb.lun_data->luns[i][1]=0;
            }
            length = MIN(length, allocation_length);
            send_command_result(tb.lun_data,
                                MIN(response_length, length));
            break;
        }

        case SCSI_INQUIRY:
            logf("scsi inquiry %d",lun);
            fill_inquiry(IF_MD(lun));
            length = MIN(length, cbw->command_block[4]);
            send_command_result(tb.inquiry,
                                MIN(sizeof(struct inquiry_data), length));
            break;

        case SCSI_REQUEST_SENSE: {
            tb.sense_data->ResponseCode=0x70;/*current error*/
            tb.sense_data->Obsolete=0;
            tb.sense_data->fei_sensekey=cur_sense_data.sense_key&0x0f;
            tb.sense_data->Information=cur_sense_data.information;
            tb.sense_data->AdditionalSenseLength=10;
            tb.sense_data->CommandSpecificInformation=0;
            tb.sense_data->AdditionalSenseCode=cur_sense_data.asc;
            tb.sense_data->AdditionalSenseCodeQualifier=cur_sense_data.ascq;
            tb.sense_data->FieldReplaceableUnitCode=0;
            tb.sense_data->SKSV=0;
            tb.sense_data->SenseKeySpecific=0;
            logf("scsi request_sense %d",lun);
            length = MIN(length, cbw->command_block[4]);
            send_command_result(tb.sense_data,
                                MIN(sizeof(struct sense_data), length));
            break;
        }

        case SCSI_MODE_SENSE_10: {
            if(!lun_present) {
                send_csw(UMS_STATUS_FAIL);
                cur_sense_data.sense_key=SENSE_NOT_READY;
                cur_sense_data.asc=ASC_MEDIUM_NOT_PRESENT;
                cur_sense_data.ascq=0;
                break;
            }
            /*unsigned char pc = (cbw->command_block[2] & 0xc0) >>6;*/
            unsigned char page_code = cbw->command_block[2] & 0x3f;
            logf("scsi mode_sense_10 %d %X",lun,page_code);
            switch(page_code) {
                case 0x3f:
                case 0x08: {
                    unsigned int total = sizeof(struct mode_sense_data_10) +
                        put_caching_page((unsigned char *)tb.ms_data_10 +
                                         sizeof(struct mode_sense_data_10), lun);
                    tb.ms_data_10->mode_data_length = htobe16(total-2);
                    tb.ms_data_10->medium_type = 0;
                    tb.ms_data_10->device_specific =
                        LUN_READONLY(lun) ? 0x80 : 0;
                    tb.ms_data_10->reserved = 0;
                    tb.ms_data_10->longlba = 1;
                    tb.ms_data_10->block_descriptor_length =
                        htobe16(sizeof(struct mode_sense_bdesc_longlba));

                    memset(tb.ms_data_10->block_descriptor.reserved,0,4);

#ifdef STORAGE_64BIT_SECTOR
                    tb.ms_data_10->block_descriptor.num_blocks[2] =
                        (bcount & 0xff00000000ULL)>>40;
                    tb.ms_data_10->block_descriptor.num_blocks[3] =
                        (bcount & 0x00ff000000ULL)>>32;
#else
                    tb.ms_data_10->block_descriptor.num_blocks[2] = 0;
                    tb.ms_data_10->block_descriptor.num_blocks[3] = 0;
#endif
                    tb.ms_data_10->block_descriptor.num_blocks[4] =
                        (bcount & 0xff000000)>>24;
                    tb.ms_data_10->block_descriptor.num_blocks[5] =
                        (bcount & 0x00ff0000)>>16;
                    tb.ms_data_10->block_descriptor.num_blocks[6] =
                        (bcount & 0x0000ff00)>>8;
                    tb.ms_data_10->block_descriptor.num_blocks[7] =
                        (bcount & 0x000000ff);

                    tb.ms_data_10->block_descriptor.block_size[0] =
                        (bsize & 0xff000000)>>24;
                    tb.ms_data_10->block_descriptor.block_size[1] =
                        (bsize & 0x00ff0000)>>16;
                    tb.ms_data_10->block_descriptor.block_size[2] =
                        (bsize & 0x0000ff00)>>8;
                    tb.ms_data_10->block_descriptor.block_size[3] =
                        (bsize & 0x000000ff);
                    length = MIN(length, load_be16(&cbw->command_block[7]));
                    send_command_result(tb.ms_data_10, MIN(total, length));
                    break;
                }
                default:
                    send_csw(UMS_STATUS_FAIL);
                    cur_sense_data.sense_key=SENSE_ILLEGAL_REQUEST;
                    cur_sense_data.asc=ASC_INVALID_FIELD_IN_CBD;
                    cur_sense_data.ascq=0;
                    break;
            }
            break;
        }

        case SCSI_MODE_SENSE_6: {
            if(!lun_present) {
                send_csw(UMS_STATUS_FAIL);
                cur_sense_data.sense_key=SENSE_NOT_READY;
                cur_sense_data.asc=ASC_MEDIUM_NOT_PRESENT;
                cur_sense_data.ascq=0;
                break;
            }
            /*unsigned char pc = (cbw->command_block[2] & 0xc0) >>6;*/
            unsigned char page_code = cbw->command_block[2] & 0x3f;
            logf("scsi mode_sense_6 %d %X",lun,page_code);
            switch(page_code) {
                case 0x3f:
                case 0x08: {
                    /* All supported pages: the caching page. */
                    unsigned int total = sizeof(struct mode_sense_data_6) +
                        put_caching_page((unsigned char *)tb.ms_data_6 +
                                         sizeof(struct mode_sense_data_6), lun);
                    tb.ms_data_6->mode_data_length = total-1;
                    tb.ms_data_6->medium_type = 0;
                    tb.ms_data_6->device_specific =
                        LUN_READONLY(lun) ? 0x80 : 0;
                    tb.ms_data_6->block_descriptor_length =
                        sizeof(struct mode_sense_bdesc_shortlba);
                    tb.ms_data_6->block_descriptor.density_code = 0;
                    tb.ms_data_6->block_descriptor.reserved = 0;
                    if(bcount > 0xffffff) {
                        tb.ms_data_6->block_descriptor.num_blocks[0] = 0xff;
                        tb.ms_data_6->block_descriptor.num_blocks[1] = 0xff;
                        tb.ms_data_6->block_descriptor.num_blocks[2] = 0xff;
                    } else {
                        tb.ms_data_6->block_descriptor.num_blocks[0] =
                            (bcount & 0xff0000)>>16;
                        tb.ms_data_6->block_descriptor.num_blocks[1] =
                            (bcount & 0x00ff00)>>8;
                        tb.ms_data_6->block_descriptor.num_blocks[2] =
                            (bcount & 0x0000ff);
                    }
                    tb.ms_data_6->block_descriptor.block_size[0] =
                        (bsize & 0xff0000)>>16;
                    tb.ms_data_6->block_descriptor.block_size[1] =
                        (bsize & 0x00ff00)>>8;
                    tb.ms_data_6->block_descriptor.block_size[2] =
                        (bsize & 0x0000ff);
                    length = MIN(length, cbw->command_block[4]);
                    send_command_result(tb.ms_data_6, MIN(total, length));
                    break;
                }
                default:
                    send_csw(UMS_STATUS_FAIL);
                    cur_sense_data.sense_key=SENSE_ILLEGAL_REQUEST;
                    cur_sense_data.asc=ASC_INVALID_FIELD_IN_CBD;
                    cur_sense_data.ascq=0;
                    break;
            }
            break;
        }

#ifdef USB_STORAGE_WRITE_CACHE
        case SCSI_SYNCHRONIZE_CACHE_10:
        case SCSI_SYNCHRONIZE_CACHE_16: {
            /* the driver's cache */
            logf("scsi synchronize cache %d",lun);
            int rc = 0;
#ifdef HAVE_STORAGE_FLUSH
            rc = storage_flush();
#endif
            if (rc < 0)
            {
                send_csw(UMS_STATUS_FAIL);
                cur_sense_data.sense_key=SENSE_MEDIUM_ERROR;
                cur_sense_data.asc=ASC_WRITE_ERROR;
                cur_sense_data.ascq=0;
            }
            else
            {
                send_csw(UMS_STATUS_GOOD);
            }
            break;
        }
#endif

        case SCSI_START_STOP_UNIT:
            logf("scsi start_stop unit %d",lun);
            if((cbw->command_block[4] & 0xf0) == 0) /*load/eject bit is valid*/
            { /* Process start and eject bits */
                logf("scsi load/eject");
                if((cbw->command_block[4] & 0x01) == 0) /* Don't start */
                {
#ifdef HAVE_STORAGE_FLUSH
                    /* The host stops or ejects the unit when it is done with
                     * it - "safely remove" - and may cut power next. Commit
                     * what the storage driver still holds in RAM, such as a
                     * flash translation layer's part-written pages. */
                    storage_flush();
#endif
                    if((cbw->command_block[4] & 0x02) != 0) /* eject */
                    {
                        logf("scsi eject");
                        ejected[lun]=true;
                    }
                }
            }
            send_csw(UMS_STATUS_GOOD);
            break;

        case SCSI_ALLOW_MEDIUM_REMOVAL:
            logf("scsi allow_medium_removal %d",lun);
            if((cbw->command_block[4] & 0x03) == 0) {
                locked[lun]=false;
                queue_broadcast(SYS_USB_LUN_LOCKED, (lun<<16)+0);
            }
            else {
                locked[lun]=true;
                queue_broadcast(SYS_USB_LUN_LOCKED, (lun<<16)+1);
            }
            send_csw(UMS_STATUS_GOOD);
            break;

        case USB_UFI_READ_FORMAT_CAPACITY: {
            logf("usb ufi read_format_capacity %d",lun);
            if(lun_present) {
                tb.format_capacity_data->following_length=htobe32(8);
                /* "block count" actually means "number of last block" */
                if (bcount > 0xffffffff)
                    tb.format_capacity_data->block_count = 0xffffffff;
                else
                    tb.format_capacity_data->block_count = htobe32(bcount - 1);
                tb.format_capacity_data->block_size = htobe32(bsize);
                tb.format_capacity_data->block_size |=
                    htobe32(SCSI_FORMAT_CAPACITY_FORMATTED_MEDIA);

                length = MIN(length, load_be16(&cbw->command_block[7]));
                send_command_result(tb.format_capacity_data,
                    MIN(sizeof(struct format_capacity), length));
           }
           else {
               send_csw(UMS_STATUS_FAIL);
               cur_sense_data.sense_key=SENSE_NOT_READY;
               cur_sense_data.asc=ASC_MEDIUM_NOT_PRESENT;
               cur_sense_data.ascq=0;
           }
           break;
        }

        case SCSI_READ_CAPACITY_10: {
            logf("scsi read_capacity10 %d",lun);

            if(lun_present) {
                /* "block count" actually means "number of last block" */
                if (bcount >= 0xffffffff) {
                    tb.capacity_data_10->block_count[0] = 0xff;
                    tb.capacity_data_10->block_count[1] = 0xff;
                    tb.capacity_data_10->block_count[2] = 0xff;
                    tb.capacity_data_10->block_count[3] = 0xff;
                } else {
                    tb.capacity_data_10->block_count[0] = ((bcount-1) & 0xff000000)>>24;
                    tb.capacity_data_10->block_count[1] = ((bcount-1) & 0x00ff0000)>>16;
                    tb.capacity_data_10->block_count[2] = ((bcount-1) & 0x0000ff00)>>8;
                    tb.capacity_data_10->block_count[3] = ((bcount-1) & 0x000000ff);
                }
                tb.capacity_data_10->block_size[0] = (bsize & 0xff000000)>>24;
                tb.capacity_data_10->block_size[1] = (bsize & 0x00ff0000)>>16;
                tb.capacity_data_10->block_size[2] = (bsize & 0x0000ff00)>>8;
                tb.capacity_data_10->block_size[3] = (bsize & 0x000000ff);

                send_command_result(tb.capacity_data_10,
                    MIN(sizeof(struct capacity_10), length));
            } else {
                send_csw(UMS_STATUS_FAIL);
                cur_sense_data.sense_key=SENSE_NOT_READY;
                cur_sense_data.asc=ASC_MEDIUM_NOT_PRESENT;
                cur_sense_data.ascq=0;
            }
            break;
        }
        case SCSI_READ_CAPACITY_16: {
            logf("scsi read_capacity16 %d",lun);

            if(lun_present) {
                /* "block count" actually means "number of last block" */
#ifdef STORAGE_64BIT_SECTOR
                    tb.capacity_data_16->block_count[2] =
                        ((bcount-1) & 0xff00000000ULL)>>40;
                    tb.capacity_data_16->block_count[3] =
                        ((bcount-1) & 0x00ff000000ULL)>>32;
#else
                    tb.capacity_data_16->block_count[2] = 0;
                    tb.capacity_data_16->block_count[3] = 0;
#endif
                    tb.capacity_data_16->block_count[4] =
                        ((bcount-1) & 0xff000000)>>24;
                    tb.capacity_data_16->block_count[5] =
                        ((bcount-1) & 0x00ff0000)>>16;
                    tb.capacity_data_16->block_count[6] =
                        ((bcount-1) & 0x0000ff00)>>8;
                    tb.capacity_data_16->block_count[7] =
                        ((bcount-1) & 0x000000ff);

                    tb.ms_data_10->block_descriptor.block_size[0] =
                        (bsize & 0xff000000)>>24;
                    tb.ms_data_10->block_descriptor.block_size[1] =
                        (bsize & 0x00ff0000)>>16;
                    tb.ms_data_10->block_descriptor.block_size[2] =
                        (bsize & 0x0000ff00)>>8;
                    tb.ms_data_10->block_descriptor.block_size[3] =
                        (bsize & 0x000000ff);

                tb.capacity_data_16->block_size[0] = (bsize & 0xff000000)>>24;
                tb.capacity_data_16->block_size[1] = (bsize & 0x00ff0000)>>16;
                tb.capacity_data_16->block_size[2] = (bsize & 0x0000ff00)>>8;
                tb.capacity_data_16->block_size[3] = (bsize & 0x000000ff);

                uint16_t flags = htobe16((1<<12) | find_first_set_bit(block_size_mult));
                memcpy(tb.capacity_data_16->flags, &flags, sizeof(flags));

                tb.capacity_data_16->lowest_aligned_lba[0] = 0;
                tb.capacity_data_16->lowest_aligned_lba[1] = 1;

                send_command_result(tb.capacity_data_16,
                    MIN(sizeof(struct capacity_16),
                        MIN(length, load_be32(&cbw->command_block[10]))));
            } else {
                send_csw(UMS_STATUS_FAIL);
                cur_sense_data.sense_key=SENSE_NOT_READY;
                cur_sense_data.asc=ASC_MEDIUM_NOT_PRESENT;
                cur_sense_data.ascq=0;
            }
            break;
        }
        case SCSI_READ_10:
            logf("scsi read10 %d",lun);
            if(!lun_present) {
                send_csw(UMS_STATUS_FAIL);
                cur_sense_data.sense_key=SENSE_NOT_READY;
                cur_sense_data.asc=ASC_MEDIUM_NOT_PRESENT;
                cur_sense_data.ascq=0;
                break;
            }
            cur_cmd.data[0] = tb.transfer_buffer;
            cur_cmd.data[1] = &tb.transfer_buffer[READ_BUFFER_SIZE];
            cur_cmd.data_select=0;
            cur_cmd.block_size = hw_sector_size;

            if(!set_transfer_range(load_be32(&cbw->command_block[2]),
                                   load_be16(&cbw->command_block[7]),
                                   block_size_mult, hw_sector_count)) {
                send_csw(UMS_STATUS_FAIL);
                cur_sense_data.sense_key=SENSE_ILLEGAL_REQUEST;
                cur_sense_data.asc=ASC_LBA_OUT_OF_RANGE;
                cur_sense_data.ascq=0;
            }
            else if(!data_stage_ok(true,
                        (uint64_t)cur_cmd.count * cur_cmd.block_size)) {
                /* phase error sent */
            }
            else if(cur_cmd.count == 0) {
                /* a transfer length of 0 moves no data (SBC) */
                send_csw(UMS_STATUS_GOOD);
            }
            else {
                logf("scsi read %llu %d", cur_cmd.sector, cur_cmd.count);
#ifdef USB_USE_RAMDISK
                memcpy(cur_cmd.data[cur_cmd.data_select],
                        ramdisk_buffer + cur_cmd.sector*cur_cmd.block_size,
                        MIN(READ_BUFFER_SIZE/cur_cmd.block_size,cur_cmd.count)*cur_cmd.block_size);
#else
                cur_cmd.last_result = storage_read_sectors(IF_MD(cur_cmd.lun,)
                        cur_cmd.sector,
                        MIN(READ_BUFFER_SIZE/cur_cmd.block_size, cur_cmd.count),
                        cur_cmd.data[cur_cmd.data_select]);
#endif
                send_and_read_next();
            }
            break;
#ifdef STORAGE_64BIT_SECTOR
        case SCSI_READ_16:
            logf("scsi read16 %d",lun);
            if(!lun_present) {
                send_csw(UMS_STATUS_FAIL);
                cur_sense_data.sense_key=SENSE_NOT_READY;
                cur_sense_data.asc=ASC_MEDIUM_NOT_PRESENT;
                cur_sense_data.ascq=0;
                break;
            }
            cur_cmd.data[0] = tb.transfer_buffer;
            cur_cmd.data[1] = &tb.transfer_buffer[READ_BUFFER_SIZE];
            cur_cmd.data_select=0;
            cur_cmd.block_size = hw_sector_size;

            if(!set_transfer_range(load_be64(&cbw->command_block[2]),
                                   load_be32(&cbw->command_block[10]),
                                   block_size_mult, hw_sector_count)) {
                send_csw(UMS_STATUS_FAIL);
                cur_sense_data.sense_key=SENSE_ILLEGAL_REQUEST;
                cur_sense_data.asc=ASC_LBA_OUT_OF_RANGE;
                cur_sense_data.ascq=0;
            }
            else if(!data_stage_ok(true,
                        (uint64_t)cur_cmd.count * cur_cmd.block_size)) {
                /* phase error sent */
            }
            else if(cur_cmd.count == 0) {
                /* a transfer length of 0 moves no data (SBC) */
                send_csw(UMS_STATUS_GOOD);
            }
            else {
                logf("scsi read %llu %d", cur_cmd.sector, cur_cmd.count);
#ifdef USB_USE_RAMDISK
                memcpy(cur_cmd.data[cur_cmd.data_select],
                        ramdisk_buffer + cur_cmd.sector*cur_cmd.block_size,
                        MIN(READ_BUFFER_SIZE/cur_cmd.block_size,cur_cmd.count)*cur_cmd.block_size);
#else
                cur_cmd.last_result = storage_read_sectors(IF_MD(cur_cmd.lun,)
                        cur_cmd.sector,
                        MIN(READ_BUFFER_SIZE/cur_cmd.block_size, cur_cmd.count),
                        cur_cmd.data[cur_cmd.data_select]);
#endif
                send_and_read_next();
            }
            break;
#endif
        case SCSI_WRITE_10:
            logf("scsi write10 %d",lun);
            if(!lun_present) {
                send_csw(UMS_STATUS_FAIL);
                cur_sense_data.sense_key=SENSE_NOT_READY;
                cur_sense_data.asc=ASC_MEDIUM_NOT_PRESENT;
                cur_sense_data.ascq=0;
                break;
            }
            if(LUN_READONLY(lun)) {
                send_csw(UMS_STATUS_FAIL);
                cur_sense_data.sense_key=SENSE_DATA_PROTECT;
                cur_sense_data.asc=ASC_WRITE_PROTECTED;
                cur_sense_data.ascq=0;
                break;
            }
            cur_cmd.data[0] = tb.transfer_buffer;
            cur_cmd.data[1] = &tb.transfer_buffer[WRITE_BUFFER_SIZE];
            cur_cmd.data_select=0;
            cur_cmd.block_size = hw_sector_size;

            /* expect data */
            if(!set_transfer_range(load_be32(&cbw->command_block[2]),
                                   load_be16(&cbw->command_block[7]),
                                   block_size_mult, hw_sector_count)) {
                /* the host is about to send the data: stall it */
                reject_command(cbw);
                cur_sense_data.asc=ASC_LBA_OUT_OF_RANGE;
            }
            else if(!data_stage_ok(false,
                        (uint64_t)cur_cmd.count * cur_cmd.block_size)) {
                /* phase error sent */
            }
            else if(cur_cmd.count == 0) {
                /* a transfer length of 0 moves no data (SBC) */
                send_csw(UMS_STATUS_GOOD);
            }
            else {
                receive_block_data(cur_cmd.data[0],
                        MIN(WRITE_BUFFER_SIZE, cur_cmd.count*cur_cmd.block_size));
            }
            break;
#ifdef STORAGE_64BIT_SECTOR
        case SCSI_WRITE_16:
            logf("scsi write16 %d",lun);
            if(!lun_present) {
                send_csw(UMS_STATUS_FAIL);
                cur_sense_data.sense_key=SENSE_NOT_READY;
                cur_sense_data.asc=ASC_MEDIUM_NOT_PRESENT;
                cur_sense_data.ascq=0;
                break;
            }
            if(LUN_READONLY(lun)) {
                send_csw(UMS_STATUS_FAIL);
                cur_sense_data.sense_key=SENSE_DATA_PROTECT;
                cur_sense_data.asc=ASC_WRITE_PROTECTED;
                cur_sense_data.ascq=0;
                break;
            }
            cur_cmd.data[0] = tb.transfer_buffer;
            cur_cmd.data[1] = &tb.transfer_buffer[WRITE_BUFFER_SIZE];
            cur_cmd.data_select=0;
            cur_cmd.block_size = hw_sector_size;

            /* expect data */
            if(!set_transfer_range(load_be64(&cbw->command_block[2]),
                                   load_be32(&cbw->command_block[10]),
                                   block_size_mult, hw_sector_count)) {
                /* the host is about to send the data: stall it */
                reject_command(cbw);
                cur_sense_data.asc=ASC_LBA_OUT_OF_RANGE;
            }
            else if(!data_stage_ok(false,
                        (uint64_t)cur_cmd.count * cur_cmd.block_size)) {
                /* phase error sent */
            }
            else if(cur_cmd.count == 0) {
                /* a transfer length of 0 moves no data (SBC) */
                send_csw(UMS_STATUS_GOOD);
            }
            else {
                receive_block_data(cur_cmd.data[0],
                        MIN(WRITE_BUFFER_SIZE, cur_cmd.count*cur_cmd.block_size));
            }
            break;
#endif

#if CONFIG_RTC
        case SCSI_WRITE_BUFFER:
            if(cbw->command_block[1]==1 /* mode = vendor specific */
            && cbw->command_block[2]==0 /* buffer id = 0 */

            && cbw->command_block[3]==0x0c /* offset (3 bytes) */
            && cbw->command_block[4]==0
            && cbw->command_block[5]==0

            /* Some versions of itunes set the parameter list length to 0.
             * Technically it should be 0x0c, which is what libgpod sends */
            && cbw->command_block[6]==0 /* parameter list (3 bytes) */
            && cbw->command_block[7]==0
            && (cbw->command_block[8]==0 || cbw->command_block[8]==0x0c)

            && cbw->command_block[9]==0) {
                if(data_stage_ok(false, 12))
                    receive_time();
            }
            else
                reject_command(cbw);
            break;
#endif /* CONFIG_RTC */

#if CONFIG_STORAGE_HAS(ATA)
    case SAT_ATA_PASSTHROUGH_12:
            if (cbw->command_block[1] == 0x08 &&
                cbw->command_block[2] == 0x0e &&
                cbw->command_block[4] == 0x01) {
                if (cbw->command_block[9] == 0xa1 ||
                    cbw->command_block[9] == 0xec) {
                    usb_storage_send_ata_identify();
                    break;
#ifdef HAVE_ATA_SMART
                } else if (cbw->command_block[9] == 0xb0) {
                    usb_storage_send_smart(cbw->command_block[3]);
                    break;
#endif
                }
            }
            send_csw(UMS_STATUS_FAIL);
            cur_sense_data.sense_key=SENSE_ILLEGAL_REQUEST;
            cur_sense_data.asc=ASC_INVALID_COMMAND;
            cur_sense_data.ascq=0;
            break;
    case SAT_ATA_PASSTHROUGH_16:
            if (cbw->command_block[1] == 0x08 &&
                cbw->command_block[2] == 0x0e &&
                cbw->command_block[6] == 0x01) {
                if (cbw->command_block[14] == 0xa1 ||
                    cbw->command_block[14] == 0xec) {
                    usb_storage_send_ata_identify();
                    break;
#ifdef HAVE_ATA_SMART
                } else if (cbw->command_block[14] == 0xb0) {
                    usb_storage_send_smart(cbw->command_block[4]);
                    break;
#endif
                }
            }
            send_csw(UMS_STATUS_FAIL);
            cur_sense_data.sense_key=SENSE_ILLEGAL_REQUEST;
            cur_sense_data.asc=ASC_INVALID_COMMAND;
            cur_sense_data.ascq=0;
            break;
#endif /* CONFIG_STORAGE_HAS(ATA) */
        default:
            logf("scsi unknown cmd %x",cbw->command_block[0x0]);
            reject_command(cbw);
            break;
    }
}

/* SET_CONFIGURATION now precedes the storage handover. Keep the first
 * CBW pending until all Rockbox clients have acknowledged/unmounted. This
 * avoids falsely reporting an absent disk to a fast host and, importantly,
 * prevents READ/WRITE commands from racing Rockbox filesystem users. The
 * OUT endpoint is not rearmed until this CBW has received its CSW. */
static void handle_scsi(struct command_block_wrapper* cbw)
{
    if(!usb_exclusive_storage()) {
        state = WAITING_FOR_STORAGE;
        return;
    }
    handle_scsi_ready(cbw);
}

static void usb_storage_notify_event(intptr_t data)
{
    (void)data;
    if(!receiving_commands()) {
        if(usb_exclusive_storage())
            start_receiving_commands();
        return;
    }
    if(state == WAITING_FOR_STORAGE && usb_exclusive_storage())
        handle_scsi((struct command_block_wrapper*)cbw_buffer);
}

/* Count data only, never the CBW or CSW. A short result must report the
 * untransferred bytes instead of claiming that the whole request succeeded. */
static void account_data_transfer(int dir, int status, int length)
{
    bool data_in = state == SENDING_RESULT || state == SENDING_BLOCKS;
    bool data_out = state == RECEIVING_BLOCKS;
#if CONFIG_RTC
    data_out |= state == RECEIVING_TIME;
#endif
    if(status == 0 && length > 0 &&
       ((data_in && dir == USB_DIR_IN) || (data_out && dir == USB_DIR_OUT)))
        cur_cmd.data_residue -= MIN(cur_cmd.data_residue, (unsigned int)length);
}

/* Check the data stage the device means to have, dev_len bytes in direction
 * dev_in, against the host's (BOT 6.7, the thirteen cases). The host gave
 * no room for the data, expects the other direction, or less of it (cases
 * 2, 3, 7, 8, 10, 13): answer with a phase error and no data, and return
 * false. A host that expects more (cases 5, 6, 11) gets the data, then
 * send_csw() ends the stage. dev_len 0 (cases 1, 4, 9) is always fine. */
static bool data_stage_ok(bool dev_in, uint64_t dev_len)
{
    if(dev_len == 0)
        return true;
    if(cur_cmd.data_length < dev_len || cur_cmd.data_in != dev_in) {
        logf("ums: phase error, host %u %s, device %llu %s",
             cur_cmd.data_length, cur_cmd.data_in ? "in" : "out",
             dev_len, dev_in ? "in" : "out");
        send_csw(UMS_STATUS_PHASE_ERROR);
        return false;
    }
    return true;
}

/* send_csw() halts the data pipe if the host still expects a data stage */
static void reject_command(const struct command_block_wrapper *cbw)
{
    (void)cbw;
    cur_sense_data.sense_key = SENSE_ILLEGAL_REQUEST;
    cur_sense_data.asc = ASC_INVALID_COMMAND;
    cur_sense_data.ascq = 0;
    send_csw(UMS_STATUS_FAIL);
}

static void send_block_data(void *data,int size)
{
    usb_drv_send_nonblocking(EP_IN, data,size);
    state = SENDING_BLOCKS;
}

static void send_command_result(void *data,int size)
{
    if(size == 0) {             /* e.g. allocation length 0: no data stage */
        send_csw(UMS_STATUS_GOOD);
        return;
    }
    if(!data_stage_ok(true, size))
        return;
    usb_drv_send_nonblocking(EP_IN, data,size);
    state = SENDING_RESULT;
}

#if CONFIG_RTC
static void receive_time(void)
{
    usb_drv_recv_nonblocking(EP_OUT, tb.transfer_buffer, 12);
    out_data = true;
    state = RECEIVING_TIME;
}
#endif /* CONFIG_RTC */

static void receive_block_data(void *data,int size)
{
    usb_drv_recv_nonblocking(EP_OUT, data, size);
    out_data = true;
    state = RECEIVING_BLOCKS;
}

static void send_csw(int status)
{
    /* A failed WRITE may leave EP_OUT armed for more data. Drop it before
     * the halt below and the CBW receive at the end. */
    if(out_data) {
#ifdef USB_HAS_RESET_ENDPOINT
        usb_drv_reset_endpoint(EP_OUT, false);
#endif
        out_data = false;
    }
    /* The host expected more data than was moved (BOT 6.7.2 cases 4 and 5,
     * 6.7.3 cases 9 and 11). Unless a short packet already ended the data
     * stage, the host is still reading or writing data: halt that pipe, or
     * it takes this CSW for data, or keeps sending, and waits for ever. The
     * host clears the halt and then reads the CSW queued behind it. */
    if(cur_cmd.data_residue) {
        unsigned int moved = cur_cmd.data_length - cur_cmd.data_residue;
        unsigned int mps = usb_drv_port_speed() ? 512 : 64;

        if(!cur_cmd.data_in)
            usb_drv_stall(EP_OUT, true, false);
        else if(moved % mps == 0)
            usb_drv_stall(EP_IN, true, true);
    }

    tb.csw->signature = htole32(CSW_SIGNATURE);
    tb.csw->tag = cur_cmd.tag;
    tb.csw->data_residue = htole32(cur_cmd.data_residue);
    tb.csw->status = status;

    usb_drv_send_nonblocking(EP_IN, tb.csw,
            sizeof(struct command_status_wrapper));
    state = WAITING_FOR_CSW_COMPLETION_OR_COMMAND;
    //logf("CSW: %X",status);
    /* Already start waiting for the next command */
    usb_drv_recv_nonblocking(EP_OUT, cbw_buffer, MAX_CBW_SIZE);
    /* The next completed transfer will be either the CSW one
     * or the new command */

    if(status == UMS_STATUS_GOOD) {
        cur_sense_data.sense_key=0;
        cur_sense_data.information=0;
        cur_sense_data.asc=0;
        cur_sense_data.ascq=0;
    }
}

static void copy_padded(char *dest, char *src, int len)
{
    for (int i = 0; i < len; i++) {
        if (src[i] == '\0') {
            memset(&dest[i], ' ', len - i);
            return;
        }
        dest[i] = src[i];
    }
}

/* build SCSI INQUIRY */
static void fill_inquiry(IF_MD_NONVOID(int lun))
{
    struct storage_info info;
    memset(tb.inquiry, 0, sizeof(struct inquiry_data));
    storage_get_info(lun,&info);
    copy_padded(tb.inquiry->VendorId,info.vendor,sizeof(tb.inquiry->VendorId));
    copy_padded(tb.inquiry->ProductId,info.product,sizeof(tb.inquiry->ProductId));
    copy_padded(tb.inquiry->ProductRevisionLevel,info.revision,sizeof(tb.inquiry->ProductRevisionLevel));

    tb.inquiry->DeviceType = DIRECT_ACCESS_DEVICE;
    tb.inquiry->AdditionalLength = 0x1f;
//    memset(tb.inquiry->Reserved, 0, sizeof(tb.inquiry->Reserved)); // Redundant
    tb.inquiry->Versions = 4; /* SPC-2 */
    tb.inquiry->Format = 2; /* SPC-2/3 inquiry format */

    tb.inquiry->DeviceTypeModifier = DEVICE_REMOVABLE;
}

struct usb_class_driver usb_cdrv_storage = {
    .needs_exclusive_storage = true,
    .needs_cpu_boost = true,
    .config = 1,
    .ep_allocs_size = ARRAYLEN(ep_allocs),
    .ep_allocs = ep_allocs,
    .set_first_interface = usb_storage_set_first_interface,
    .get_config_descriptor = usb_storage_get_config_descriptor,
    .init_connection = usb_storage_init_connection,
    .init = usb_storage_init,
    .disconnect = usb_storage_disconnect,
    .transfer_complete = usb_storage_transfer_complete,
    .control_request = usb_storage_control_request,
    .notify_event = usb_storage_notify_event,
#ifdef HAVE_HOTSWAP
    .notify_hotswap = usb_storage_notify_hotswap,
#endif
};
