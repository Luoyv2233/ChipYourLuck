#ifndef CHIPYOURLUCK_SHIFT595_H
#define CHIPYOURLUCK_SHIFT595_H

#include "spi.h"

/* Initialize mode 0, MSB first, and drive latch low without updating outputs. */
spi_status_t shift595_init(uint32_t hz);

/* Send bits 23..0 in that order, then pulse latch only after TXC.
 * The future CS/RST mapper supplies this raw word after the PCB is verified.
 */
spi_status_t shift595_write24(uint32_t outputs);

#endif
