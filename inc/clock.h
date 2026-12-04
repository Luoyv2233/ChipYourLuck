#ifndef INC_CLOCK
#define INC_CLOCK

#include <stdbool.h>
#include <stdint.h>

extern uint32_t SystemCoreClock;

/* Verify the Nano reset clock and set up GCLK1 before starting peripherals. */
bool clock_init(void);
void mclk_enable_bus_clock(volatile uint32_t *reg, uint32_t mask);
bool gclk_enable_peripheral_channel(uint8_t channel, uint8_t generator);
bool clock_wait_register(volatile const uint32_t *reg, uint32_t mask, uint32_t expected);

#endif
