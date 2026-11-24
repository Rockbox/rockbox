/***************************************************************************
*             __________               __   ___.
*   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
*   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
*   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
*   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
*                     \/            \/     \/    \/            \/
*
* Copyright (C) 2008 by Maurus Cuelenaere
*
* All files in this archive are subject to the GNU General Public License.
* See the file COPYING in the source tree root for full license agreement.
*
* This software is distributed on an "AS IS" basis, WITHOUT WARRANTY OF ANY
* KIND, either express or implied.
*
****************************************************************************/

#include "system.h"
#include "cpu.h" /* discard_dcache_range() */
#include "string.h" /* memcpy() in relocate_and_boot() */
#include "lcd.h"
#include "../kernel-internal.h"
#include "storage.h"
#include "ata-target.h"
#include "file_internal.h"
#include "disk.h"
#include "font.h"
#include "backlight.h"
#include "button.h"
#include "common.h"
#include "loader_strerror.h"
#include "rb-loader.h"
#include "usb.h"
#include "version.h"
#include "i2c-dm320.h" /* i2c_init() */

/* Start an EDOC image (the format of Creative's own firmware files) without
 * going through the original firmware's loader: copy each block to the
 * address it declares, then jump to the reset vector found in block 0 (the
 * vector table). */
static unsigned int edoc_u32(const unsigned char *p)
{
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8)
         | ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

static void relocate_and_boot(unsigned char *edoc, unsigned int edoc_len)
{
    unsigned int off = 0xC;
    unsigned int reset_vector = 0;
    bool got_reset = false;

    if(edoc[0] != 'E' || edoc[1] != 'D' || edoc[2] != 'O' || edoc[3] != 'C')
    {
        printf("relocate: bad magic");
        return;
    }

    while(off + 12 <= edoc_len)
    {
        unsigned int addr = edoc_u32(edoc + off);
        unsigned int size = edoc_u32(edoc + off + 4);
        if(size == 0)
            break;
        if(off + 12 + size > edoc_len)
        {
            printf("relocate: block overrun 0x%x", off);
            return;
        }
        /* Block 0 (address 0) is the vector table; its data carries the real
         * reset vector at offset 0x20. Take it from the source bytes so it
         * does not depend on the copy order. */
        if(addr == 0 && size >= 0x24 && !got_reset)
        {
            reset_vector = edoc_u32(edoc + off + 12 + 0x20);
            got_reset = true;
        }
        memcpy((void*)addr, edoc + off + 12, size);
        off += 12 + size;
    }

    if(!got_reset || reset_vector == 0)
    {
        printf("relocate: no reset vector");
        return;
    }
    printf("relocate ok: 0x%x", reset_vector);

    /* Tear down the hardware state the original firmware does not expect:
     * stop the watchdog (nothing feeds it once interrupts are masked, and it
     * would reset the chip), mask every interrupt source at the interrupt
     * controller, clean and invalidate the D-cache, switch the MMU and caches
     * off, invalidate both caches and drain the write buffer. Then jump. */
    {
        register unsigned int entry = reset_vector;
        asm volatile(
            "ldr r2, =0x00030400\n"    /* IO_WATCHDOG_MODE: stop watchdog */
            "mov r3, #0\n"
            "strh r3, [r2]\n"
            "ldr r2, =0x00030528\n"    /* IO_INTC_EINT0/1/2: mask all */
            "strh r3, [r2]\n"
            "strh r3, [r2, #2]\n"
            "strh r3, [r2, #4]\n"
        "1:  mrc p15, 0, r15, c7, c14, 3\n"  /* clean+invalidate D-cache */
            "bne 1b\n"
            "mrc p15, 0, r2, c1, c0, 0\n"
            "ldr r3, =0x1005\n"
            "bic r2, r2, r3\n"
            "mcr p15, 0, r2, c1, c0, 0\n"    /* MMU + caches off */
            "mov r2, #0\n"
            "mcr p15, 0, r2, c7, c7, 0\n"    /* invalidate both I+D caches */
            "mcr p15, 0, r2, c7, c10, 4\n"   /* drain write buffer */
            "nop\n"
            "nop\n"
            "mov pc, %0"
            :
            : "r"(entry)
            : "r2", "r3", "cc", "memory");
    }
    while(1);
}

