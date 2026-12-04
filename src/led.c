#include "board.h"
#include "led.h"
#include "clock.h"

void led_init(void)
{
    // Enable the bus clock for the PORT
    mclk_enable_bus_clock(
        &MCLK_REGS->MCLK_APBBMASK,
        MCLK_APBBMASK_PORT_Msk
    );

    // Use standard GPIO functions
    PORT_REGS->GROUP[BOARD_LED_PIN / 32U].PORT_PINCFG[(BOARD_LED_PIN % 32U)] = 0U;

    // set the initial output to a high level?LED off
    PORT_REGS->GROUP[BOARD_LED_PIN / 32U].PORT_OUTSET = (1U << (BOARD_LED_PIN % 32U));

    // configure the pins as outputs
    PORT_REGS->GROUP[BOARD_LED_PIN / 32U].PORT_DIRSET = (1U << (BOARD_LED_PIN % 32U));
}

void led_toggle(void)
{
    PORT_REGS->GROUP[BOARD_LED_PIN / 32U].PORT_OUTTGL = (1U << (BOARD_LED_PIN % 32U));
}

void led_off(void)
{
    PORT_REGS->GROUP[BOARD_LED_PIN / 32U].PORT_OUTSET = (1U << (BOARD_LED_PIN % 32U));
}

void led_on(void)
{
    PORT_REGS->GROUP[BOARD_LED_PIN / 32U].PORT_OUTCLR = (1U << (BOARD_LED_PIN % 32U));
}