/*
 * Rockbox virtual platform (RBVP) register map.
 *
 * This file is the contract between the QEMU devices and the Rockbox drivers.
 * Identical copies live in both trees:
 *   qemu:    include/hw/rbvp/rbvp-regs.h
 *   rockbox: firmware/export/rbvp-regs.h
 *
 * All registers are 32 bits wide, accessed as aligned words, in the guest's
 * native byte order. Addresses are physical. On MIPS, reach them through
 * KSEG1 by adding 0xA0000000.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef RBVP_REGS_H
#define RBVP_REGS_H

/*
 * Memory map. RAM starts at 0 on MIPS, where KSEG0 maps it at 0x80000000 and a
 * null pointer is an unmapped user address. On ARM and ColdFire it starts
 * higher, so that nothing answers at 0 and a null pointer access faults. ARM
 * therefore uses high exception vectors, in a small RAM page of their own.
 */
#define RBVP_RAM_BASE           0x00000000
#define RBVP_ARM_RAM_BASE       0x20000000
#define RBVP_ARM_VECTORS_BASE   0xffff0000
#define RBVP_ARM_VECTORS_SIZE   0x1000
/* ColdFire: as on ARM, nothing at 0. VBR points at the firmware's vectors. */
#define RBVP_COLDFIRE_RAM_BASE  0x20000000
#define RBVP_RAM_MAX            0x10000000      /* 256 MiB */
#define RBVP_MMIO_BASE          0x10000000

#define RBVP_SYS_BASE           (RBVP_MMIO_BASE + 0x0000)
#define RBVP_INTC_BASE          (RBVP_MMIO_BASE + 0x1000)
#define RBVP_TIMER_BASE         (RBVP_MMIO_BASE + 0x2000)
#define RBVP_KEYS_BASE          (RBVP_MMIO_BASE + 0x3000)
#define RBVP_LCD_BASE           (RBVP_MMIO_BASE + 0x4000)
#define RBVP_DMA_BASE           (RBVP_MMIO_BASE + 0x5000)
#define RBVP_STORAGE_BASE       (RBVP_MMIO_BASE + 0x6000)
#define RBVP_AUDIO_BASE         (RBVP_MMIO_BASE + 0x7000)
#define RBVP_RADIO_BASE         (RBVP_MMIO_BASE + 0x8000)
#define RBVP_BATTERY_BASE       (RBVP_MMIO_BASE + 0x9000)
#define RBVP_USB_BASE           (RBVP_MMIO_BASE + 0xa000)
#define RBVP_RTC_BASE           (RBVP_MMIO_BASE + 0xb000)
#define RBVP_BACKLIGHT_BASE     (RBVP_MMIO_BASE + 0xc000)
#define RBVP_STORAGE_WIN_BASE   (RBVP_MMIO_BASE + 0x100000)

#define RBVP_REG_BLOCK_SIZE     0x1000

/* Interrupt sources */
#define RBVP_IRQ_TIMER0         0
#define RBVP_IRQ_TIMER1         1
#define RBVP_IRQ_KEYS           2
#define RBVP_IRQ_STORAGE        3
#define RBVP_IRQ_DMA0           4
#define RBVP_IRQ_DMA1           5
#define RBVP_IRQ_AUDIO          6
#define RBVP_IRQ_UART           7
#define RBVP_IRQ_USB            8
#define RBVP_NUM_IRQS           32

/* SYS: identification, debug UART, power control */
#define RBVP_SYS_ID             0x00    /* RO: RBVP_SYS_ID_VALUE */
#define RBVP_SYS_VERSION        0x04    /* RO: RBVP_SYS_VERSION_VALUE */
#define RBVP_SYS_RAM_SIZE       0x08    /* RO: bytes */
#define RBVP_SYS_POWEROFF       0x0c    /* WO: any value, QEMU exits with 0 */
#define RBVP_SYS_RESET          0x10    /* WO: any value */
#define RBVP_SYS_EXIT           0x14    /* WO: QEMU exits with this code */
#define RBVP_SYS_UART_DATA      0x18    /* W: transmit, R: receive */
#define RBVP_SYS_UART_STATUS    0x1c    /* RO */
#define RBVP_SYS_UART_CTRL      0x20    /* RW */
#define RBVP_SYS_PANIC          0x24    /* WO: firmware panicked, see below */

#define RBVP_SYS_ID_VALUE       0x52425650      /* "RBVP" */
#define RBVP_SYS_VERSION_VALUE  1

#define RBVP_UART_STATUS_RX     (1u << 0)       /* a byte can be read */
#define RBVP_UART_CTRL_RXIRQ    (1u << 0)       /* IRQ while a byte waits */

