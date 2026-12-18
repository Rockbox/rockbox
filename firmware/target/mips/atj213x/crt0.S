/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2015 by Marcin Bukat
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
#include "mips.h"
#if defined(HAVE_BOOTDATA) && !defined(BOOTLOADER)
#include "bootdata.h"
#endif

#ifdef BOOTLOADER
/* The bootloader stands in for WELCOME.BIN in the LFI: BREC loads it to
 * physical 0 and calls it as int welcome(char) (the OF's boot logo and power
 * on check), before it loads the OF kernel. Returning 0 boots the OF as
 * without us, a negative value makes BREC fall back to the boot ROM's ADFU
 * mode. The file (atjboottool --e150-patch) is the original WELCOME with its
 * first 16 bytes a jump to us: the OF reads data out of WELCOME.BIN
 * (CONFIG.APP and others, 28 bytes at 0x4ea10), all of it stays in place.
 * SHUTOFF.BIN follows at 0x80000 as BREC loaded it, then our header
 * (WELCOME_HDR before us: magic, WELCOME's size, its first 16 bytes) and
 * us. */
#define GPIO_BASE       0xb01c0000
#define WELCOME_MAGIC   0x4d434c57      /* "WLCM" */
#define WELCOME_HDR     0x20
#endif

    .extern main
    .global start

    .set mips32r2
    .set noreorder
    .set noat

/* irq_handler's frame: 23 registers, padded to the 8 byte stack alignment
 * of the C calling convention. exception_handler's: 32 words, as
 * system_exception() reads them. */
#define IRQ_FRAME_SIZE   96
#define EXC_FRAME_SIZE   128

    .section .init.text,"ax",%progbits

start:
#ifdef BOOTLOADER
    # BREC calls us as a function: a frame on its stack keeps its ra and the
    # s registers for the return, and the GPIO setting the key check changes
    addiu  sp, sp, -48
    sw     ra, 44(sp)
    sw     s0, 40(sp)
    sw     s1, 36(sp)
    move   s0, a0             # BREC's argument for WELCOME
    bltzal zero, loaded_at    # ra = PC + 8, branch not taken
    nop
loaded_at:
    addiu  s1, ra, start - loaded_at

    # Keys first, WELCOME (its logo takes a while) only for the OF. Vol+
    # (A12) is active low, Vol- (B31) active high (button-e150.c). The GPIO
    # setting goes back as it was right after: the OF gets it as from BREC.
    la     t0, GPIO_BASE
    lw     t1, 0x00(t0)       # GPIO_AOUTEN: A12 input
    sw     t1, 16(sp)
    li     t2, ~(1 << 12)
    and    t1, t1, t2
    sw     t1, 0x00(t0)
    lw     t1, 0x04(t0)       # GPIO_AINEN
    sw     t1, 20(sp)
    ori    t1, t1, (1 << 12)
    sw     t1, 0x04(t0)
    lw     t1, 0x0c(t0)       # GPIO_BOUTEN: B31 input
    sw     t1, 24(sp)
    li     t2, ~(1 << 31)
    and    t1, t1, t2
    sw     t1, 0x0c(t0)
    lw     t1, 0x10(t0)       # GPIO_BINEN
    sw     t1, 28(sp)
    lui    t2, 0x8000
    or     t1, t1, t2
    sw     t1, 0x10(t0)
    li     t1, 2000           # let the inputs settle