/* Load an EDOC file from minifs to 0x00A00000 and start it. Returns only on
 * failure. (The minifs size includes a 28-byte trailer, and the DMA read must
 * be discarded from the D-cache before the CPU reads the buffer.) */
static void boot_minifs_edoc(const char *name)
{
    unsigned char *loadbuffer = (unsigned char*)0x00A00000;
    int ret = load_minifs_file((char*)name, loadbuffer);
    unsigned int edoc_len;

    printf("%s: %d", name, ret);
    if(ret <= 0) /* -1 = not found, -2 = bad chain */
        return;
    edoc_len = ret;
    if(loadbuffer[0] == 'E' && loadbuffer[1] == 'D' && loadbuffer[2] == 'O'
       && loadbuffer[3] == 'C')
    {
        unsigned int computed = (loadbuffer[4] | (loadbuffer[5] << 8)
                                | (loadbuffer[6] << 16)
                                | (loadbuffer[7] << 24)) + 8;
        if(computed > 0 && computed <= (unsigned int)ret)
            edoc_len = computed;
    }
    discard_dcache_range(loadbuffer, edoc_len);
    set_irq_level(IRQ_DISABLED);
    set_fiq_status(FIQ_DISABLED);
    relocate_and_boot(loadbuffer, edoc_len);
}

void main(void)
{
    int ret;

    /* Make sure interrupts are disabled */
    set_irq_level(IRQ_DISABLED);
    set_fiq_status(FIQ_DISABLED);
    system_init();
    kernel_init();

    /* Now enable interrupts */
    set_irq_level(IRQ_ENABLED);
    set_fiq_status(FIQ_ENABLED);
    lcd_init();
    backlight_init(); /* BUGFIX backlight_init MUST BE AFTER lcd_init */
    font_init();
    /* system_init() gates the I2C module clock (IO_CLK_MOD2 = CLK_MOD2_GIO)
     * and nothing else in the bootloader turns it back on; i2c_init() is
     * only called by apps/main.c (full firmware) and, in system_init(), under
     * SANSA_CONNECT. Without it every PIC read returns garbage. Also
     * initialises i2c_mtx. */
    i2c_init();
    button_init();
    usb_init();
    /* Boot selection window: print one line, then poll silently for 2 s (each
     * printed line costs about a second on this LCD path). A press, hold or
     * release of one of the six buttons around the screen during the window
     * selects the original firmware; the touch strip, power switch and status
     * events (cables) do not, see zvm_boot_key() in pic-creativezvm.c. Leaves
     * the loop as soon as a button is seen. */
    {
        int i;
        lcd_setfont(FONT_SYSFIXED);
        reset_screen();
        printf("Any button: Creative firmware");
        for(i = 0; i < 40 && button_read_device() == 0; i++)
            sleep(HZ / 20);
    }

#ifdef HAVE_LCD_ENABLE
    lcd_enable(true);
#endif
    lcd_setfont(FONT_SYSFIXED);
    reset_screen();
    printf("Rockbox boot loader");
    printf("Version %s", rbversion);

    ret = storage_init();
    if(ret)
        printf("ATA error: %d", ret);

    filesystem_init();

    /* Both boot targets are EDOC files in the minifs. No key: rockbox.jrm
     * (the main Rockbox build). A key held: creativeos.jrm (the original
     * firmware). If rockbox.jrm is missing or bad, say so and fall through to
     * the original firmware. */
    if(button_read_device() == 0)
    {
        printf("Loading Rockbox (rockbox.jrm)...");
        boot_minifs_edoc("rockbox.jrm");
        printf("rockbox.jrm FAILED - Creative firmware in 10 s");
        sleep(10 * HZ);
    }
    printf("Loading Creative firmware...");
    boot_minifs_edoc("creativeos.jrm");
    printf("FAILED!");

    storage_sleepnow();

    while(1);
}
