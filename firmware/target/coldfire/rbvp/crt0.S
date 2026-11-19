/*
 * Rockbox virtual platform (RBVP): ColdFire startup. QEMU loads the ELF and
 * starts here in supervisor mode with interrupts masked.
 */
#include "config.h"
#include "cpu.h"

    .section .init.text,"ax",@progbits

    .global start
start:
    move.w  #0x2700, %sr

    move.l  #vbr, %d0
    movec.l %d0, %vbr

    /* A stack for any exception before main's own is set up below */
    lea     stackend, %sp

    /* The firmware is linked for MEMORYSIZE. With less RAM, copying .init
     * below would hit missing memory, so stop here with a clear message. */
    lea     RBVP_SYS_BASE, %a1
    move.l  RBVP_SYS_RAM_SIZE(%a1), %d0
    cmp.l   #RBVP_SDRAM_SIZE, %d0
    bcc.b   ram_ok
    lea     ram_msg, %a0
    lea     RBVP_SYS_BASE + RBVP_SYS_UART_DATA, %a1
1:
    clr.l   %d0
    move.b  (%a0)+, %d0
    beq.b   2f
    move.l  %d0, (%a1)
    bra.b   1b
2:
    lea     RBVP_SYS_BASE, %a1
    moveq   #1, %d0
    move.l  %d0, RBVP_SYS_PANIC(%a1)
3:
    bra.b   3b
ram_msg:
    .asciz  "*PANIC* RAM is smaller than this build's --ram\n"
    .align  2
ram_ok:

#ifdef HAVE_INIT_ATTR
    /* Copy init code to the codec buffer, before BSS is cleared */
    lea     _initcopy, %a2
    lea     _initstart, %a3
    lea     _initend, %a4
1:
    cmp.l   %a3, %a4
    bls.b   2f
    move.l  (%a2)+, (%a3)+
    bra.b   1b
2:
#endif

    /* Clear BSS */
    lea     _edata, %a2
    lea     _end, %a4
    clr.l   %d0
1:
    cmp.l   %a2, %a4
    bls.b   2f
    move.l  %d0, (%a2)+
    bra.b   1b
2:

    /* Set up the stack and fill it with the check pattern */
    lea     stackbegin, %a2
    lea     stackend, %a4
    move.l  %a4, %sp
    move.l  #0xdeadbeef, %d0
1:
    cmp.l   %a2, %a4
    bls.b   2f
    move.l  %d0, (%a2)+
    bra.b   1b
2:

    jsr     main
3:
    bra.b   3b