1:
    bnez   t1, 1b
    addiu  t1, t1, -1
    lw     t3, 0x14(t0)       # GPIO_BDAT
    lw     t4, 0x08(t0)       # GPIO_ADAT
    lw     t1, 16(sp)
    sw     t1, 0x00(t0)
    lw     t1, 20(sp)
    sw     t1, 0x04(t0)
    lw     t1, 24(sp)
    sw     t1, 0x0c(t0)
    lw     t1, 28(sp)
    sw     t1, 0x10(t0)
    bgez   t3, rockbox        # Vol- (bit 31) not pressed: Rockbox
    nop
    andi   t4, t4, (1 << 12)
    beqz   t4, ret_brec       # Vol+ and Vol-: BREC falls back to ADFU
    li     v0, -1

    # Vol- alone: the OF, after WELCOME as without us. Loaded on our own
    # (adfuload at 0xa0000000) there is no WELCOME.
    lui    t0, 0xa000
    beq    s1, t0, ret_brec
    move   v0, zero
    lw     t1, -WELCOME_HDR(s1)
    li     t2, WELCOME_MAGIC
    bne    t1, t2, ret_brec
    move   v0, zero
    # its first 16 bytes back, then WELCOME in place of us, with BREC's
    # registers and return address: it returns to BREC itself (negative is
    # its refusal, BREC falls back to ADFU)
    lw     t1, -WELCOME_HDR + 8(s1)
    sw     t1, 0(t0)
    lw     t1, -WELCOME_HDR + 12(s1)
    sw     t1, 4(t0)
    lw     t1, -WELCOME_HDR + 16(s1)
    sw     t1, 8(t0)
    lw     t1, -WELCOME_HDR + 20(s1)
    sw     t1, 12(t0)
    move   a0, s0
    lw     ra, 44(sp)
    lw     s0, 40(sp)
    lw     s1, 36(sp)
    jr.hb  t0
    addiu  sp, sp, 48

ret_brec:
    lw     ra, 44(sp)
    lw     s0, 40(sp)
    lw     s1, 36(sp)
    jr     ra
    addiu  sp, sp, 48

rockbox:
#endif
    di                        # disable interrupts
    bltzal zero, load_addr    # ra = PC + 8, branch not taken
    nop

load_addr:
    addiu  a0, ra, start - load_addr  # calc real load address


#if defined(HAVE_BOOTDATA) && !defined(BOOTLOADER)
    b      core_clk_setup
    nop

    /* the bootloader writes the boot volume here (within the first
     * BOOT_DATA_SEARCH_SIZE bytes of the image) */
    put_boot_data_here
#endif

core_clk_setup:
    la     t0, 0xb0010000     # CMU base
    li     t1, 0x440          # HOSC enable, bypass
    sw     t1, 0(t0)          # CMU_COREPLL

    lw     t2, 0x0c(t0)       # CMU_BUSCLK: keep the bus clock enables
    li     t3, 0xf8000000     # KEYE, ALME, SIRE, USBE set by the boot ROM
    and    t2, t2, t3
    li     t1, 0x350          # CORECLKS 24M, CCLKDIV = 1, SCLKDIV = 2,
                              # PCLKDIV = 4
    or     t1, t1, t2
    sw     t1, 0x0c(t0)       # CMU_BUSCLK
    li     t1, 0xde           # HOSC enable, PLL enable, 30*6M = 180M
    sw     t1, 0(t0)          # CMU_COREPLL

    li     t1, 2400           # no PLL lock feedback: wait ~200us at 24MHz
1:
    bnez   t1, 1b
    addiu  t1, t1, -1

    # CORECLKS COREPLL, CCLKDIV = 4, SCLKDIV = 1, PCLKDIV = 4:
    # CCLK:SCLK:PCLK = 45:45:11.25, Rockbox's unboosted level (not one
    # of the OF's), see set_cpu_frequency()
    li     t1, 0x38c
    or     t1, t1, t2
    sw     t1, 0x0c(t0)       # CMU_BUSCLK

mmu_init:
    mfc0    t0, C0_Config1
    ext     t1, t0, 25, 6      # extract number of TLB entries

    mtc0    zero, C0_EntryLo0
    mtc0    zero, C0_EntryLo1
    mtc0    zero, C0_PageMask
    mtc0    zero, C0_Wired
    li      t2, 0x80000000

1:
    mtc0    t1, C0_Index       # store TLB index
    mtc0    t2, C0_EntryHi
    ehb                        # clear hazard
    tlbwi                      # write TLB entry
    addiu   t2, t2, 0x2000     # 4k * 2 per entry
    bnez    t1, 1b
    addiu   t1, t1, -1

