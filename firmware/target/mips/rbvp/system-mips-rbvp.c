/*
 * Rockbox virtual platform (RBVP): MIPS-specific system code.
 */
#include "system.h"
#include "mips.h"
#include "mmu-mips.h"

void system_early_init(void)
{
    write_c0_status(M_StatusCU0 | M_StatusIM2);
}

void rbvp_arch_init(void)
{
    mmu_init();
}

void intr_handler(void)
{
    rbvp_irq_dispatch();
}