/*
 * A write to SYS_PANIC exits QEMU with code 1 when started with
 * "-global rbvp-sys.panic-exit=on". Otherwise it does nothing, so the panic
 * screen stays visible in an interactive session.
 */

/* INTC: level triggered, a source stays pending until its device clears it */
#define RBVP_INTC_PENDING       0x00    /* RO: raw source levels */
#define RBVP_INTC_ENABLE        0x04    /* RW */
#define RBVP_INTC_CLAIM         0x08    /* RO: lowest pending enabled source */

#define RBVP_INTC_CLAIM_NONE    0xffffffffu

/* TIMER: 1 MHz */
#define RBVP_TIMER_COUNTER      0x00    /* RO: free-running microseconds */
#define RBVP_TIMER_CH_BASE(n)   (0x10 + (n) * 0x10)
#define RBVP_TIMER_NUM_CH       2

/* Offsets within a timer channel */
#define RBVP_TIMER_LOAD         0x00    /* RW: period in microseconds */
#define RBVP_TIMER_VALUE        0x04    /* RO: current count */
#define RBVP_TIMER_CTRL         0x08    /* RW */
#define RBVP_TIMER_STATUS       0x0c    /* R, write 1 to clear */

#define RBVP_TIMER_CTRL_EN      (1u << 0)
#define RBVP_TIMER_CTRL_PERIODIC (1u << 1)      /* otherwise one-shot */
#define RBVP_TIMER_CTRL_IRQEN   (1u << 2)
#define RBVP_TIMER_STATUS_EXPIRED (1u << 0)

/* KEYS */
#define RBVP_KEYS_STATE         0x00    /* RO: 1 = pressed, LOCK 1 = locked */
#define RBVP_KEYS_CHANGED       0x04    /* R, write 1 to clear */
#define RBVP_KEYS_CTRL          0x08    /* RW */

#define RBVP_KEY_LEFT           (1u << 0)
#define RBVP_KEY_RIGHT          (1u << 1)
#define RBVP_KEY_UP             (1u << 2)
#define RBVP_KEY_DOWN           (1u << 3)
#define RBVP_KEY_SELECT         (1u << 4)
#define RBVP_KEY_VOLDOWN        (1u << 5)
#define RBVP_KEY_VOLUP          (1u << 6)
#define RBVP_KEY_POWER          (1u << 7)
#define RBVP_KEY_LOCK           (1u << 8)       /* each press toggles */

#define RBVP_KEYS_CTRL_IRQEN    (1u << 0)

/*
 * LCD: scans out from guest memory, rows packed with no padding. Size and format
 * are set on the QEMU command line, and firmware must be built to match.
 */
#define RBVP_LCD_WIDTH          0x00    /* RO: pixels */
#define RBVP_LCD_HEIGHT         0x04    /* RO: pixels */
#define RBVP_LCD_FB_ADDR        0x08    /* RW: physical address */
#define RBVP_LCD_CTRL           0x0c    /* RW */
#define RBVP_LCD_FORMAT         0x10    /* RO: one of RBVP_LCD_FMT_* */

#define RBVP_LCD_CTRL_EN        (1u << 0)

#define RBVP_LCD_FMT_RGB565     0       /* 16 bits in guest byte order */
#define RBVP_LCD_FMT_RGB565_SWAPPED 1   /* 16 bits in the opposite byte order */
#define RBVP_LCD_FMT_RGB888     2       /* bytes in memory: B, G, R */
#define RBVP_LCD_FMT_XRGB8888   3       /* bytes in memory: B, G, R, unused */
/*
 * Mono: a set bit is black. Greyscale: levels run from 0 (white) to 3 (black).
 * Rows of the framebuffer below hold (WIDTH + 3) / 4 bytes for GREY_HORIZONTAL
 * and WIDTH elements otherwise. Rows of pixels are grouped in the vertical ones.
 */
#define RBVP_LCD_FMT_MONO       4       /* byte per column per 8 rows, bit 0 top */
#define RBVP_LCD_FMT_GREY_VERTICAL 5    /* byte per column per 4 rows, bits 1:0 top */
#define RBVP_LCD_FMT_GREY_HORIZONTAL 6  /* byte per 4 columns, bits 7:6 left */
/* 16 bits per column per 8 rows, guest byte order. Bit n of each byte is row n:
 * the low byte holds bit 0 of the level and the high byte holds bit 1. */
#define RBVP_LCD_FMT_GREY_INTERLEAVED 7

/* DMA: memory to memory, both addresses increment */
#define RBVP_DMA_CH_BASE(n)     ((n) * 0x20)
#define RBVP_DMA_NUM_CH         2

