/*
 * Rockbox virtual platform (RBVP): memory layout and register access.
 * The register map itself is in rbvp-regs.h, shared with the QEMU devices.
 */
#ifndef __RBVP_H__
#define __RBVP_H__

#include "rbvp-regs.h"

#define RBVP_SDRAM_SIZE     (MEMORYSIZE * 1024 * 1024)

#if defined(CPU_MIPS)
# define RBVP_IO_OFFSET     0xa0000000      /* KSEG1 */
# define RBVP_SDRAM_BASE    0x80000000      /* KSEG0 */
# define RBVP_PHYS(addr)    ((unsigned long)(addr) & 0x1fffffff)
/* The first 16 KiB hold the exception vectors and the stacks. */
# define RBVP_IRAM_BASE     RBVP_SDRAM_BASE
# define RBVP_IRAM_SIZE     (16 * 1024)
# define RBVP_DRAM_BASE     (RBVP_IRAM_BASE + RBVP_IRAM_SIZE)
# define RBVP_DRAM_SIZE     (RBVP_SDRAM_SIZE - RBVP_IRAM_SIZE)
# define RBVP_DRAM_END      (RBVP_DRAM_BASE + RBVP_DRAM_SIZE)
# define RBVP_STACKSIZE     0x1e00
# define RBVP_IRQSTACKSIZE  0x300
# define CACHEALIGN_BITS    5
# define CACHEALIGN_SIZE    32
# define CACHE_SIZE         (16 * 1024)
#elif defined(CPU_ARM)
/* No MMU: everything is at its physical address. RAM is not at 0, so a null
 * pointer access aborts. */
# define RBVP_IO_OFFSET     0
# define RBVP_SDRAM_BASE    RBVP_ARM_RAM_BASE
# define RBVP_PHYS(addr)    ((unsigned long)(addr))
# define RBVP_DRAM_BASE     RBVP_SDRAM_BASE
# define RBVP_DRAM_SIZE     RBVP_SDRAM_SIZE
# define RBVP_DRAM_END      (RBVP_DRAM_BASE + RBVP_DRAM_SIZE)
# define CACHEALIGN_BITS    5
# define CACHEALIGN_SIZE    32
#elif defined(CPU_COLDFIRE)
/* No MMU, and no caches to manage. RAM is not at 0, so a null pointer access
 * takes an access error. */
# define RBVP_IO_OFFSET     0
# define RBVP_SDRAM_BASE    RBVP_COLDFIRE_RAM_BASE
# define RBVP_PHYS(addr)    ((unsigned long)(addr))
# define RBVP_DRAM_BASE     RBVP_SDRAM_BASE
# define RBVP_DRAM_SIZE     RBVP_SDRAM_SIZE
# define RBVP_DRAM_END      (RBVP_DRAM_BASE + RBVP_DRAM_SIZE)
#else
# error "RBVP: unsupported architecture"
#endif

#define RBVP_REG(base, off) \
    (*(volatile uint32_t *)(RBVP_IO_OFFSET + (base) + (off)))

#define SYS_REG(off)        RBVP_REG(RBVP_SYS_BASE, off)
#define INTC_REG(off)       RBVP_REG(RBVP_INTC_BASE, off)
#define TIMER_REG(off)      RBVP_REG(RBVP_TIMER_BASE, off)
#define TIMER_CH_REG(n, off) RBVP_REG(RBVP_TIMER_BASE, RBVP_TIMER_CH_BASE(n) + (off))
#define KEYS_REG(off)       RBVP_REG(RBVP_KEYS_BASE, off)
#define LCD_REG(off)        RBVP_REG(RBVP_LCD_BASE, off)
#define DMA_REG(n, off)     RBVP_REG(RBVP_DMA_BASE, RBVP_DMA_CH_BASE(n) + (off))
#define STORAGE_REG(off)    RBVP_REG(RBVP_STORAGE_BASE, off)
#define AUDIO_REG(off)      RBVP_REG(RBVP_AUDIO_BASE, off)
#define RADIO_REG(off)      RBVP_REG(RBVP_RADIO_BASE, off)
#define BATTERY_REG(off)    RBVP_REG(RBVP_BATTERY_BASE, off)

#define USB_NUM_ENDPOINTS   RBVP_USB_NUM_EP
#define USB_DEVBSS_ATTR     __attribute__((aligned(32)))

#define TIMER_FREQ          1000000

#endif /* __RBVP_H__ */
