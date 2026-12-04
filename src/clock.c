#include "clock.h"
#include "board.h"

uint32_t SystemCoreClock;

bool clock_wait_register(volatile const uint32_t *reg, uint32_t mask, uint32_t expected)
{
    /* Used during startup, before either timebase is available. */
    for (uint32_t attempts = 0U; attempts < 100000U; ++attempts) {
        if ((*reg & mask) == expected) {
            return true;
        }
    }
    return false;
}

void mclk_enable_bus_clock(volatile uint32_t *reg, uint32_t mask)
{
    *reg |= mask;
}

bool clock_init(void)
{
    MCLK_REGS->MCLK_APBAMASK |= MCLK_APBAMASK_GCLK_Msk;

    /* XC32's device startup leaves the reset clock tree in place. Validate
     * DFLL48M -> GCLK0 with a linear divide by 1 before using its frequency.
     */
    if (!clock_wait_register(&GCLK_REGS->GCLK_SYNCBUSY,
                             GCLK_SYNCBUSY_GENCTRL_GCLK0, 0U)) {
        return false;
    }
    uint32_t main_clock = GCLK_REGS->GCLK_GENCTRL[0];
    uint32_t mask = GCLK_GENCTRL_SRC_Msk | GCLK_GENCTRL_GENEN_Msk | GCLK_GENCTRL_DIVSEL_Msk;
    uint32_t gclk_div = (main_clock & GCLK_GENCTRL_DIV_Msk) >> GCLK_GENCTRL_DIV_Pos;
    uint8_t cpu_div = MCLK_REGS->MCLK_CPUDIV & MCLK_CPUDIV_DIV_Msk;
    if ((main_clock & mask) != (GCLK_GENCTRL_SRC_DFLL | GCLK_GENCTRL_GENEN_Msk) ||
        gclk_div > 1U || cpu_div == 0U ||
        (OSCCTRL_REGS->OSCCTRL_DFLLCTRLA & OSCCTRL_DFLLCTRLA_ENABLE_Msk) == 0U ||
        !clock_wait_register(&OSCCTRL_REGS->OSCCTRL_STATUS,
                             OSCCTRL_STATUS_DFLLRDY_Msk, OSCCTRL_STATUS_DFLLRDY_Msk)) {
        return false;
    }
    SystemCoreClock = BOARD_DFLL_HZ / cpu_div;

    /* Both the UART core and TC0 get this undisturbed DFLL-derived clock. */
    uint32_t sync_mask = GCLK_SYNCBUSY_GENCTRL_GCLK1;
    if (!clock_wait_register(&GCLK_REGS->GCLK_SYNCBUSY, sync_mask, 0U)) {
        return false;
    }
    GCLK_REGS->GCLK_GENCTRL[BOARD_SERVICE_GCLK] = GCLK_GENCTRL_SRC_DFLL |
        GCLK_GENCTRL_DIV(BOARD_SERVICE_GCLK_DIV) | GCLK_GENCTRL_GENEN_Msk;
    return clock_wait_register(&GCLK_REGS->GCLK_SYNCBUSY, sync_mask, 0U);
}

bool gclk_enable_peripheral_channel(uint8_t channel, uint8_t generator)
{
    volatile uint32_t *control = &GCLK_REGS->GCLK_PCHCTRL[channel];
    *control &= ~GCLK_PCHCTRL_CHEN_Msk;
    if (!clock_wait_register(control, GCLK_PCHCTRL_CHEN_Msk, 0U)) {
        return false;
    }
    uint32_t config = GCLK_PCHCTRL_GEN(generator) | GCLK_PCHCTRL_CHEN_Msk;
    *control = config;
    return clock_wait_register(control, GCLK_PCHCTRL_GEN_Msk | GCLK_PCHCTRL_CHEN_Msk,
                               config);
}
