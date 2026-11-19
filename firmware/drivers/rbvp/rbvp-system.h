/*
 * Rockbox virtual platform (RBVP): system API shared by all architectures.
 */
#ifndef __RBVP_SYSTEM_H__
#define __RBVP_SYSTEM_H__

#include <stdint.h>
#include "cpu.h"

typedef void (*irq_handler_t)(void);

void system_set_irq_handler(int irq, irq_handler_t handler);
void system_enable_irq(int irq);
void system_disable_irq(int irq);
void rbvp_irq_dispatch(void);

void system_early_init(void);
void rbvp_arch_init(void);

void rbvp_uart_puts(const char *s);

void udelay(unsigned us);
void mdelay(unsigned ms);

#endif /* __RBVP_SYSTEM_H__ */