mmu_map_iram:
# map iram PMA: 0x14040000 VMA: 0xc1000000 SIZE: 0x18000
# use 16k pagesize, cacheable, writable
    li      t0, 0
    mtc0    t0, C0_Index
    li      t1, 0x6000         # 16k pagesize
    mtc0    t1, C0_PageMask
    li      t1, 0xc1000000     # VMA
    mtc0    t1, C0_EntryHi
    li      t2, 0x50101f       # PMA, cacheable, writable, valid
    mtc0    t2, C0_EntryLo0
    addiu   t2, t2, 0x100
    mtc0    t2, C0_EntryLo1
    ehb
    tlbwi                      # write mapping

    li      t3, 0x8000
    addiu   t0, t0, 1
    mtc0    t0, C0_Index
    addu    t1, t1, t3         # VMA
    mtc0    t1, C0_EntryHi
    addiu   t2, t2, 0x100
    mtc0    t2, C0_EntryLo0
    addiu   t2, t2, 0x100
    mtc0    t2, C0_EntryLo1
    ehb
    tlbwi                       # write mapping

    addiu   t0, t0, 1
    mtc0    t0, C0_Index
    addu    t1, t1, t3          # VMA
    mtc0    t1, C0_EntryHi
    addiu   t2, t2, 0x100
    mtc0    t2, C0_EntryLo0
    addiu   t2, t2, 0x100
    mtc0    t2, C0_EntryLo1
    ehb
    tlbwi                      # write mapping

mmu_map_dram:
# map dram PMA: 0x00000000 VMA: 0xc0000000 SIZE: 0x800000
# use 4M pagesize, cacheable, writable
    addiu   t0, t0, 1
    mtc0    t0, C0_Index
    li      t1, 0x7fe000
    mtc0    t1, C0_PageMask    # 4M pagesize
    li      t1, 0xc0000000     # VMA
    mtc0    t1, C0_EntryHi
    li      t2, 0x1f           # PMA, cacheable, writable, valid
    mtc0    t2, C0_EntryLo0
    li      t2, 0x1001f
    mtc0    t2, C0_EntryLo1
    ehb
    tlbwi                      # write mapping

    addiu   t0, t0, 1
    mtc0    t0, C0_Wired       # 4 TLB entries used total
    ehb

cache_setup:
    la     t0, 0x80000000     # an idx op should use an unmappable address
    ori    t1, t0, 0x4000     # 16kB cache
    mtc0   zero, C0_TAGLO
    mtc0   zero, C0_TAGHI

cache_init_loop:
    cache  ICIndexStTag, 0(t0)    # index store icache tag
    cache  DCIndexStTag, 0(t0)    # index store dcache tag
    bne    t0, t1, cache_init_loop
    addiu  t0, t0, 0x10

    li     t0, 3              # enable cache for kseg0 accesses
    mtc0   t0, C0_CONFIG
    ehb

reloc:
    la     a1, _relocstart
    la     a2, _relocend
    beq    a0, a1, entry_point    # no relocation needed
    nop

    bal    code_copy
    nop

entry_point_jump:
    la     t0, entry_point
    sync
    jr.hb  t0
    nop

entry_point:
#ifndef BOOTLOADER
    # small data is reached relative to $gp (-G in configure, _gp in
    # app.lds). Nothing changes it afterwards: interrupts and thread
    # switches leave it alone.
    la     gp, _gp
#endif

intc_setup:
    li     t0, 0xb0020000     # INTC base
    sw     zero, 4(t0)        # INTC_MSK mask all interrupt sources

core_irq_setup:
    li     t0, 0x00404000     # BEV=1 for C0_EBASE setup, IM6=1, IE=0
    mtc0   t0, C0_STATUS

    la     t0, 0x94040000//_irqbase       # vectors base address must be 4k aligned
    mtc0   t0, C0_EBASE

    li     t0, 0x00004000
    mtc0   t0, C0_STATUS      # BEV=0, IM6=1, IE=0

    li     t1, 0x08800000
    mtc0   t1, C0_CAUSE       # DC=1, IV=1
    mtc0   zero, C0_INTCTL    # VS = 0

iram_copy:
    la     a0, _iramcopy
    la     a1, _iramstart
    la     a2, _iramend
    subu   a3, a2, a1
    beqz   a3, init_copy
    nop

    bal    code_copy
    nop

init_copy:
#ifndef BOOTLOADER
    la     a0, _initcopy
    la     a1, _initstart
    la     a2, _initend
    subu   a3, a2, a1
    beqz   a3, clear_bss
    nop

    bal    code_copy
    nop
