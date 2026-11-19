/*
 * Rockbox virtual platform (RBVP): MIPS system definitions.
 */
#ifndef __SYSTEM_TARGET_H__
#define __SYSTEM_TARGET_H__

#include "cpu.h"
#include "mmu-mips.h"
#include "mipsregs.h"
#include "mipsr2-endian.h"
#include "system-mips.h"
#include <stdint.h>

/* EHB is the hazard barrier MIPS32r2 requires after writing Status. It also
 * keeps MTC0 out of a branch delay slot, where QEMU would not check for a
 * pending interrupt until much later. */
static inline void rbvp_write_status(unsigned val)
{
    __asm__ __volatile__(
        ".set push\n\t"
        ".set noreorder\n\t"
        ".set mips32r2\n\t"
        "mtc0 %0, $12\n\t"
        "ehb\n\t"
        ".set pop\n\t"
        :: "r"(val));
}

static inline int set_irq_level(int lev)
{
    unsigned reg, oldreg;
    reg = oldreg = read_c0_status();
    if(lev)
        reg |= ST0_IE;
    else
        reg &= ~ST0_IE;

    rbvp_write_status(reg);
    return oldreg;
}

#define enable_irq()        ((void)set_irq_level(1))
#define disable_irq()       ((void)set_irq_level(0))
#define disable_irq_save()  set_irq_level(0)
#define restore_irq(arg)    rbvp_write_status(arg)
#define HIGHEST_IRQ_LEVEL   0

static inline void core_sleep(void)
{
    /* Called with interrupts disabled. WAIT still wakes on a pending interrupt
     * because the board sets Config7.WII, so none can be missed before it. */
    __asm__ __volatile__(
        ".set push\n\t"
        ".set mips32r2\n\t"
        "wait\n\t"
        ".set pop\n\t");

    enable_irq();
}

#include "rbvp-system.h"

#endif /* __SYSTEM_TARGET_H__ */
