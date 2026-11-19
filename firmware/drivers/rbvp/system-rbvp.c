/*
 * Rockbox virtual platform (RBVP): interrupts, timers and power control,
 * shared by all architectures.
 */
#include "system.h"
#include "kernel.h"
#include "panic.h"
#include "timer.h"
#include "tick.h"
#include "power.h"
#include "powermgmt.h"

extern char panic_buf[128];

static irq_handler_t irq_vector[RBVP_NUM_IRQS];

void system_set_irq_handler(int irq, irq_handler_t handler)
{
    irq_vector[irq] = handler;
}

void system_enable_irq(int irq)
{
    int oldlevel = disable_irq_save();
    INTC_REG(RBVP_INTC_ENABLE) |= 1u << irq;
    restore_irq(oldlevel);
}

void system_disable_irq(int irq)
{
    int oldlevel = disable_irq_save();
    INTC_REG(RBVP_INTC_ENABLE) &= ~(1u << irq);
    restore_irq(oldlevel);
}

void rbvp_irq_dispatch(void)
{
    uint32_t irq;

    while((irq = INTC_REG(RBVP_INTC_CLAIM)) != RBVP_INTC_CLAIM_NONE)
    {
        if(irq_vector[irq])
        {
            irq_vector[irq]();
        }
        else
        {
            /* Nothing can clear this source, so stop it from repeating. */
            INTC_REG(RBVP_INTC_ENABLE) &= ~(1u << irq);
            panicf("Unhandled IRQ %lu", (unsigned long)irq);
        }
    }
}

void system_init(void)
{
    INTC_REG(RBVP_INTC_ENABLE) = 0;
    rbvp_arch_init();

    /* The firmware is linked for MEMORYSIZE, so less RAM cannot work. */
    if(SYS_REG(RBVP_SYS_RAM_SIZE) < RBVP_SDRAM_SIZE)
    {
        rbvp_uart_puts("*PANIC* RAM is smaller than this build's --ram\n");
        SYS_REG(RBVP_SYS_PANIC) = 1;
        while(1);
    }
}

void system_reboot(void)
{
    SYS_REG(RBVP_SYS_RESET) = 1;
    while(1);
}

void system_exception_wait(void)
{
    rbvp_uart_puts("*PANIC* ");
    /* A CPU exception reports only to the screen and leaves this empty. */
    rbvp_uart_puts(panic_buf[0] ? panic_buf : "unhandled exception, see the screen");
    rbvp_uart_puts("\n");
    SYS_REG(RBVP_SYS_PANIC) = 1;
    while(1);
}

void rbvp_uart_puts(const char *s)
{
    while(*s)
        SYS_REG(RBVP_SYS_UART_DATA) = (unsigned char)*s++;
}

void udelay(unsigned us)
{
    uint32_t start = TIMER_REG(RBVP_TIMER_COUNTER);

    while(TIMER_REG(RBVP_TIMER_COUNTER) - start < us);
}

void mdelay(unsigned ms)
{
    while(ms--)
        udelay(1000);
}

/* Timer channel 0 is the kernel tick. */
static void tick_irq(void)
{
    TIMER_CH_REG(0, RBVP_TIMER_STATUS) = RBVP_TIMER_STATUS_EXPIRED;
    call_tick_tasks();
}

void tick_start(unsigned int interval_in_ms)
{
    TIMER_CH_REG(0, RBVP_TIMER_LOAD) = interval_in_ms * 1000;
    TIMER_CH_REG(0, RBVP_TIMER_CTRL) = RBVP_TIMER_CTRL_EN |
        RBVP_TIMER_CTRL_PERIODIC | RBVP_TIMER_CTRL_IRQEN;
    system_set_irq_handler(RBVP_IRQ_TIMER0, tick_irq);
    system_enable_irq(RBVP_IRQ_TIMER0);
}

/* Timer channel 1 is the user timer. */
static void timer_irq(void)
{
    TIMER_CH_REG(1, RBVP_TIMER_STATUS) = RBVP_TIMER_STATUS_EXPIRED;

    if(pfn_timer)
        pfn_timer();
}

bool timer_set(long cycles, bool start)
{
    if(cycles <= 0)
        return false;

    if(start && pfn_unregister)
    {
        pfn_unregister();
        pfn_unregister = NULL;
    }

    TIMER_CH_REG(1, RBVP_TIMER_LOAD) = cycles;
    return start ? timer_start() : true;
}

bool timer_start(void)
{
    TIMER_CH_REG(1, RBVP_TIMER_CTRL) = RBVP_TIMER_CTRL_EN |
        RBVP_TIMER_CTRL_PERIODIC | RBVP_TIMER_CTRL_IRQEN;
    system_set_irq_handler(RBVP_IRQ_TIMER1, timer_irq);
    system_enable_irq(RBVP_IRQ_TIMER1);
    return true;
}

void timer_stop(void)
{
    system_disable_irq(RBVP_IRQ_TIMER1);
    TIMER_CH_REG(1, RBVP_TIMER_CTRL) = 0;
    TIMER_CH_REG(1, RBVP_TIMER_STATUS) = RBVP_TIMER_STATUS_EXPIRED;
}

/* Power: a single-cell lithium battery whose voltage the host sets. */
unsigned short battery_level_disksafe = 3450;
unsigned short battery_level_shutoff = 3400;

/* Voltages (mV) at 0%, 10%, ... 100%. The charge table reads higher, as a cell
 * does while charging. Both end at RBVP_BATTERY_FULL_MV. */
unsigned short percent_to_volt_discharge[11] =
{
    3400, 3540, 3600, 3640, 3680, 3720, 3770, 3830, 3910, 4000, 4150
};

unsigned short percent_to_volt_charge[11] =
{
    3500, 3650, 3710, 3750, 3790, 3830, 3880, 3940, 4020, 4100, 4150
};

int _battery_voltage(void)
{
    return BATTERY_REG(RBVP_BATTERY_VOLTAGE);
}

unsigned int power_input_status(void)
{
    unsigned int status = POWER_INPUT_NONE;

    if(BATTERY_REG(RBVP_BATTERY_STATUS) & RBVP_BATTERY_STATUS_CHARGER)
        status |= POWER_INPUT_MAIN_CHARGER;
#ifdef HAVE_USB_POWER
    if(RBVP_REG(RBVP_USB_BASE, RBVP_USB_STATUS) & RBVP_USB_STATUS_VBUS)
        status |= POWER_INPUT_USB_CHARGER;
#endif
    return status;
}

bool charging_state(void)
{
    return !!(BATTERY_REG(RBVP_BATTERY_STATUS) & RBVP_BATTERY_STATUS_CHARGING);
}

void power_init(void)
{
}

void power_off(void)
{
    SYS_REG(RBVP_SYS_POWEROFF) = 1;
    while(1);
}

/* Hardware the platform does not have */
void adc_init(void)
{
}

void i2c_init(void)
{
}

bool dbg_hw_info(void)
{
    return false;
}

bool dbg_ports(void)
{
    return false;
}