#endif

clear_bss:
    la     t0, _bss_start
    la     t1, _bss_end
    beq    t0, t1, clear_ibss
    nop

clear_bss_loop:
    sw     zero, 0(t0)
    bne    t0, t1, clear_bss_loop
    addiu  t0, 4

clear_ibss:
    la     t0, _ibss_start
    la     t1, _ibss_end
    beq    t0, t1, stack_setup
    nop

clear_ibss_loop:
    sw     zero, 0(t0)
    bne    t0, t1, clear_ibss_loop
    addiu  t0, t0, 4

stack_setup:
    # setup stack
    la     sp, stackend
    la     t0, stackbegin
    li     t1, 0xdeadbeef

stack_munge_loop:
    sw     t1, 0(t0)
    sltu   t2, t0, sp
    bne    t2, zero, stack_munge_loop
    addiu  t0, t0, 4

irq_stack_setup:
    # setup irq stack
    la     k0, irqstackend
    la     t0, irqstackbegin

irq_stack_munge_loop:
    sw     t1, 0(t0)
    sltu   t2, t0, sp
    bne    t2, zero, irq_stack_munge_loop
    addiu  t0, t0, 4

main_jump:
    # jump to C code with enabled interrupts
    la     t0, main
    jr.hb  t0
    ei


/* void code_copy(src, dst, dst_end)
 * naive version of memcpy() which does
 * move in 16bytes blocks and ensures
 * cache coherency
 *
 * dst should be 16bytes aligned otherwise
 * cache operations will have side  effects
 *
 * clobbers t0-t3, a0-a3
 */
code_copy:
    lw     t0, 0(a0)          # src
    lw     t1, 4(a0)
    lw     t2, 8(a0)
    lw     t3, 12(a0)

    sw     t0, 0(a1)          # dst
    sw     t1, 4(a1)
    sw     t2, 8(a1)
    sw     t3, 12(a1)

    synci  0(a1)              # dcache writeback invalidate
                              # icache invalidate

    addiu  a1, a1, 16         # inc dst addr
    slt    a3, a1, a2
    bnez   a3, code_copy
    addiu  a0, a0, 16         # inc src addr
    jr     ra
    nop

    /* 0x000 - TLB refill handler
     * 0x100 - Cache error handler
     * 0x180 - Exception/Interrupt handler
     * 0x200 - Special Exception Interrupt handler (when IV is set in CP0_STATUS)
     */

    .section .vectors.tlb_refill,"ax",%progbits
    b      exception_handler
    nop

    .section .vectors.cache_error,"ax",%progbits
    b      exception_handler
    nop

    .section .vectors.exception,"ax",%progbits
    b      exception_handler
    nop

    /* this helper function prepares exception arguments,
     * switches to irqstack and finally call
     * system_exception(unsigned int sp, unsigned int cause, unsigned int epc)
     * exceptions are considered fatal and we don't bother to preserve anything
     */ 
    .extern system_exeption
    .global exception_handler
    .section .vectors,"ax",%progbits

exception_handler:
    /* save SP */
    move k0, sp

    /* switch to irqstack, below an irq frame that may be there
     * (IRQ_FRAME_SIZE bytes), with an EXC_FRAME_SIZE byte exception frame:
     * both multiples of 8, the alignment the C calling convention
     * needs for system_exception()
     */
    la     sp, irqstackend
    addiu  sp, sp, -(IRQ_FRAME_SIZE + EXC_FRAME_SIZE)

    /* save register file */
    sw     k0, 116(sp)
    mfc0   k1, C0_STATUS
    ehb
    sw     k1, 0(sp)

    sw     AT,   4(sp)
    sw     v0,   8(sp)
    sw     v1,  12(sp)
    sw     a0,  16(sp)
    sw     a1,  20(sp)
    sw     a2,  24(sp)
    sw     a3,  28(sp)
    sw     t0,  32(sp)
    sw     t1,  36(sp)
    sw     t2,  40(sp)
    sw     t3,  44(sp)
    sw     t4,  48(sp)
    sw     t5,  52(sp)
    sw     t6,  56(sp)
    sw     t7,  60(sp)
    sw     s0,  64(sp)
    sw     s1,  68(sp)
    sw     s2,  72(sp)
    sw     s3,  76(sp)
    sw     s4,  80(sp)
    sw     s5,  84(sp)
    sw     s6,  88(sp)
    sw     s7,  92(sp)
    sw     t8,  96(sp)
    sw     t9, 100(sp)
    mfhi   k0
    mflo   k1
    sw     k0, 104(sp)
    sw     k1, 108(sp)
    sw     gp, 112(sp)        # for the exception screen only
    /* sp saved early */
    sw     fp, 120(sp)
    sw     ra, 124(sp)


    mfc0   a0, C0_CAUSE
    ehb
    mfc0   a1, C0_EPC
    ehb
    move   a2, sp
    /* void system_exception(unsigned int cause,
     *                       unsigned int epc,
     *                       unsigned int *ef)
     */
    la     k0, system_exception
    jr     k0
    nop