/* Offsets within a DMA channel */
#define RBVP_DMA_SRC            0x00    /* RW: physical address */
#define RBVP_DMA_DST            0x04    /* RW: physical address */
#define RBVP_DMA_LEN            0x08    /* RW: bytes */
#define RBVP_DMA_CTRL           0x0c    /* RW */
#define RBVP_DMA_STATUS         0x10    /* R, write 1 to clear DONE and ERR */

#define RBVP_DMA_CTRL_START     (1u << 0)       /* self-clearing */
#define RBVP_DMA_CTRL_IRQEN     (1u << 1)
#define RBVP_DMA_STATUS_DONE    (1u << 0)
#define RBVP_DMA_STATUS_ERR     (1u << 1)
#define RBVP_DMA_STATUS_BUSY    (1u << 2)

/*
 * STORAGE: linear 512-byte sectors. A command moves COUNT sectors between the
 * disk and the start of the storage window.
 */
#define RBVP_STORAGE_LBA        0x00    /* RW */
#define RBVP_STORAGE_COUNT      0x04    /* RW: 1 to RBVP_STORAGE_MAX_SECTORS */
#define RBVP_STORAGE_CMD        0x08    /* WO: starts the command */
#define RBVP_STORAGE_STATUS     0x0c    /* R, write 1 to clear DONE and ERR */
#define RBVP_STORAGE_CAPACITY   0x10    /* RO: sectors, 0 if no disk */
#define RBVP_STORAGE_CTRL       0x14    /* RW */

#define RBVP_STORAGE_SECTOR_SIZE 512
#define RBVP_STORAGE_WIN_SIZE   0x10000         /* 64 KiB */
#define RBVP_STORAGE_MAX_SECTORS \
    (RBVP_STORAGE_WIN_SIZE / RBVP_STORAGE_SECTOR_SIZE)

#define RBVP_STORAGE_CMD_READ   1       /* disk to window */
#define RBVP_STORAGE_CMD_WRITE  2       /* window to disk */
#define RBVP_STORAGE_CMD_FLUSH  3

#define RBVP_STORAGE_STATUS_DONE (1u << 0)
#define RBVP_STORAGE_STATUS_ERR (1u << 1)
#define RBVP_STORAGE_CTRL_IRQEN (1u << 0)

/*
 * AUDIO: S16 stereo in guest byte order, read directly from guest memory.
 * Writing BUF_LEN while enabled starts taking the buffer into an internal FIFO.
 * DONE is set when all of it has been taken, ahead of it finishing playing, so
 * the next buffer should follow at once. Samples already in the FIFO still play
 * after EN is cleared.
 */
#define RBVP_AUDIO_BUF_ADDR     0x00    /* RW: physical address */
#define RBVP_AUDIO_BUF_LEN      0x04    /* RW: bytes */
#define RBVP_AUDIO_RATE         0x08    /* RW: Hz */
#define RBVP_AUDIO_CTRL         0x0c    /* RW */
#define RBVP_AUDIO_STATUS       0x10    /* R, write 1 to clear DONE */

#define RBVP_AUDIO_CTRL_EN      (1u << 0)
#define RBVP_AUDIO_CTRL_IRQEN   (1u << 1)
#define RBVP_AUDIO_STATUS_DONE  (1u << 0)
#define RBVP_AUDIO_STATUS_ACTIVE (1u << 1)

/*
 * RADIO: an FM tuner. Its audio goes to the host directly, like the analogue
 * path on a real player, and plays while POWER and OUTPUT are set, MUTE is clear
 * and a station is tuned. RDS text reads as one character per register.
 */
#define RBVP_RADIO_CTRL         0x00    /* RW */
#define RBVP_RADIO_FREQ         0x04    /* RW: Hz */
#define RBVP_RADIO_STATUS       0x08    /* RO */
#define RBVP_RADIO_RSSI         0x0c    /* RO: 0 to 75 */
#define RBVP_RADIO_VOLUME       0x10    /* RW: centibels, 0 is full scale */
#define RBVP_RADIO_NAME(i)      (0x100 + (i) * 4)   /* RO: RDS station name */
#define RBVP_RADIO_TEXT(i)      (0x200 + (i) * 4)   /* RO: RDS radio text */

#define RBVP_RADIO_NAME_LEN     8
#define RBVP_RADIO_TEXT_LEN     64
#define RBVP_RADIO_RSSI_MAX     75
#define RBVP_RADIO_VOLUME_MUTE  (-740)  /* this or lower is silent */

#define RBVP_RADIO_CTRL_POWER   (1u << 0)
#define RBVP_RADIO_CTRL_MUTE    (1u << 1)
#define RBVP_RADIO_CTRL_MONO    (1u << 2)       /* force mono */
#define RBVP_RADIO_CTRL_OUTPUT  (1u << 3)       /* route audio to the output */

