#include "millis.h"
#include "board.h"
#include "clock.h"

#define TC_TICKS_PER_MS (BOARD_SERVICE_GCLK_HZ / 1000U)
#if (BOARD_SERVICE_GCLK_HZ % 1000U) != 0U || TC_TICKS_PER_MS < 1U || TC_TICKS_PER_MS > 65536U
#error "The millisecond timer needs an integral COUNT16 compare period"
#endif

static volatile uint32_t uptime_ms;

bool millis_init(void)
{
    tc_count16_registers_t *tc = BOARD_MILLIS_TC;
    NVIC_DisableIRQ(BOARD_MILLIS_IRQ);
    mclk_enable_bus_clock(BOARD_MILLIS_APB_REG, BOARD_MILLIS_APB_MASK);
    if (!gclk_enable_peripheral_channel(BOARD_MILLIS_CHANNEL, BOARD_SERVICE_GCLK)) {
        return false;
    }

    tc->TC_CTRLA = TC_CTRLA_SWRST_Msk;
    if (!clock_wait_register(&tc->TC_SYNCBUSY, TC_SYNCBUSY_SWRST_Msk, 0U)) {
        return false;
    }
    tc->TC_CTRLA = TC_CTRLA_MODE_COUNT16 | TC_CTRLA_PRESCALER_DIV1;
    tc->TC_WAVE = TC_WAVE_WAVEGEN_MFRQ;
    tc->TC_CC[0] = (uint16_t)(TC_TICKS_PER_MS - 1U);
    if (!clock_wait_register(&tc->TC_SYNCBUSY, TC_SYNCBUSY_CC0_Msk, 0U)) {
        return false;
    }
    uptime_ms = 0U;
    tc->TC_INTFLAG = TC_INTFLAG_MC0_Msk;
    tc->TC_INTENSET = TC_INTENSET_MC0_Msk;
    NVIC_ClearPendingIRQ(BOARD_MILLIS_IRQ);

    tc->TC_CTRLA |= TC_CTRLA_ENABLE_Msk;
    if (!clock_wait_register(&tc->TC_SYNCBUSY, TC_SYNCBUSY_ENABLE_Msk, 0U)) {
        return false;
    }
    NVIC_EnableIRQ(BOARD_MILLIS_IRQ);
    return true;
}

void BOARD_MILLIS_HANDLER(void)
{
    if ((BOARD_MILLIS_TC->TC_INTFLAG & TC_INTFLAG_MC0_Msk) != 0U) {
        BOARD_MILLIS_TC->TC_INTFLAG = TC_INTFLAG_MC0_Msk;
        ++uptime_ms;
    }
}

uint32_t millis(void)
{
    return uptime_ms;
}