/* s0-s7 not saved as this are callee saved registers, nor gp, which
 * stays as crt0 set it
 * CO_STATUS is saved to allow proper handling of exceptions
 * inside irq handlers
 *
 * Separate irqstack is used for context save and irq processing
 */
    .extern irqvector
    .section .vectors.interrupt,"ax",%progbits

irq_handler:
    # save SP and switch to irqstack
    move   k0, sp
    la     sp, irqstackend

    addiu  sp, sp, -IRQ_FRAME_SIZE
    sw     k0, 80(sp)
    ehb
    mfc0   k0, C0_STATUS
    ehb
    sw     k0, 0(sp)

    # switch to kernel mode with irq disabled
    li     k0, 0x00004000
    mtc0   k0, C0_STATUS
    ehb

    # context save
    sw     AT,  4(sp)
    sw     v0,  8(sp)
    sw     v1, 12(sp)
    sw     a0, 16(sp)
    sw     a1, 20(sp)
    sw     a2, 24(sp)
    sw     a3, 28(sp)
    sw     t0, 32(sp)
    sw     t1, 36(sp)
    sw     t2, 40(sp)
    sw     t3, 44(sp)
    sw     t4, 48(sp)
    sw     t5, 52(sp)
    sw     t6, 56(sp)
    sw     t7, 60(sp)
    sw     t8, 64(sp)
    sw     t9, 68(sp)
    mfhi   k0
    mflo   k1
    sw     k0, 72(sp)
    sw     k1, 76(sp)
    /* sp saved early */
    sw     fp, 84(sp)
    sw     ra, 88(sp)
    /* 92: padding */

    # dispatch interrupt
    lui    t0, 0xb002         # INTC base
    lw     a0, 0(t0)          # INTC_PD
    lw     a1, 4(t0)          # INTC_MSK
    and    a0, a0, a1         # mask
    clz    a0, a0             # IRQ number

    # a0 holds irq number to be serviced
    #
    # In case of spurious interrupt there
    # is no active irq flagged in INTC_PD, a0
    # will evaluate to 32 hence irqvector[] has
    # one more pointer then hw irqs and this
    # will trigger UIRQ()

    sll    a1, a0, 2          # offset
    la     a2, irqvector      # array address
    addu   a3, a2, a1         # irq handler pointer address
    lw     k1, 0(a3)
    jalr   k1                 # call handler function
    nop

    # context restore
    lw     ra, 88(sp)
    lw     fp, 84(sp)
    lw     k1, 76(sp)
    lw     k0, 72(sp)
    mtlo   k1
    mthi   k0
    lw     t9, 68(sp)
    lw     t8, 64(sp)
    lw     t7, 60(sp)
    lw     t6, 56(sp)
    lw     t5, 52(sp)
    lw     t4, 48(sp)
    lw     t3, 44(sp)
    lw     t2, 40(sp)
    lw     t1, 36(sp)
    lw     t0, 32(sp)
    lw     a3, 28(sp)
    lw     a2, 24(sp)
    lw     a1, 20(sp)
    lw     a0, 16(sp)
    lw     v1, 12(sp)
    lw     v0,  8(sp)
    lw     AT,  4(sp)
    lw     k0,  0(sp)
    mtc0   k0, C0_STATUS
    lw     sp,  80(sp)

    eret
    .set reorder
    .set at