#define RBVP_RADIO_STATUS_TUNED (1u << 0)
#define RBVP_RADIO_STATUS_STEREO (1u << 1)
#define RBVP_RADIO_STATUS_RDS   (1u << 2)

/*
 * BATTERY: set by the host, and constant unless the host changes it. CHARGING is
 * set while a charger is connected and the voltage is below RBVP_BATTERY_FULL_MV.
 */
#define RBVP_BATTERY_VOLTAGE    0x00    /* RO: millivolts */
#define RBVP_BATTERY_STATUS     0x04    /* RO */

#define RBVP_BATTERY_FULL_MV    4150

#define RBVP_BATTERY_STATUS_CHARGER (1u << 0)
#define RBVP_BATTERY_STATUS_CHARGING (1u << 1)

/*
 * USB: a device controller. QEMU exports the device over USB/IP, so a host
 * sees it once VBUS is present and the firmware sets CONNECT. Endpoint buffers
 * are read and written in guest memory, packet by packet, as a host polls.
 * EP0 is control. Each SETUP packet is written to SETUP_ADDR, then raises
 * INT_SETUP.
 */
#define RBVP_USB_CTRL           0x00    /* RW */
#define RBVP_USB_STATUS         0x04    /* RO */
#define RBVP_USB_INT            0x08    /* R, write 1 to clear */
#define RBVP_USB_INTEN          0x0c    /* RW */
#define RBVP_USB_EPINT          0x10    /* R, write 1 to clear */
#define RBVP_USB_EPINTEN        0x14    /* RW */
#define RBVP_USB_SETUP_ADDR     0x18    /* RW: physical address, 8 bytes */
#define RBVP_USB_ADDRESS        0x1c    /* RW: device address, informational */
#define RBVP_USB_EP_BASE(n, in) (0x100 + (n) * 0x20 + ((in) ? 0x10 : 0))
#define RBVP_USB_NUM_EP         4

/* Offsets within an endpoint direction */
#define RBVP_USB_EP_ADDR        0x00    /* RW: physical address */
#define RBVP_USB_EP_LEN         0x04    /* RW: bytes */
#define RBVP_USB_EP_CTRL        0x08    /* RW */
#define RBVP_USB_EP_ACTUAL      0x0c    /* RO: bytes moved by the last transfer */

#define RBVP_USB_CTRL_CONNECT   (1u << 0)       /* pull-up: visible to a host */
#define RBVP_USB_CTRL_IRQEN     (1u << 1)

#define RBVP_USB_STATUS_VBUS    (1u << 0)
#define RBVP_USB_STATUS_HIGHSPEED (1u << 1)
#define RBVP_USB_STATUS_HOST    (1u << 2)       /* a host has the device */

#define RBVP_USB_INT_RESET      (1u << 0)       /* bus reset: all EPs cancelled */
#define RBVP_USB_INT_SETUP      (1u << 1)
#define RBVP_USB_INT_VBUS       (1u << 2)       /* VBUS changed */

#define RBVP_USB_EPINT_IN(n)    (1u << (n))
#define RBVP_USB_EPINT_OUT(n)   (1u << (16 + (n)))

/*
 * ARM starts a transfer and clears when it completes; writing 0 cancels it.
 * An IN transfer of LEN bytes sends LEN / MPS packets rounded up, or one empty
 * packet when LEN is 0. An OUT transfer ends when LEN bytes have arrived or a
 * packet shorter than MPS does. MPS 0 means 64 for EP0, else 512 at high speed
 * and 64 at full speed. A new SETUP clears STALL on EP0. Writing CTRL with ARM
 * still set leaves a transfer in progress running.
 */
#define RBVP_USB_EP_CTRL_ARM    (1u << 0)
#define RBVP_USB_EP_CTRL_STALL  (1u << 1)
#define RBVP_USB_EP_CTRL_TYPE_SHIFT 4           /* USB transfer type, 2 bits */
#define RBVP_USB_EP_CTRL_MPS_SHIFT 16           /* 11 bits */
#define RBVP_USB_EP_CTRL_MPS_MASK (0x7ffu << RBVP_USB_EP_CTRL_MPS_SHIFT)

/*
 * RTC: seconds since 1970-01-01 00:00:00 UTC, unsigned, so it lasts until 2106.
 * It starts at the host time, or as QEMU's -rtc option says. A written time
 * keeps running from the value written and survives a machine reset.
 */
#define RBVP_RTC_TIME           0x00    /* RW: seconds */

/*
 * BACKLIGHT: the LCD shows black while it is off, whatever its pixel format.
 * It is on after reset.
 */
#define RBVP_BACKLIGHT_CTRL     0x00    /* RW */

#define RBVP_BACKLIGHT_CTRL_ON  (1u << 0)

#endif /* RBVP_REGS_H */
