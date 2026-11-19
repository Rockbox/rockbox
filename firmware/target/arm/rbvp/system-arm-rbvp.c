/*
 * Rockbox virtual platform (RBVP): ARM-specific system code. The MMU stays
 * off, which also leaves the data cache off on ARM926.
 */
#include "system.h"

void irq_handler(void) __attribute__((interrupt("IRQ")));
void fiq_handler(void) __attribute__((interrupt("FIQ")));

void system_early_init(void)
{
}

void rbvp_arch_init(void)
{
}

void irq_handler(void)
{
    rbvp_irq_dispatch();
}

/* Nothing is connected to FIQ. */
void fiq_handler(void)
{
}
