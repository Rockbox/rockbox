/*
 * Rockbox virtual platform (RBVP): ColdFire-specific system code. The RBVP
 * interrupt controller raises the level 3 autovector, vector 27. Every other
 * exception is reported through panicf, so it reaches the UART.
 */
#include "system.h"
#include "panic.h"

void rbvp_exception(unsigned long format, unsigned long pc);
void UIE(void);
void irq_handler(void) __attribute__((interrupt_handler));

/* The exception frame holds the format word, then the PC. Pass both on. */
asm (
    "    .text                          \n"
    "    .global UIE                    \n"
    "UIE:                               \n"
    "    move.l  4(%sp), -(%sp)         \n"     /* PC */
    "    move.l  4(%sp), -(%sp)         \n"     /* format word */
    "    jsr     rbvp_exception         \n"
);

static const char *const exception_name[] = {
    [2] = "Access error",
    [3] = "Address error",
    [4] = "Illegal instruction",
    [5] = "Divide by zero",
    [8] = "Privilege violation",
    [9] = "Trace",
    [10] = "Line A",
    [11] = "Line F",
    [12] = "Debug",
    [14] = "Format error",
};

void rbvp_exception(unsigned long format, unsigned long pc)
{
    unsigned vector = (format >> 18) & 0xff;
    const char *name = vector < ARRAYLEN(exception_name) &&
                       exception_name[vector] ? exception_name[vector] :
                       "Exception";

    panicf("%s (vector %u) at %08lx", name, vector, pc);
}

void irq_handler(void)
{
    rbvp_irq_dispatch();
}

#define VEC4    UIE, UIE, UIE, UIE
#define VEC16   VEC4, VEC4, VEC4, VEC4

/* VBR must be 1 MiB aligned. The linker script puts this at the start of RAM. */
void (* const vbr[256]) (void) __attribute__ ((section (".vectors"))) =
{
    [0 ... 255] = UIE,
    [24 + 3] = irq_handler,
};

void system_early_init(void)
{
}

void rbvp_arch_init(void)
{
}

/* The MCF5249 uses its debug module for this. QEMU has none, so it is off. */
int system_memory_guard(int newmode)
{
    (void)newmode;
    return MEMGUARD_NONE;
}

/* The caches stay off, so there is nothing to clean or invalidate. */
void commit_discard_idcache(void)
{
}
